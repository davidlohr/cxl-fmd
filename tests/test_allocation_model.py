# SPDX-License-Identifier: LGPL-2.1
"""
Allocation scenarios checked against a model kept by the test.

The other tests check one request at a time. These run sequences of
allocations and frees and compare what cxl-fmd answers, and what it then
serves, with an allocator of the test's own: a bitmap for the fixed
capacity of a memory domain (MemoryChunks), and a budget with the extents
given for a Dynamic Capacity region (mock/dcd-device.json).

- fixed capacity: seeded choices against the bitmap; holes that are split
  and coalesce; clients racing for the last free space;
- Dynamic Capacity: seeded adds and releases against the budget, then a
  drain of the whole region; a Contiguous add across holes that a Free one
  fills; the unused part of an add accepted in part; the capacity an
  unanswered add holds.
"""

import random

import pytest
import requests

from test_concurrency import together
from test_dcd import (SLD, SLD_ADD, SLD_RELEASE, TAG_SEED, dc_post,  # noqa: F401
                      dcd_daemon, host_response, release_body, started, wait_task)
from test_memory_lifecycle import SLD_CHUNKS, SLD_DOMAIN_MIB, SLD_SHIPPED

# the seed of every sequence here: a failure is the same on every run
SEED = 4701

GIB = 1024                      # MiB
UNITS = SLD_DOMAIN_MIB // GIB


# =============================================================================
# Fixed capacity: the chunks of a memory domain
# =============================================================================

class Bitmap:
    """A domain of UNITS GiB: chunks placed first fit, as cxl-fmd places
    one POSTed with no offset."""

    def __init__(self):
        self.used = [False] * UNITS

    def first_fit(self, units):
        run = 0
        for i, taken in enumerate(self.used):
            run = 0 if taken else run + 1
            if run == units:
                return i - units + 1
        return None

    def take(self, at, units):
        assert not any(self.used[at:at + units])
        self.used[at:at + units] = [True] * units

    def give(self, at, units):
        assert all(self.used[at:at + units])
        self.used[at:at + units] = [False] * units

    def free(self):
        return self.used.count(False)


def post_gib(api_client, units):
    """POST a chunk of @units GiB: (status, where it is, its offset in GiB)"""
    status, data, location = api_client.post(SLD_CHUNKS,
                                             {"MemoryChunkSizeMiB": units * GIB})
    if status != 201:
        return status, None, None
    assert data["MemoryChunkSizeMiB"] == units * GIB
    assert data["AddressRangeOffsetMiB"] % GIB == 0
    return status, location, data["AddressRangeOffsetMiB"] // GIB


def chunk_count(api_client):
    status, data = api_client.get(SLD_CHUNKS)
    assert status == 200
    return data["Members@odata.count"]


@pytest.mark.mock_topology("mock/single-sld.json")
class TestFixedCapacityAgainstABitmap:

    def test_seeded_choices(self, api_client):
        """48 allocations and frees, chosen by a seeded generator: each is
        answered as the bitmap says, 201 at the first hole that fits or 409
        with none that does; then, with everything freed, the whole domain
        is one chunk and nothing more fits."""
        rng = random.Random(SEED)
        model = Bitmap()
        chunks = {}             # where: (offset, units)
        assert api_client.delete(SLD_SHIPPED) == 204
        refused = 0

        for step in range(48):
            if chunks and rng.random() < 0.4:
                where = rng.choice(sorted(chunks))
                at, units = chunks.pop(where)
                assert api_client.delete(where) == 204, (step, where)
                model.give(at, units)
            else:
                units = rng.choice([1, 1, 2, 3, 4, 6])
                want = model.first_fit(units)
                status, where, at = post_gib(api_client, units)
                if want is None:
                    assert status == 409, (step, units, model.used)
                    refused += 1
                else:
                    assert (status, at) == (201, want), (step, units, model.used)
                    model.take(at, units)
                    chunks[where] = (at, units)
            assert chunk_count(api_client) == len(chunks), step

        # the sequence had requests that did not fit, some with room in all
        assert refused > 0
        for where in chunks:
            assert api_client.delete(where) == 204
        assert chunk_count(api_client) == 0
        assert post_gib(api_client, UNITS)[::2] == (201, 0)
        assert post_gib(api_client, 1)[0] == 409

    def test_split_holes_then_coalesce(self, api_client):
        """Holes that are not adjacent do not add up: 3 GiB free in three
        holes holds no 2 GiB chunk. A free between two of them makes one
        hole of the three, which a 3 GiB chunk then fills."""
        assert api_client.delete(SLD_SHIPPED) == 204
        where = []
        for i in range(UNITS):
            status, location, at = post_gib(api_client, 1)
            assert (status, at) == (201, i)
            where.append(location)
        for i in (1, 3, 5):
            assert api_client.delete(where[i]) == 204
        assert post_gib(api_client, 2)[0] == 409

        assert api_client.delete(where[2]) == 204       # 1, 2 and 3 are one hole
        assert post_gib(api_client, 3)[::2] == (201, 1)
        assert post_gib(api_client, 1)[::2] == (201, 5)
        assert post_gib(api_client, 1)[0] == 409
        assert chunk_count(api_client) == UNITS - 2

    def test_clients_race_for_the_last_space(self, api_client):
        """Eight clients ask for the last 4 GiB at the same moment: one has
        it, the others are refused with 409 and no chunk is made for them.
        Once it is given back, one of them has it."""
        base = api_client.base_url
        assert api_client.delete(SLD_SHIPPED) == 204
        assert post_gib(api_client, UNITS - 4)[::2] == (201, 0)

        def ask():
            r = requests.post(base + SLD_CHUNKS, json={"MemoryChunkSizeMiB": 4 * GIB},
                              timeout=30)
            return r.status_code, r.headers.get("Location")

        for _ in range(5):
            results = together([ask] * 8)
            assert sorted(status for status, _ in results) == [201] + [409] * 7, results
            winner = next(where for status, where in results if status == 201)
            assert chunk_count(api_client) == 2
            assert api_client.delete(winner) == 204
            assert chunk_count(api_client) == 1


# =============================================================================
# Dynamic Capacity: region 0 of cxl_dcd0
# =============================================================================

REGION_BASE = 16384             # MiB
REGION_LEN = 32768
BLOCK = 256
SEED_EXTENT = (16384, 4096, TAG_SEED)


def new_tag(n):
    return f"6f1a2c3e-0000-4000-8000-0000000001{n:02x}"


def extents(client):
    """What the device lists for its host: {(offset MiB, size MiB, tag)}"""
    status, data = client.get(SLD + "/MemoryExtents")
    assert status == 200
    listed = set()
    for member in data["Members"]:
        status, e = client.get(member["@odata.id"])
        assert status == 200
        listed.add((e["ExtentOffsetMiB"], e["ExtentSizeMiB"], e["Tag"]))
    return listed


def add(client, policy, mib, tag):
    """An add, once its host has answered: (status, the extents accepted)"""
    task = client.post(SLD_ADD, {"Policy": policy, "RegionNumber": 0, "Length": mib,
                                 "Tag": tag})
    if task[0] != 202:
        return task[0], set()
    done = wait_task(client, started(*task))
    got = {(e["ExtentOffsetBytes"] >> 20, e["ExtentSizeBytes"] >> 20, e["Tag"])
           for e in done["Oem"]["Cxl"]["DynamicCapacity"]["AcceptedExtents"]}
    return (200 if done["TaskState"] == "Completed" else 409), got


def check_region(have):
    """Extents lie in the region, on its blocks, and do not overlap"""
    end = REGION_BASE
    for at, size, _ in sorted(have):
        assert at >= end, have
        assert at % BLOCK == 0 and size % BLOCK == 0 and size > 0, have
        end = at + size
    assert end <= REGION_BASE + REGION_LEN, have


@pytest.mark.mock_topology("mock/dcd-device.json")
class TestDynamicCapacityAgainstABudget:

    def test_seeded_adds_and_releases(self, api_client):
        """24 Free adds and Tag-based releases, chosen by a seeded
        generator. An add that fits the region's free capacity is accepted
        in full, in extents that overlap none the host has; one that does
        not is refused with 409 and changes nothing. After each, the
        device lists exactly what the model has. Then everything is
        released and the whole region is added at once."""
        rng = random.Random(SEED)
        model = {SEED_EXTENT}
        tags = {}               # tag: MiB
        refused = 0

        for step in range(24):
            free = REGION_LEN - sum(size for _, size, _ in model)
            if tags and (len(tags) >= 10 or rng.random() < 0.3):
                tag = rng.choice(sorted(tags))
                status, _, _ = dc_post(api_client, SLD_RELEASE, release_body(
                    "TagBased", Tag=tag, Length=tags.pop(tag)))
                assert status == 200, (step, tag)
                model = {e for e in model if e[2] != tag}
            else:
                # up to 10 GiB, or 20 GiB about one time in three
                mib = BLOCK * rng.randint(4, 80 if rng.random() < 0.3 else 40)
                tag = new_tag(step)
                status, got = add(api_client, "Free", mib, tag)
                if mib > free:
                    assert status == 409 and not got, (step, mib, free)
                    refused += 1
                else:
                    assert status == 200, (step, mib, free)
                    assert sum(size for _, size, _ in got) == mib, (step, got)
                    assert all(t == tag for _, _, t in got), (step, got)
                    model |= got
                    tags[tag] = mib
            check_region(model)
            assert extents(api_client) == model, step

        # the sequence had adds that did not fit
        assert refused > 0
        for tag, mib in list(tags.items()) + [(TAG_SEED, SEED_EXTENT[1])]:
            status, _, _ = dc_post(api_client, SLD_RELEASE, release_body(
                "TagBased", Tag=tag, Length=mib))
            assert status == 200, tag
        assert extents(api_client) == set()
        status, got = add(api_client, "Free", REGION_LEN, new_tag(0xf0))
        assert status == 200 and got == {(REGION_BASE, REGION_LEN, new_tag(0xf0))}
        assert add(api_client, "Free", BLOCK, new_tag(0xf1))[0] == 409

    def test_contiguous_across_holes(self, api_client):
        """Two 4 GiB holes that are not adjacent: a Contiguous add of 8 GiB
        is refused, and a Free one is given both."""
        model = {SEED_EXTENT}
        mine = []
        for i in range(7):
            status, got = add(api_client, "Contiguous", 4096, new_tag(i))
            assert status == 200 and len(got) == 1, (i, got)
            model |= got
            mine.append(next(iter(got)))
        check_region(model)
        assert sum(size for _, size, _ in model) == REGION_LEN
        for i in (1, 4):
            status, _, _ = dc_post(api_client, SLD_RELEASE, release_body(
                "TagBased", Tag=new_tag(i), Length=4096))
            assert status == 200
            model.discard(mine[i])
        assert extents(api_client) == model

        assert add(api_client, "Contiguous", 8192, new_tag(0x10)) == (409, set())
        assert extents(api_client) == model
        status, got = add(api_client, "Free", 8192, new_tag(0x11))
        assert status == 200
        assert {(at, size) for at, size, _ in got} == {mine[1][:2], mine[4][:2]}
        assert add(api_client, "Free", BLOCK, new_tag(0x12))[0] == 409


def test_unused_part_of_an_add_is_free_again(dcd_daemon):  # noqa: F811
    """A host that accepts three of the six blocks offered: the other three
    are the region's again, and the next add starts where they did."""
    client = dcd_daemon(host_response(add="part"))
    first = SEED_EXTENT[0] + SEED_EXTENT[1]
    status, got = add(client, "Free", 6 * BLOCK, new_tag(1))
    assert status == 200 and got == {(first, 3 * BLOCK, new_tag(1))}
    status, got = add(client, "Free", 2 * BLOCK, new_tag(2))
    assert status == 200 and got == {(first + 3 * BLOCK, BLOCK, new_tag(2))}
    assert extents(client) == {SEED_EXTENT, (first, 3 * BLOCK, new_tag(1)),
                               (first + 3 * BLOCK, BLOCK, new_tag(2))}


def test_unanswered_add_holds_its_capacity(dcd_daemon):  # noqa: F811
    """An add its host has not answered has its capacity, with nothing
    listed for the host: an add that needs any of it is refused, and one
    that fits beside it is not."""
    client = dcd_daemon(host_response(add="never"))
    free = REGION_LEN - SEED_EXTENT[1]
    body = {"Policy": "Free", "RegionNumber": 0, "Length": free - BLOCK,
            "Tag": new_tag(1)}
    held = started(*client.post(SLD_ADD, body))
    assert extents(client) == {SEED_EXTENT}

    status, data, _ = client.post(SLD_ADD, dict(body, Length=2 * BLOCK, Tag=new_tag(2)))
    assert status == 409, data
    beside = started(*client.post(SLD_ADD, dict(body, Length=BLOCK, Tag=new_tag(3))))
    status, data, _ = client.post(SLD_ADD, dict(body, Length=BLOCK, Tag=new_tag(4)))
    assert status == 409, data

    for task in (held, beside):
        status, now = client.get(task["@odata.id"])
        assert status == 200 and now["TaskState"] == "Running"
    assert extents(client) == {SEED_EXTENT}

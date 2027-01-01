# SPDX-License-Identifier: LGPL-2.1
"""
The kill-point sweep: cxl-fmd dies at each step of its journal I/O in turn
while an operation is under way, and is started again on the same state
directory (--state-dir, src/journal.c).

The daemon that dies is cxl-fmd-killpoints, the daemon's own sources built
with FMD_KILL_POINTS (include/killpoint.h, tests/killpoint.c): each
FMD_KILL_POINT() it passes is counted, and it dies by SIGKILL at the one
CXL_FMD_KILL_AT names. The daemon that is started again is the cxl-fmd
that is installed, which has no kill point in it.

For each operation the journal has a record of and a mock topology can be
asked for, the points it passes are learnt from one run that is not killed
(CXL_FMD_KILL_LOG), and the operation is then run once for each point, to
die there. SIGKILL loses nothing that was written, so a point at which
something is written and not synced is also died at with that cut off
(CXL_FMD_KILL_LOSE, the "lost" of a case), as a power failure may; a
"half-written" point leaves half a line. Then the invariants of
check_restart() are checked. Deaths during start-up are swept the same
way, on a new state directory, on one with a bind under way, on one whose
last line a death cut short, and on one with the record of a Set LD
Allocations or a Set Partition Info that was not sent, which the start
ends.

What "lost" covers: the end of each file of the journal's, back to its
last fmd_journal_sync(). A file is one of the journal's from the first
line written to it (not from its first sync), and what it had before that
counts as synced: nothing for journal.tmp, what an earlier run left for
journal.jsonl. So an end record, a boot record written and not synced, and
every line of a journal.tmp not synced yet are lost. The file is followed
by its inode: a journal.tmp renamed over journal.jsonl without having been
synced is an empty journal.jsonl in a "lost" death after the rename. What
it does not cover: a directory entry (a rename, or a file made, whose
directory was not synced is not undone), a loss of only part of what was
not synced, and a loss anywhere but at the end of a file.

What is not swept: Set Partition Info for a chunk of an SLD, which a mock
is not sent (src/redfish/handlers.c); the commands of a PBR fabric
(--pbr-manage), whose records hold nothing; and the journal written again
because it grew past 1 MiB, which is the code a start runs (compact_locked())
at another moment. tests/discovery-tests.c has those against hardware
answers.

A mock topology is loaded again from its file at each start ("only the
tasks and their holds carry over, not what the mock device did",
docs/Redfish-API.md, "Operations under way across a restart"): what is
checked after a restart is the task and its hold, not what the device has.
"""

import json
import os
import shutil
import signal
import subprocess
import tempfile
import time
import traceback
from pathlib import Path

import pytest
import requests

from conftest import PROJECT_ROOT, _find_free_port

REDFISH = "/redfish/v1"
TASKS = REDFISH + "/TaskService/Tasks"
CONNECTIONS = REDFISH + "/Fabrics/CXL/Connections"
CONNECTION = CONNECTIONS + "/switch_0_vcs0_vppb1_p2"
DCD = REDFISH + "/Chassis/cxl_dcd0/PCIeDevices/cxl_dcd0"
DCD_LD = DCD + "/CXLLogicalDevices/0"
TAG_SEED = "6f1a2c3e-0000-4000-8000-000000000001"   # an extent of the file's
TAG_NEW = "6f1a2c3e-0000-4000-8000-0000000000aa"
MLD_CHUNKS = (REDFISH + "/Chassis/cxl_mld_0/MemoryDomains/cxl_mld_0_domain0"
              "/MemoryChunks")
MLD_CHUNK = MLD_CHUNKS + "/cxl_mld_0_ld0_chunk"
SLD_MEMORY = REDFISH + "/Chassis/sld_0/Memory/sld_0"

# the kinds of record whose operation is a Task again after a restart
TASK_KINDS = ("bind", "unbind", "dc_add", "dc_release")

# A defect the sweep found and that is not fixed: (operation, kill point,
# "kept" or "lost") -> what it is. The case must fail (a strict xfail).
KNOWN_DEFECTS = {}


@pytest.fixture(scope="session")
def killpoints_executable():
    """cxl-fmd-killpoints: the one meson built (tests/meson.build), which
    must be there when meson names it; else the one of a build directory."""
    named = os.environ.get("CXL_FMD_KILLPOINTS")
    if named:
        assert Path(named).exists(), f"{named} was not built"
        return Path(named)
    roots = [Path(r) for r in (os.environ.get("MESON_BUILD_ROOT"),) if r]
    roots += [PROJECT_ROOT / "build", PROJECT_ROOT / "builddir"]
    for root in roots:
        if (root / "tests" / "cxl-fmd-killpoints").exists():
            return root / "tests" / "cxl-fmd-killpoints"
    pytest.skip("cxl-fmd-killpoints is not built")


# ---- the operations ----

def mock(name):
    return json.loads((PROJECT_ROOT / "mock" / name).read_text())


def switch_topology(bind_time_ms, bound):
    """background-bind.json: a switch that binds in the background, or at
    once (no bind_time_ms), with vPPB 1 of VCS 0 unbound or bound to sld_0"""
    topology = mock("background-bind.json")
    switch = topology["switches"][0]
    if bind_time_ms:
        switch["bind_time_ms"] = bind_time_ms
    else:
        del switch["bind_time_ms"]
    if bound:
        switch["vcs"][0]["vppbs"][1].update(
            {"binding_status": "bound_physical_port", "bound_port_id": 2})
    return topology


def dcd_topology():
    """dcd-device.json with only its SLD, whose host answers after 3 turns
    of the event loop: the add is seen pending first"""
    topology = mock("dcd-device.json")
    topology["devices"] = [d for d in topology["devices"] if d["id"] == "cxl_dcd0"]
    topology["devices"][0]["dcd"]["host_response"] = {"after_ticks": 3}
    return topology


def partition_topology():
    """fm-boots-first.json with all of sld_0's capacity partitionable"""
    topology = mock("fm-boots-first.json")
    dev = topology["devices"][0]
    assert dev["id"] == "sld_0"
    dev["identify_memory_device"].update({"volatile_capacity_mb": 0,
                                          "persistent_capacity_mb": 0,
                                          "partition_align_mb": 256})
    dev["partition_info"] = {"active_volatile_mb": 16384, "active_persistent_mb": 0,
                             "next_volatile_mb": 0, "next_persistent_mb": 0}
    return topology


def members(base, collection):
    response = requests.get(base + collection, timeout=30)
    assert response.status_code == 200, response.text
    return [m["@odata.id"] for m in response.json()["Members"]]


def state_of(base, uri):
    """Status.State of @uri, None if it is not there"""
    response = requests.get(base + uri, timeout=30)
    if response.status_code == 404:
        return None
    assert response.status_code == 200, response.text
    return response.json()["Status"]["State"]


class Operation:
    """
    A request that has a journal record: its mock topology, the daemon's
    arguments, the status it is answered with, and, for the checks after a
    restart, what its hold is (held()), what there is with no hold
    (free()), and what a second one may leave at most (once()).
    """
    name = kind = None
    args = ()
    status = 202
    records = 1         # the journal records of prepare() and send()

    def topology(self):
        raise NotImplementedError

    def prepare(self, base):
        """What the request needs done first, in the same run"""

    def send(self, base):
        raise NotImplementedError

    def held(self, base):
        raise NotImplementedError

    def free(self, base):
        raise NotImplementedError

    def once(self, base):
        assert len(members(base, TASKS)) <= 1


class Bind(Operation):
    """A Connection POST: Bind vPPB (5201h)"""
    kind = "bind"

    def __init__(self, name, bind_time_ms):
        self.name = name
        self.bind_time_ms = bind_time_ms
        # "201 Created ... a Connection whose bind the switch finished
        # before answering"; 202 "when the switch binds ... in the
        # background" (HTTP Status Codes)
        self.status = 202 if bind_time_ms else 201

    def topology(self):
        return switch_topology(self.bind_time_ms, False)

    def send(self, base):
        chunks = members(base, REDFISH + "/Chassis/sld_0/MemoryDomains")
        chunk = members(base, chunks[0] + "/MemoryChunks")[0]
        return requests.post(base + CONNECTIONS, timeout=30, json={
            "ConnectionType": "Memory",
            "Links": {
                "InitiatorEndpoints": [
                    {"@odata.id": REDFISH + "/Fabrics/CXL/Endpoints/switch_0_host0"}],
                "TargetEndpoints": [
                    {"@odata.id": REDFISH + "/Fabrics/CXL/Endpoints/sld_0"}]},
            "MemoryChunkInfo": [{"MemoryChunk": {"@odata.id": chunk}}]})

    def held(self, base):
        # "its Connection is `Starting` or `Updating`, and its vPPB held"
        assert state_of(base, CONNECTION) == "Starting"
        assert members(base, CONNECTIONS) == [CONNECTION]

    def free(self, base):
        assert members(base, CONNECTIONS) == []

    def once(self, base):
        assert members(base, CONNECTIONS) == [CONNECTION]
        assert len(members(base, TASKS)) <= 1


class Unbind(Operation):
    """A Connection DELETE: Unbind vPPB (5202h)"""
    kind = "unbind"

    def __init__(self, name, bind_time_ms):
        self.name = name
        self.bind_time_ms = bind_time_ms
        self.status = 202 if bind_time_ms else 204

    def topology(self):
        return switch_topology(self.bind_time_ms, True)

    def send(self, base):
        return requests.delete(base + CONNECTION, timeout=30)

    def held(self, base):
        assert state_of(base, CONNECTION) == "Updating"

    def free(self, base):
        assert state_of(base, CONNECTION) == "Enabled"

    def once(self, base):
        # unbound, or being unbound by one task
        assert state_of(base, CONNECTION) in (None, "Updating")
        assert len(members(base, TASKS)) <= 1


class DynamicCapacity(Operation):
    """DynamicCapacityAdd (5604h), DynamicCapacityRelease and a
    MemoryExtent DELETE (5605h)"""

    def __init__(self, name, kind, method, uri, body=None):
        self.name = name
        self.kind = kind
        self.method = method
        self.uri = uri
        self.body = body

    def topology(self):
        return dcd_topology()

    def send(self, base):
        return requests.request(self.method, base + self.uri, json=self.body,
                                timeout=30)

    def held(self, base):
        # its "hold on the host and Tag": "409 ... a Dynamic Capacity add,
        # release or `MemoryExtent` `DELETE` for a host and Tag a `Task`
        # already follows ... (`ResourceInUse`, nothing sent)"
        response = self.send(base)
        assert response.status_code == 409, response.text
        assert "ResourceInUse" in response.text

    def free(self, base):
        # the file's extent, and nothing following its host
        assert state_of(base, DCD + "/MemoryExtents/ext_0_400000000") == "Enabled"


class ChunkDelete(Operation):
    """A MemoryChunk DELETE on an MLD: Set LD Allocations (5402h)"""
    name = "chunk-delete"
    kind = "ld_alloc"
    status = 204

    def topology(self):
        return mock("mld-device.json")

    def send(self, base):
        return requests.delete(base + MLD_CHUNK, timeout=30)

    def held(self, base):
        raise AssertionError("a Set LD Allocations is read at the start, not held")

    def free(self, base):
        # no chunk of the device is fenced: all four of the file are served
        assert len(members(base, MLD_CHUNKS)) == 4
        response = requests.get(base + MLD_CHUNK, timeout=30)
        assert response.status_code == 200, response.text

    def once(self, base):
        assert len(members(base, MLD_CHUNKS)) == 3


class ChunkPost(ChunkDelete):
    """A MemoryChunk POST on an MLD, into the room a DELETE made"""
    name = "chunk-post"
    status = 201
    records = 2

    def prepare(self, base):
        response = requests.delete(base + MLD_CHUNK, timeout=30)
        assert response.status_code == 204, response.text

    def send(self, base):
        memory = REDFISH + "/Chassis/cxl_mld_0/Memory/cxl_mld_0_ld0"
        return requests.post(base + MLD_CHUNKS, timeout=30, json={
            "MemoryChunkSizeMiB": 1024,
            "InterleaveSets": [{"Memory": {"@odata.id": memory}}]})

    def once(self, base):
        assert len(members(base, MLD_CHUNKS)) == 4


class PatchMemory(Operation):
    """A Memory PATCH: Set Partition Info (4101h)"""
    name = "memory-patch"
    kind = "sld_partition"
    status = 200
    # Set Partition Info is not sent as an MCTP message unless allowed
    args = ("--allow-mctp-restricted",)

    def topology(self):
        return partition_topology()

    def staged(self, base):
        response = requests.get(base + SLD_MEMORY, timeout=30)
        assert response.status_code == 200, response.text
        return response.json().get("CXL", {}).get("StagedVolatileSizeMiB")

    def send(self, base):
        return requests.patch(base + SLD_MEMORY, timeout=30,
                              json={"CXL": {"StagedVolatileSizeMiB": 1024}})

    def held(self, base):
        raise AssertionError("a mock's partition is as its file has it")

    def free(self, base):
        assert self.staged(base) in (None, 0)

    def once(self, base):
        assert self.staged(base) == 1024


OPERATIONS = [
    Bind("bind-background", 100),
    Bind("bind-at-once", 0),
    Unbind("unbind-background", 100),
    Unbind("unbind-at-once", 0),
    DynamicCapacity("dc-add", "dc_add", "POST",
                    DCD_LD + "/Actions/CXLLogicalDevice.DynamicCapacityAdd",
                    {"Policy": "Free", "RegionNumber": 0, "Length": 1024,
                     "Tag": TAG_NEW}),
    DynamicCapacity("dc-release", "dc_release", "POST",
                    DCD_LD + "/Actions/CXLLogicalDevice.DynamicCapacityRelease",
                    {"Policy": "TagBased", "ForcedRemoval": False,
                     "SanitizeOnRelease": False, "Tag": TAG_SEED, "Length": 1024}),
    DynamicCapacity("extent-delete", "dc_release", "DELETE",
                    DCD + "/MemoryExtents/ext_0_400000000"),
    ChunkDelete(),
    ChunkPost(),
    PatchMemory(),
]


# ---- the daemon ----

class Daemon:
    """A cxl-fmd on @topology and @state, started and not waited for"""

    def __init__(self, executable, topology, state, args=(), env=None):
        port = _find_free_port()
        self.base = f"http://localhost:{port}"
        self.log = tempfile.TemporaryFile()
        self.proc = subprocess.Popen(
            [str(executable), "-M", str(topology), "-p", str(port), "-e", "0",
             "-r", "0", "--state-dir", str(state), *args],
            stdout=self.log, stderr=subprocess.STDOUT,
            env=dict(os.environ, **(env or {})))

    def output(self):
        self.log.seek(0)
        return self.log.read().decode(errors="replace")[-3000:]

    def serving(self, timeout=30):
        """Whether it came to serve requests; False if it exited instead"""
        end = time.monotonic() + timeout
        while time.monotonic() < end and self.proc.poll() is None:
            try:
                if requests.get(self.base + REDFISH, timeout=5).status_code == 200:
                    return True
            except requests.ConnectionError:
                time.sleep(0.01)
        return False

    def died(self, timeout=15):
        """Its exit status once it is dead; None if it lives on"""
        try:
            return self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            return None

    def stop(self):
        """SIGTERM: its exit status"""
        if self.proc.poll() is None:
            self.proc.terminate()
        status = self.died(10)
        if status is None:
            self.proc.kill()
            self.proc.wait()
        self.log.close()
        return status


def passed(log):
    """The points of a CXL_FMD_KILL_LOG: (name, bytes not synced) each"""
    if not log.exists():
        return []
    points = []
    for n, line in enumerate(log.read_text().splitlines(), 1):
        number, name, unsynced = line.split()
        assert int(number) == n, f"{log}: line {n} is point {number}"
        points.append((name, int(unsynced.split("=")[1])))
    return points


def journal(state):
    """
    journal.jsonl as a start has to take it: every line but the last a
    JSON object, and the last one too if it ends in a newline ("A last
    line a crash cut short is left out"). Returns the records, and whether
    a last line was cut short.
    """
    path = Path(state) / "journal.jsonl"
    if not path.exists():
        return [], False
    lines = path.read_bytes().split(b"\n")
    torn = lines.pop() != b""
    records = []
    for n, line in enumerate(lines, 1):
        try:
            record = json.loads(line)
        except ValueError:
            raise AssertionError(f"line {n} of {path} is no JSON: {line[:60]!r}")
        assert isinstance(record, dict) and "t" in record, f"line {n}: {line[:60]!r}"
        records.append(record)
    return records, torn


def under_way(records):
    """Id -> the last "op" record of each operation with no "end" """
    live, every = {}, {}
    for record in records:
        if record["t"] == "op":
            live[record["id"]] = every[record["id"]] = record
        elif record["t"] == "end":
            live.pop(record["id"], None)
    return live, every


# ---- the invariants ----

def check_restart(executable, op, topology, state, answer):
    """
    What must hold of @state, which a death left, when cxl-fmd is started on
    it again. @answer is the response the client had to the request of @op
    before the death, None for none.

    (a) An answer is kept: the operation a client was answered for is in
        the journal. While it has no end record, "a bind or unbind is its
        `Task` again, under its Id, `Interrupted`, with
        `Oem.Cxl.OperatorDecision` `Required`", and a Dynamic Capacity
        task "is its `Task` again, under its Id, with its request,
        baseline and hold on the host and Tag". Once it has one, it is
        over: nothing of it is made again.
    (b) No answer, no surprise: the Tasks served are those of the records
        with no end, each with its hold, and nothing else is held: no
        task without a record, no hold without a task, one record a
        request.
    (c) The start is not refused, whatever the death left, and neither is
        the one after the operator has ended what was taken up ("A
        `DELETE` of the monitor of a task taken up again ends it ...
        (`204` ...), and frees what it held"), which finds nothing to
        take up and a journal of one line: "The journal is written again
        with only the records not ended at each start".
    (d) The file is one a start takes: whole lines, but for a last one cut
        short.
    (e) The request made again then is answered as the first was, and
        leaves one hold.
    """
    # (d), on what the death left
    records, _ = journal(state)
    live, every = under_way(records)
    kinds = [r["kind"] for r in every.values()]
    assert len(every) <= op.records, f"{len(every)} records, not {op.records}: {kinds}"
    assert all(kind == op.kind for kind in kinds), kinds

    # (a)
    answered_task = None
    if answer is not None:
        assert answer.status_code == op.status, answer.text
        assert len(every) == op.records, \
            f"answered {answer.status_code} with no record on the disk"
        if answer.status_code == 202:
            answered_task = answer.json()
            assert answered_task["Id"] in every, \
                f"answered with Task {answered_task['Id']}, which has no record"
    tasks = {i: r for i, r in live.items() if r["kind"] in TASK_KINDS}

    # (c): the start
    daemon = Daemon(executable, topology, state, op.args)
    try:
        assert daemon.serving(), "the start was refused:\n" + daemon.output()
        assert not (Path(state) / "journal.tmp").exists()
        # (d): written again at the start, with no line cut short ...
        again, torn = journal(state)
        assert not torn
        # ... the boot record and what is under way; a Set LD Allocations
        # or Set Partition Info is read at the start, and is over
        assert [r["t"] for r in again].count("boot") == 1
        assert set(under_way(again)[0]) == set(tasks)

        # (a), (b): the tasks of the records, and no other
        served = members(daemon.base, TASKS)
        assert sorted(served) == sorted(f"{TASKS}/{i}" for i in tasks)
        for task_id in tasks:
            response = requests.get(f"{daemon.base}{TASKS}/{task_id}", timeout=30)
            assert response.status_code == 200, response.text
            task = response.json()
            assert task["Id"] == task_id
            assert task["TaskState"] == "Interrupted", task
            assert task["Oem"]["Cxl"]["OperatorDecision"] == "Required", task
            if answered_task and answered_task["Id"] == task_id:
                assert task["@odata.id"] == answered_task["@odata.id"]
                assert task["TaskMonitor"] == answered_task["TaskMonitor"]
            monitor = requests.get(daemon.base + task["TaskMonitor"], timeout=30)
            assert monitor.status_code == 202, monitor.text
            assert "DELETE" in monitor.headers.get("Allow", "")
        if tasks:
            op.held(daemon.base)
        else:
            op.free(daemon.base)

        # the operator ends what was taken up, which frees what it held
        for task_id in tasks:
            monitor = f"{daemon.base}{REDFISH}/TaskService/TaskMonitors/{task_id}"
            assert requests.delete(monitor, timeout=30).status_code == 204
            assert requests.get(f"{daemon.base}{TASKS}/{task_id}",
                                timeout=30).status_code == 404
        assert members(daemon.base, TASKS) == []
        op.free(daemon.base)
    finally:
        status = daemon.stop()
    assert status == 0, f"exit status {status} at SIGTERM"

    # (c): the start after it
    daemon = Daemon(executable, topology, state, op.args)
    try:
        assert daemon.serving(), "the third start was refused:\n" + daemon.output()
        assert members(daemon.base, TASKS) == []
        op.free(daemon.base)
        last, torn = journal(state)
        assert [r["t"] for r in last] == ["boot"] and not torn, last
        assert not (Path(state) / "journal.tmp").exists()

        # (e)
        op.prepare(daemon.base)
        response = op.send(daemon.base)
        assert response.status_code == op.status, response.text
        op.once(daemon.base)
        assert len(under_way(journal(state)[0])[1]) == op.records
    finally:
        status = daemon.stop()
    assert status == 0, f"exit status {status} at SIGTERM"


# ---- the sweep ----

class Sweep:
    """The cases of one test: each is run whatever the one before came to,
    and those that failed fail the test together"""

    def __init__(self, name):
        self.name = name
        self.cases = 0
        self.failures = []
        self.start = time.monotonic()

    def case(self, point, mode, check):
        label = f"{self.name}, killed at {point} (what was not synced {mode})"
        known = KNOWN_DEFECTS.get((self.name, point, mode))
        self.cases += 1
        try:
            check()
        except (AssertionError, requests.RequestException, KeyError,
                ValueError) as e:
            if known:
                return
            line = traceback.extract_tb(e.__traceback__)[-1]
            self.failures.append(f"{label}: {line.name}():{line.lineno}: "
                                 f"{type(e).__name__}: {str(e)[:1500]}")
            return
        if known:
            self.failures.append(f"{label}: passed, with a defect known: {known}")

    def done(self, points):
        print(f"\nkill points: {self.name}: {points} points, {self.cases} deaths, "
              f"{time.monotonic() - self.start:.1f} s")
        assert not self.failures, "\n\n".join(self.failures)


def modes(point):
    """How to die at @point: with all that was written kept, and, where
    some of it is not synced, with that lost (not where half a line is
    written: that is what is lost there)"""
    name, unsynced = point
    if unsynced and not name.endswith(":half-written"):
        return ("kept", "lost")
    return ("kept",)


def kill_env(log, at=0, mode="kept", name=None):
    """@at: the point to die at, the @at-th of those of @name if one is
    given"""
    env = {"CXL_FMD_KILL_LOG": str(log), "CXL_FMD_KILL_AT": str(at)}
    if name:
        env["CXL_FMD_KILL_NAME"] = name
    if mode == "lost":
        env["CXL_FMD_KILL_LOSE"] = "1"
    return env


def settled(log, count=None):
    """
    The points passed once the last request's response has been sent, which
    is after its client has it; with @count, once there are that many
    """
    end = time.monotonic() + 30
    points = []
    while time.monotonic() < end:
        points = passed(log)
        if count is None and points and points[-1][0] == "request:answered":
            return points
        if count is not None and len(points) >= count:
            return points
        time.sleep(0.005)
    raise AssertionError(f"not settled: {points[-3:]}")


def write_topology(op, tmp_path):
    path = tmp_path / f"{op.name}.json"
    path.write_text(json.dumps(op.topology()))
    return path


def learn(killpoints, op, topology, tmp_path):
    """
    The points @op passes when nothing kills: those of the start, those of
    what it needs done first, and those from its request to its end. With
    CXL_FMD_KILL_AT 0 no point kills, and the daemon stops as any does.
    """
    state, log = tmp_path / "learn", tmp_path / "learn.log"
    daemon = Daemon(killpoints, topology, state, op.args, kill_env(log))
    try:
        assert daemon.serving(), daemon.output()
        prepared = len(passed(log))
        if op.records > 1:
            op.prepare(daemon.base)
            prepared = len(settled(log))
        response = op.send(daemon.base)
        assert response.status_code == op.status, response.text
        # Over once its end record is written and the response sent, which
        # is told from one reading of the log and of nothing else: a point
        # is in the log once it is passed, and the end record's is passed
        # after its line is in the file. (The journal read as well, in a
        # second read, can have an end record that the points read before
        # it do not.)
        end = time.monotonic() + 30
        while time.monotonic() < end:
            points = passed(log)
            names = [name for name, _ in points[prepared:]]
            if ("request:answered" in names and
                    "journal:end-record:written-not-synced" in names and
                    names[-1] in ("request:answered",
                                  "journal:end-record:written-not-synced")):
                break
            time.sleep(0.02)
        else:
            raise AssertionError(f"{op.name} did not end: {points[prepared:]}")
        # read after the log said so: the file can only have more than then
        assert not under_way(journal(state)[0])[0], f"{op.name}: {names}"
        if op.status == 202:
            task = requests.get(daemon.base + response.json()["@odata.id"],
                                timeout=30).json()
            assert task["TaskState"] == "Completed", task
    finally:
        status = daemon.stop()
    assert status == 0, f"exit status {status} with no kill point asked for"
    # no point is passed once the operation is over, nor as the daemon stops
    assert passed(log) == points, (passed(log)[len(points):], points[prepared:])
    return prepared, points


def die_at(killpoints, op, topology, state, log, points, at, mode, prepared):
    """
    @op on a new @state, the daemon to die at the point @at of @points, those
    learn() saw it pass: the response the client had, None if the connection
    broke, and whether the response had been sent. The daemon is dead,
    killed, at that point. @prepared: the points passed before the request.

    The point is named to the daemon, as the n-th of its name, and not by
    its number among them all: the request's thread and the event loop's
    both pass points, a task's end record against the response of its
    request, and which comes first is not the same from a run to the next.
    """
    expected = points[at - 1][0]
    nth = [name for name, _ in points[:at]].count(expected)
    daemon = Daemon(killpoints, topology, state, op.args,
                    kill_env(log, nth, mode, expected))
    try:
        assert daemon.serving(), daemon.output()
        op.prepare(daemon.base)
        assert len(settled(log, prepared)) == prepared
        try:
            answer = op.send(daemon.base)
        except requests.ConnectionError:
            answer = None
        status = daemon.died()
        assert status == -signal.SIGKILL, \
            f"exit status {status}, not killed:\n{daemon.output()}"
    finally:
        daemon.stop()
    died = [name for name, _ in passed(log)]
    assert died[-1:] == [expected] and died.count(expected) == nth, \
        f"died at {died[-1:]}, the {died.count(expected)}. of it, not at " \
        f"the {nth}. {expected}"
    learned = [name for name, _ in points[:prepared]]
    sent = died.count("request:answered") > learned.count("request:answered")
    return answer, sent


@pytest.mark.parametrize("op", OPERATIONS, ids=[op.name for op in OPERATIONS])
def test_death_at_each_point_of_an_operation(killpoints_executable,
                                             cxl_fmd_executable, tmp_path, op):
    topology = write_topology(op, tmp_path)
    prepared, points = learn(killpoints_executable, op, topology, tmp_path)
    names = [name for name, _ in points[prepared:]]
    # the steps of its record, and those of its answer
    for name in ("journal:op-record:before-write", "journal:op-record:half-written",
                 "journal:op-record:written-before-sync", "journal:op-record:synced",
                 "journal:intent:durable-before-command",
                 "journal:end-record:before-write", "journal:end-record:half-written",
                 "journal:end-record:written-not-synced",
                 "request:handled-before-response", "request:answered"):
        assert name in names, f"{op.name} does not pass {name}: {names}"

    sweep = Sweep(op.name)
    for at in range(prepared + 1, len(points) + 1):
        name = points[at - 1][0]
        for mode in modes(points[at - 1]):
            state = tmp_path / f"state-{at}-{mode}"
            log = tmp_path / f"kill-{at}-{mode}.log"

            def check():
                answer, sent = die_at(killpoints_executable, op, topology, state,
                                      log, points, at, mode, prepared)
                # the response is sent by "request:answered", and not before
                if sent:
                    assert answer is not None, "no answer, and it was sent"
                else:
                    assert answer is None, "an answer before it was sent"
                check_restart(cxl_fmd_executable, op, topology, state, answer)

            sweep.case(name, mode, check)
            shutil.rmtree(state, ignore_errors=True)
    sweep.done(len(names))


def state_left_at(killpoints, op, topology, tmp_path, point):
    """A state directory whose daemon died at @point of @op, with all that
    was written kept: the directory, and the answer the client had"""
    prepared, points = learn(killpoints, op, topology, tmp_path)
    at = prepared + [name for name, _ in points[prepared:]].index(point) + 1
    state = tmp_path / "left"
    answer, _ = die_at(killpoints, op, topology, state, tmp_path / "prepare.log",
                       points, at, "kept", prepared)
    return state, answer


def state_with_a_bind_under_way(killpoints, op, topology, tmp_path):
    """A state directory whose daemon died with a bind answered"""
    state, answer = state_left_at(killpoints, op, topology, tmp_path,
                                  "request:answered")
    assert answer.status_code == 202
    assert len(under_way(journal(state)[0])[0]) == 1
    return state


def state_with_a_line_cut_short(killpoints, op, topology, tmp_path):
    """A state directory whose daemon died with half its bind's record
    written"""
    state, answer = state_left_at(killpoints, op, topology, tmp_path,
                                  "journal:op-record:half-written")
    assert answer is None
    records, torn = journal(state)
    assert [r["t"] for r in records] == ["boot"] and torn
    return state


def state_with_a_command_not_answered(killpoints, op, topology, tmp_path):
    """A state directory whose daemon died with the record of a command on
    the disk and the command not sent: a Set LD Allocations or a Set
    Partition Info, which the next start reads the device for and ends"""
    state, answer = state_left_at(killpoints, op, topology, tmp_path,
                                  "journal:intent:durable-before-command")
    assert answer is None
    records, torn = journal(state)
    assert [r["kind"] for r in under_way(records)[0].values()] == [op.kind]
    assert not torn
    return state


def operation(name):
    return next(op for op in OPERATIONS if op.name == name)


# the state a start is died on: the operation that left it, and how
STARTS = {"new-state": ("bind-background", None),
          "bind-under-way": ("bind-background", state_with_a_bind_under_way),
          "line-cut-short": ("bind-background", state_with_a_line_cut_short),
          "chunk-delete-not-answered": ("chunk-delete",
                                        state_with_a_command_not_answered),
          "memory-patch-not-answered": ("memory-patch",
                                        state_with_a_command_not_answered)}

START_POINTS = ("journal:open:read-before-boot-record",
                "journal:boot-record:before-write",
                "journal:boot-record:half-written",
                "journal:boot-record:written-before-sync",
                "journal:boot-record:synced", "journal:open:boot-record-durable",
                "journal:compact:before-tmp-file",
                "journal:compact-record:before-write",
                "journal:compact-record:half-written",
                "journal:compact-record:written-not-synced",
                "journal:compact:tmp-synced-before-rename",
                "journal:compact:renamed-before-dir-sync",
                "journal:compact:dir-synced")
# those of the end record of an operation the start reads the device for
START_END_POINTS = ("journal:end-record:before-write",
                    "journal:end-record:half-written",
                    "journal:end-record:written-not-synced")


@pytest.mark.parametrize("on", STARTS)
def test_death_at_each_point_of_a_start(killpoints_executable, cxl_fmd_executable,
                                        tmp_path, on):
    """
    The daemon dies while it starts: reading the journal, writing its boot
    record, taking up what was under way, ending what a read of the device
    settles (a Set LD Allocations, a Set Partition Info), writing the file
    again. The next start comes up and serves, with what was under way
    before, no more and no less.
    """
    op, prepared = operation(STARTS[on][0]), STARTS[on][1]
    topology = write_topology(op, tmp_path)
    first = tmp_path / "first"
    if prepared:
        first = prepared(killpoints_executable, op, topology, tmp_path)
    before = under_way(journal(first)[0])[0]
    tasks = {i for i, r in before.items() if r["kind"] in TASK_KINDS}

    def copy_of(name):
        state = tmp_path / name
        if first.exists():
            shutil.copytree(first, state)
        return state

    # The points of a start that is not killed. All are passed before a
    # request is served (src/main.c: the journal is opened, read, taken up
    # and written again before fmd_redfish_start()), so the log is whole
    # once the daemon serves: it has no more when the daemon has stopped.
    log = tmp_path / "start.log"
    daemon = Daemon(killpoints_executable, topology, copy_of("start"), op.args,
                    kill_env(log))
    try:
        assert daemon.serving(), daemon.output()
        points = passed(log)
    finally:
        assert daemon.stop() == 0
    assert passed(log) == points, passed(log)[len(points):]
    names = [name for name, _ in points]
    for name in START_POINTS + (START_END_POINTS if before and not tasks else ()):
        assert name in names, f"a start does not pass {name}: {names}"
    if on == "line-cut-short":
        assert names[0] == "journal:open:torn-line-cut", names
    # with the file known from its first write, not from its first sync:
    # the boot record and each line of journal.tmp are not synced once
    # written, and are died at with them lost
    for name in ("journal:boot-record:written-before-sync",
                 "journal:compact-record:written-not-synced"):
        assert dict(points)[name] > 0, f"nothing not synced at {name}: {points}"

    sweep = Sweep("start-on-" + on)
    for at in range(1, len(points) + 1):
        name = points[at - 1][0]
        for mode in modes(points[at - 1]):
            state = copy_of(f"state-{at}-{mode}")
            kill_log = tmp_path / f"kill-{at}-{mode}.log"

            def check():
                daemon = Daemon(killpoints_executable, topology, state, op.args,
                                kill_env(kill_log, at, mode))
                try:
                    status = daemon.died()
                    assert status == -signal.SIGKILL, \
                        f"exit status {status}, not killed:\n{daemon.output()}"
                finally:
                    daemon.stop()
                died = passed(kill_log)
                assert len(died) == at and died[-1][0] == name, died[-1:]
                # What was under way still is: a start loses no record. One
                # that is no task is ended by the start, and gone only once
                # its end record is written, and either kept or left out
                # of the file that was renamed over the journal.
                left = set(under_way(journal(state)[0])[0])
                assert left <= set(before), left - set(before)
                assert tasks <= left, tasks - left
                if left != set(before):
                    ended = "journal:end-record:written-not-synced" in names[:at]
                    renamed = "journal:compact:renamed-before-dir-sync" in names[:at]
                    assert ended and (mode == "kept" or renamed), \
                        f"{set(before) - left} has no record any more"
                check_restart(cxl_fmd_executable, op, topology, state, None)

            sweep.case(name, mode, check)
            shutil.rmtree(state, ignore_errors=True)
    sweep.done(len(names))


def test_the_installed_daemon_has_no_kill_point(killpoints_executable,
                                               cxl_fmd_executable, tmp_path):
    """
    The cxl-fmd that is installed has nothing of the kill points: none of
    their names nor of the environment variables is in its file, which
    all are in the test's, and the variables do nothing to it.
    """
    marks = (b"CXL_FMD_KILL_AT", b"CXL_FMD_KILL_LOG", b"CXL_FMD_KILL_LOSE",
             b"CXL_FMD_KILL_NAME",
             b"fmd_kill_point", b"journal:intent:durable-before-command",
             b"request:answered", b"half-written")
    installed = Path(cxl_fmd_executable).read_bytes()
    instrumented = Path(killpoints_executable).read_bytes()
    for mark in marks:
        assert mark in instrumented, mark
        assert mark not in installed, mark

    op = OPERATIONS[0]
    log = tmp_path / "kill.log"
    daemon = Daemon(cxl_fmd_executable, write_topology(op, tmp_path),
                    tmp_path / "state", op.args, kill_env(log, 1))
    try:
        assert daemon.serving(), daemon.output()
        assert op.send(daemon.base).status_code == op.status
    finally:
        assert daemon.stop() == 0
    assert not log.exists()

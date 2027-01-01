# SPDX-License-Identifier: LGPL-2.1
"""
"faults" of a mock topology (docs/mock-topology.md, Faults): the nth time
cxl-fmd would send a command to a device, a read among them, the device
answers with a return code, does not answer, carries the command out and
its response is lost, answers with less than the output payload, or
answers late. What cxl-fmd makes of it is what it makes of the same from
hardware.
"""

import json
import re
import subprocess
import threading
import time
from pathlib import Path

import pytest
import requests

from conftest import RedfishClient, _find_free_port, _wait_for_service
from test_bound_actions import PORT, port_of
from test_dcd import (MLD, MLD_REFERENCE, SLD, SLD_ADD, SLD_LD0, SLD_RELEASE,
                      TAG_NEW, TAG_SEED, TAG_SHARED, dc_delete, dc_post,
                      extent_ids, release_body, task_over)
from test_kill_points import MLD_CHUNK
from test_ld_security import BODY, FLAG, LD, MEMORY
from test_orchestration import bindings, bound, chunk_of
from test_pbr_fabric import BIND_PID, VDSP, make_pid_fabric  # noqa: F401
from test_tasks import post_connection

ROOT = Path(__file__).resolve().parent.parent
SWITCH = "switch_0"
HOST = "switch_0_host0"


@pytest.fixture
def start(cxl_fmd_executable, tmp_path):
    """start(base, change, *args) runs cxl-fmd on the mock topology @base as
    change() leaves it, and returns a RedfishClient for it."""
    started = []

    def run(base, change, *args):
        topology = json.loads((ROOT / "mock" / base).read_text())
        change(topology)
        path = tmp_path / f"topology-{len(started)}.json"
        path.write_text(json.dumps(topology))
        port = _find_free_port()
        # read through another handle: the daemon's offset is not moved
        log_path = tmp_path / f"log-{len(started)}"
        log = log_path.open("w+b")
        proc = subprocess.Popen([str(cxl_fmd_executable), "--mock", str(path),
                                 "--port", str(port), *args],
                                stdout=log, stderr=subprocess.STDOUT)
        started.append((proc, log))
        if not _wait_for_service(f"http://localhost:{port}/redfish/v1"):
            pytest.fail("cxl-fmd did not start:\n" +
                        log_path.read_text(errors="replace"))
        client = RedfishClient(f"http://localhost:{port}")
        client.log = lambda: log_path.read_text(errors="replace")
        return client

    yield run

    for proc, log in started:
        died = proc.poll()
        proc.terminate()
        rc = proc.wait(timeout=10)
        log.seek(0)
        text = log.read().decode(errors="replace")
        log.close()
        assert died is None, f"cxl-fmd exited during the test:\n{text[-4000:]}"
        assert rc == 0, f"cxl-fmd did not shut down cleanly:\n{text[-4000:]}"


@pytest.fixture
def daemon(start):
    return lambda change, *args: start("background-bind.json", change, *args)


@pytest.fixture
def dcd_daemon(start):
    return lambda change, *args: start("dcd-device.json", change, *args)


def faults(*entries, time_ms=0):
    def change(t):
        t["faults"] = list(entries)
        for sw in t.get("switches", []):
            sw["bind_time_ms"] = time_ms
    return change


def fault(command, result, device=SWITCH, **kw):
    """An entry of "faults"; a @result of None is an entry with none"""
    entry = dict(device=device, command=command, **kw)
    if result is not None:
        entry["result"] = result
    return entry


def bind(client, dev="sld_0"):
    return post_connection(client.base_url, HOST, dev, chunk_of(client, dev))


def fired(client, command):
    """How many faults of @command the mock has said were due"""
    return client.log().count(f"mock fault: {command} ")


def counted(command, device=SWITCH):
    """An entry that changes nothing, for every @command to @device: the
    mock says each is due, so fired() counts the commands cxl-fmd sends
    and not only those that fail. It goes after the entries that do
    something: the first of the file that is due is the one."""
    return fault(command, None, device=device, delay_ms=0, count=0)


def marked_while_unread(client, command, count, marked):
    """marked() is so while the first @count reads @command of a device
    fail. cxl-fmd reads again on each turn of its loop, so when the last
    of them fails is not the test's to say: marked() is looked at, and if
    fewer than @count had failed after that, no read had been answered
    when it was. On a runner so slow that they all have, nothing is
    asserted here, and the count of the reads, which the caller asserts,
    still shows that what could not be read was read again."""
    seen = marked()
    if fired(client, command) < count:
        assert seen


@pytest.mark.parametrize("result,http", [
    ("busy", 503), ("unsupported", 501), ("invalid_input", 400),
    ("internal_error", 500)])
def test_bind_answered_with_a_return_code(daemon, result, http):
    """The switch answers Bind vPPB with the return code, once: nothing is
    bound, and the same request then binds."""
    client = daemon(faults(fault("5201h", result)))
    response = bind(client)
    assert response.status_code == http, response.text
    assert bound(bindings(client, SWITCH)) == {}
    assert bind(client).status_code == 201
    assert len(bound(bindings(client, SWITCH))) == 1


def test_retry_required_once_is_sent_again(daemon):
    """"An optional single retry may resolve the issue" (Table 8-208)."""
    client = daemon(faults(fault("5201h", "retry_required"),
                           fault("5201h", "busy", nth=3)))
    assert bind(client, "sld_0").status_code == 201
    assert fired(client, "5201h") == 1
    # the retry was the second Bind vPPB: the next is the third
    assert bind(client, "sld_1").status_code == 503


def test_retry_required_twice(daemon):
    client = daemon(faults(fault("5201h", "retry_required", count=2)))
    assert bind(client).status_code == 503
    assert bound(bindings(client, SWITCH)) == {}


def test_nth(daemon):
    """The second Bind vPPB the switch is sent, not the first."""
    client = daemon(faults(fault("5201h", "busy", nth=2)))
    assert bind(client, "sld_0").status_code == 201
    assert bind(client, "sld_1").status_code == 503
    assert bind(client, "sld_1").status_code == 201


def test_count_ends(daemon):
    client = daemon(faults(fault("5201h", "busy", count=2)))
    assert [bind(client).status_code for _ in range(3)] == [503, 503, 201]


def test_the_first_entry_that_is_due(daemon):
    """busy for two, unsupported for three: the third is the first that
    only the second entry has."""
    client = daemon(faults(fault("5201h", "busy", count=2),
                           fault("5201h", "unsupported", count=3)))
    assert [bind(client).status_code for _ in range(4)] == [503, 503, 501, 201]


def test_count_zero_is_every_time(daemon):
    client = daemon(faults(fault("5201h", "busy", count=0)))
    for _ in range(3):
        assert bind(client).status_code == 503


def interrupted(client, response):
    """A bind whose response could not be read is a task, Interrupted until
    a read of the switch settles it (docs/Redfish-API.md, "Binds and
    unbinds in the background")."""
    assert response.status_code == 202, response.text
    monitor = requests.get(client.base_url + response.headers["Location"],
                           timeout=30)
    assert monitor.status_code == 202
    assert monitor.json()["TaskState"] == "Interrupted"


def test_bind_not_answered(daemon):
    """No response, and the switch did nothing. cxl-fmd cannot know: the
    same request reads the switch, finds the vPPB unbound, and binds."""
    client = daemon(faults(fault("5201h", "no_response")))
    interrupted(client, bind(client))
    assert bound(bindings(client, SWITCH)) == {}
    assert bind(client).status_code == 201
    assert len(bound(bindings(client, SWITCH))) == 1


def test_bind_done_and_the_response_lost(daemon):
    """The switch bound the vPPB, and its response was lost: the task is
    the same, the vPPB reads bound, and the same request is answered with
    the Connection there is, with no second Bind vPPB."""
    client = daemon(faults(fault("5201h", "response_lost"),
                           fault("5201h", "internal_error", nth=2, count=0)))
    interrupted(client, bind(client))
    assert len(bound(bindings(client, SWITCH))) == 1
    assert bind(client).status_code == 200
    assert len(bound(bindings(client, SWITCH))) == 1


def test_bind_in_the_background_and_the_response_lost(daemon):
    """The switch started the bind in the background, and its response was
    lost. Nothing follows the operation, and it ends all the same: the
    vPPB reads bound once its time is up, and the switch takes another
    bind."""
    client = daemon(faults(fault("5201h", "response_lost"), time_ms=300))
    interrupted(client, bind(client, "sld_0"))
    time.sleep(0.6)
    assert bind(client, "sld_0").status_code == 200
    assert len(bound(bindings(client, SWITCH))) == 1
    response = bind(client, "sld_1")
    assert response.status_code == 202, response.text
    assert task_over(client, response.json())[0] == 201


def test_a_background_unbind_that_fails_and_a_bind_at_once(daemon):
    """No fault: the switch is busy until the task of its unbind has asked
    how it went, so the bind that follows at once does not take the
    unbind's return code from it."""
    def change(t):
        t["switches"][0]["bind_time_ms"] = 300
        t["switches"][0]["unbind_result"] = "invalid_input"
    client = daemon(change)
    response = bind(client, "sld_0")
    assert task_over(client, response.json())[0] == 201
    started = unbind(client, response.headers["Location"]
                     if "Connections" in response.headers["Location"]
                     else connection_of(client))
    assert started.status_code == 202, started.text
    deadline = time.time() + 10
    while bind(client, "sld_1").status_code == 503:
        assert time.time() < deadline
    status, data = task_over(client, started.json())
    assert status == 400, data
    assert "Invalid Input" in data["error"]["message"]


def connection_of(client):
    members = client.get("/redfish/v1/Fabrics/CXL/Connections")[1]["Members"]
    assert len(members) == 1
    return members[0]["@odata.id"]


def test_bind_in_the_background_lost_reads_bound_when_the_switch_is_read(daemon):
    """Nothing reads the switch until a bind or an unbind does: the vPPB
    is served Busy till then."""
    client = daemon(faults(fault("5201h", "response_lost"), time_ms=200))
    interrupted(client, bind(client, "sld_0"))
    time.sleep(0.5)
    assert bind(client, "sld_1").status_code in (201, 202)
    assert len(bound(bindings(client, SWITCH))) >= 1


def unbind(client, uri):
    return requests.delete(client.base_url + uri, timeout=30)


def test_unbind_not_answered(daemon):
    """The Connection stays, its unbind a task, Interrupted; the same
    DELETE reads the switch, finds the vPPB bound, and unbinds."""
    client = daemon(faults(fault("5202h", "no_response")))
    uri = bind(client).headers["Location"]
    interrupted(client, unbind(client, uri))
    assert len(bound(bindings(client, SWITCH))) == 1
    assert unbind(client, uri).status_code == 204
    assert bound(bindings(client, SWITCH)) == {}


def test_unbind_done_and_the_response_lost(daemon):
    """The vPPB reads unbound, and the same DELETE finds no Connection."""
    client = daemon(faults(fault("5202h", "response_lost")))
    uri = bind(client).headers["Location"]
    interrupted(client, unbind(client, uri))
    assert bound(bindings(client, SWITCH)) == {}
    assert unbind(client, uri).status_code == 404
    assert fired(client, "5202h") == 1


@pytest.mark.parametrize("count,http", [(1, 204), (2, 503)])
def test_unbind_retry_required(daemon, count, http):
    client = daemon(faults(fault("5202h", "retry_required", count=count)))
    uri = bind(client).headers["Location"]
    assert unbind(client, uri).status_code == http
    assert fired(client, "5202h") == count


def test_unbind_answered_busy(daemon):
    client = daemon(faults(fault("5202h", "busy")))
    made = bind(client)
    assert made.status_code == 201
    uri = made.headers["Location"]
    assert unbind(client, uri).status_code == 503
    assert len(bound(bindings(client, SWITCH))) == 1
    assert unbind(client, uri).status_code == 204
    assert bound(bindings(client, SWITCH)) == {}


ADD = {"Policy": "Free", "RegionNumber": 0, "Length": 1024, "Tag": TAG_NEW}


def test_add_capacity_answered_resources_exhausted(dcd_daemon):
    client = dcd_daemon(faults(fault("5604h", "resources_exhausted",
                                     device="cxl_dcd0")))
    before = extent_ids(client)
    status, data, _ = dc_post(client, SLD_ADD, ADD)
    assert status == 409
    assert "Insufficient free capacity" in data["error"]["message"]
    assert extent_ids(client) == before
    status, _, _ = dc_post(client, SLD_ADD, ADD)
    assert status == 200
    assert len(extent_ids(client)) == len(before) + 1


def test_add_capacity_not_answered(dcd_daemon):
    """No response, and the device did nothing: the add is a task until 3
    reads of the host have shown nothing of it (docs/DCD-FM-API.md)."""
    client = dcd_daemon(faults(fault("5604h", "no_response", device="cxl_dcd0")),
                        "--event-poll", "1")
    before = extent_ids(client)
    status, task, _ = client.post(SLD_ADD, ADD)
    assert status == 202, task
    status, data = task_over(client, task, timeout=20)
    assert status == 500
    assert data["error"]["message"].startswith("Outcome unknown: nothing observed")
    assert extent_ids(client) == before
    # the host was to be read again, and was: nothing is behind
    assert health(client) == {"OK"}
    assert dc_post(client, SLD_ADD, ADD)[0] == 200
    assert health(client) == {"OK"}


def test_add_capacity_done_and_the_response_lost(dcd_daemon):
    """The device added the capacity, and its response was lost: the task
    ends as the add does, on what is seen of the host."""
    client = dcd_daemon(faults(fault("5604h", "response_lost", device="cxl_dcd0")),
                        "--event-poll", "1")
    before = extent_ids(client)
    status, data, _ = dc_post(client, SLD_ADD, ADD)
    assert status == 200, data
    assert len(extent_ids(client)) == len(before) + 1
    assert fired(client, "5604h") == 1
    assert "Initiate Dynamic Capacity Add: outcome not known" in client.log()
    time.sleep(1.5)
    assert health(client) == {"OK"}


def test_a_fault_is_for_a_command_that_is_sent(dcd_daemon):
    """A Length that is not a multiple of the block size is refused, and
    nothing is sent (Table 7-72): the fault is for the add that is."""
    client = dcd_daemon(faults(fault("5604h", "busy", device="cxl_dcd0")))
    status, _, _ = client.post(SLD_ADD, dict(ADD, Length=1))
    assert status == 400
    assert fired(client, "5604h") == 0
    assert dc_post(client, SLD_ADD, ADD)[0] == 503
    assert dc_post(client, SLD_ADD, ADD)[0] == 200


def test_not_answered_and_the_task_ended(dcd_daemon):
    """The host is read again whether or not a task is left to wait."""
    client = dcd_daemon(faults(fault("5604h", "no_response", device="cxl_dcd0")))
    status, task, monitor = client.post(SLD_ADD, ADD)
    assert status == 202, task
    assert requests.delete(client.base_url + monitor, timeout=30).status_code == 204
    deadline = time.time() + 10
    while health(client) != {"OK"}:
        assert time.time() < deadline
        time.sleep(0.2)


def health(client):
    """The Health of every extent and region of the SLD's host"""
    out = set()
    for ext in extent_ids(client):
        out.add(client.get(f"{SLD}/MemoryExtents/{ext}")[1]["Status"]["Health"])
    for region in (0, 1):
        out.add(client.get(f"{SLD_LD0}/MemoryRegions/{region}")[1]["Status"]["Health"])
    return out


RELEASE = release_body("TagBased", Tag=TAG_SEED, Length=4096)


@pytest.mark.parametrize("result,http", [
    ("busy", 503), ("invalid_input", 400), ("resources_exhausted", 409)])
def test_release_answered_with_a_return_code(dcd_daemon, result, http):
    client = dcd_daemon(faults(fault("5605h", result, device="cxl_dcd0")))
    before = extent_ids(client)
    assert dc_post(client, SLD_RELEASE, RELEASE)[0] == http
    assert extent_ids(client) == before
    assert dc_post(client, SLD_RELEASE, RELEASE)[0] == 200
    assert extent_ids(client) == []


def test_release_done_and_the_response_lost(dcd_daemon):
    client = dcd_daemon(faults(fault("5605h", "response_lost", device="cxl_dcd0")))
    assert dc_post(client, SLD_RELEASE, RELEASE)[0] == 200
    assert extent_ids(client) == []
    assert "Initiate Dynamic Capacity Release: outcome not known" in client.log()


def load(cxl_fmd_executable, tmp_path, base, *entries):
    t = json.loads((ROOT / "mock" / base).read_text())
    t["faults"] = list(entries)
    path = tmp_path / "t.json"
    path.write_text(json.dumps(t))
    proc = subprocess.run([str(cxl_fmd_executable), "--mock", str(path),
                           "--check"], capture_output=True, text=True,
                          timeout=30)
    return proc.returncode, proc.stdout + proc.stderr


@pytest.mark.parametrize("base,entry,said", [
    ("background-bind.json", fault("5201h", "busy", device="nobody"),
     "no component nobody"),
    ("background-bind.json", fault("5604h", "busy"),
     "5604h is not a command"),
    ("background-bind.json", fault("bind", "busy"), "is not an opcode"),
    ("background-bind.json", fault("5201h", "sideways"), "is not a return code"),
    ("background-bind.json", fault("5201h", "busy", nth=0),
     "nth is not an integer from 1"),
    ("background-bind.json", fault("5201h", "busy", nth="2"),
     "nth is not an integer from 1"),
    ("background-bind.json", fault("5201h", "busy", nth=1 << 40),
     "nth is not an integer from 1"),
    ("background-bind.json", fault("5201h", "busy", count=-1),
     "count is not an integer from 0"),
    ("background-bind.json", fault("5201h", "busy", count=1.5),
     "count is not an integer from 0"),
    ("background-bind.json", fault("0x02h", "busy"), "is not an opcode"),
    ("background-bind.json", fault("+002h", "busy"), "is not an opcode"),
    ("background-bind.json", fault(" 002h", "busy"), "is not an opcode"),
    ("background-bind.json", fault("5201", "busy"), "is not an opcode"),
    ("background-bind.json", fault("5201H", "busy"), "is not an opcode"),
    ("background-bind.json", fault("05201h", "busy"), "is not an opcode"),
    ("background-bind.json", fault("5201h", "success"), "is not a return code"),
    ("dcd-device.json", fault("5402h", "busy", device="cxl_dcd0"),
     "5402h is not a command"),
    ("mld-device.json", fault("5604h", "busy", device="cxl_mld_0"),
     "5604h is not a command"),
    ("mld-device.json", fault("5605h", "busy", device="cxl_mld_0"),
     "5605h is not a command"),
    ("mld-device.json", fault("5602h", "busy", device="cxl_mld_0"),
     "5602h is not a command"),
    ("mld-device.json", fault("5603h", "busy", device="cxl_mld_0"),
     "5603h is not a command"),
    ("mld-device.json", fault("5606h", "busy", device="cxl_mld_0"),
     "5606h is not a command"),
    ("mld-device.json", fault("5607h", "busy", device="cxl_mld_0"),
     "5607h is not a command"),
    ("mld-device.json", fault("5608h", "busy", device="cxl_mld_0"),
     "5608h is not a command"),
    ("dcd-device.json", fault("5200h", "busy", device="cxl_dcd0"),
     "5200h is not a command"),
    ("background-bind.json", fault("4101h", "busy"), "4101h is not a command"),
    ("background-bind.json", fault("4100h", "busy"), "4100h is not a command"),
    ("mhd-device.json", fault("4101h", "busy", device="cxl_mhsld_0"),
     "4101h is not a command"),
    # a read changes nothing: its response lost is its response not come
    ("background-bind.json", fault("5200h", "response_lost"), "response_lost"),
    ("dcd-device.json", fault("5603h", "response_lost", device="cxl_dcd0"),
     "response_lost"),
    ("dcd-device.json", fault("5608h", "response_lost", device="cxl_dcd0"),
     "response_lost"),
    ("mld-device.json", fault("4100h", "response_lost", device="cxl_mld_0"),
     "response_lost"),
    # no output payload to be short of (the payload tables of CXL r4.0)
    ("background-bind.json", fault("5102h", "short_response"),
     "5102h has no output payload"),
    ("background-bind.json", fault("5201h", "short_response"),
     "5201h has no output payload"),
    ("background-bind.json", fault("5202h", "short_response"),
     "5202h has no output payload"),
    ("pbr-fabric.json", fault("5706h", "short_response", device="pbr_sw0"),
     "5706h has no output payload"),
    ("dcd-device.json", fault("5604h", "short_response", device="cxl_dcd0"),
     "5604h has no output payload"),
    ("dcd-device.json", fault("5605h", "short_response", device="cxl_dcd0"),
     "5605h has no output payload"),
    ("dcd-device.json", fault("5606h", "short_response", device="cxl_dcd0"),
     "5606h has no output payload"),
    ("dcd-device.json", fault("5607h", "short_response", device="cxl_dcd0"),
     "5607h has no output payload"),
    ("mld-device.json", fault("4101h", "short_response", device="cxl_mld_0"),
     "4101h has no output payload"),
    ("mld-device.json", fault("4304h", "short_response", device="cxl_mld_0"),
     "4304h has no output payload"),
    ("mld-device.json", fault("4501h", "short_response", device="cxl_mld_0"),
     "4501h has no output payload"),
    ("mld-device.json", fault("4502h", "short_response", device="cxl_mld_0"),
     "4502h has no output payload"),
    ("mld-device.json", fault("4503h", "short_response", device="cxl_mld_0"),
     "4503h has no output payload"),
    ("mld-device.json", fault("4504h", "short_response", device="cxl_mld_0"),
     "4504h has no output payload"),
    ("mld-device.json", fault("4505h", "short_response", device="cxl_mld_0"),
     "4505h has no output payload"),
    ("background-bind.json", fault("5201h", "busy", delay_ms=-1),
     "delay_ms is not an integer from 0 to 10000"),
    ("background-bind.json", fault("5201h", "busy", delay_ms=10001),
     "delay_ms is not an integer from 0 to 10000"),
    ("background-bind.json", fault("5201h", "busy", delay_ms="100"),
     "delay_ms is not an integer from 0 to 10000"),
    ("background-bind.json", fault("5201h", "busy", delay_ms=1.5),
     "delay_ms is not an integer from 0 to 10000"),
    ("background-bind.json", fault("5201h", None, delay_ms=1 << 40),
     "delay_ms is not an integer from 0 to 10000"),
    # only with delay_ms may an entry have no result
    ("background-bind.json", fault("5201h", None), "is not a return code"),
    ("background-bind.json", fault("5201h", None, delay_ms=None),
     "delay_ms is not an integer from 0 to 10000"),
    ("background-bind.json", fault("5201h", "sideways", delay_ms=100),
     "is not a return code"),
    ("background-bind.json", fault("5201h", 5, delay_ms=100),
     "is not a return code"),
    ("mhd-device.json", fault("4501h", "busy", device="cxl_mhsld_0"),
     "4501h is not a command"),
    ("mhd-device.json", fault("4304h", "busy", device="cxl_mhsld_0"),
     "4304h is not a command"),
    ("background-bind.json", fault("0002h", "response_lost"),
     "response_lost"),
    ("background-bind.json", fault("5706h", "busy"), "5706h is not a command"),
    ("dcd-device.json", fault("5201h", "busy", device="cxl_dcd0"),
     "5201h is not a command"),
    # a PBR switch that is only observed is not asked for its VCSs
    ("pbr-foreign.json", fault("5200h", "busy", device="pbr_sw1"),
     "5200h is not a command"),
    ("pbr-unmanaged.json", fault("5200h", "no_response", device="pbr_sw0"),
     "5200h is not a command"),
    ("pbr-unmanaged.json", fault("5200h", None, device="pbr_sw0", delay_ms=5),
     "5200h is not a command"),
])
def test_faults_that_are_refused(cxl_fmd_executable, tmp_path, base, entry, said):
    rc, out = load(cxl_fmd_executable, tmp_path, base, entry)
    assert rc != 0, out
    assert said in out, out


def test_faults_is_an_array(cxl_fmd_executable, tmp_path):
    t = json.loads((ROOT / "mock" / "single-sld.json").read_text())
    t["faults"] = {}
    path = tmp_path / "t.json"
    path.write_text(json.dumps(t))
    proc = subprocess.run([str(cxl_fmd_executable), "--mock", str(path),
                           "--check"], capture_output=True, text=True,
                          timeout=30)
    assert proc.returncode != 0
    assert "faults is not an array" in proc.stdout + proc.stderr


def test_background_status_not_answered(daemon):
    """Background Operation Status fails once, while the switch binds in
    the background: the bind is followed all the same, and ends bound."""
    client = daemon(faults(fault("0002h", "no_response"), time_ms=300))
    response = bind(client)
    assert response.status_code == 202, response.text
    status, _ = task_over(client, response.json())
    assert status == 201
    assert len(bound(bindings(client, SWITCH))) == 1
    assert "background operation status failed" in client.log()


def test_background_status_never_answered(daemon):
    """A switch that does not answer Background Operation Status, several
    times over, is asked no more, and the task is Interrupted. The switch
    ends the bind all the same: the same POST reads the vPPB bound."""
    client = daemon(faults(fault("0002h", "no_response", count=0),
                           counted("5200h"), time_ms=100))
    response = bind(client)
    assert response.status_code == 202, response.text
    assert fired(client, "5200h") == 2
    deadline = time.time() + 20
    while fired(client, "0002h") < 5:
        assert time.time() < deadline
        time.sleep(0.1)
    time.sleep(0.3)
    assert fired(client, "0002h") == 5
    assert response.json()["@odata.id"] and client.get(
        response.json()["@odata.id"])[1]["TaskState"] == "Interrupted"
    # the vPPB was read once more before the task gave up: still busy
    assert fired(client, "5200h") == 3
    assert bind(client).status_code == 200
    assert len(bound(bindings(client, SWITCH))) == 1


FREEZE = LD + "/Actions/CXLLogicalDevice.FreezeSecurityState"


@pytest.mark.parametrize("result,http", [
    ("invalid_security_state", 409), ("incorrect_passphrase", 400),
    ("busy", 503), ("unsupported", 501), ("internal_error", 500),
    ("no_response", 500)])
def test_security_command(start, result, http):
    """Freeze Security State (4504h), answered with each return code the
    action tells apart, and not answered; then carried out."""
    client = start("mld-device.json",
                   faults(fault("4504h", result, device="cxl_mld_0")), FLAG)
    assert requests.post(client.base_url + FREEZE, json={},
                         timeout=30).status_code == http
    assert requests.post(client.base_url + FREEZE, json={},
                         timeout=30).status_code == 200


@pytest.mark.parametrize("action,command", [
    ("SetPassphrase", "4501h"), ("DisablePassphrase", "4502h"),
    ("Unlock", "4503h"), ("FreezeSecurityState", "4504h"),
    ("PassphraseSecureErase", "4505h")])
def test_each_security_command_has_its_opcode(start, action, command):
    client = start("mld-device.json",
                   faults(fault(command, "busy", device="cxl_mld_0")), FLAG)
    uri = f"{LD}/Actions/CXLLogicalDevice.{action}"
    for other in BODY:
        if other != action:
            assert client.post(f"{LD}/Actions/CXLLogicalDevice.{other}",
                               BODY[other])[0] == 200
    assert client.post(uri, BODY[action])[0] == 503
    assert client.post(uri, BODY[action])[0] == 200


def test_scan_media(start):
    client = start("mld-device.json",
                   faults(fault("4304h", "busy", device="cxl_mld_0")), FLAG)
    scan = MEMORY + "/Actions/Memory.ScanMedia"
    body = {"PhysicalAddress": "0x0", "Length": 4096}
    assert client.post(scan, body)[0] == 400
    assert client.post(scan, body)[0] == 200


def test_scan_media_not_answered(start):
    client = start("mld-device.json",
                   faults(fault("4304h", "no_response", device="cxl_mld_0")), FLAG)
    assert client.post(MEMORY + "/Actions/Memory.ScanMedia",
                       {"PhysicalAddress": "0x0", "Length": 4096})[0] == 400


def test_scan_media_started_in_the_background(start):
    """Background Command Started is what a device answers Scan Media
    with: not a failure."""
    client = start("mld-device.json",
                   faults(fault("4304h", "background_command_started",
                                device="cxl_mld_0")), FLAG)
    assert client.post(MEMORY + "/Actions/Memory.ScanMedia",
                       {"PhysicalAddress": "0x0", "Length": 4096})[0] == 200
    assert fired(client, "4304h") == 1


@pytest.mark.parametrize("result", ["busy", "no_response"])
def test_reset_of_a_port(daemon, result):
    client = daemon(faults(fault("5102h", result)))
    reset = PORT % (SWITCH, port_of(client.base_url, SWITCH, 3))
    assert client.post(reset, {})[0] == 400
    assert client.post(reset, {})[0] == 200


def fabric_log(fabric):
    """The daemon's log, through a handle of its own"""
    with open(fabric.log.name, errors="replace") as f:
        return f.read()


def pid_fault(result, device="pbr_sw0", **kw):
    def change(t):
        t["faults"] = [fault("5706h", result, device=device, **kw)]
    return change


def test_configure_pid_binding_answered_with_a_return_code(make_pid_fabric):
    """As "pbr_faults" has it: the Host ES answers the second step Internal
    Error, and the first is undone."""
    fabric = make_pid_fabric(change=pid_fault("internal_error"))
    started = fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    done = fabric.finish(started)
    assert done.status_code == 500, done.text
    assert "the first step was undone" in done.json()["error"]["message"]
    assert fabric.get(VDSP)["BindingStatus"] == "Unbound"
    again = fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    assert fabric.finish(again).status_code == 204


def test_configure_pid_binding_first_step_busy(make_pid_fabric):
    fabric = make_pid_fabric(change=pid_fault("busy", device="pbr_sw2"))
    response = fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    assert response.status_code == 503, response.text
    assert fabric.get(VDSP)["BindingStatus"] == "Unbound"


@pytest.mark.parametrize("result", ["invalid_input", "internal_error",
                                    "no_response"])
def test_set_ld_allocations_not_done(start, result):
    """Set LD Allocations (5402h) refused, failed or not answered, and the
    LD as it was: the chunk stays, and the same DELETE then removes it."""
    client = start("mld-device.json",
                   faults(fault("5402h", result, device="cxl_mld_0")))
    assert client.delete(MLD_CHUNK) == 500
    assert client.get(MLD_CHUNK)[0] == 200
    assert client.delete(MLD_CHUNK) == 204
    assert client.get(MLD_CHUNK)[0] == 404


def test_set_ld_allocations_done_and_the_response_lost(start):
    """What the LD has is read back (cxl-fmd's choice), and it shows the
    allocation gone: the DELETE is answered as one that was answered."""
    client = start("mld-device.json",
                   faults(fault("5402h", "response_lost", device="cxl_mld_0")))
    assert client.delete(MLD_CHUNK) == 204
    assert client.get(MLD_CHUNK)[0] == 404
    assert fired(client, "5402h") == 1
    assert "allocation: outcome not known" in client.log()


@pytest.mark.parametrize("count,http", [(1, 204), (2, 503)])
def test_configure_pid_binding_retry_required(make_pid_fabric, count, http):
    """The first step, to the Downstream ES, answered Retry Required: sent
    again once."""
    fabric = make_pid_fabric(change=pid_fault("retry_required",
                                              device="pbr_sw2", count=count))
    response = fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    if http == 503:
        assert response.status_code == 503, response.text
        assert fabric.get(VDSP)["BindingStatus"] == "Unbound"
    else:
        assert fabric.finish(response).status_code == 204
        assert fabric.get(VDSP)["BindingStatus"] == "BoundPID"
    assert fabric_log(fabric).count("mock fault: 5706h ") == count


def test_configure_pid_binding_in_the_background_not_followed(make_pid_fabric):
    """The Host ES started the binding in the background and does not
    answer Background Operation Status: the task ends with the outcome
    not known. The switch ends the operation all the same, and takes the
    next."""
    def change(t):
        for sw in t["switches"]:
            sw["bind_time_ms"] = 200
        t["faults"] = [fault("0002h", "no_response", device="pbr_sw0", count=5)]
    fabric = make_pid_fabric(change=change)
    started = fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    assert fabric.finish(started).status_code == 500
    time.sleep(0.5)
    again = fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    assert again.status_code != 503, again.text


def test_configure_pid_binding_second_step_not_followed(make_pid_fabric):
    """As above, of the switch of a second step, which is sent with the
    task already under way: the Downstream ES ends the unbind nothing
    asked about, and is not busy to the second step of a later PID
    unbind. It answers that one Invalid Input: its VCS is unbound by
    now."""
    def change(t):
        for sw in t["switches"]:
            sw["bind_time_ms"] = 200
        t["faults"] = [fault("0002h", "no_response", device="pbr_sw2", count=5)]
    fabric = make_pid_fabric(bound=True, change=change)
    started = fabric.post(f"{VDSP}/Actions/Oem/Cxl.UnbindPID", {})
    assert fabric.finish(started).status_code == 500
    time.sleep(0.5)
    again = fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    assert fabric.finish(again).status_code == 204
    done = fabric.finish(fabric.post(f"{VDSP}/Actions/Oem/Cxl.UnbindPID", {}))
    assert "ongoing background operation" not in done.text
    assert done.status_code == 400, done.text
    assert "the unbind of the Downstream ES VCS, failed: cmd input was invalid" \
        in done.json()["error"]["message"]


def test_a_pid_binding_reads_the_switch(make_pid_fabric):
    """A bind in the background on the Downstream ES, its status never
    answered: the task is Interrupted. The PID unbind whose second step
    goes to that switch finds the bind over, and the task ends."""
    from test_journal import chunk_of
    from test_tasks import post_connection

    def change(t):
        t["switches"][2]["vcs"][0]["vppbs"][1] = {"vppb_id": 1,
                                                  "binding_status": "unbound"}
        for sw in t["switches"]:
            sw["bind_time_ms"] = 300
        t["faults"] = [fault("0002h", "no_response", device="pbr_sw2", count=5)]
    fabric = make_pid_fabric(bound=True, change=change)
    response = post_connection(fabric.base, "pbr_sw0_host0", "pbr_sw2_dev0",
                               chunk_of(fabric.base, "pbr_sw2_dev0"))
    assert response.status_code == 202, response.text
    monitor = fabric.base + response.headers["Location"]
    deadline = time.time() + 20
    while requests.get(monitor, timeout=30).json().get("TaskState") != "Interrupted":
        assert time.time() < deadline
        time.sleep(0.1)
    unbound = fabric.finish(fabric.post(f"{VDSP}/Actions/Oem/Cxl.UnbindPID", {}))
    assert unbound.status_code == 204, unbound.text
    task = fabric.get(response.json()["@odata.id"])
    assert task["TaskState"] == "Completed", task
    assert "The vPPB is bound (read from the vPPB" in fabric_log(fabric)


def test_configure_pid_binding_not_answered(make_pid_fabric):
    fabric = make_pid_fabric(change=pid_fault("no_response"))
    started = fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    done = fabric.finish(started)
    assert done.status_code == 500, done.text
    assert "no response" in done.json()["error"]["message"]
    assert fabric.get(VDSP)["BindingStatus"] == "Unbound"


def test_configure_pid_binding_done_and_the_response_lost(make_pid_fabric):
    """The Host ES bound the vPPB, and its response was lost: the switch
    is read, shows it done, and the bind ends as one that was answered."""
    fabric = make_pid_fabric(change=pid_fault("response_lost"))
    started = fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    assert fabric.finish(started).status_code == 204
    assert fabric.get(VDSP)["BindingStatus"] == "BoundPID"
    assert "mock fault: 5706h is carried out" in fabric_log(fabric)


def test_every_entry_that_is_refused_is_said(cxl_fmd_executable, tmp_path):
    rc, out = load(cxl_fmd_executable, tmp_path, "background-bind.json",
                   fault("5201h", "sideways"), fault("5201h", "busy"),
                   fault("bind", "busy"))
    assert rc != 0
    assert "faults 0: result" in out and "faults 2: command" in out
    assert "faults 1" not in out


SLD_MEMORY = "/redfish/v1/Chassis/sld_0/Memory/sld_0"
SLD_CHUNKS = "/redfish/v1/Chassis/sld_0/MemoryDomains/sld_0_domain0/MemoryChunks"
STAGE = {"CXL": {"StagedVolatileSizeMiB": 1024}}


@pytest.fixture
def partition_daemon(start):
    """fm-boots-first.json with all of sld_0 partitionable, and the faults
    @entries; Set Partition Info allowed (test_partition_bound.py)."""
    def run(*entries):
        def change(t):
            dev = t["devices"][0]
            assert dev["id"] == "sld_0"
            dev["identify_memory_device"].update({
                "volatile_capacity_mb": 0, "persistent_capacity_mb": 0,
                "partition_align_mb": 256})
            dev["partition_info"] = {
                "active_volatile_mb": 0, "active_persistent_mb": 16384,
                "next_volatile_mb": 0, "next_persistent_mb": 0}
            # an entry for 4100h or 4101h is the SLD's
            t["faults"] = [dict(e, device="sld_0") if e["command"][:2] == "41"
                           else e for e in entries]
        client = start("fm-boots-first.json", change, FLAG)
        # room in the domain for the chunk of the tests
        assert client.delete(SLD_CHUNKS + "/sld_0_chunk0") == 204
        return client
    return run


def staged(client, uri=SLD_MEMORY):
    """StagedVolatileSizeMiB of the Memory; None with no change pending"""
    status, data = client.get(uri)
    assert status == 200
    return data.get("CXL", {}).get("StagedVolatileSizeMiB")


def patch(client, uri=SLD_MEMORY, body=STAGE):
    response = requests.patch(client.base_url + uri, json=body, timeout=30)
    return response.status_code, (response.json() if response.content else None)


@pytest.mark.parametrize("result", [
    "unsupported", "invalid_input", "retry_required", "busy",
    "invalid_security_state", "media_disabled", "invalid_payload_length",
    "unsupported_mailbox_or_cci"])
def test_set_partition_info_refused(partition_daemon, result):
    """Set Partition Info (4101h) answered with a return code that says
    nothing was changed: nothing is read back, and nothing is staged."""
    client = partition_daemon(fault("4101h", result))
    status, data = patch(client)
    assert status == 500
    assert data["error"]["message"] == "CCI command failed"
    assert staged(client) is None
    assert "sld_0: set partition info refused" in client.log()
    assert "read back" not in client.log()
    assert patch(client)[0] == 200
    assert staged(client) == 1024
    assert fired(client, "4101h") == 1


@pytest.mark.parametrize("result,code", [("internal_error", "4"),
                                         ("no_response", "-110")])
def test_set_partition_info_not_done_is_read_back(partition_daemon, result, code):
    """Internal Error, or no response: whether the device staged the change
    is not known, Get Partition Info is read, and it shows that it did
    not."""
    client = partition_daemon(fault("4101h", result))
    assert patch(client)[0] == 500
    assert staged(client) is None
    log = client.log()
    assert f"sld_0: set partition info: outcome not known ({code}): read back" in log
    assert "sld_0: partition not set: 0 MB volatile next, not 1024 MB" in log
    assert patch(client)[0] == 200
    assert staged(client) == 1024


def test_set_partition_info_done_and_the_response_lost(partition_daemon):
    """The device staged the change, and its response was lost: the read
    back shows it, and the PATCH is answered as one that was answered."""
    client = partition_daemon(fault("4101h", "response_lost"))
    assert patch(client)[0] == 200
    assert staged(client) == 1024
    assert "sld_0: partition set to volatile=1024 MB, as read back" in client.log()
    assert fired(client, "4101h") == 1


def test_set_partition_info_is_for_one_that_is_sent(partition_daemon):
    """A capacity the device cannot be partitioned to is sent nothing."""
    client = partition_daemon(fault("4101h", "busy"))
    assert patch(client, body={"CXL": {"StagedVolatileSizeMiB": 100}})[0] == 400
    assert patch(client, body={"CXL": {"StagedVolatileSizeMiB": 32768}})[0] == 400
    assert fired(client, "4101h") == 0
    assert patch(client)[0] == 500
    assert fired(client, "4101h") == 1


VOLATILE_CHUNK = {"AddressRangeType": "Volatile", "MemoryChunkSizeMiB": 256}


@pytest.mark.parametrize("unread", ["no_response", "short_response", "busy"])
@pytest.mark.parametrize("result,then", [("no_response", None),
                                         ("response_lost", 1024)])
def test_partition_not_known(partition_daemon, result, then, unread):
    """No response to Set Partition Info, and Get Partition Info fails too:
    the partition is not known, and the Memory is served as last read,
    whatever the device did. A chunk that would change the partition has
    it read first: it is known again, and is what the device has."""
    client = partition_daemon(fault("4101h", result), fault("4100h", unread))
    status, data = patch(client)
    assert status == 500
    assert data["error"]["message"].startswith(
        "Outcome unknown: Set Partition Info may or may not have been carried out")
    assert staged(client) is None
    assert "sld_0: partition not known" in client.log()
    assert fired(client, "4100h") == 1
    status, _, _ = client.post(SLD_CHUNKS, VOLATILE_CHUNK)
    assert status == 201
    assert "sld_0: partition known again" in client.log()
    assert staged(client) == then


@pytest.mark.parametrize("result,code", [("no_response", "-110"),
                                         ("short_response", "-71")])
def test_partition_stays_not_known_while_it_cannot_be_read(partition_daemon,
                                                           result, code):
    """Get Partition Info fails every time: the chunk is refused, with
    nothing made, each time it is asked for; the read is made each time,
    and logged with libcxlmi's errno, which the read back is not."""
    client = partition_daemon(fault("4101h", "response_lost"),
                              fault("4100h", result, count=3))
    assert patch(client)[0] == 500
    assert "sld_0: get partition info failed" not in client.log()
    for reads in (2, 3):
        status, data, _ = client.post(SLD_CHUNKS, VOLATILE_CHUNK)
        assert status == 500, data
        assert data["error"]["message"] == "Failed to create memory chunk"
        assert fired(client, "4100h") == reads
        assert client.log().count(
            f"sld_0: get partition info failed: {code}") == reads - 1
        assert staged(client) is None
    assert client.post(SLD_CHUNKS, VOLATILE_CHUNK)[0] == 201
    assert staged(client) == 1024


def test_a_partition_set_again_while_not_known(partition_daemon):
    """A second PATCH, answered, while the first is not known: what is
    read afterwards is what the second set."""
    client = partition_daemon(fault("4101h", "response_lost"),
                              fault("4100h", "no_response"))
    assert patch(client)[0] == 500
    assert patch(client, body={"CXL": {"StagedVolatileSizeMiB": 2048}})[0] == 200
    assert staged(client) == 2048
    assert client.post(SLD_CHUNKS, VOLATILE_CHUNK)[0] == 201
    assert staged(client) == 2048


def test_get_partition_info_is_not_read_when_the_answer_comes(partition_daemon):
    """The read back is made only of an outcome that is not known."""
    client = partition_daemon(fault("4100h", "no_response", count=0))
    assert patch(client)[0] == 200
    assert staged(client) == 1024
    assert fired(client, "4100h") == 0


LD_STAGE = {"CXL": {"StagedVolatileSizeMiB": 256}}


def test_set_partition_info_of_an_ld(start):
    """The fault is the MLD's, for the command to any of its LDs."""
    entries = faults(fault("4101h", "busy", device="cxl_mld_0"),
                     fault("4101h", "no_response", device="cxl_mld_0", nth=2),
                     fault("4100h", "no_response", device="cxl_mld_0"))

    def change(t):
        entries(t)
        ld = t["devices"][0]["logical_devices"][1]
        del ld["persistent_capacity_mb"]
        ld["partition_align_mb"] = 256
    client = start("mld-device.json", change, FLAG)
    before = staged(client, MEMORY)
    assert patch(client, MEMORY, LD_STAGE)[0] == 500
    assert staged(client, MEMORY) == before
    status, data = patch(client, MEMORY, LD_STAGE)
    assert status == 500
    assert data["error"]["message"].startswith("Outcome unknown")
    assert staged(client, MEMORY) == before
    assert patch(client, MEMORY, LD_STAGE)[0] == 200
    assert staged(client, MEMORY) == 256


REGION0 = SLD_LD0 + "/MemoryRegions/0"
SEED_EXTENT = SLD + "/MemoryExtents/ext_0_400000000"
BLOCK = {"BlockSizeMiB": 512}


def block_size(client):
    status, data = client.get(REGION0)
    assert status == 200
    return data["BlockSizeMiB"]


def region_daemon(dcd_daemon, *entries):
    """dcd-device.json with the faults @entries of cxl_dcd0, and region 0
    of the SLD with no capacity allocated, so that it can be configured"""
    client = dcd_daemon(faults(*[dict(e, device="cxl_dcd0") for e in entries]),
                        "--event-poll", "1")
    assert dc_delete(client, SEED_EXTENT) == 204
    return client


@pytest.mark.parametrize("result,http", [
    ("busy", 503), ("retry_required", 503), ("unsupported", 409),
    ("invalid_input", 400), ("internal_error", 500),
    ("invalid_security_state", 500)])
def test_set_region_configuration_answered_with_a_return_code(dcd_daemon, result, http):
    """Set DC Region Configuration (5602h): the region is as it was, and
    the same PATCH then configures it. Unsupported is what the command
    "shall fail with" while blocks are allocated to the region."""
    client = region_daemon(dcd_daemon, fault("5602h", result))
    assert client.patch(REGION0, BLOCK)[0] == http
    assert block_size(client) == 256
    assert health(client) == {"OK"}
    assert "cxl_dcd0: Set DC Region Configuration failed:" in client.log()
    assert client.patch(REGION0, BLOCK)[0] == 200
    assert block_size(client) == 512
    assert fired(client, "5602h") == 1


def test_set_region_configuration_is_for_one_that_is_sent(dcd_daemon):
    """With capacity allocated to the region nothing is sent (409), nor
    for a block size the region does not support (400)."""
    client = dcd_daemon(faults(fault("5602h", "busy", device="cxl_dcd0")))
    assert client.patch(REGION0, BLOCK)[0] == 409
    assert client.patch(SLD_LD0 + "/MemoryRegions/1", {"BlockSizeMiB": 128})[0] == 400
    assert fired(client, "5602h") == 0
    assert dc_delete(client, SEED_EXTENT) == 204
    assert client.patch(REGION0, BLOCK)[0] == 503
    assert fired(client, "5602h") == 1


def wait_for(what, timeout=10):
    deadline = time.time() + timeout
    while not what():
        assert time.time() < deadline
        time.sleep(0.1)


@pytest.mark.parametrize("result,code,size", [
    ("no_response", "-110", 256), ("response_lost", "-110", 512),
    ("short_response", "-71", 512)])
def test_set_region_configuration_outcome_not_known(dcd_daemon, result, code, size):
    """No response, or one without the 16 bytes of Table 7-69, which
    libcxlmi fails: cxl-fmd cannot tell whether the device configured the
    region, and every host is read again. A short response is to a command
    the device carried out."""
    client = region_daemon(dcd_daemon, fault("5602h", result))
    status, data = client.patch(REGION0, BLOCK)
    assert status == 500
    assert data["error"]["message"].startswith("Outcome unknown")
    assert ("cxl_dcd0: Set DC Region Configuration: outcome not known (not sent, "
            f"not answered, or the response could not be read): {code}") in client.log()
    wait_for(lambda: health(client) == {"OK"})
    assert block_size(client) == size


REFERENCE = {"Tag": TAG_SHARED, "FMReference": True}


def fm_reference(client):
    status, data = client.get(MLD)
    assert status == 200
    view = data["Oem"]["Cxl"]["DynamicCapacityTags"]
    if not view["TagsKnown"]:
        return None
    return {t["Tag"]: t for t in view["Tags"]}[TAG_SHARED]["FMHoldsReference"]


def reference_is(client, held):
    """Have the FM hold a reference on TAG_SHARED, or not, to begin with"""
    if fm_reference(client) is not held:
        assert dc_post(client, MLD_REFERENCE,
                       dict(REFERENCE, FMReference=held))[0] == 200
    assert fm_reference(client) is held


def reference_daemon(dcd_daemon, *entries):
    return dcd_daemon(faults(*[dict(e, device="cxl_dcd_mld0") for e in entries]),
                      "--event-poll", "1")


@pytest.mark.parametrize("command,add", [("5606h", True), ("5607h", False)])
@pytest.mark.parametrize("result,http", [
    ("busy", 503), ("retry_required", 503), ("invalid_input", 400),
    ("unsupported", 500), ("internal_error", 500)])
def test_reference_answered_with_a_return_code(dcd_daemon, command, add, result, http):
    """Dynamic Capacity Add Reference (5606h) and Remove Reference
    (5607h): the tag is as it was, and the same request is then carried
    out."""
    other = "5607h" if add else "5606h"
    client = reference_daemon(dcd_daemon, fault(command, result), counted(other))
    reference_is(client, not add)
    sent = fired(client, other)
    body = dict(REFERENCE, FMReference=add)
    assert dc_post(client, MLD_REFERENCE, body)[0] == http
    assert fm_reference(client) is (not add)
    assert dc_post(client, MLD_REFERENCE, body)[0] == 200
    assert fm_reference(client) is add
    assert fired(client, command) == 1
    # the other of the two was not sent for either request
    assert fired(client, other) == sent


@pytest.mark.parametrize("command,add", [("5606h", True), ("5607h", False)])
@pytest.mark.parametrize("result", ["no_response", "response_lost"])
def test_reference_outcome_not_known(dcd_daemon, command, add, result):
    """No response: the tag list is not known to be current, and is not
    served as if it were, until it has been read again; it then shows
    whether the device did it."""
    client = reference_daemon(dcd_daemon, fault(command, result), counted("5608h"))
    reference_is(client, not add)
    read = fired(client, "5608h")
    status, data, _ = dc_post(client, MLD_REFERENCE, dict(REFERENCE, FMReference=add))
    assert status == 500
    assert data["error"]["message"].startswith("Outcome unknown")
    # a read on a turn of the loop: not yet, unless the list is served
    known = fm_reference(client)
    assert known is None or fired(client, "5608h") > read
    wait_for(lambda: fm_reference(client) is not None)
    assert fm_reference(client) is (add if result == "response_lost" else not add)
    assert fired(client, "5608h") > read


def test_reference_tags_not_known_until_read(dcd_daemon):
    """The tag list is read again on each turn of the daemon's loop until
    a read of it completes: here it fails twice, and TagsKnown is false
    for as long, with the extents of a tag marked."""
    client = reference_daemon(dcd_daemon, fault("5607h", "response_lost"),
                              fault("5608h", "no_response", count=2))
    assert dc_post(client, MLD_REFERENCE, dict(REFERENCE, FMReference=False))[0] == 500
    wait_for(lambda: fired(client, "5608h") == 1)
    assert fm_reference(client) is None
    extent = MLD + "/MemoryExtents/" + extent_ids(client, MLD)[0]
    assert client.get(extent)[1]["Status"]["Health"] == "Warning"
    assert "cxl_dcd_mld0: DC list tags failed: -110" in client.log()
    wait_for(lambda: fm_reference(client) is not None)
    assert fired(client, "5608h") == 2
    assert fm_reference(client) is False
    assert client.get(extent)[1]["Status"]["Health"] == "OK"


def test_reference_done_and_the_tag_list_not_read(dcd_daemon):
    """The device answered Success, and the read of the tag list after it
    fails: 200, with the message of a state that is stale."""
    client = reference_daemon(dcd_daemon, fault("5608h", "short_response"))
    reference_is_not = dict(REFERENCE, FMReference=False)
    status, data, _ = dc_post(client, MLD_REFERENCE, reference_is_not)
    assert status == 200
    assert "could not be read back" in json.dumps(data)
    assert ("cxl_dcd_mld0: Dynamic Capacity Remove Reference was carried out, but "
            "the tag list could not be read after it") in client.log()
    assert "cxl_dcd_mld0: DC list tags failed: -71" in client.log()
    assert fm_reference(client) is None
    wait_for(lambda: fm_reference(client) is not None)
    assert fm_reference(client) is False


def test_reference_is_for_one_that_is_sent(dcd_daemon):
    """An all-zero Tag names none, and nothing is sent; a Tag the device
    does not have is sent, and the device's to refuse."""
    client = reference_daemon(dcd_daemon, fault("5606h", "busy"))
    zero = dict(REFERENCE, Tag="00000000-0000-0000-0000-000000000000")
    assert dc_post(client, MLD_REFERENCE, zero)[0] == 400
    assert fired(client, "5606h") == 0
    assert dc_post(client, MLD_REFERENCE, dict(REFERENCE, Tag=TAG_NEW))[0] == 503
    assert dc_post(client, MLD_REFERENCE, dict(REFERENCE, Tag=TAG_NEW))[0] == 400
    assert fired(client, "5606h") == 1


UNREAD = "The switch's Virtual CXL Switch could not be read: nothing was sent"


@pytest.mark.parametrize("result", ["no_response", "short_response", "busy",
                                    "internal_error"])
def test_vcs_not_read_before_a_bind(daemon, result):
    """Get Virtual CXL Switch Info (5200h) fails when the request reads
    the switch: what cxl-fmd has of the host's VCS is from before, nothing
    is decided on it, and nothing is sent. The same POST then binds."""
    client = daemon(faults(fault("5200h", result),
                           fault("5201h", "internal_error")))
    response = bind(client)
    assert response.status_code == 503, response.text
    assert UNREAD in response.json()["error"]["message"]
    assert fired(client, "5200h") == 1
    assert fired(client, "5201h") == 0
    # no errno of the read is logged: the mock's line is all that says how
    # (as cxl-fmd writes one, after ": " or in brackets: the log has paths)
    assert not re.search(r"[:(] ?-(110|71)\b", client.log())
    assert bound(bindings(client, SWITCH)) == {}
    assert bind(client).status_code == 500
    assert fired(client, "5201h") == 1
    assert bind(client).status_code == 201


def test_vcs_not_read_by_the_bind(daemon):
    """The request read the switch, and the read fmd_vppb_bind() makes
    before it sends Bind vPPB fails: the second read of a POST."""
    client = daemon(faults(fault("5200h", "no_response", nth=2),
                           fault("5201h", "internal_error")))
    response = bind(client)
    assert response.status_code == 503, response.text
    assert UNREAD in response.json()["error"]["message"]
    assert "switch_0: VCS 0 could not be read: nothing is bound" in client.log()
    assert fired(client, "5201h") == 0
    assert bound(bindings(client, SWITCH)) == {}


def test_vcs_not_read_before_an_unbind(daemon):
    """The Connection stays, and is served as it was last read."""
    client = daemon(faults(fault("5200h", "no_response", nth=3)))
    uri = bind(client).headers["Location"]
    assert fired(client, "5200h") == 0
    response = unbind(client, uri)
    assert response.status_code == 503, response.text
    assert UNREAD in response.json()["error"]["message"]
    assert fired(client, "5200h") == 1
    assert client.get(uri)[0] == 200
    assert len(bound(bindings(client, SWITCH))) == 1
    assert unbind(client, uri).status_code == 204
    assert bound(bindings(client, SWITCH)) == {}


def test_vcs_never_read(daemon):
    """A switch that answers no 5200h: every bind is refused, each after
    one read, and what was bound before stays served."""
    client = daemon(faults(fault("5200h", "no_response", nth=3, count=0)))
    uri = bind(client, "sld_0").headers["Location"]
    for n in (1, 2, 3):
        assert bind(client, "sld_1").status_code == 503
        assert fired(client, "5200h") == n
    assert unbind(client, uri).status_code == 503
    assert len(bound(bindings(client, SWITCH))) == 1


def test_a_bind_in_the_background_ends_when_the_vcs_is_read(daemon):
    """The switch says its bind is over, and the read of the vPPB that
    would show it fails: the task goes on, asks again, and ends on the
    read that is answered."""
    client = daemon(faults(fault("5200h", "no_response", nth=3, count=2),
                           time_ms=200))
    response = bind(client)
    assert response.status_code == 202, response.text
    status, _ = task_over(client, response.json())
    assert status == 201
    assert fired(client, "5200h") == 2
    assert "could not be read" in client.log()
    assert len(bound(bindings(client, SWITCH))) == 1


def test_the_reads_of_the_vcss_that_are_counted(daemon):
    """The reads the document says a request makes of its switch
    (docs/mock-topology.md, Reads): two for a POST that binds and for a
    DELETE that unbinds, one for either answered from the first, one for
    a reset of a port, and none for a GET or a request that is not
    valid."""
    client = daemon(faults(counted("5200h")))

    def reads(request):
        before = fired(client, "5200h")
        status = request()
        return status, fired(client, "5200h") - before

    made = bind(client)
    uri = made.headers["Location"]
    assert (made.status_code, fired(client, "5200h")) == (201, 2)
    assert reads(lambda: bind(client).status_code) == (200, 1)
    assert reads(lambda: client.get(uri)[0]) == (200, 0)
    assert reads(lambda: client.get(
        "/redfish/v1/Fabrics/CXL/Switches/" + SWITCH)[0]) == (200, 0)
    assert reads(lambda: requests.post(
        client.base_url + "/redfish/v1/Fabrics/CXL/Connections", json={},
        timeout=30).status_code) == (400, 0)
    assert reads(lambda: requests.delete(
        client.base_url + uri, headers={"If-Match": '"another"'},
        timeout=30).status_code) == (412, 1)
    assert reads(lambda: unbind(client, uri).status_code) == (204, 2)
    assert reads(lambda: unbind(client, uri).status_code) == (404, 1)
    # a DELETE with an If-Match that holds: the read its precondition
    # makes is the request's, not one more
    uri = bind(client).headers["Location"]
    etag = requests.get(client.base_url + uri, timeout=30).headers["ETag"]
    assert reads(lambda: requests.delete(
        client.base_url + uri, headers={"If-Match": etag},
        timeout=30).status_code) == (204, 2)
    reset = PORT % (SWITCH, port_of(client.base_url, SWITCH, 3))
    assert reads(lambda: client.post(reset, {})[0]) == (200, 1)


@pytest.mark.parametrize("command", ["5201h", "5202h"])
def test_the_vcss_are_read_after_a_command_started_in_the_background(daemon, command):
    """A fault answers Bind vPPB or Unbind vPPB with Background Command
    Started: the VCSs are read after it, a third read of the request, as
    they are of a switch. The mock switch has nothing under way, so the
    task ends on the read it makes when it first asks: the vPPB is as it
    was."""
    client = daemon(faults(counted("5200h"),
                           fault(command, "background_command_started")))
    response = bind(client)
    if command == "5202h":
        assert response.status_code == 201
        response = unbind(client, response.headers["Location"])
    before = 2 if command == "5202h" else 0
    assert response.status_code == 202, response.text
    assert fired(client, "5200h") == before + 3
    status, data = task_over(client, response.json())
    assert status == 500, data
    assert " vPPB completed and the vPPB is " in data["error"]["message"]
    assert fired(client, "5200h") == before + 4
    assert len(bound(bindings(client, SWITCH))) == (1 if command == "5202h" else 0)


def test_a_bind_in_the_background_whose_vcs_is_never_read(daemon):
    """The switch says its bind is over, and the vPPB cannot be read, 5
    times in a row: the task reads once more, and is Interrupted."""
    client = daemon(faults(fault("5200h", "no_response", nth=3, count=0),
                           time_ms=100))
    response = bind(client)
    assert response.status_code == 202, response.text
    task = response.json()["@odata.id"]
    wait_for(lambda: client.get(task)[1]["TaskState"] == "Interrupted")
    assert fired(client, "5200h") == 6
    assert "the vPPB could not be read" in client.get(task)[1]["Messages"][0]["Message"]


def test_vcs_not_read_for_a_partition(partition_daemon):
    """Whether a binding exposes the device is not known while a VCS that
    could bind it cannot be read: Set Partition Info is not sent."""
    client = partition_daemon(fault("5200h", "no_response", nth=2),
                              fault("4101h", "busy"))
    assert fired(client, "5200h") == 0      # the DELETE of the fixture's chunk
    status, data = patch(client)
    assert status == 503, data
    assert fired(client, "4101h") == 0
    assert staged(client) is None


ADD2 = dict(ADD, Tag="6f1a2c3e-0000-4000-8000-0000000000bb")
STALE = ("The device accepted the request, but the host could not be read "
         "back after it")
# how many reads in a row fail where the test looks at what is marked
# meanwhile: one on each turn of the loop, a tenth of a second apart while
# a task runs
READS = 8


def marked(client):
    """Every region and extent of the SLD's host is served as stale"""
    return health(client) == {"Warning"}


@pytest.mark.parametrize("result,code", [
    ("no_response", "-110"), ("short_response", "-71"), ("busy", "6")])
def test_extent_list_not_read_after_an_add(dcd_daemon, result, code):
    """Get DC Region Extent Lists (5603h) fails in the read after an add
    the device accepted, and in those that follow: the add is not failed,
    nor sent again. Its task says the host could not be read, what is
    served of the host is marked and the host read again on each turn of
    the loop, and the task ends once it is read."""
    client = dcd_daemon(faults(fault("5603h", result, device="cxl_dcd0",
                                     count=READS),
                               counted("5604h", "cxl_dcd0")))
    before = extent_ids(client)
    status, task, _ = client.post(SLD_ADD, ADD)
    assert status == 202, task
    assert STALE in json.dumps(task)
    marked_while_unread(client, "5603h", READS, lambda: marked(client))
    log = client.log()
    assert f"cxl_dcd0: get host 0 DC extent list failed: {code}" in log
    assert ("cxl_dcd0: Initiate Dynamic Capacity Add was carried out, but the "
            "read after it failed (-5)") in log
    assert task_over(client, task)[0] == 200
    # read again because it was stale, until a read was answered
    assert fired(client, "5603h") == READS
    assert fired(client, "5604h") == 1
    assert len(extent_ids(client)) == len(before) + 1
    assert health(client) == {"OK"}


@pytest.mark.parametrize("result", ["no_response", "short_response", "busy"])
def test_extent_list_never_read(dcd_daemon, result):
    """A host that cannot be read: what is served of it is marked, the
    task of its add is left as it was, and an add that would have to be
    judged on a host not read is not sent."""
    client = dcd_daemon(faults(fault("5603h", result, device="cxl_dcd0",
                                     count=0),
                               counted("5604h", "cxl_dcd0")))
    status, task, _ = client.post(SLD_ADD, ADD)
    assert status == 202, task
    wait_for(lambda: fired(client, "5603h") >= 3)
    assert health(client) == {"Warning"}
    state = client.get(task["@odata.id"])[1]
    assert state["TaskState"] == "Running"
    assert STALE in json.dumps(state)
    reads = fired(client, "5603h")
    status, data, _ = client.post(SLD_ADD, ADD2)
    assert status == 503, data
    assert data["error"]["message"].startswith(
        "The host's extents could not be read before the request: nothing was sent")
    assert fired(client, "5603h") > reads
    # the first add, and not the second
    assert fired(client, "5604h") == 1


def test_extent_list_not_read_again(dcd_daemon):
    """The host is to be read again after an add that was not answered,
    and that read fails twice: the host is marked until the third."""
    client = dcd_daemon(faults(fault("5604h", "no_response", device="cxl_dcd0"),
                               fault("5603h", "no_response", device="cxl_dcd0",
                                     count=2)))
    status, task, _ = client.post(SLD_ADD, ADD)
    assert status == 202, task
    assert health(client) == {"Warning"}
    wait_for(lambda: health(client) == {"OK"})
    assert fired(client, "5603h") == 2
    assert client.log().count("cxl_dcd0: get host 0 DC extent list failed: -110") == 2


def test_extent_list_not_read_after_a_region_is_configured(dcd_daemon):
    """Set DC Region Configuration answered Success, and the read of the
    host after it fails, and the next: 200, with what is served said to
    be stale, and marked until the host is read."""
    client = region_daemon(dcd_daemon,
                           fault("5603h", "no_response", nth=2, count=2))
    assert fired(client, "5603h") == 0       # the read after the release
    status, data = client.patch(REGION0, BLOCK)
    assert status == 200
    assert "its state could not be read back after it" in json.dumps(data)
    marked_while_unread(client, "5603h", 2, lambda: marked(client))
    assert fired(client, "5603h") >= 1
    assert block_size(client) == 512
    wait_for(lambda: health(client) == {"OK"})
    assert fired(client, "5603h") == 2


def tags_known(client, device=SLD):
    return client.get(device)[1]["Oem"]["Cxl"]["DynamicCapacityTags"]["TagsKnown"]


@pytest.mark.parametrize("result,code", [
    ("no_response", "-110"), ("short_response", "-71"), ("internal_error", "4")])
def test_tag_list_not_read_after_an_add(dcd_daemon, result, code):
    """Dynamic Capacity List Tags (5608h) fails in the read after an add,
    and in those that follow: the last list is kept and not served as
    current, the add is not failed, its task says what it has is stale,
    and the list is read again until it is read."""
    client = dcd_daemon(faults(fault("5608h", result, device="cxl_dcd0",
                                     count=READS)))
    before = extent_ids(client)
    assert tags_known(client) is True
    status, task, _ = client.post(SLD_ADD, ADD)
    assert status == 202, task
    assert STALE in json.dumps(task)
    marked_while_unread(client, "5608h", READS,
                        lambda: tags_known(client) is False)
    assert f"cxl_dcd0: DC list tags failed: {code}" in client.log()
    assert task_over(client, task)[0] == 200
    assert tags_known(client) is True
    # read again because it was not known, until a read was answered
    assert fired(client, "5608h") == READS
    assert len(extent_ids(client)) == len(before) + 1
    assert health(client) == {"OK"}


def test_tag_list_never_read(dcd_daemon):
    """Whether the host has answered an add shows only in the tag list:
    while it cannot be read the task says so and does not end, the extents
    with a tag are marked, and another add of a tag is not sent."""
    client = dcd_daemon(faults(fault("5608h", "no_response", device="cxl_dcd0",
                                     count=0),
                               counted("5604h", "cxl_dcd0")))
    status, task, _ = client.post(SLD_ADD, ADD)
    assert status == 202, task
    wait_for(lambda: "The tag list could not be read: whether the host has answered"
             in json.dumps(client.get(task["@odata.id"])[1]))
    assert client.get(task["@odata.id"])[1]["TaskState"] == "Running"
    assert tags_known(client) is False
    assert "Warning" in health(client)
    status, data, _ = client.post(SLD_ADD, ADD2)
    assert status == 503, data
    assert data["error"]["message"].startswith(
        "The tag list could not be read before the request")
    # the first add, and not the second
    assert fired(client, "5604h") == 1


def test_tag_list_not_read_and_the_host_answers(dcd_daemon):
    """The tag list cannot be read, and the host answers the add late:
    what the mock holds changes, and the list cxl-fmd has is no more known
    for that. It stays unread, and the task waits, until a read of it is
    answered."""
    def change(t):
        faults(fault("5608h", "no_response", device="cxl_dcd0", count=0))(t)

        def late(node):
            if isinstance(node, dict):
                if node.get("id") == "cxl_dcd0":
                    node["dcd"]["host_response"] = {"after_ticks": 10}
                for value in node.values():
                    late(value)
            elif isinstance(node, list):
                for value in node:
                    late(value)
        late(t)

    client = dcd_daemon(change)
    before = extent_ids(client)
    status, task, _ = client.post(SLD_ADD, ADD)
    assert status == 202, task
    # the host has answered: its extent is listed
    wait_for(lambda: len(extent_ids(client)) > len(before), timeout=20)
    for _ in range(4):
        time.sleep(0.5)
        assert tags_known(client) is False
        assert client.get(task["@odata.id"])[1]["TaskState"] == "Running"


def test_release_not_answered_and_the_tag_list_not_read(dcd_daemon):
    """No response to a release, the device did nothing, and the tag list
    cannot be read. A read of the host that shows nothing of the release
    counts towards the 3 that end its task only with the tag list read:
    the task is left as it is while the list is not, for longer than 3
    such reads take, and ends after them once it is."""
    unread = 40         # a turn of the loop each: the 3 reads take 3 s
    client = dcd_daemon(faults(fault("5605h", "no_response", device="cxl_dcd0"),
                               fault("5608h", "no_response", device="cxl_dcd0",
                                     count=unread)),
                        "--event-poll", "1")
    before = extent_ids(client)
    status, task, _ = client.post(SLD_RELEASE, RELEASE)
    assert status == 202, task
    wait_for(lambda: fired(client, "5608h") >= unread // 2)
    state = client.get(task["@odata.id"])[1]
    if fired(client, "5608h") < unread:
        assert state["TaskState"] == "Running"
        assert "of the host show nothing of it so far" not in json.dumps(state)
    status, data = task_over(client, task, timeout=30)
    assert status == 500
    assert data["error"]["message"].startswith("Outcome unknown: nothing observed")
    # it did not end while the list was not read
    assert fired(client, "5608h") == unread
    assert tags_known(client) is True
    assert extent_ids(client) == before


def test_release_done_the_response_lost_and_the_tag_list_not_read(dcd_daemon):
    """The device released the capacity, its response was lost, and the tag
    list is never read. The capacity gone from the host's extent list,
    which was read, is what the task ends on: that needs no tag list."""
    client = dcd_daemon(faults(fault("5605h", "response_lost", device="cxl_dcd0"),
                               fault("5608h", "no_response", device="cxl_dcd0",
                                     count=0)),
                        "--event-poll", "1")
    status, data, _ = dc_post(client, SLD_RELEASE, RELEASE)
    assert status == 200, data
    assert extent_ids(client) == []
    assert fired(client, "5608h") >= 1
    assert tags_known(client) is False


def test_tag_list_unsupported(dcd_daemon):
    """A device that answers 5608h Unsupported has no tag list, which is
    not a list that could not be read: the add ends as it does, and
    nothing is marked. The next read of the host reads the list."""
    client = dcd_daemon(faults(fault("5608h", "unsupported", device="cxl_dcd0")))
    assert dc_post(client, SLD_ADD, ADD)[0] == 200
    assert tags_known(client) is False
    assert health(client) == {"OK"}
    assert "DC list tags failed" not in client.log()
    assert dc_post(client, SLD_ADD, ADD2)[0] == 200
    assert tags_known(client) is True
    assert fired(client, "5608h") == 1


def test_reads_are_not_made_of_a_request_that_is_refused(dcd_daemon):
    """Nothing is read after an add the device refused, or that was not
    sent: the reads counted are those cxl-fmd makes."""
    client = dcd_daemon(faults(fault("5604h", "busy", device="cxl_dcd0"),
                               counted("5603h", "cxl_dcd0"),
                               counted("5608h", "cxl_dcd0")))
    assert client.post(SLD_ADD, dict(ADD, Length=1))[0] == 400
    assert dc_post(client, SLD_ADD, ADD)[0] == 503
    assert fired(client, "5603h") == 0
    assert fired(client, "5608h") == 0
    assert health(client) == {"OK"}


@pytest.mark.parametrize("result,code", [("no_response", "-110"),
                                         ("short_response", "-71")])
def test_background_status_short_or_not_answered(daemon, result, code):
    """A response to Background Operation Status without its 8 bytes
    (Table 8-217) is to cxl-fmd what none is, but for libcxlmi's errno in
    the log: the bind is followed all the same."""
    client = daemon(faults(fault("0002h", result), time_ms=300))
    response = bind(client)
    assert response.status_code == 202, response.text
    assert task_over(client, response.json())[0] == 201
    assert f"switch_0: background operation status failed: {code}" in client.log()


def test_set_ld_allocations_done_and_the_response_short(start):
    """Set LD Allocations answers with the allocations (Table 7-51): a
    response without them is one to a command the device carried out, and
    the read back shows it."""
    client = start("mld-device.json",
                   faults(fault("5402h", "short_response", device="cxl_mld_0")))
    assert client.delete(MLD_CHUNK) == 204
    assert client.get(MLD_CHUNK)[0] == 404
    log = client.log()
    assert "mock fault: 5402h is carried out, and answered with a short response" in log
    assert "allocation: outcome not known (-71): read back" in log


def timed(request):
    begun = time.monotonic()
    result = request()
    return result, time.monotonic() - begun


def test_a_command_answered_late(daemon):
    """delay_ms with no result: the bind is carried out as it is with no
    fault, after the switch has taken its time; the next is not late, as
    the mock says of none that it is."""
    client = daemon(faults(fault("5201h", None, delay_ms=600)))
    response, took = timed(lambda: bind(client, "sld_0"))
    assert response.status_code == 201, response.text
    assert took >= 0.6
    assert "switch_0: mock fault: 5201h is answered 600 ms late" in client.log()
    assert len(bound(bindings(client, SWITCH))) == 1
    assert bind(client, "sld_1").status_code == 201
    assert fired(client, "5201h") == 1


def test_a_return_code_answered_late(daemon):
    """delay_ms and a result: the second bind is late, and refused."""
    client = daemon(faults(fault("5201h", "busy", delay_ms=500, nth=2)))
    assert bind(client, "sld_0").status_code == 201
    assert fired(client, "5201h") == 0
    response, took = timed(lambda: bind(client, "sld_1"))
    assert response.status_code == 503
    assert took >= 0.5
    assert fired(client, "5201h") == 1
    assert bind(client, "sld_1").status_code == 201


@pytest.mark.parametrize("result,said", [
    ("no_response", "is not answered"),
    ("short_response", "is answered with a short response")])
def test_a_read_that_fails_late(daemon, result, said):
    """delay_ms and a result, on a read: the switch takes its time, and
    the read then fails as it does at once. Nothing is sent."""
    client = daemon(faults(fault("5200h", result, delay_ms=500),
                           counted("5201h")))
    response, took = timed(lambda: bind(client))
    assert response.status_code == 503, response.text
    assert UNREAD in response.json()["error"]["message"]
    assert took >= 0.5
    assert f"switch_0: mock fault: 5200h {said}" in client.log()
    assert fired(client, "5200h") == 1
    assert fired(client, "5201h") == 0
    assert bound(bindings(client, SWITCH)) == {}
    assert bind(client).status_code == 201
    assert fired(client, "5201h") == 1


def test_the_longest_delay_loads(cxl_fmd_executable, tmp_path):
    """delay_ms 10000, the most there is, with and without a result; one
    more is refused (test_faults_that_are_refused)."""
    rc, out = load(cxl_fmd_executable, tmp_path, "background-bind.json",
                   fault("5201h", None, delay_ms=10000),
                   fault("5200h", "no_response", delay_ms=10000),
                   fault("5201h", "busy", delay_ms=0))
    assert rc == 0, out


def test_delay_of_none(daemon):
    """delay_ms 0, and no result: an entry that changes nothing."""
    client = daemon(faults(fault("5201h", None, delay_ms=0, count=0)))
    assert bind(client, "sld_0").status_code == 201
    assert bind(client, "sld_1").status_code == 201
    assert len(bound(bindings(client, SWITCH))) == 2


def test_a_read_answered_late(daemon):
    """A late read holds the request that makes it, and a GET made
    meanwhile waits for it, as for a command to a switch. The read sleeps
    for all of its delay somewhere within the bind, so a GET sent no
    earlier than the delay before the bind's end is sent after the sleep
    began, and is answered no sooner than the sleep is over: the delay
    after the bind began, at the soonest. On a runner where the bind takes
    so long besides that the GET was sent before that, there is nothing to
    compare, and only the bind is looked at."""
    delay = 1.0
    client = daemon(faults(fault("5200h", None, delay_ms=int(delay * 1000))))
    bind_of = {}

    def late_bind():
        bind_of["begun"] = time.monotonic()
        bind_of["response"] = bind(client)
        bind_of["ended"] = time.monotonic()

    thread = threading.Thread(target=late_bind)
    thread.start()
    time.sleep(delay / 2)
    asked = time.monotonic()
    status, _ = client.get("/redfish/v1/Fabrics/CXL/Switches/" + SWITCH)
    answered = time.monotonic()
    thread.join()
    assert bind_of["response"].status_code == 201, bind_of["response"].text
    assert bind_of["ended"] - bind_of["begun"] >= delay
    assert status == 200
    if asked >= bind_of["ended"] - delay:
        assert answered >= bind_of["begun"] + delay
    assert "switch_0: mock fault: 5200h is answered 1000 ms late" in client.log()


def test_a_late_entry_and_one_that_fails(daemon):
    """The first entry of the file that is due is the one: the late one
    for the first bind, the return code for the second."""
    client = daemon(faults(fault("5201h", None, delay_ms=300),
                           fault("5201h", "busy", count=2)))
    response, took = timed(lambda: bind(client))
    assert response.status_code == 201 and took >= 0.3
    assert bind(client, "sld_1").status_code == 503
    assert bind(client, "sld_1").status_code == 201


def documented_commands():
    """The commands table of "Faults" in docs/mock-topology.md: for each
    opcode, the component it is said to be for, and whether response_lost
    and short_response are said to be allowed."""
    text = (ROOT / "docs" / "mock-topology.md").read_text()
    section = text[text.index("\n## Faults\n"):]
    section = section[:section.index("\n## ", 1)]
    table = {}
    for line in section.splitlines():
        cells = [c.strip() for c in line.strip().strip("|").split("|")]
        if len(cells) != 5 or not re.match(r"`[0-9a-f]{4}h`", cells[0]):
            continue
        assert cells[2] in COMPONENT, line
        assert cells[3] in ("Yes", "No") and cells[4] in ("Yes", "No"), line
        opcodes = re.findall(r"`([0-9a-f]{4}h)`", cells[0])
        if " to " in cells[0]:
            first, last = (int(o[:4], 16) for o in opcodes)
            opcodes = [f"{o:04x}h" for o in range(first, last + 1)]
        for opcode in opcodes:
            assert opcode not in table, opcode
            table[opcode] = (cells[2], cells[3] == "Yes", cells[4] == "Yes")
    return table


# What the Component column of that table says, and whether it is so of a
# component that is all of @kinds
COMPONENT = {
    "A switch": lambda kinds: "switch" in kinds,
    "A switch that is not only observed":
        lambda kinds: "switch" in kinds and "observed" not in kinds,
    "A PBR switch of this FM's": lambda kinds: "own PBR" in kinds,
    "An MLD or a Multi-Headed device":
        lambda kinds: "MLD" in kinds or "MHD" in kinds,
    "A device with `dcd`": lambda kinds: "dcd" in kinds,
    "An SLD or an MLD": lambda kinds: "SLD" in kinds or "MLD" in kinds,
}

# a component of each kind the table tells apart, and what it is
COMPONENTS = [
    ("background-bind.json", SWITCH, {"switch"}),
    ("pbr-fabric.json", "pbr_sw0", {"switch", "own PBR"}),
    ("pbr-foreign.json", "pbr_sw1", {"switch", "observed"}),
    ("pbr-unmanaged.json", "pbr_sw0", {"switch", "observed"}),
    ("mld-device.json", "cxl_mld_0", {"MLD"}),
    ("single-sld.json", "cxl_mem0", {"SLD"}),
    ("mhd-device.json", "cxl_mhsld_0", {"MHD"}),
    ("dcd-device.json", "cxl_dcd0", {"SLD", "dcd"}),
    ("dcd-device.json", "cxl_dcd_mld0", {"MLD", "dcd"})]


def documented_for(table, kinds):
    """The commands the table says a component of @kinds takes"""
    return {opcode for opcode, row in table.items() if COMPONENT[row[0]](kinds)}


def refused(cxl_fmd_executable, tmp_path, base, entries):
    """Load @base with the faults @entries, in one start: the indexes of
    those the loader refused, each with what it said. Every entry that is
    refused is said, and the others are not
    (test_every_entry_that_is_refused_is_said)."""
    rc, out = load(cxl_fmd_executable, tmp_path, base, *entries)
    said = {int(n): why for n, why in
            re.findall(r"mock topology: faults (\d+): (.*)", out)}
    assert (rc != 0) == bool(said), out[-2000:]
    return said


def test_the_commands_the_document_lists(cxl_fmd_executable, tmp_path):
    """The table in docs/mock-topology.md and the loader say the same of
    a component of each kind: each command the Component column gives it
    loads for it, with a return code, with no_response and late;
    response_lost and short_response load where the table says Yes and
    are refused, as such, where it says No. Every row of the table is for
    one of the components at least."""
    table = documented_commands()
    assert set(table) == set().union(*(documented_for(table, kinds)
                                       for _, _, kinds in COMPONENTS))
    for base, device, kinds in COMPONENTS:
        commands = sorted(documented_for(table, kinds))
        assert not refused(cxl_fmd_executable, tmp_path, base, [
            fault(c, result, device=device, **kw) for c in commands
            for result, kw in (("busy", {}), ("no_response", {}),
                               (None, {"delay_ms": 5}))]), (base, device)
        entries = [(c, result, table[c][column]) for c in commands
                   for result, column in (("response_lost", 1),
                                          ("short_response", 2))]
        said = refused(cxl_fmd_executable, tmp_path, base,
                       [fault(c, result, device=device) for c, result, _ in entries])
        for n, (command, result, allowed) in enumerate(entries):
            assert (n not in said) == allowed, (device, command, result, said.get(n))
            if not allowed:
                assert said[n].startswith(f"{result}: {command} "), said[n]


def test_a_command_the_table_does_not_have(cxl_fmd_executable, tmp_path):
    """Every opcode there is, 0000h to FFFFh, for a component of each
    kind, in one start each: the loader takes the commands the table
    gives that component, and refuses every other as one a mock cannot be
    given a fault for."""
    table = documented_commands()
    opcodes = [f"{o:04x}h" for o in range(0x10000)]
    for base, device, kinds in COMPONENTS:
        said = refused(cxl_fmd_executable, tmp_path, base,
                       [fault(o, "busy", device=device) for o in opcodes])
        taken = {o for n, o in enumerate(opcodes) if n not in said}
        assert taken == documented_for(table, kinds), (base, device)
        for n, why in said.items():
            assert why == (f"{opcodes[n]} is not a command a mock {device} "
                           "can be given a fault for"), why

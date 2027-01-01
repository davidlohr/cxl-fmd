# SPDX-License-Identifier: LGPL-2.1
"""
"faults" of a mock topology (docs/mock-topology.md, Faults): the nth time
cxl-fmd would send a command to a device, the device answers with a return
code, does not answer, or carries the command out and its response is lost.
What cxl-fmd makes of it is what it makes of the same from hardware.
"""

import json
import subprocess
import time
from pathlib import Path

import pytest
import requests

from conftest import RedfishClient, _find_free_port, _wait_for_service
from test_bound_actions import PORT, port_of
from test_dcd import (SLD, SLD_ADD, SLD_LD0, SLD_RELEASE, TAG_NEW, TAG_SEED,
                      dc_post, extent_ids, release_body, task_over)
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
    return dict(device=device, command=command, result=result, **kw)


def bind(client, dev="sld_0"):
    return post_connection(client.base_url, HOST, dev, chunk_of(client, dev))


def fired(client, command):
    """How many faults of @command the mock has said were due"""
    return client.log().count(f"mock fault: {command} ")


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
    ("dcd-device.json", fault("5602h", "busy", device="cxl_dcd0"),
     "5602h is not a command"),
    ("mhd-device.json", fault("4501h", "busy", device="cxl_mhsld_0"),
     "4501h is not a command"),
    ("mhd-device.json", fault("4304h", "busy", device="cxl_mhsld_0"),
     "4304h is not a command"),
    ("background-bind.json", fault("0002h", "response_lost"),
     "response_lost"),
    ("background-bind.json", fault("5706h", "busy"), "5706h is not a command"),
    ("dcd-device.json", fault("5201h", "busy", device="cxl_dcd0"),
     "5201h is not a command"),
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
    client = daemon(faults(fault("0002h", "no_response", count=0), time_ms=100))
    response = bind(client)
    assert response.status_code == 202, response.text
    deadline = time.time() + 20
    while fired(client, "0002h") < 5:
        assert time.time() < deadline
        time.sleep(0.1)
    time.sleep(0.3)
    assert fired(client, "0002h") == 5
    assert response.json()["@odata.id"] and client.get(
        response.json()["@odata.id"])[1]["TaskState"] == "Interrupted"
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


def test_the_commands_the_document_lists(cxl_fmd_executable, tmp_path):
    """Each command of the table in docs/mock-topology.md loads for the
    component it is said to be for."""
    for base, device, commands in [
            ("background-bind.json", SWITCH, ["0002h", "5102h", "5201h", "5202h"]),
            ("pbr-fabric.json", "pbr_sw0", ["5706h"]),
            ("mld-device.json", "cxl_mld_0",
             ["5402h", "4304h", "4501h", "4502h", "4503h", "4504h", "4505h"]),
            ("mhd-device.json", "cxl_mhsld_0", ["5402h"]),
            ("dcd-device.json", "cxl_dcd0", ["5604h", "5605h"])]:
        rc, out = load(cxl_fmd_executable, tmp_path, base,
                       *[fault(c, "busy", device=device) for c in commands])
        assert rc == 0, out

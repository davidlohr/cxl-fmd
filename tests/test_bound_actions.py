# SPDX-License-Identifier: LGPL-2.1
"""
Requests that send a device or a port a command a host would feel, while a
binding exposes it.

A PATCH of a Memory, and a chunk POST or DELETE, are 409 while a vPPB is
bound to the device or LD (test_partition_bound.py). The security actions
(4501h to 4505h) and Scan Media (4304h) were sent whatever was bound, and
so was Port.ResetPPB (Physical Port Control, 5102h), which "is used by the
FM to control unbound ports and MLD ports" (CXL r4.0 Section 7.6.7.1.3).
They are refused as the PATCH is, before anything is sent.
"""

import copy
import json
from pathlib import Path

import pytest
import requests

from test_health import daemon  # noqa: F401  (the fixture)
from test_partition_bound import bind_sld, refused_as_bound

ROOT = Path(__file__).resolve().parent.parent
BOOTS_FIRST = json.loads((ROOT / "mock" / "fm-boots-first.json").read_text())
SWITCH_MLD = json.loads((ROOT / "mock" / "unit" / "unit-switch-mld.json").read_text())
CONNECTIONS = "/redfish/v1/Fabrics/CXL/Connections"
FLAG = "--allow-mctp-restricted"
CEL = ["identify", "get_supported_logs", "get_log", "memdev_identify",
       "get_partition_info", "get_health_info", "get_security_state",
       "set_passphrase", "disable_passphrase", "unlock", "freeze_security_state",
       "passphrase_secure_erase"]
BODY = {
    "SetPassphrase": {"PassphraseType": "User", "Passphrase": "x", "NewPassphrase": "y"},
    "DisablePassphrase": {"PassphraseType": "Master", "Passphrase": "x"},
    "Unlock": {"PassphraseType": "User", "Passphrase": "x"},
    "FreezeSecurityState": {},
    "PassphraseSecureErase": {"PassphraseType": "Master", "Passphrase": "x"},
}
SLD_LD = "/redfish/v1/Chassis/sld_0/PCIeDevices/sld_0/CXLLogicalDevices/0"
SLD_MEMORY = "/redfish/v1/Chassis/sld_0/Memory/sld_0"
SCAN = {"PhysicalAddress": "0x0", "Length": 4096}
PORT = "/redfish/v1/Fabrics/CXL/Switches/%s/Ports/%s/Actions/Port.ResetPPB"


def with_cel(topology):
    topology = copy.deepcopy(topology)
    for dev in topology["devices"]:
        dev["cel_commands"] = CEL
    return topology


def post(base, uri, body=None):
    return requests.post(base + uri, json=body if body is not None else {}, timeout=30)


def ld_action(base, ld, action, body=None):
    return post(base, f"{ld}/Actions/CXLLogicalDevice.{action}",
                BODY[action] if body is None else body)


def port_of(base, switch, number):
    """The Id of the Port of physical port @number"""
    ports = requests.get(f"{base}/redfish/v1/Fabrics/CXL/Switches/{switch}/Ports",
                         timeout=30).json()["Members"]
    for member in ports:
        port = requests.get(base + member["@odata.id"], timeout=30).json()
        if port["PortId"] == str(number):
            return port["Id"]
    raise AssertionError(f"no port {number}")


def test_unbound_sld_is_sent_them(daemon):
    base = daemon(with_cel(BOOTS_FIRST), FLAG)
    for action in BODY:
        assert ld_action(base, SLD_LD, action).status_code == 200, action
    assert post(base, SLD_MEMORY + "/Actions/Memory.ScanMedia", SCAN).status_code == 200
    assert post(base, SLD_MEMORY + "/Actions/Memory.FreezeSecurityState").status_code == 200


def test_bound_sld_is_refused(daemon):
    """every security action, their Memory aliases and Scan Media; once the
    Connection is deleted, they are carried out"""
    base = daemon(with_cel(BOOTS_FIRST), FLAG)
    connection = bind_sld(base)
    for action in BODY:
        refused_as_bound(ld_action(base, SLD_LD, action))
    refused_as_bound(post(base, SLD_MEMORY + "/Actions/Memory.FreezeSecurityState"))
    refused_as_bound(post(base, SLD_MEMORY + "/Actions/Memory.ScanMedia", SCAN))
    assert requests.delete(base + connection, timeout=30).status_code == 204
    for action in BODY:
        assert ld_action(base, SLD_LD, action).status_code == 200, action
    assert post(base, SLD_MEMORY + "/Actions/Memory.ScanMedia", SCAN).status_code == 200


def test_what_is_refused_first(daemon):
    """A request that is not right is 400, one for what is not there 404
    and a command the CEL does not list 501, bound or not: the binding is
    looked at when there is something to send."""
    base = daemon(with_cel(BOOTS_FIRST), FLAG)
    bind_sld(base)
    assert ld_action(base, SLD_LD, "Unlock", {"Passphrase": "x"}).status_code == 400
    assert ld_action(base, SLD_LD.replace("/0", "/3"), "Unlock").status_code == 404
    assert post(base, SLD_MEMORY + "/Actions/Memory.ScanMedia",
                {"PhysicalAddress": "0x0", "Length": 100}).status_code == 400
    no_cel = daemon(BOOTS_FIRST, FLAG)
    bind_sld(no_cel)
    assert ld_action(no_cel, SLD_LD, "Unlock").status_code == 501


def test_bound_sld_without_the_flag(daemon):
    """a command that may not be sent is said first, as before"""
    base = daemon(with_cel(BOOTS_FIRST))
    bind_sld(base)
    for response in (ld_action(base, SLD_LD, "Unlock"),
                     post(base, SLD_MEMORY + "/Actions/Memory.ScanMedia", SCAN)):
        assert response.status_code == 409
        assert "Table 8-308" in response.json()["error"]["message"]


def test_bound_ld_is_refused_and_another_is_not(daemon):
    """unit-switch-mld.json: LD 0 and LD 1 of mld_0 are bound"""
    base = daemon(with_cel(SWITCH_MLD), FLAG)
    ld = "/redfish/v1/Chassis/mld_0/PCIeDevices/mld_0/CXLLogicalDevices/%d"
    memory = "/redfish/v1/Chassis/mld_0/Memory/mld_0_ld%d/Actions/Memory.ScanMedia"
    members = requests.get(base + CONNECTIONS, timeout=30).json()["Members"]
    ld0 = [m["@odata.id"] for m in members if m["@odata.id"].endswith("_ld0")]
    assert len(ld0) == 1, members
    for n in (0, 1):
        refused_as_bound(ld_action(base, ld % n, "PassphraseSecureErase"))
        refused_as_bound(post(base, memory % n, SCAN))
    assert requests.delete(base + ld0[0], timeout=30).status_code == 204
    assert ld_action(base, ld % 0, "PassphraseSecureErase").status_code == 200
    assert post(base, memory % 0, SCAN).status_code == 200
    refused_as_bound(ld_action(base, ld % 1, "PassphraseSecureErase"))
    refused_as_bound(post(base, memory % 1, SCAN))
    # an LD the MLD does not have is no Memory of it, whatever is bound
    assert post(base, memory % 9, SCAN).status_code == 400
    assert ld_action(base, ld % 9, "PassphraseSecureErase").status_code == 404


def test_sld_bound_since_the_switch_was_last_read(daemon):
    """Another Fabric Manager has bound a vPPB to sld_0's port since
    cxl-fmd read the switch: the action reads the switch again."""
    topology = with_cel(BOOTS_FIRST)
    topology["external"] = [{"switch": "switch_0", "vcs": 1, "vppb": 2,
                             "action": "bind", "port": 2, "on_read": True}]
    base = daemon(topology, FLAG)
    assert requests.get(base + CONNECTIONS, timeout=30).json()["Members"] == []
    refused_as_bound(ld_action(base, SLD_LD, "PassphraseSecureErase"))


def test_sld_whose_vppb_is_busy(daemon):
    topology = with_cel(BOOTS_FIRST)
    topology["switches"][0]["vcs"][1]["vppbs"][3]["binding_status"] = "busy"
    base = daemon(topology, FLAG)
    refused_as_bound(post(base, SLD_MEMORY + "/Actions/Memory.ScanMedia", SCAN))


@pytest.mark.parametrize("flag", [(), (FLAG,)])
def test_reset_ppb_of_a_bound_port(daemon, flag):
    """Physical Port Control "is used by the FM to control unbound ports
    and MLD ports": the port of a bound SLD is neither. Not a command
    restricted on MCTP, so the same with and without the option."""
    base = daemon(BOOTS_FIRST, *flag)
    reset = PORT % ("switch_0", port_of(base, "switch_0", 2))
    other = PORT % ("switch_0", port_of(base, "switch_0", 3))
    assert post(base, reset).status_code == 200
    connection = bind_sld(base)
    response = post(base, reset)
    assert response.status_code == 409, response.text
    error = response.json()["error"]
    assert "A vPPB is bound to the port" in error["message"]
    assert "nothing was sent" in error["message"]
    assert error["@Message.ExtendedInfo"][0]["MessageId"].endswith("ResourceInUse")
    # the port of another device is not
    assert post(base, other).status_code == 200
    assert requests.delete(base + connection, timeout=30).status_code == 204
    assert post(base, reset).status_code == 200


def test_reset_ppb_of_an_mld_port(daemon):
    """an MLD port is reset whatever of its LDs is bound"""
    base = daemon(SWITCH_MLD)
    assert requests.get(base + CONNECTIONS, timeout=30).json()["Members"]
    assert post(base, PORT % ("switch_0", port_of(base, "switch_0", 1))).status_code == 200


def test_reset_ppb_of_a_port_bound_since_the_switch_was_read(daemon):
    topology = copy.deepcopy(BOOTS_FIRST)
    topology["external"] = [{"switch": "switch_0", "vcs": 1, "vppb": 2,
                             "action": "bind", "port": 2, "on_read": True}]
    base = daemon(topology)
    assert post(base, PORT % ("switch_0", port_of(base, "switch_0", 2))).status_code == 409

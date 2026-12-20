# SPDX-License-Identifier: LGPL-2.1
"""
cxl-fmd on QEMU-emulated CXL devices, through the real libcxlmi transports.

scripts/qemu/qemu-cxl-test.sh and qemu-mctp-test.sh boot the guest, which
starts cxl-fmd, and run these tests on the host against the guest's Redfish
port; qemu-mctp-test.sh --pbr boots it twice, cxl-fmd only observing the
PBR switch and then managing it. They set CXL_FMD_QEMU_URL to that port and CXL_FMD_QEMU_TOPOLOGY to
the QEMU command line they started, which TOPOLOGIES below describes: what
the tests expect is what QEMU was told to emulate, so each is to change with
the script's QEMU arguments.

Without CXL_FMD_QEMU_URL, as under meson test, every test is skipped.
"""

import os
import re
from urllib.parse import urlparse

import pytest
import requests

URL = os.environ.get("CXL_FMD_QEMU_URL")
TOPOLOGY = os.environ.get("CXL_FMD_QEMU_TOPOLOGY")

pytestmark = pytest.mark.skipif(
    not URL, reason="needs a guest: scripts/qemu/qemu-cxl-test.sh or qemu-mctp-test.sh")

# Each topology: the Type 3 devices by serial number (the sn= of their
# cxl-type3) with their capacity in MiB (the size of their memory backend),
# and the switches by serial number with the physical port numbers of their
# downstream ports (the port= of their cxl-downstream), or None for a switch
# cxl-fmd only observes, which has none served. "pbr" names the switch that
# is linked to a cxl-pbr-switch, with the PID of the FM cxl-fmd is
# (--fm-pid), None without --pbr-manage, and the PID it is to assign the
# switch: the lowest of --pbr-pids that nothing has, the FM PID excluded.
TOPOLOGIES = {
    # qemu-cxl-test.sh: two SLDs, each on its own root port, by ioctl
    "ioctl": {
        "type3": {0xDEADBEEF: 256, 0xCAFEBABE: 512},
        "switches": {},
    },
    # qemu-mctp-test.sh: a switch (sn=1234) with three downstream ports,
    # SLDs on ports 0 and 2 and a PCIe device on port 1, all by MCTP
    "mctp": {
        "type3": {3: 256, 4: 512},
        "switches": {1234: [0, 1, 2]},
    },
    # qemu-mctp-test.sh --pbr: a switch (sn=1234) linked to a
    # cxl-pbr-switch, by MCTP over USB, with two downstream ports and no
    # Type 3 device. cxl-fmd without --pbr-manage: the switch has no
    # primary FM, and is only observed.
    "pbr": {
        "type3": {},
        "switches": {1234: None},
        "pbr": {"switch": 1234, "fm_pid": None},
    },
    # the same QEMU, booted again: cxl-fmd with --pbr-manage --fm-pid 0x001
    "pbr-manage": {
        "type3": {},
        "switches": {1234: [0, 1]},
        "pbr": {"switch": 1234, "fm_pid": 0x001, "pid": 0x002},
    },
}

# the PrimaryFM or SecondaryFM of a switch that has none (FFFh)
NO_FM = {"PID": None, "UUID": None}


def component_id(serial):
    """The Id cxl-fmd gives a component with a Device Serial Number."""
    return f"cxl_{serial:016x}"


@pytest.fixture(scope="module")
def topology():
    if TOPOLOGY not in TOPOLOGIES:
        pytest.fail(f"CXL_FMD_QEMU_TOPOLOGY={TOPOLOGY!r}: not one of {sorted(TOPOLOGIES)}")
    return TOPOLOGIES[TOPOLOGY]


def get(path):
    resp = requests.get(URL + path, timeout=30)
    assert resp.status_code == 200, f"GET {path}: {resp.status_code}\n{resp.text}"
    return resp.json()


def members(path):
    body = get(path)
    assert body["Members@odata.count"] == len(body["Members"]), path
    return [m["@odata.id"] for m in body["Members"]]


def test_service_root():
    root = get("/redfish/v1")
    assert root["RedfishVersion"]
    assert root["Fabrics"]["@odata.id"] == "/redfish/v1/Fabrics"
    assert root["Chassis"]["@odata.id"] == "/redfish/v1/Chassis"


def test_chassis_are_the_devices_qemu_emulates(topology):
    """One Chassis per component, named by its serial number: nothing
    missing, nothing more."""
    serials = list(topology["type3"]) + list(topology["switches"])
    expected = {f"/redfish/v1/Chassis/{component_id(s)}" for s in serials}
    assert set(members("/redfish/v1/Chassis")) == expected


def test_type3_devices(topology):
    """Each Type 3 device: its serial number, an SLD, and its capacity, as
    Identify Memory Device read through the transport gives it."""
    for serial, mib in topology["type3"].items():
        cid = component_id(serial)
        chassis = get(f"/redfish/v1/Chassis/{cid}")
        assert int(chassis["SerialNumber"], 16) == serial, cid
        assert chassis["ChassisType"] == "Component", cid

        pcie = get(f"/redfish/v1/Chassis/{cid}/PCIeDevices/{cid}")
        assert int(pcie["SerialNumber"], 16) == serial, cid
        assert pcie["CXLDevice"]["DeviceType"] == "Type3", cid
        assert pcie["CXLDevice"]["DeviceClass"] == "SLD", cid

        assert members(f"/redfish/v1/Chassis/{cid}/Memory") == [
            f"/redfish/v1/Chassis/{cid}/Memory/{cid}"]
        memory = get(f"/redfish/v1/Chassis/{cid}/Memory/{cid}")
        assert memory["CapacityMiB"] == mib, cid

        domains = members(f"/redfish/v1/Chassis/{cid}/MemoryDomains")
        assert domains, f"{cid}: no MemoryDomains"
        assert sum(get(d)["MemorySizeMiB"] for d in domains) == mib, cid


def test_endpoints(topology):
    """Each Type 3 device is a fabric endpoint."""
    endpoints = set(members("/redfish/v1/Fabrics/CXL/Endpoints"))
    for serial in topology["type3"]:
        assert f"/redfish/v1/Fabrics/CXL/Endpoints/{component_id(serial)}" in endpoints


def test_switches(topology):
    """The switches, with a downstream port for each of QEMU's."""
    expected = {f"/redfish/v1/Fabrics/CXL/Switches/{component_id(s)}"
                for s in topology["switches"]}
    assert set(members("/redfish/v1/Fabrics/CXL/Switches")) == expected

    for serial, dsps in topology["switches"].items():
        path = f"/redfish/v1/Fabrics/CXL/Switches/{component_id(serial)}"
        assert get(path)["SwitchType"] == "CXL"
        ports = [get(p) for p in members(path + "/Ports")]
        if dsps is None:
            # only observed: nothing 5100h or 5101h would have said
            assert ports == [], path
            continue
        downstream = sorted(int(p["PortId"]) for p in ports
                            if p["PortType"] == "DownstreamPort")
        assert downstream == sorted(dsps), path
        assert any(p["PortType"] == "UpstreamPort" for p in ports), path


@pytest.fixture(scope="module")
def pbr(topology):
    if "pbr" not in topology:
        pytest.skip(f"topology {TOPOLOGY}: no PBR switch")
    return topology["pbr"]


def pbr_switch(pbr):
    path = f"/redfish/v1/Fabrics/CXL/Switches/{component_id(pbr['switch'])}"
    sw = get(path)
    assert sw["Oem"]["Cxl"]["@odata.type"] == "#Cxl.v1_0_0.Switch", path
    return path, sw, sw["Oem"]["Cxl"]["PBR"]


def test_pbr_switch_observed_only(pbr):
    """Without --pbr-manage, what the switch answered Identify PBR
    Component (0700h): no PID and no FM, so nobody's. It is sent no claim,
    and nothing else that a PBR switch refuses an FM that is not its
    primary (CXL r4.0 Section 7.7.12.2): no ports, no VCSs, no host."""
    if pbr["fm_pid"] is not None:
        pytest.skip("cxl-fmd manages the switch (--pbr-manage)")
    path, sw, oem = pbr_switch(pbr)
    assert oem == {"Ownership": "Unowned", "PID": None,
                   "PrimaryFM": NO_FM, "SecondaryFM": NO_FM,
                   "FMPIDMismatch": False, "State": "Identified",
                   "Incomplete": False}
    assert sw["Status"] == {"State": "StandbyOffline", "Health": "OK"}
    assert members(path + "/Ports") == []
    assert members(sw["CXL"]["VirtualCXLSwitches"]["@odata.id"]) == []
    assert sw["CXL"]["MaxVCSsSupported"] == 0
    cid = component_id(pbr["switch"])
    assert not [s for s in members("/redfish/v1/Systems") if cid in s]


# Oem.Cxl.PBR State, in the order of enum fmd_pbr_state (include/cxl-fmd.h)
PBR_STATES = ["Seen", "Identified", "Owned", "Routed", "Read"]


def test_pbr_switch_claimed(pbr):
    """With --pbr-manage, Claim Ownership (0701h) registered cxl-fmd as
    the primary FM, with its --fm-pid, and assigned the switch a PID, as
    Identify PBR Component reads it after the claim."""
    if pbr["fm_pid"] is None:
        pytest.skip("cxl-fmd only observes the switch (no --pbr-manage)")
    _, _, oem = pbr_switch(pbr)
    assert oem["Ownership"] == "Self"
    assert oem["PID"] == pbr["pid"]
    assert oem["PrimaryFM"]["PID"] == pbr["fm_pid"]
    # the UUID of <state_dir>/fm-uuid, drawn in the guest
    assert re.fullmatch(r"[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}",
                        oem["PrimaryFM"]["UUID"]), oem["PrimaryFM"]
    assert oem["SecondaryFM"] == NO_FM
    assert oem["FMPIDMismatch"] is False
    # Owned, or past it once the switch answered the 57xxh commands it is
    # read with: the steps of enum fmd_pbr_state, in their order
    assert PBR_STATES.index(oem["State"]) >= PBR_STATES.index("Owned"), oem


def test_pbr_switch_gate_open(pbr):
    """Once claimed, the switch takes from cxl-fmd the commands it refused
    it before: Identify Switch Device (5100h), which says how many VCSs it
    has, and Get Physical Port State (5101h), which gives its ports."""
    if pbr["fm_pid"] is None:
        pytest.skip("cxl-fmd only observes the switch (no --pbr-manage)")
    path, sw, _ = pbr_switch(pbr)
    assert sw["Status"]["State"] == "Enabled"
    assert sw["CXL"]["MaxVCSsSupported"] >= 1
    ports = [get(p) for p in members(path + "/Ports")]
    assert any(p["PortType"] == "UpstreamPort" for p in ports), path
    assert any(p["PortType"] == "DownstreamPort" for p in ports), path


def test_pbr_switch_commands(pbr):
    """What the PBR Switch command set (57xxh) reads, when the switch has
    it. Whether it has is what it answered in this run: a switch that
    failed a 57xxh command cxl-fmd reads it with is served Incomplete, with
    that command as its LastError, and these checks are then skipped,
    saying so."""
    if pbr["fm_pid"] is None:
        pytest.skip("cxl-fmd only observes the switch (no --pbr-manage)")
    _, sw, oem = pbr_switch(pbr)
    if oem["Incomplete"]:
        err = oem["LastError"]
        # another cause than a 57xxh command is no reason to skip
        assert 0x5700 <= err["Opcode"] <= 0x57ff, err
        pytest.skip(f"the switch lacks a PBR Switch command: "
                    f"{err['Opcode']:04x}h answered {err['ReturnCode']}: "
                    f"{err['Message']}")
    assert "LastError" not in oem, oem["LastError"]
    # "This value shall be greater than 0" (CXL r4.0 Table 7-114)
    assert oem["NumberOfDRTs"] >= 1
    assert isinstance(sw["CXL"]["PIDTargetList"], list)


def links(body):
    """Every @odata.id in a resource, but its own."""
    found = []

    def walk(value, top):
        if isinstance(value, dict):
            for key, v in value.items():
                if key == "@odata.id" and not top and isinstance(v, str):
                    found.append(v)
                else:
                    walk(v, False)
        elif isinstance(value, list):
            for v in value:
                walk(v, False)

    walk(body, True)
    return found


def test_every_link_resolves():
    """From the service root, every resource a link names answers 200 with
    itself: no link cxl-fmd serves for these devices leads nowhere."""
    seen, todo = set(), ["/redfish/v1"]
    while todo:
        path = todo.pop()
        if path in seen:
            continue
        seen.add(path)
        body = get(path)
        assert body["@odata.id"] == path
        for link in links(body):
            # a link into a resource, as ".../Ports#/Links", is to the resource
            link = urlparse(link).path
            if link.startswith("/redfish/v1") and link not in seen:
                todo.append(link)
        assert len(seen) < 5000, "more resources than these devices make"


def test_redfish_validator(schema_dir, validator_venv):
    """The DMTF Redfish Service Validator, against the guest."""
    from test_redfish_validator import TestRedfishValidator

    TestRedfishValidator()._validate(URL, schema_dir, validator_venv)

# SPDX-License-Identifier: LGPL-2.1
"""
cxl-fmd on QEMU-emulated CXL devices, through the real libcxlmi transports.

scripts/qemu/qemu-cxl-test.sh and qemu-mctp-test.sh boot the guest, which
starts cxl-fmd, and run these tests on the host against the guest's Redfish
port. They set CXL_FMD_QEMU_URL to that port and CXL_FMD_QEMU_TOPOLOGY to
the QEMU command line they started, which TOPOLOGIES below describes: what
the tests expect is what QEMU was told to emulate, so each is to change with
the script's QEMU arguments.

Without CXL_FMD_QEMU_URL, as under meson test, every test is skipped.
"""

import os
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
# downstream ports (the port= of their cxl-downstream).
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
}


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
        downstream = sorted(int(p["PortId"]) for p in ports
                            if p["PortType"] == "DownstreamPort")
        assert downstream == sorted(dsps), path
        assert any(p["PortType"] == "UpstreamPort" for p in ports), path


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

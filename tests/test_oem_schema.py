# SPDX-License-Identifier: LGPL-2.1
"""
cxl-fmd's Oem properties and Oem action have a schema (review DCD-Q A6,
P5.5).

Every "Oem": {"Cxl": ...} object cxl-fmd serves names its type with
@odata.type, "#Cxl.v1_0_0.<Type>", and that type is in schema/oem/csdl/
Cxl_v1.xml, which is served at /redfish/v1/Schemas/Cxl_v1.xml ("Local copy
of a Redfish schema file", DSP0266 1.25.0 Table 4) and referenced from
$metadata ("The OData metadata document may reference additional schema
documents that describe OEM-specific extensions that the service uses",
Section 8.4.2.2). Each OEM action is "#<OEMSchemaName>.<Action>" (Section
9.8.8): #Cxl.ForceUnbind is the ForceUnbind action of the Cxl namespace.

The tests walk every resource of a few mock topologies and check each Oem
object against the CSDL: its type, each property declared, each enum
value a member, each nested object of its declared type.
"""

import re
import xml.etree.ElementTree as ET
from collections import deque
from pathlib import Path

import pytest
import requests

ROOT = Path(__file__).resolve().parent.parent
SCHEMA_FILE = ROOT / "schema" / "oem" / "csdl" / "Cxl_v1.xml"
EDM = "{http://docs.oasis-open.org/odata/ns/edm}"
EDMX = "{http://docs.oasis-open.org/odata/ns/edmx}"


def load_schema():
    """{qualified name: element} of the complex, enum types and actions"""
    types = {}
    tree = ET.parse(SCHEMA_FILE)
    for schema in tree.iter(EDM + "Schema"):
        ns = schema.get("Namespace")
        for el in schema:
            if el.tag in (EDM + "ComplexType", EDM + "EnumType", EDM + "Action"):
                types[f"{ns}.{el.get('Name')}"] = el
    return types


TYPES = load_schema()
EDM_CHECK = {
    "Edm.String": lambda v: isinstance(v, str),
    "Edm.Boolean": lambda v: isinstance(v, bool),
    "Edm.Int64": lambda v: isinstance(v, int) and not isinstance(v, bool),
    # cxl-fmd serves its times in UTC, "YYYY-MM-DDThh:mm:ssZ"
    "Edm.DateTimeOffset": lambda v: isinstance(v, str) and
        re.fullmatch(r"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z", v) is not None,
}


# The entity types of DMTF schemas a navigation property of Cxl_v1.xml
# links to, and the @odata.id of such a resource
LINKS_TO = {
    "VirtualCXLSwitch.VirtualCXLSwitch":
        r"/redfish/v1/Fabrics/CXL/Switches/[^/]+/VCSs/[^/]+",
}


def check_value(where, typename, value):
    if typename.startswith("Collection("):
        assert isinstance(value, list), where
        for i, item in enumerate(value):
            check_value(f"{where}/{i}", typename[11:-1], item)
        return
    if typename in EDM_CHECK:
        assert EDM_CHECK[typename](value), f"{where}: {value!r} is not {typename}"
        return
    if typename.startswith("MemoryExtent."):
        # a link to a MemoryExtent resource
        assert set(value) == {"@odata.id"}, where
        assert "/MemoryExtents/" in value["@odata.id"], where
        return
    if typename in LINKS_TO:
        # a link to a resource of a DMTF schema it references
        assert isinstance(value, dict) and set(value) == {"@odata.id"}, where
        assert re.fullmatch(LINKS_TO[typename], value["@odata.id"]), where
        return
    el = TYPES.get(typename)
    assert el is not None, f"{where}: type {typename} is not in Cxl_v1.xml"
    if el.tag == EDM + "EnumType":
        assert value in [m.get("Name") for m in el.findall(EDM + "Member")], \
            f"{where}: {value!r} is not a member of {typename}"
        return
    check_object(where, typename, value)


def check_object(where, typename, obj):
    el = TYPES[typename]
    assert isinstance(obj, dict), where
    props = {p.get("Name"): p for p in el
             if p.tag in (EDM + "Property", EDM + "NavigationProperty")}
    for name, value in obj.items():
        if name == "@odata.type":
            continue
        assert name in props, f"{where}/{name} is not declared in {typename}"
        prop = props[name]
        if value is None:
            assert prop.get("Nullable") != "false", f"{where}/{name} is null"
            continue
        check_value(f"{where}/{name}", prop.get("Type"), value)


def check_oem(uri, resource):
    found = check_oem_object(uri, resource.get("Oem"))
    # and the Oem of its Links (Resource.Links), "#Cxl.v1_0_0.<Type>Links"
    found += check_oem_object(f"{uri}/Links", resource.get("Links", {}).get("Oem"))
    actions = resource.get("Actions", {}).get("Oem", {})
    for name, action in actions.items():
        assert name.startswith("#Cxl."), f"{uri}: {name}"
        el = TYPES.get(name[1:])
        assert el is not None and el.tag == EDM + "Action", f"{uri}: {name} is not defined"
        # the binding parameter: the resource's OemActions
        binding = el.find(EDM + "Parameter")
        rtype = resource["@odata.type"].split(".")[0].lstrip("#")
        assert binding.get("Type") == f"{rtype}.v1_0_0.OemActions", name
        # "<ResourceUri>/Actions/Oem/<OEMSchemaName>.<Action>" (Section 9.8.8)
        assert action["target"] == f"{resource['@odata.id']}/Actions/Oem/{name[1:]}"
        found.append(name)
    return found


def check_oem_object(uri, oem):
    found = []
    if oem is not None:
        assert set(oem) == {"Cxl"}, uri
        cxl = oem["Cxl"]
        odata_type = cxl.get("@odata.type", "")
        assert odata_type.startswith("#Cxl.v1_0_0."), f"{uri}: Oem.Cxl @odata.type {odata_type!r}"
        typename = odata_type[1:]
        assert typename in TYPES, f"{uri}: {typename} is not in Cxl_v1.xml"
        assert TYPES[typename].get("BaseType") == "Resource.OemObject", typename
        check_object(f"{uri}/Oem/Cxl", typename, cxl)
        found.append(typename)
    return found


def links(obj):
    if isinstance(obj, dict):
        for key, value in obj.items():
            if key == "@odata.id" and isinstance(value, str):
                yield value
            else:
                yield from links(value)
    elif isinstance(obj, list):
        for item in obj:
            yield from links(item)


def crawl(base):
    """Every resource reachable from the service root: {uri: payload}"""
    seen, todo, out = set(), deque(["/redfish/v1"]), {}
    while todo:
        uri = todo.popleft().split("#")[0].rstrip("/")
        if uri in seen or not uri.startswith("/redfish/v1"):
            continue
        seen.add(uri)
        response = requests.get(base + uri, timeout=30)
        if response.status_code != 200 or \
           not response.headers.get("Content-Type", "").startswith("application/json"):
            continue
        data = response.json()
        if "@odata.id" not in data:
            continue
        out[uri] = data
        todo.extend(links(data))
    return out


@pytest.mark.parametrize("topology, expected", [
    ("mock/dcd-device.json", {"Cxl.v1_0_0.PCIeDevice", "Cxl.v1_0_0.Connection",
                              "Cxl.v1_0_0.MemoryDomain", "Cxl.v1_0_0.MemoryRegion",
                              "Cxl.v1_0_0.MemoryExtent", "Cxl.v1_0_0.CXLLogicalDevice"}),
    ("mock/event-logs.json", {"Cxl.v1_0_0.Connection", "Cxl.v1_0_0.MemoryDomain",
                              "#Cxl.ForceUnbind"}),
    ("mock/mhd-device.json", {"Cxl.v1_0_0.Connection", "Cxl.v1_0_0.MemoryDomain"}),
    # Oem.Cxl.PBR of a PBR switch: with no primary FM, and this FM's own
    # and another's
    ("mock/pbr-unmanaged.json", {"Cxl.v1_0_0.Switch"}),
    ("mock/pbr-foreign.json", {"Cxl.v1_0_0.Switch", "Cxl.v1_0_0.Connection"}),
    # and Oem.Cxl.PBR of the ports of one: their PIDs
    ("mock/pbr-fabric.json", {"Cxl.v1_0_0.Switch", "Cxl.v1_0_0.Port",
                              "Cxl.v1_0_0.Connection",
                              # the role and PID binding of a VCS, and the
                              # VCS a vPPB bound to a PID leads to
                              "Cxl.v1_0_0.VirtualCXLSwitch",
                              "Cxl.v1_0_0.VirtualPCI2PCIBridgeLinks"}),
])
def test_every_oem_object_has_its_schema(cxl_fmd_executable, topology, expected):
    from conftest import _find_free_port, _wait_for_service
    import subprocess
    import tempfile

    port = _find_free_port()
    log = tempfile.TemporaryFile()
    proc = subprocess.Popen([str(cxl_fmd_executable), "--mock", str(ROOT / topology),
                             "--port", str(port)], stdout=log, stderr=subprocess.STDOUT)
    try:
        base = f"http://localhost:{port}"
        assert _wait_for_service(base + "/redfish/v1")
        found = set()
        for uri, data in crawl(base).items():
            found.update(check_oem(uri, data))
        assert found >= expected, found
    finally:
        proc.terminate()
        proc.wait(timeout=10)
        log.close()


@pytest.mark.mock_topology("mock/single-sld.json")
class TestServed:

    def test_schema_file(self, cxl_fmd_daemon):
        response = requests.get(cxl_fmd_daemon["url"] + "/redfish/v1/Schemas/Cxl_v1.xml",
                                timeout=30)
        assert response.status_code == 200
        assert response.headers["Content-Type"].startswith("application/xml")
        assert response.content == SCHEMA_FILE.read_bytes()

    def test_unknown_schema_is_404(self, api_client):
        assert api_client.get("/redfish/v1/Schemas/Chassis_v1.xml")[0] == 404
        assert api_client.get("/redfish/v1/Schemas")[0] == 404

    def test_metadata_references_it(self, cxl_fmd_daemon):
        text = requests.get(cxl_fmd_daemon["url"] + "/redfish/v1/$metadata", timeout=30).text
        root = ET.fromstring(text)
        refs = {r.get("Uri"): {i.get("Namespace") for i in r.findall(EDMX + "Include")}
                for r in root.findall(EDMX + "Reference")}
        assert refs["/redfish/v1/Schemas/Cxl_v1.xml"] == {"Cxl", "Cxl.v1_0_0"}


def test_schema_is_well_formed():
    """Every type it uses is its own, Edm's, or one it references."""
    tree = ET.parse(SCHEMA_FILE)
    included = {i.get("Namespace") for i in tree.iter(EDMX + "Include")}
    included |= {i.get("Alias") for i in tree.iter(EDMX + "Include") if i.get("Alias")}
    for el in tree.iter():
        for attr in ("Type", "BaseType"):
            t = el.get(attr)
            if not t:
                continue
            t = t[11:-1] if t.startswith("Collection(") else t
            if t.startswith("Edm.") or t in TYPES:
                continue
            assert t.rsplit(".", 1)[0] in included, f"{t} is not referenced"
    for name, el in TYPES.items():
        if el.tag == EDM + "ComplexType":
            assert el.find(EDM + "Annotation[@Term='OData.Description']") is not None, name


# Oem.Cxl of a PBR switch, as tests/discovery-tests.c (test_pbr_redfish)
# has the handler serve it: more than the mock topologies with a PBR switch
# (above) have, a secondary FM, an FM PID mismatch and a LastError
OUR_UUID = "4f1d0b52-8c1e-4a7b-9d35-6e0211c85a90"
NO_FM = {"PID": None, "UUID": None}
PBR_SWITCHES = [
    {"Ownership": "Unowned", "PID": None, "PrimaryFM": NO_FM, "SecondaryFM": NO_FM,
     "FMPIDMismatch": False, "State": "Identified", "Incomplete": False},
    {"Ownership": "OtherFM", "PID": 32,
     "PrimaryFM": {"PID": 3, "UUID": "00000000-0000-0000-0000-000000000000"},
     "SecondaryFM": {"PID": 1, "UUID": OUR_UUID},
     "FMPIDMismatch": False, "State": "Identified", "Incomplete": False},
    {"Ownership": "Self", "PID": 32, "PrimaryFM": {"PID": 5, "UUID": OUR_UUID},
     "SecondaryFM": NO_FM, "FMPIDMismatch": True, "State": "Owned",
     "Incomplete": False, "NumberOfDRTs": 2, "NumberOfRGTs": 1,
     "GAESupportVCSs": [0, 2, 63],
     "DynamicRoutingModes": ["Random", "CongestionAvoidance", "VendorSpecific1",
                             "VendorSpecific2"]},
    {"Ownership": "Self", "PID": 32, "PrimaryFM": {"PID": 1, "UUID": OUR_UUID},
     "SecondaryFM": NO_FM, "FMPIDMismatch": False, "State": "Owned",
     "Incomplete": True,
     "LastError": {"Opcode": 0x5700, "ReturnCode": 3,
                   "Message": "lists this FM as primary but refuses it"}},
    # as test_drt_conflict has it: a switch that is not routed
    {"Ownership": "Self", "PID": 17, "PrimaryFM": {"PID": 1, "UUID": OUR_UUID},
     "SecondaryFM": NO_FM, "FMPIDMismatch": False, "State": "Read",
     "Incomplete": False, "Conditions": ["RouteConflict"],
     "LastError": {"Opcode": 0x5708, "ReturnCode": 0,
                   "Message": "DRT 0 of sw, entry 011h: not this FM's"}},
    # as test_isl_down has it: an ISL of it is down, and it is out of reach
    {"Ownership": "Self", "PID": 17, "PrimaryFM": {"PID": 1, "UUID": OUR_UUID},
     "SecondaryFM": NO_FM, "FMPIDMismatch": False, "State": "Read",
     "Incomplete": False, "Conditions": ["ISLDown", "Unreachable"]},
]


def test_pbr_switch_has_its_schema():
    """Oem.Cxl of a PBR switch is a Cxl.v1_0_0.Switch: every property the
    handler serves is declared, of its type, and null only where a PID of
    FFFh or an FM that is not registered makes it so."""
    for pbr in PBR_SWITCHES:
        found = check_oem("/redfish/v1/Fabrics/CXL/Switches/sw",
                          {"Oem": {"Cxl": {"@odata.type": "#Cxl.v1_0_0.Switch",
                                           "PBR": pbr}}})
        assert found == ["Cxl.v1_0_0.Switch"]
    # every state of a PBR switch but "Configured", which is not one
    # of State, and the three owners
    def members(name):
        return [m.get("Name") for m in TYPES[name].findall(EDM + "Member")]
    assert members("Cxl.v1_0_0.PBROwnership") == ["Self", "OtherFM", "Unowned"]
    assert members("Cxl.v1_0_0.PBRState") == ["Seen", "Identified", "Owned", "Routed", "Read"]
    assert members("Cxl.v1_0_0.PBRDynamicRoutingMode") == [
        "Random", "CongestionAvoidance", "AdvancedCongestionAvoidance",
        "VendorSpecific1", "VendorSpecific2"]
    assert members("Cxl.v1_0_0.PBRCondition") == [
        "RouteConflict", "RouteUnverified", "RouteDependencyCycle",
        "ISLDown", "Unreachable"]
    # and the check does refuse what is not declared
    for bad in ({"Ownership": "Mine"}, {"PID": "020h"}, {"Ownership": None},
                {"Reach": "Direct"}, {"PrimaryFM": {"Pid": 1}},
                {"Conditions": ["PIDConflict"]}, {"Conditions": "RouteConflict"}):
        with pytest.raises(AssertionError):
            check_object("bad", "Cxl.v1_0_0.PBRSwitch", bad)


# Oem.Cxl of a port of a PBR switch, as tests/discovery-tests.c
# (test_pbr_redfish_links) has the handler serve it: no mock topology
# gives a port a link partner or a PID yet
PBR_PORTS = [
    {"Asymmetric": False, "PIDs": []},
    {"Asymmetric": True, "PIDs": []},
    {"PIDs": []},
    {"Asymmetric": False},
    {"Asymmetric": False,
     "PIDs": [{"InstanceID": 0, "PID": 256, "TargetType": "FabricPort"},
              {"InstanceID": 2, "PID": 258}]},
    {"PIDs": [{"InstanceID": 1, "PID": 257, "TargetType": "HostEdgePort"},
              {"InstanceID": 0, "PID": 260, "TargetType": "HostEdgePort"}]},
    {"PIDs": [{"InstanceID": 0, "PID": 16, "TargetType": "DownstreamEdgePort"}]},
]


def test_pbr_port_has_its_schema():
    """Oem.Cxl of a port of a PBR switch is a Cxl.v1_0_0.Port: its PIDs,
    each with the Target Type of Table 7-122 unless that is reserved, and
    whether the far end of its link agrees with it."""
    for pbr in PBR_PORTS:
        found = check_oem("/redfish/v1/Fabrics/CXL/Switches/sw/Ports/sw_dsp4",
                          {"Oem": {"Cxl": {"@odata.type": "#Cxl.v1_0_0.Port",
                                           "PBR": pbr}}})
        assert found == ["Cxl.v1_0_0.Port"]
    # the target types are those of Switch.v1_11_0.TargetType
    dmtf = ET.parse(ROOT / "schema" / "dmtf" / "csdl" / "Switch_v1.xml")
    theirs = [m.get("Name") for e in dmtf.iter(EDM + "EnumType")
              if e.get("Name") == "TargetType" for m in e.findall(EDM + "Member")]
    ours = [m.get("Name")
            for m in TYPES["Cxl.v1_0_0.PBRTargetType"].findall(EDM + "Member")]
    assert ours == theirs == ["FabricPort", "HostEdgePort", "DownstreamEdgePort"]
    for bad in ({"Asymmetric": None}, {"PIDs": None}, {"PIDs": [{"PID": None}]},
                {"PIDs": [{"PID": 16, "TargetType": "Fabric"}]},
                {"PIDs": [{"PID": "010h"}]}, {"InTree": True},
                {"Asymmetric": "no"}):
        with pytest.raises(AssertionError):
            check_object("bad", "Cxl.v1_0_0.PBRPort", bad)


# Oem.Cxl of a VCS of a PBR switch, and Links.Oem.Cxl of a vPPB: what
# mock/pbr-fabric.json has (above), and what it has not
PBR_VCSS = [
    {"Role": "HostES"},
    {"Role": "None"},
    {"Role": "DownstreamES"},
    {"Role": "DownstreamES",
     "PIDBinding": {"PID": 256, "LatencyEntryBaseUnit": 1000, "LatencyEntry": 5,
                    "BWEntryBaseUnit": 1000, "BWEntry": 16}},
    # unbound; a base unit past what an Edm.Int64 holds
    {"Role": "DownstreamES",
     "PIDBinding": {"PID": None, "LatencyEntryBaseUnit": None, "LatencyEntry": 0,
                    "BWEntryBaseUnit": 0, "BWEntry": 65535}},
]


def test_pbr_vcs_and_vppb_have_their_schema():
    """Oem.Cxl of a VCS of a PBR switch is a Cxl.v1_0_0.VirtualCXLSwitch,
    its role and the PID binding Get PID Binding (5705h, Table 7-126)
    gave; Links.Oem.Cxl of a vPPB is a Cxl.v1_0_0.VirtualPCI2PCIBridgeLinks,
    with a link to the VCS it is bound to."""
    vcs = "/redfish/v1/Fabrics/CXL/Switches/sw/VCSs/0"
    for pbr in PBR_VCSS:
        found = check_oem(vcs, {"Oem": {"Cxl": {
            "@odata.type": "#Cxl.v1_0_0.VirtualCXLSwitch", "PBR": pbr}}})
        assert found == ["Cxl.v1_0_0.VirtualCXLSwitch"]
    assert [m.get("Name") for m in
            TYPES["Cxl.v1_0_0.PBRVCSRole"].findall(EDM + "Member")] == \
        ["HostES", "DownstreamES", "None"]
    found = check_oem(f"{vcs}/VPPBs/2", {"Links": {"Oem": {"Cxl": {
        "@odata.type": "#Cxl.v1_0_0.VirtualPCI2PCIBridgeLinks",
        "BoundVCS": {"@odata.id": "/redfish/v1/Fabrics/CXL/Switches/sw2/VCSs/0"}}}}})
    assert found == ["Cxl.v1_0_0.VirtualPCI2PCIBridgeLinks"]
    for bad in ({"Role": "Host"}, {"Role": None}, {"PIDBinding": None},
                {"PIDBinding": {"PID": "100h"}}, {"PIDBinding": {"LatencyEntry": None}},
                {"PIDBinding": {"Pid": 256}}, {"Binding": {}}):
        with pytest.raises(AssertionError):
            check_object("bad", "Cxl.v1_0_0.PBRVirtualCXLSwitch", bad)
    for bad in ({"BoundVCS": None},
                {"BoundVCS": {"@odata.id": "/redfish/v1/Fabrics/CXL/Zones/sw2_vcs0"}},
                {"BoundVCS": "/redfish/v1/Fabrics/CXL/Switches/sw2/VCSs/0"},
                {"BoundPort": {"@odata.id": "/redfish/v1/Fabrics/CXL/Switches/sw2/Ports/p"}}):
        with pytest.raises(AssertionError):
            check_object("bad", "Cxl.v1_0_0.VirtualPCI2PCIBridgeLinks", bad)

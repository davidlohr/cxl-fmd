# SPDX-License-Identifier: LGPL-2.1
"""
A PBR fabric as cxl-fmd serves it, from the mock topologies that have one.

A PBR switch is managed by the FM registered as its primary: "A PBR device
shall accept only the following commands from an FM that is not registered
as the primary FM: Identify, Get Supported Logs, Get Log, Identify PBR
Component, Claim Ownership. All other commands shall fail" (CXL r4.0 Section
7.7.12.2). So of a switch with no primary FM (mock/pbr-unmanaged.json), or
with another FM as its primary (pbr_sw1 of mock/pbr-foreign.json), cxl-fmd
knows what Identify and Identify PBR Component (0700h, Table 8-303) say and
nothing else: it serves the switch, whose it is, and no ports and no VCSs.
Its own (pbr_sw0 of mock/pbr-foreign.json) it serves as any switch, with
what Identify PBR Switch (5700h, Table 7-114) says.

A mock topology is the result of a discovery, and nothing is sent: with
--pbr-manage too, a switch is whose the file says it is.

What a port of its own switch received from the far end of a PBR link (Get
PBR Link Partner Info, 5702h, Table 7-119) is the Port's
LinkPartnerReceived, the switch port it names is in the Port's Links, and
the PID targets of the switch (Get PID Target List, 5703h, Table 7-122) are
its CXL.PIDTargetList. A mock topology gives both, as the switch would
have: a PID target for each port of a switch of its own, with the "pids"
of the port, and a link partner to each end of a link of its "links"
(mock/pbr-fabric.json: three switches in a line). They are checked as
served from it, their shapes, as tests/discovery-tests.c has the handler
serve them, against the DMTF schemas, and against each other: the two ends
of a link name each other.

tests/discovery-tests.c has the discovery itself (test_pbr_probe*) and the
handlers byte for byte (test_pbr_redfish, test_pbr_redfish_links).
"""

import copy
import json

import pytest

FABRIC = "/redfish/v1/Fabrics/CXL"
SWITCHES = f"{FABRIC}/Switches"

FM_UUID = "6c1f0a4e-93d2-4b7a-8e15-2f6d0c9b7a31"
OTHER_UUID = "d2a8c5f0-1b3e-4c6d-9f47-5e8a0b1c2d3e"
NO_FM = {"PID": None, "UUID": None}

UNOWNED = {"Ownership": "Unowned", "PID": None, "PrimaryFM": NO_FM,
           "SecondaryFM": NO_FM, "FMPIDMismatch": False,
           "State": "Identified", "Incomplete": False}
OTHER = {"Ownership": "OtherFM", "PID": 0x011,
         "PrimaryFM": {"PID": 0x002, "UUID": OTHER_UUID}, "SecondaryFM": NO_FM,
         "FMPIDMismatch": False, "State": "Identified", "Incomplete": False}
SELF = {"Ownership": "Self", "PID": 0x010,
        "PrimaryFM": {"PID": 0x001, "UUID": FM_UUID}, "SecondaryFM": NO_FM,
        "FMPIDMismatch": False, "State": "Owned", "Incomplete": False,
        "NumberOfDRTs": 2, "NumberOfRGTs": 1, "GAESupportVCSs": [0],
        "DynamicRoutingModes": ["Random", "CongestionAvoidance"]}


# Two ends of a PBR link that agree, as test_pbr_redfish_links() of
# tests/discovery-tests.c has them served: port 4 of switch A and port 6 of
# switch B, each with what it received and, from the other, what it sent
A, B = f"{SWITCHES}/cxl_0000000000007f20", f"{SWITCHES}/cxl_0000000000007f21"
A4, B6 = f"{A}/Ports/cxl_0000000000007f20_dsp4", f"{B}/Ports/cxl_0000000000007f21_dsp6"
A4_RECEIVED = {"DeviceType": "Switch", "PortId": "6", "PBRId": 0x021,
               "LinkPartnerId": "8680930d00000000217f000000000000",
               "PrimaryFMId": "4f1d0b52-8c1e-4a7b-9d35-6e0211c85a90",
               "SecondaryFMId": "4f1d0b52-8c1e-4a7b-9d35-6e0211c85a91"}
B6_RECEIVED = {"DeviceType": "Switch", "PortId": "4", "PBRId": 0x020,
               "LinkPartnerId": "8680930d00000000207f000000000000",
               "PrimaryFMId": "4f1d0b52-8c1e-4a7b-9d35-6e0211c85a90",
               "SecondaryFMId": None}


def link_end(uri, port_id, received, sent, peer_switch, peer):
    return {"@odata.id": uri, "PortId": port_id,
            "LinkPartnerReceived": dict(received),
            "LinkPartnerTransmit": dict(sent),
            "Links": {"ConnectedSwitches": [{"@odata.id": peer_switch}],
                      "ConnectedSwitchPorts": [{"@odata.id": peer}]},
            "Oem": {"Cxl": {"@odata.type": "#Cxl.v1_0_0.Port",
                            "PBR": {"Asymmetric": False, "PIDs": []}}}}


LINK = {A4: link_end(A4, "4", A4_RECEIVED, B6_RECEIVED, B, B6),
        B6: link_end(B6, "6", B6_RECEIVED, A4_RECEIVED, A, A4)}

# CXL.PIDTargetList of a switch, likewise: a Fabric Port, a Host Edge Port
# with its VCS, and a Downstream Edge Port with no PID
PID_TARGETS = [
    {"TargetID": 2560, "TargetType": "FabricPort", "InstanceID": 0,
     "PortID": 128, "PID": 256},
    {"TargetID": 2561, "TargetType": "HostEdgePort", "InstanceID": 1,
     "VcsID": 1, "PortID": 129, "PID": 257},
    {"TargetID": 2565, "TargetType": "DownstreamEdgePort", "InstanceID": 1,
     "PortID": 133, "PID": 4095},
]


def link_problems(ports):
    """What is wrong with the PBR links of @ports, {uri: Port}: a port is
    connected to one switch port at most, of the switch it names; a port
    that says what it sends is named back by the port it is connected to,
    which received just that, and neither end is asymmetric then; a port
    that is asymmetric is connected to a port and says nothing of what it
    sends."""
    problems = []
    for uri, port in ports.items():
        links = port.get("Links", {})
        peers = [m["@odata.id"] for m in links.get("ConnectedSwitchPorts", [])]
        switches = [m["@odata.id"] for m in links.get("ConnectedSwitches", [])]
        received = port.get("LinkPartnerReceived")
        sent = port.get("LinkPartnerTransmit")
        pbr = port.get("Oem", {}).get("Cxl", {}).get("PBR", {})
        if len(peers) != len(switches) or len(peers) > 1:
            problems.append(f"{uri}: {len(peers)} port(s) of {len(switches)} switch(es)")
            continue
        if received is None:
            if peers or sent is not None or "Asymmetric" in pbr:
                problems.append(f"{uri}: a link with nothing received")
            continue
        if not isinstance(received.get("PortId"), str):
            problems.append(f"{uri}: PortId {received.get('PortId')!r} is no string")
        if pbr.get("Asymmetric") is not (bool(peers) and sent is None):
            problems.append(f"{uri}: Asymmetric {pbr.get('Asymmetric')!r}")
        if not peers:
            if sent is not None:
                problems.append(f"{uri}: sends to no port")
            continue
        if not peers[0].startswith(switches[0] + "/Ports/"):
            problems.append(f"{uri}: {peers[0]} is no port of {switches[0]}")
        peer = ports.get(peers[0])
        if peer is None:
            problems.append(f"{uri}: {peers[0]} is not served")
            continue
        if peer.get("PortId") != received.get("PortId"):
            problems.append(f"{uri}: received port {received.get('PortId')}, "
                            f"linked to port {peer.get('PortId')}")
        if sent is None:
            continue
        back = [m["@odata.id"] for m in
                peer.get("Links", {}).get("ConnectedSwitchPorts", [])]
        if back != [uri]:
            problems.append(f"{uri}: {peers[0]} is connected to {back}")
        if peer.get("LinkPartnerReceived") != sent:
            problems.append(f"{uri}: sends what {peers[0]} did not receive")
        if sent.get("PortId") != port.get("PortId"):
            problems.append(f"{uri}: sends port {sent.get('PortId')}")
    return problems


def test_two_ends_of_a_link_name_each_other():
    """The check of the links, on a link both ends agree on and on that
    link with one thing wrong at a time."""
    assert link_problems(LINK) == []

    def broken(change):
        ports = copy.deepcopy(LINK)
        change(ports)
        return link_problems(ports)

    def one_way(p):
        del p[B6]["Links"]

    def another_port(p):
        p[B6]["Links"]["ConnectedSwitchPorts"][0]["@odata.id"] = A4 + "0"

    def not_received(p):
        p[B6]["LinkPartnerReceived"]["PBRId"] = None

    def number(p):
        p[A4]["LinkPartnerReceived"]["PortId"] = 6

    def asymmetric(p):
        p[A4]["Oem"]["Cxl"]["PBR"]["Asymmetric"] = True

    def unserved(p):
        del p[B6]

    def far_port(p):
        p[A4]["LinkPartnerReceived"]["PortId"] = "7"

    def two(p):
        p[A4]["Links"]["ConnectedSwitchPorts"].append({"@odata.id": B6})

    def nothing_received(p):
        del p[A4]["LinkPartnerReceived"]

    for change in (one_way, another_port, not_received, number, asymmetric,
                   unserved, far_port, two, nothing_received):
        assert broken(change), change.__name__

    # a far end that says otherwise: connected, asymmetric, nothing sent
    ports = copy.deepcopy(LINK)
    del ports[A4]["LinkPartnerTransmit"]
    ports[A4]["Oem"]["Cxl"]["PBR"]["Asymmetric"] = True
    del ports[B6]["LinkPartnerTransmit"]
    del ports[B6]["Links"]
    assert link_problems(ports) == []


def get(api_client, uri):
    status, data = api_client.get(uri)
    assert status == 200, (uri, status, data)
    return data


def switch(api_client, switch_id):
    return get(api_client, f"{SWITCHES}/{switch_id}")


def members(api_client, uri):
    data = get(api_client, uri)
    assert data["Members@odata.count"] == len(data["Members"])
    return [m["@odata.id"] for m in data["Members"]]


def observed_only(api_client, switch_id, pbr, state):
    """What is served of a switch cxl-fmd is not the primary FM of."""
    sw = switch(api_client, switch_id)
    assert sw["Oem"]["Cxl"] == {"@odata.type": "#Cxl.v1_0_0.Switch", "PBR": pbr}
    assert sw["Status"] == {"State": state, "Health": "OK"}
    # nothing 5100h, 5101h or 5200h would have said
    assert members(api_client, sw["Ports"]["@odata.id"]) == []
    assert members(api_client,
                   sw["CXL"]["VirtualCXLSwitches"]["@odata.id"]) == []
    assert sw["CXL"]["MaxVCSsSupported"] == 0
    assert sw["CXL"]["TotalNumbervPPBs"] == 0


def no_host_of(api_client, switch_id):
    """A host is the hierarchy of a VCS: a switch with none has no host."""
    for uri in members(api_client, "/redfish/v1/Systems"):
        assert switch_id not in uri, uri


@pytest.mark.mock_topology("mock/pbr-unmanaged.json")
class TestUnmanaged:
    """A PBR switch with no primary FM."""

    def test_switch_is_unowned(self, api_client):
        assert members(api_client, SWITCHES) == [f"{SWITCHES}/pbr_sw0"]
        observed_only(api_client, "pbr_sw0", UNOWNED, "StandbyOffline")

    def test_switch_makes_no_host(self, api_client):
        no_host_of(api_client, "pbr_sw0")

    def test_nothing_of_it_can_be_bound(self, api_client):
        """No VCS, so no vPPB to bind and no Connection to make."""
        status, _ = api_client.get(f"{SWITCHES}/pbr_sw0/VCSs/0")
        assert status == 404
        assert members(api_client, "/redfish/v1/Fabrics/CXL/Connections") == []
        # the host cxl-fmd is on, which every mock topology with no host has
        assert members(api_client, "/redfish/v1/Fabrics/CXL/Endpoints") == [
            "/redfish/v1/Fabrics/CXL/Endpoints/local"]

    @pytest.mark.daemon_args("--pbr-manage")
    def test_pbr_manage_claims_nothing_in_a_mock(self, api_client,
                                                 cxl_fmd_daemon):
        """--pbr-manage needs no --fm-pid with a mock topology, and the
        switch stays whose the file says: nothing is sent to register."""
        observed_only(api_client, "pbr_sw0", UNOWNED, "StandbyOffline")
        assert "Claim Ownership" not in cxl_fmd_daemon["output"]()


@pytest.mark.mock_topology("mock/pbr-foreign.json")
class TestForeign:
    """A switch of this FM's, and behind it one of another FM's."""

    def test_both_switches_are_served(self, api_client):
        assert sorted(members(api_client, SWITCHES)) == [
            f"{SWITCHES}/pbr_sw0", f"{SWITCHES}/pbr_sw1"]

    def test_foreign_switch_is_only_observed(self, api_client):
        observed_only(api_client, "pbr_sw1", OTHER, "UnavailableOffline")
        no_host_of(api_client, "pbr_sw1")

    def test_own_switch(self, api_client):
        sw = switch(api_client, "pbr_sw0")
        assert sw["Oem"]["Cxl"] == {"@odata.type": "#Cxl.v1_0_0.Switch",
                                    "PBR": SELF}
        assert sw["Status"] == {"State": "Enabled", "Health": "OK"}

    def test_own_switch_is_read(self, api_client):
        """Its ports, the Fabric Port among them, its VCS and the host of
        that, as of any switch."""
        sw = switch(api_client, "pbr_sw0")
        ports = members(api_client, sw["Ports"]["@odata.id"])
        assert len(ports) == 3
        assert f"{SWITCHES}/pbr_sw0/Ports/pbr_sw0_dsp4" in ports
        assert members(api_client,
                       sw["CXL"]["VirtualCXLSwitches"]["@odata.id"]) == [
            f"{SWITCHES}/pbr_sw0/VCSs/0"]
        assert sw["CXL"]["MaxVCSsSupported"] == 4
        assert any("pbr_sw0" in uri
                   for uri in members(api_client, "/redfish/v1/Systems"))

    def ports(self, api_client):
        return {uri: get(api_client, uri) for uri in
                members(api_client, f"{SWITCHES}/pbr_sw0/Ports")}

    # each port of pbr_sw0 is a PID target, and the file assigns no PID
    NO_PIDS = [
        {"TargetID": 0, "TargetType": "HostEdgePort", "InstanceID": 0,
         "VcsID": 0, "PortID": 0, "PID": 4095},
        {"TargetID": 4, "TargetType": "FabricPort", "InstanceID": 0,
         "PortID": 4, "PID": 4095},
        {"TargetID": 8, "TargetType": "DownstreamEdgePort", "InstanceID": 0,
         "PortID": 8, "PID": 4095},
    ]

    def test_no_link_partner_without_a_link_and_no_pid_without_pids(
            self, api_client):
        """The topology has no link and gives its ports no PID: no port
        received anything, and every PID target is unassigned, FFFh."""
        ports = self.ports(api_client)
        fabric = ports[f"{SWITCHES}/pbr_sw0/Ports/pbr_sw0_dsp4"]
        assert fabric["PortType"] == "InterswitchPort"
        for port in ports.values():
            assert "LinkPartnerReceived" not in port
            assert "LinkPartnerTransmit" not in port
            assert "ConnectedSwitches" not in port.get("Links", {})
            assert "ConnectedSwitchPorts" not in port.get("Links", {})
            assert port["Oem"] == {"Cxl": {"@odata.type": "#Cxl.v1_0_0.Port",
                                           "PBR": {"PIDs": []}}}
        assert switch(api_client, "pbr_sw0")["CXL"]["PIDTargetList"] == \
            self.NO_PIDS
        assert link_problems(ports) == []

    def test_pid_of_a_target_is_not_written(self, api_client):
        """PID of a PID target is read-write in Switch.v1_11_0; cxl-fmd
        assigns no PID through it, and a Switch has no PATCH."""
        status, _ = api_client.patch(
            f"{SWITCHES}/pbr_sw0",
            {"CXL": {"PIDTargetList": [{"PID": 0x030}]}})
        assert status == 405
        assert switch(api_client, "pbr_sw0")["CXL"]["PIDTargetList"] == \
            self.NO_PIDS

    def test_pbr_properties_fit_port_and_switch(self, api_client):
        """The PBR properties of a Port and of a Switch, as the handlers
        serve them when there are some, against what Port.v1_20_0 and
        Switch.v1_11_0 of DSP8010 declare for the properties of those
        names; and CXL of the switch served here, with and without a
        PIDTargetList."""
        jsonschema = pytest.importorskip("jsonschema")
        from conftest import PROJECT_ROOT
        schemas = PROJECT_ROOT / "schema" / "dmtf" / "json-schema"
        store = {}
        for path in schemas.glob("*.json"):
            doc = json.loads(path.read_text())
            for prefix in ("http://redfish.dmtf.org/schemas/v1/",
                           "https://redfish.dmtf.org/schemas/v1/"):
                store[prefix + path.name] = doc

        def offline(uri):
            raise AssertionError(f"$ref {uri} is not in {schemas}")

        def errors(name, resource, prop, value):
            """@value as property @prop of @resource of schema file @name"""
            doc = json.loads((schemas / name).read_text())
            declared = doc["definitions"][resource]["properties"]
            assert prop in declared, f"{resource} of {name} has no {prop}"
            schema = dict(declared[prop], definitions=doc["definitions"])
            resolver = jsonschema.RefResolver.from_schema(
                schema, store=store, handlers={"http": offline, "https": offline})
            return [e.message for e in jsonschema.Draft7Validator(
                schema, resolver=resolver).iter_errors(value)]

        def port_errors(prop, value):
            return errors("Port.v1_20_0.json", "Port", prop, value)

        end = LINK[A4]
        for prop in ("LinkPartnerReceived", "LinkPartnerTransmit"):
            assert port_errors(prop, end[prop]) == [], prop
        # Links: arrays of links to resources (Port.json and Switch.json,
        # which schema/dmtf does not have: not followed)
        links = json.loads((schemas / "Port.v1_20_0.json").read_text())[
            "definitions"]["Links"]["properties"]
        for prop, target in (("ConnectedSwitches", "Switch"),
                             ("ConnectedSwitchPorts", "Port")):
            assert links[prop]["type"] == "array"
            assert links[prop]["items"]["$ref"].endswith(
                f"/{target}.json#/definitions/{target}")
            assert all(set(m) == {"@odata.id"} for m in end["Links"][prop])
        # a PID that is not initialized, a UUID of zeros, no known type
        assert port_errors("LinkPartnerReceived", {
            "PortId": "7", "PBRId": None, "PrimaryFMId": None,
            "SecondaryFMId": None,
            "LinkPartnerId": "8680930d00000000217f000000000000"}) == []
        for bad in ({"PortId": 6}, {"DeviceType": "GFD"}, {"PBRId": "021h"},
                    {"FarEndPortId": "6"}):
            assert port_errors("LinkPartnerReceived",
                               dict(A4_RECEIVED, **bad)), bad

        def cxl_errors(cxl):
            return errors("Switch.v1_11_0.json", "Switch", "CXL", cxl)

        cxl = switch(api_client, "pbr_sw0")["CXL"]
        assert cxl_errors(cxl) == []
        assert cxl_errors(dict(cxl, PIDTargetList=PID_TARGETS)) == []
        assert cxl_errors(dict(cxl, PIDTargetList=[])) == []
        for bad in ({"PID": None}, {"TargetType": "Fabric"}, {"VCSID": 1}):
            assert cxl_errors(dict(
                cxl, PIDTargetList=[dict(PID_TARGETS[0], **bad)])), bad

    def test_fm_of_the_topology_is_the_fm(self, cxl_fmd_daemon):
        """The identity is the topology's: a mock has no state directory
        to keep an fm-uuid in."""
        assert f"FM UUID {FM_UUID}, PID 001h" in cxl_fmd_daemon["output"]()

    @pytest.mark.daemon_args("--fm-pid", "0x005")
    def test_fm_pid_that_is_not_the_one_registered(self, api_client,
                                                   cxl_fmd_daemon):
        """--fm-pid is the PID cxl-fmd would register with; the switch
        names its primary FM by the 001h it was registered with, and no
        operation of Claim Ownership changes that (Table 8-304)."""
        sw = switch(api_client, "pbr_sw0")
        assert sw["Oem"]["Cxl"]["PBR"] == dict(SELF, FMPIDMismatch=True)
        assert sw["Status"] == {"State": "Enabled", "Health": "OK"}
        assert ("pbr_sw0: its primary FM has this FM's UUID and the PID "
                "001h, not the 005h of --fm-pid") in cxl_fmd_daemon["output"]()

    @pytest.mark.daemon_args("--fm-pid", "0x001")
    def test_fm_pid_that_is_the_one_registered(self, api_client):
        assert switch(api_client, "pbr_sw0")["Oem"]["Cxl"]["PBR"] == SELF


HOST_ES_VCS = f"{SWITCHES}/pbr_sw0/VCSs/0"
DS_ES_VCS = f"{SWITCHES}/pbr_sw2/VCSs/0"


def fabric_target(port, pid):
    return {"TargetID": port, "TargetType": "FabricPort", "InstanceID": 0,
            "PortID": port, "PID": pid}


def edge_target(port, pid):
    return {"TargetID": port, "TargetType": "DownstreamEdgePort",
            "InstanceID": 0, "PortID": port, "PID": pid}


def fabric_port(sw, port):
    return f"{SWITCHES}/pbr_sw{sw}/Ports/pbr_sw{sw}_dsp{port}"


def received(sw, port, pid):
    """What a port received from port @port of pbr_sw@sw, whose PID is
    @pid: the Link Partner ID is the first 16 bytes of that switch's
    Identify (vendor 8086h, device 0e10h, no subsystem IDs, its serial
    number), each field little-endian."""
    return {"DeviceType": "Switch", "PortId": str(port), "PBRId": pid,
            "LinkPartnerId": "8680100e00000000" + f"3{sw}30304246524250",
            "PrimaryFMId": FM_UUID, "SecondaryFMId": None}


@pytest.mark.mock_topology("mock/pbr-fabric.json")
class TestFabric:
    """Three switches of this FM's in a line: pbr_sw0 and pbr_sw1 on two
    parallel links (ports 4 and 5 of each), pbr_sw1 port 6 and pbr_sw2 port
    4 on a third."""

    # (switch, port, its PID), and the same of the far end
    LINKS = [((0, 4, 0x020), (1, 4, 0x040)),
             ((0, 5, 0x020), (1, 5, 0x040)),
             ((1, 6, 0x041), (2, 4, 0x060))]

    def ports(self, api_client):
        return {uri: get(api_client, uri) for n in range(3) for uri in
                members(api_client, f"{SWITCHES}/pbr_sw{n}/Ports")}

    def test_switches_are_this_fms(self, api_client):
        for n, pid in enumerate((0x010, 0x011, 0x012)):
            pbr = switch(api_client, f"pbr_sw{n}")["Oem"]["Cxl"]["PBR"]
            assert (pbr["Ownership"], pbr["PID"], pbr["State"]) == \
                ("Self", pid, "Owned")

    def test_pid_targets_are_the_ports_with_their_pids(self, api_client):
        """A target for each port, in the order of the port numbers; the
        Target ID is the port number. A Host Edge Port has the VCS it is
        the USP of. A port given no PID is unassigned, FFFh (Table
        7-122)."""
        assert switch(api_client, "pbr_sw0")["CXL"]["PIDTargetList"] == [
            {"TargetID": 0, "TargetType": "HostEdgePort", "InstanceID": 0,
             "VcsID": 0, "PortID": 0, "PID": 0x100},
            fabric_target(4, 0x020), fabric_target(5, 0x020),
            edge_target(8, 0x030)]
        assert switch(api_client, "pbr_sw1")["CXL"]["PIDTargetList"] == [
            fabric_target(4, 0x040), fabric_target(5, 0x040),
            fabric_target(6, 0x041)]
        assert switch(api_client, "pbr_sw2")["CXL"]["PIDTargetList"] == [
            edge_target(2, 0x050), edge_target(3, 4095),
            fabric_target(4, 0x060)]

    def test_port_has_its_pids(self, api_client):
        ports = self.ports(api_client)

        def pbr(uri):
            oem = ports[uri]["Oem"]["Cxl"]
            assert oem["@odata.type"] == "#Cxl.v1_0_0.Port"
            return oem["PBR"]

        assert pbr(fabric_port(0, 4)) == {"Asymmetric": False, "PIDs": [
            {"PID": 0x020, "InstanceID": 0, "TargetType": "FabricPort"}]}
        assert pbr(f"{SWITCHES}/pbr_sw0/Ports/pbr_sw0_usp0") == {"PIDs": [
            {"PID": 0x100, "InstanceID": 0, "TargetType": "HostEdgePort"}]}
        assert pbr(fabric_port(2, 2)) == {"PIDs": [
            {"PID": 0x050, "InstanceID": 0,
             "TargetType": "DownstreamEdgePort"}]}
        # no PID, and nothing received: it is the end of no link
        assert pbr(fabric_port(2, 3)) == {"PIDs": []}

    def test_each_end_received_the_other(self, api_client):
        """Each end of a link received the number of the far port, the
        first PID of that port, the Link Partner ID of its switch and the
        UUID of the primary FM of that switch (Table 7-119), and is
        connected to that port; what it sends is what the far end
        received."""
        ports = self.ports(api_client)
        for a, b in self.LINKS:
            for (sw, port, pid), (far_sw, far_port, far_pid) in ((a, b),
                                                                 (b, a)):
                end = ports[fabric_port(sw, port)]
                assert end["LinkPartnerReceived"] == received(
                    far_sw, far_port, far_pid)
                assert end["LinkPartnerTransmit"] == received(sw, port, pid)
                assert end["Links"]["ConnectedSwitches"] == [
                    {"@odata.id": f"{SWITCHES}/pbr_sw{far_sw}"}]
                assert end["Links"]["ConnectedSwitchPorts"] == [
                    {"@odata.id": fabric_port(far_sw, far_port)}]
                assert end["Oem"]["Cxl"]["PBR"]["Asymmetric"] is False

    def test_links_are_symmetric(self, api_client):
        """Every port of the three switches: the six ends of the three
        links name each other, and no other port is connected."""
        ports = self.ports(api_client)
        assert len(ports) == 10
        assert link_problems(ports) == []
        ends = {fabric_port(sw, port) for link in self.LINKS
                for sw, port, _ in link}
        assert {uri for uri, port in ports.items()
                if "LinkPartnerReceived" in port} == ends
        assert {uri for uri, port in ports.items()
                if "LinkPartnerTransmit" in port} == ends

    def test_vdsp_is_bound_to_the_fabric_pid_of_the_downstream_es(
            self, api_client):
        """vPPB 2 of the Host ES is bound to a PID, that of the Fabric
        Port of pbr_sw2 (Binding Status 04h, Table 7-34)."""
        targets = switch(api_client, "pbr_sw2")["CXL"]["PIDTargetList"]
        assert fabric_target(4, 0x060) in targets
        vppb = get(api_client, f"{SWITCHES}/pbr_sw0/VCSs/0/VPPBs/2")
        assert vppb["BoundPBRId"] == 0x060

    def test_downstream_es_vcs_makes_no_host(self, api_client):
        """VCS 0 of pbr_sw2 is enabled and its USP ID is a Fabric Port: it
        is a Downstream ES VCS (Table 7-34), with no root port above it on
        its switch. The only host is that of the Host ES VCS."""
        assert members(api_client, "/redfish/v1/Systems") == \
            ["/redfish/v1/Systems/pbr_sw0_host0"]
        no_host_of(api_client, "pbr_sw2")
        endpoints = members(api_client, f"{FABRIC}/Endpoints")
        assert f"{FABRIC}/Endpoints/pbr_sw0_host0" in endpoints
        assert [uri for uri in endpoints if "host" in uri] == \
            [f"{FABRIC}/Endpoints/pbr_sw0_host0"]
        for uri in ("/redfish/v1/Systems/pbr_sw2_host0",
                    f"{FABRIC}/Endpoints/pbr_sw2_host0"):
            status, _ = api_client.get(uri)
            assert status == 404, uri

    def test_downstream_es_vcs_has_its_port_and_its_targets(self, api_client):
        """Its Port is the Fabric Port its USP ID names, and its Endpoints
        are what is bound in it, with no initiator among them."""
        dev = {"@odata.id": f"{FABRIC}/Endpoints/pbr_sw2_dev0"}
        vcs = get(api_client, f"{SWITCHES}/pbr_sw2/VCSs/0")
        assert vcs["Status"]["State"] == "Enabled"
        port = get(api_client, vcs["Links"]["Port"]["@odata.id"])
        assert port["PortId"] == "4"
        assert fabric_target(4, 0x060) in \
            switch(api_client, "pbr_sw2")["CXL"]["PIDTargetList"]
        assert vcs["Links"]["Endpoints"] == [dev]
        zones = members(api_client, f"{FABRIC}/Zones")
        assert f"{FABRIC}/Zones/pbr_sw2_vcs0" in zones
        zone = get(api_client, f"{FABRIC}/Zones/pbr_sw2_vcs0")
        assert zone["Links"]["Endpoints"] == [dev]
        get(api_client, dev["@odata.id"])
        # the Host ES VCS has its host as before
        zone = get(api_client, f"{FABRIC}/Zones/pbr_sw0_vcs0")
        assert {"@odata.id": f"{FABRIC}/Endpoints/pbr_sw0_host0"} in \
            zone["Links"]["Endpoints"]

    def test_binding_in_a_downstream_es_vcs_is_a_connection_of_its_host(
            self, api_client):
        """vPPB 1 of the Downstream ES VCS is bound to port 2. A Connection
        has an initiator, and the PID binding of that VCS (5705h) and the
        Bound PID of vPPB 2 of the Host ES VCS say which host that VCS is
        bound to: the binding is a Connection of pbr_sw0_host0."""
        vppb = get(api_client, f"{SWITCHES}/pbr_sw2/VCSs/0/VPPBs/1")
        assert vppb["BindingStatus"] == "BoundPhysicalPort"
        assert members(api_client, f"{FABRIC}/Connections") == \
            [f"{FABRIC}/Connections/pbr_sw0_vcs0_vppb1_p8",
             f"{FABRIC}/Connections/pbr_sw2_vcs0_vppb1_p2"]
        for uri in members(api_client, f"{FABRIC}/Connections"):
            conn = get(api_client, uri)
            assert conn["Links"]["InitiatorEndpoints"] == \
                [{"@odata.id": f"{FABRIC}/Endpoints/pbr_sw0_host0"}]

    def test_vcs_role_and_pid_binding(self, api_client):
        """VCS 0 of pbr_sw0 is a Host ES VCS, "the single Edge Switch
        connected to the RP", and VCS 0 of pbr_sw2 a Downstream ES VCS
        with the PID binding Get PID Binding (5705h, Table 7-126) gave."""
        assert get(api_client, HOST_ES_VCS)["Oem"]["Cxl"] == {
            "@odata.type": "#Cxl.v1_0_0.VirtualCXLSwitch",
            "PBR": {"Role": "HostES"}}
        assert get(api_client, DS_ES_VCS)["Oem"]["Cxl"] == {
            "@odata.type": "#Cxl.v1_0_0.VirtualCXLSwitch",
            "PBR": {"Role": "DownstreamES", "PIDBinding": {
                "PID": 0x100, "LatencyEntryBaseUnit": 1000,
                "LatencyEntry": 5, "BWEntryBaseUnit": 1000,
                "BWEntry": 16}}}

    def test_vdsp_links_the_downstream_es_vcs(self, api_client):
        """vPPB 2 of the Host ES VCS, bound to the PID 060h, leads to the
        Downstream ES VCS: its Links.Oem.Cxl.BoundVCS. The others of that
        VCS are bound to no PID and name no VCS."""
        vppbs = f"{HOST_ES_VCS}/VPPBs"
        assert get(api_client, f"{vppbs}/2")["Links"] == {"Oem": {"Cxl": {
            "@odata.type": "#Cxl.v1_0_0.VirtualPCI2PCIBridgeLinks",
            "BoundVCS": {"@odata.id": DS_ES_VCS}}}}
        get(api_client, DS_ES_VCS)
        for n in (0, 1, 3):
            vppb = get(api_client, f"{vppbs}/{n}")
            assert "Oem" not in vppb.get("Links", {}), n

    def test_zone_of_the_host_es_vcs_has_the_downstream_es(self, api_client):
        """The Zone of the Host ES VCS involves its switch and pbr_sw2, the
        switch of the Downstream ES VCS bound to it, and has the targets
        bound in that VCS: so has the VCS. The Zone of the Downstream ES
        VCS has its switch and its targets, and the target is in both."""
        host = {"@odata.id": f"{FABRIC}/Endpoints/pbr_sw0_host0"}
        dev0 = {"@odata.id": f"{FABRIC}/Endpoints/pbr_sw0_dev0"}
        dev2 = {"@odata.id": f"{FABRIC}/Endpoints/pbr_sw2_dev0"}
        zone = get(api_client, f"{FABRIC}/Zones/pbr_sw0_vcs0")
        assert zone["Links"]["InvolvedSwitches"] == [
            {"@odata.id": f"{SWITCHES}/pbr_sw0"},
            {"@odata.id": f"{SWITCHES}/pbr_sw2"}]
        assert zone["Links"]["Endpoints"] == [host, dev0, dev2]
        assert get(api_client, HOST_ES_VCS)["Links"]["Endpoints"] == \
            [host, dev0, dev2]
        zone = get(api_client, f"{FABRIC}/Zones/pbr_sw2_vcs0")
        assert zone["Links"]["InvolvedSwitches"] == [
            {"@odata.id": f"{SWITCHES}/pbr_sw2"}]
        assert zone["Links"]["Endpoints"] == [dev2]
        zones = get(api_client, dev2["@odata.id"])["Links"]["Zones"]
        assert sorted(z["@odata.id"] for z in zones) == [
            f"{FABRIC}/Zones/pbr_sw0_vcs0", f"{FABRIC}/Zones/pbr_sw2_vcs0"]
        for uri in (f"{SWITCHES}/pbr_sw0", f"{SWITCHES}/pbr_sw2"):
            get(api_client, uri)


def test_state_directory_uuid_is_not_the_mock_fm(cxl_fmd_executable, tmp_path):
    """With --state-dir a mock topology has an fm-uuid file too. The fm of
    the topology is what its switches are registered with, so it is the
    identity, and the file is left as it is."""
    import subprocess
    from conftest import PROJECT_ROOT, _find_free_port, _wait_for_service

    kept = "00112233-4455-6677-8899-aabbccddeeff"
    (tmp_path / "fm-uuid").write_text(kept + "\n")
    port = _find_free_port()
    log = (tmp_path / "log").open("w+")
    proc = subprocess.Popen([str(cxl_fmd_executable), "--mock",
                             str(PROJECT_ROOT / "mock" / "pbr-foreign.json"),
                             "--port", str(port), "--state-dir", str(tmp_path)],
                            stdout=log, stderr=subprocess.STDOUT)
    try:
        assert _wait_for_service(f"http://localhost:{port}/redfish/v1")
        import requests
        sw = requests.get(f"http://localhost:{port}{SWITCHES}/pbr_sw0",
                          timeout=30).json()
        assert sw["Oem"]["Cxl"]["PBR"] == SELF
    finally:
        proc.terminate()
        proc.wait(timeout=10)
    log.seek(0)
    text = log.read()
    log.close()
    assert (f"the FM UUID {kept} of the state directory is not used: the "
            f"topology gives {FM_UUID}") in text, text
    assert (tmp_path / "fm-uuid").read_text() == kept + "\n"


def no_pid_binding(vcs):
    del vcs["pid_binding"]


def unbound_pid_binding(vcs):
    del vcs["pid_binding"]["pid"]


@pytest.mark.parametrize("change, binding", [
    (no_pid_binding, None),
    (unbound_pid_binding, {"PID": None, "LatencyEntryBaseUnit": 1000,
                           "LatencyEntry": 5, "BWEntryBaseUnit": 1000,
                           "BWEntry": 16}),
])
def test_downstream_es_vcs_that_is_not_bound(cxl_fmd_executable, tmp_path,
                                             change, binding):
    """mock/pbr-fabric.json with no PID binding of the Downstream ES VCS,
    or one that is "FFFh if unbound" (Table 7-126), and a disabled VCS 1 on
    pbr_sw0: nothing leads to the Downstream ES VCS, which has no host. Its
    binding is no Connection, vPPB 2 names no VCS, and the Zone of the
    Host ES VCS has its own switch and targets only. A VCS that is not
    enabled is of neither role."""
    import subprocess
    import requests
    from conftest import PROJECT_ROOT, _find_free_port, _wait_for_service

    topology = json.loads((PROJECT_ROOT / "mock" / "pbr-fabric.json").read_text())
    change(topology["switches"][2]["vcs"][0])
    topology["switches"][0]["vcs"].append(
        {"vcs_id": 1, "state": 0, "upstream_port_id": 0, "vppbs": []})
    path = tmp_path / "topology.json"
    path.write_text(json.dumps(topology))
    port = _find_free_port()
    log = (tmp_path / "log").open("w+")
    proc = subprocess.Popen([str(cxl_fmd_executable), "--mock", str(path),
                             "--port", str(port)],
                            stdout=log, stderr=subprocess.STDOUT)
    base = f"http://localhost:{port}"

    def get(uri):
        response = requests.get(base + uri, timeout=30)
        assert response.status_code == 200, (uri, response.status_code)
        return response.json()

    try:
        assert _wait_for_service(base + "/redfish/v1"), log.read()
        ds_es = {"Role": "DownstreamES"}
        if binding:
            ds_es["PIDBinding"] = binding
        assert get(DS_ES_VCS)["Oem"]["Cxl"]["PBR"] == ds_es
        assert get(HOST_ES_VCS)["Oem"]["Cxl"]["PBR"] == {"Role": "HostES"}
        assert get(f"{SWITCHES}/pbr_sw0/VCSs/1")["Oem"]["Cxl"]["PBR"] == \
            {"Role": "None"}
        assert "Oem" not in get(f"{HOST_ES_VCS}/VPPBs/2").get("Links", {})
        assert [m["@odata.id"] for m in
                get(f"{FABRIC}/Connections")["Members"]] == \
            [f"{FABRIC}/Connections/pbr_sw0_vcs0_vppb1_p8"]
        zone = get(f"{FABRIC}/Zones/pbr_sw0_vcs0")
        assert zone["Links"]["InvolvedSwitches"] == [
            {"@odata.id": f"{SWITCHES}/pbr_sw0"}]
        assert zone["Links"]["Endpoints"] == [
            {"@odata.id": f"{FABRIC}/Endpoints/pbr_sw0_host0"},
            {"@odata.id": f"{FABRIC}/Endpoints/pbr_sw0_dev0"}]
        zones = get(f"{FABRIC}/Endpoints/pbr_sw2_dev0")["Links"]["Zones"]
        assert zones == [{"@odata.id": f"{FABRIC}/Zones/pbr_sw2_vcs0"}]
    finally:
        proc.terminate()
        proc.wait(timeout=10)
        log.close()


# #Cxl.BindPID and #Cxl.UnbindPID (src/pid_bind.c): mock/pbr-fabric.json
# with vPPB 2 of pbr_sw0 VCS 0 (Host ES, Host Edge PID 100h) and pbr_sw2 VCS
# 0 (Downstream ES, Fabric Port PID 060h) unbound, so that the one may be
# bound to the other with Configure PID Binding (5706h). The mock carries
# out each command as the switch would, and "pbr_faults" answers one with a
# return code.
VDSP = f"{HOST_ES_VCS}/VPPBs/2"
BIND_PID = {
    "DownstreamVCS": {"@odata.id": DS_ES_VCS},
    "LatencyEntryBaseUnit": 1000, "LatencyEntry": 5,
    "BWEntryBaseUnit": 1000, "BWEntry": 16,
}


class PidFabric:
    """cxl-fmd on an unbound copy of mock/pbr-fabric.json"""

    def __init__(self, executable, tmp_path, manage=True, faults=None,
                 bind_time_ms=None, half=False, second_vcs=False,
                 args=(), bound=False, change=None):
        import subprocess
        from conftest import PROJECT_ROOT, _find_free_port, _wait_for_service

        topology = json.loads(
            (PROJECT_ROOT / "mock" / "pbr-fabric.json").read_text())
        vppbs = topology["switches"][0]["vcs"][0]["vppbs"]
        # bound: the vDSP and the Downstream ES VCS bound as the file has
        # them
        if not bound:
            vppbs[2] = {"vppb_id": 2, "binding_status": "unbound"}
        # half: the Downstream ES VCS stays bound to the Host Edge PID,
        # the first step of a bind whose second did not happen
        if not half and not bound:
            del topology["switches"][2]["vcs"][0]["pid_binding"]["pid"]
        if change:
            change(topology)
        # second_vcs: another Downstream ES VCS, VCS 1, unbound
        if second_vcs:
            topology["switches"][2]["vcs"].append({
                "vcs_id": 1, "state": 1, "upstream_port_id": 4,
                "pid_binding": {},
                "vppbs": [{"vppb_id": 0, "binding_status": "unbound"},
                          {"vppb_id": 1, "binding_status": "unbound"}]})
        if faults:
            topology["pbr_faults"] = faults
        if bind_time_ms:
            for sw in topology["switches"]:
                sw["bind_time_ms"] = bind_time_ms
        path = tmp_path / "topology.json"
        path.write_text(json.dumps(topology))
        state = tmp_path / "state"
        state.mkdir()
        port = _find_free_port()
        self.log = (tmp_path / "log").open("w+")
        extra = args
        args = [str(executable), "--mock", str(path), "--port", str(port),
                "--state-dir", str(state)]
        if manage:
            args.append("--pbr-manage")
        args += list(extra)
        self.proc = subprocess.Popen(args, stdout=self.log,
                                     stderr=subprocess.STDOUT)
        self.base = f"http://localhost:{port}"
        if not _wait_for_service(self.base + "/redfish/v1"):
            self.close()
            raise AssertionError("cxl-fmd did not start")

    def get(self, uri):
        import requests
        response = requests.get(self.base + uri, timeout=30)
        assert response.status_code == 200, (uri, response.status_code)
        return response.json()

    def post(self, uri, body=None, data=None):
        import requests
        return requests.post(self.base + uri, json=body, data=data,
                             timeout=30)

    def delete(self, uri):
        import requests
        return requests.delete(self.base + uri, timeout=30)

    def finish(self, response):
        """the monitor of the task @response started, once it is over"""
        import time
        import requests
        assert response.status_code == 202, (response.status_code,
                                             response.text)
        monitor = response.headers["Location"]
        assert monitor == response.json()["TaskMonitor"]
        for _ in range(100):
            done = requests.get(self.base + monitor, timeout=30)
            if done.status_code != 202:
                return done
            time.sleep(0.05)
        raise AssertionError(f"{monitor} still running")

    def sent(self, switch):
        """how many Configure PID Binding cxl-fmd sent @switch"""
        self.log.flush()
        self.log.seek(0)
        return self.log.read().count(
            f"Configure PID Binding to {switch}:")

    def close(self):
        self.proc.terminate()
        self.proc.wait(timeout=10)
        self.log.close()


@pytest.fixture
def make_pid_fabric(cxl_fmd_executable, tmp_path):
    """PidFabric(**kwargs), closed at the end of the test"""
    made = []

    def make(**kwargs):
        made.append(PidFabric(cxl_fmd_executable, tmp_path, **kwargs))
        return made[-1]
    yield make
    for fabric in made:
        fabric.close()


@pytest.fixture
def pid_fabric(make_pid_fabric):
    return make_pid_fabric()


def message_id(response):
    return response.json()["error"]["@Message.ExtendedInfo"][0]["MessageId"]


def test_bind_pid_and_unbind_pid(pid_fabric):
    """BindPID makes a task that ends Completed, its monitor 204; then the
    vPPB is bound to the PID of the Fabric Port of the Downstream ES VCS,
    which is bound to the Host Edge PID with the latency and bandwidth
    given, and the binding resolves: BoundVCS, and the Connection of the
    Downstream ES VCS's vPPB with the host. UnbindPID undoes both."""
    from test_oem_schema import check_oem

    vppb = pid_fabric.get(VDSP)
    actions = vppb["Actions"]["Oem"]
    assert actions["#Cxl.BindPID"] == {
        "target": f"{VDSP}/Actions/Oem/Cxl.BindPID",
        "@Redfish.ActionInfo": f"{VDSP}/BindPIDActionInfo"}
    assert actions["#Cxl.UnbindPID"] == {
        "target": f"{VDSP}/Actions/Oem/Cxl.UnbindPID"}
    check_oem(VDSP, vppb)
    info = pid_fabric.get(f"{VDSP}/BindPIDActionInfo")
    assert info["@odata.type"] == "#ActionInfo.v1_6_0.ActionInfo"
    assert [(p["Name"], p["Required"], p["DataType"])
            for p in info["Parameters"]] == [
        ("DownstreamVCS", True, "Object"),
        ("LatencyEntryBaseUnit", False, "Number"),
        ("LatencyEntry", False, "Number"),
        ("BWEntryBaseUnit", False, "Number"),
        ("BWEntry", False, "Number")]
    assert info["Parameters"][0]["ObjectDataType"] == \
        "#VirtualCXLSwitch.VirtualCXLSwitch"
    # vPPB 0, the vUSP, and the Downstream ES VCS's vPPBs have none
    assert "Actions" not in pid_fabric.get(f"{HOST_ES_VCS}/VPPBs/0")
    assert "Actions" not in pid_fabric.get(f"{DS_ES_VCS}/VPPBs/1")

    started = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    task = started.json()
    assert task["Name"] == "Bind PID"
    assert task["Payload"] == {
        "TargetUri": f"{VDSP}/Actions/Oem/Cxl.BindPID",
        "HttpOperation": "POST"}
    assert pid_fabric.finish(started).status_code == 204
    task = pid_fabric.get(task["@odata.id"])
    assert (task["TaskState"], task["TaskStatus"]) == ("Completed", "OK")

    vppb = pid_fabric.get(VDSP)
    assert (vppb["BindingStatus"], vppb["BoundPBRId"]) == ("BoundPID", 0x060)
    assert vppb["Links"]["Oem"]["Cxl"]["BoundVCS"] == {"@odata.id": DS_ES_VCS}
    assert pid_fabric.get(DS_ES_VCS)["Oem"]["Cxl"]["PBR"]["PIDBinding"] == {
        "PID": 0x100, "LatencyEntryBaseUnit": 1000, "LatencyEntry": 5,
        "BWEntryBaseUnit": 1000, "BWEntry": 16}
    connections = [m["@odata.id"] for m in
                   pid_fabric.get(f"{FABRIC}/Connections")["Members"]]
    assert f"{FABRIC}/Connections/pbr_sw2_vcs0_vppb1_p2" in connections

    # bound: a second bind is refused, before anything is sent
    again = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    assert again.status_code == 400, again.text

    started = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.UnbindPID")
    assert started.json()["Name"] == "Unbind PID"
    assert pid_fabric.finish(started).status_code == 204
    assert pid_fabric.get(VDSP)["BindingStatus"] == "Unbound"
    assert pid_fabric.get(DS_ES_VCS)["Oem"]["Cxl"]["PBR"]["PIDBinding"][
        "PID"] is None
    connections = [m["@odata.id"] for m in
                   pid_fabric.get(f"{FABRIC}/Connections")["Members"]]
    assert f"{FABRIC}/Connections/pbr_sw2_vcs0_vppb1_p2" not in connections


def test_bind_pid_in_the_background(make_pid_fabric):
    """Switches that carry Configure PID Binding out in the background:
    the task runs, its monitor 202, until both steps are done."""
    pid_fabric = make_pid_fabric(bind_time_ms=300)
    started = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    assert started.json()["TaskState"] == "Running"
    assert pid_fabric.finish(started).status_code == 204
    assert pid_fabric.get(VDSP)["BindingStatus"] == "BoundPID"


@pytest.mark.parametrize("change, status, message", [
    (lambda b: b.pop("DownstreamVCS"), 400, "PropertyMissing"),
    (lambda b: b.pop("BWEntry"), 400, "PropertyMissing"),
    (lambda b: b.update(LatencyEntry=0x10000), 400, "PropertyValueError"),
    (lambda b: b.update(BWEntryBaseUnit=-1), 400, "PropertyValueError"),
    (lambda b: b.update(LatencyEntry="5"), 400, "PropertyValueError"),
    (lambda b: b.update(DownstreamVCS={"@odata.id": f"{SWITCHES}/nope/VCSs/0"}),
     400, "PropertyValueError"),
    (lambda b: b.update(DownstreamVCS={"@odata.id": f"{SWITCHES}/pbr_sw2/VCSs/7"}),
     400, "PropertyValueError"),
    # the Host ES VCS itself: no Downstream ES VCS
    (lambda b: b.update(DownstreamVCS={"@odata.id": HOST_ES_VCS}),
     400, "GeneralError"),
])
def test_bind_pid_bad_parameters(pid_fabric, change, status, message):
    """400 for a parameter that is missing or not allowed, and for a
    binding the bind rule refuses; nothing is bound."""
    body = copy.deepcopy(BIND_PID)
    change(body)
    response = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", body)
    assert response.status_code == status, response.text
    assert message_id(response).split(".")[-1] == message
    assert pid_fabric.get(VDSP)["BindingStatus"] == "Unbound"
    tasks = pid_fabric.get("/redfish/v1/TaskService/Tasks")
    assert tasks["Members"] == []


def test_bind_pid_malformed_body(pid_fabric):
    response = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID",
                               data="{not json")
    assert response.status_code == 400
    assert message_id(response).split(".")[-1] == "MalformedJSON"


def test_unbind_pid_of_an_unbound_vppb(pid_fabric):
    response = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.UnbindPID")
    assert response.status_code == 400, response.text


def test_bind_pid_without_pbr_manage(make_pid_fabric):
    """Without --pbr-manage cxl-fmd writes nothing: no action is offered,
    and one asked for is ActionNotSupported."""
    pid_fabric = make_pid_fabric(manage=False)
    assert "Actions" not in pid_fabric.get(VDSP)
    response = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    assert response.status_code == 400
    assert message_id(response).split(".")[-1] == "ActionNotSupported"
    import requests
    assert requests.get(pid_fabric.base + f"{VDSP}/BindPIDActionInfo",
                        timeout=30).status_code == 404


def test_bind_pid_second_step_fails(make_pid_fabric):
    """The Host ES answers the second step Internal Error: the first, to
    the Downstream ES, is undone, and the task ends Exception, its monitor
    500 with what happened."""
    pid_fabric = make_pid_fabric(faults=[
        {"switch": "pbr_sw0", "action": "bind_pid", "rc": "internal_error"}])
    started = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    done = pid_fabric.finish(started)
    assert done.status_code == 500, done.text
    assert "the first step was undone" in done.json()["error"]["message"]
    task = pid_fabric.get(started.json()["@odata.id"])
    assert (task["TaskState"], task["TaskStatus"]) == ("Exception", "Critical")
    assert pid_fabric.get(VDSP)["BindingStatus"] == "Unbound"
    assert pid_fabric.get(DS_ES_VCS)["Oem"]["Cxl"]["PBR"]["PIDBinding"][
        "PID"] is None
    # the fault was the first bind only: a second goes through
    again = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    assert pid_fabric.finish(again).status_code == 204


def test_bind_pid_first_step_busy(make_pid_fabric):
    """The Downstream ES answers the first step Busy: nothing else is sent,
    and the action is 503 at once, with no task."""
    pid_fabric = make_pid_fabric(faults=[
        {"switch": "pbr_sw2", "action": "bind_pid", "rc": "busy"}])
    response = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    assert response.status_code == 503, response.text
    assert pid_fabric.get("/redfish/v1/TaskService/Tasks")["Members"] == []
    assert pid_fabric.get(VDSP)["BindingStatus"] == "Unbound"


def test_bind_pid_finishes_a_half_binding(make_pid_fabric):
    """The Downstream ES VCS is bound to the Host Edge PID already, and the
    vPPB is not: BindPID sends only the Host ES its step, and completes."""
    pid_fabric = make_pid_fabric(half=True)
    started = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    assert pid_fabric.finish(started).status_code == 204
    assert pid_fabric.get(VDSP)["BindingStatus"] == "BoundPID"
    assert (pid_fabric.sent("pbr_sw2"), pid_fabric.sent("pbr_sw0")) == (0, 1)


def test_bind_pid_while_one_runs(make_pid_fabric):
    """A second BindPID of the vPPB while the first runs: 409, and no
    second task."""
    pid_fabric = make_pid_fabric(bind_time_ms=3000)
    started = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    assert started.status_code == 202, started.text
    again = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    assert again.status_code == 409, again.text
    assert message_id(again).split(".")[-1] == "ResourceInUse"
    tasks = pid_fabric.get("/redfish/v1/TaskService/Tasks")["Members"]
    assert len(tasks) == 1


def test_bind_pid_on_a_busy_switch(make_pid_fabric):
    """Another vPPB bound to another Downstream ES VCS of the same switch
    while the first bind runs there in the background: the switch answers
    Busy, and the action is 503 with no task."""
    pid_fabric = make_pid_fabric(bind_time_ms=3000, second_vcs=True)
    started = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", BIND_PID)
    assert started.status_code == 202, started.text
    body = dict(BIND_PID,
                DownstreamVCS={"@odata.id": f"{SWITCHES}/pbr_sw2/VCSs/1"})
    busy = pid_fabric.post(f"{HOST_ES_VCS}/VPPBs/3/Actions/Oem/Cxl.BindPID",
                           body)
    assert busy.status_code == 503, busy.text
    tasks = pid_fabric.get("/redfish/v1/TaskService/Tasks")["Members"]
    assert len(tasks) == 1


def test_bind_pid_computes_latency_and_bandwidth(make_pid_fabric):
    """With no latency and bandwidth given, they are computed for the path
    of two ISLs, each x16 at 32.0 GT/s (the mock's defaults): the latency
    two times --pbr-isl-latency-ns, in a base unit of 1000 ps, and the
    bandwidth 16 lanes of 4000 MB/s, in a base unit of 1 MB/s."""
    pid_fabric = make_pid_fabric(args=["--pbr-isl-latency-ns", "50"])
    started = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID",
                              {"DownstreamVCS": {"@odata.id": DS_ES_VCS}})
    assert pid_fabric.finish(started).status_code == 204
    assert pid_fabric.get(DS_ES_VCS)["Oem"]["Cxl"]["PBR"]["PIDBinding"] == {
        "PID": 0x100, "LatencyEntryBaseUnit": 1000, "LatencyEntry": 100,
        "BWEntryBaseUnit": 1, "BWEntry": 64000}


def test_bind_pid_latency_without_isl_latency(make_pid_fabric):
    """No latency given, and no --pbr-isl-latency-ns to compute it with:
    400, and nothing is bound. The bandwidth alone may be left out."""
    pid_fabric = make_pid_fabric()
    body = {"DownstreamVCS": {"@odata.id": DS_ES_VCS}}
    response = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", body)
    assert response.status_code == 400, response.text
    assert "--pbr-isl-latency-ns" in response.json()["error"]["message"]
    assert pid_fabric.get(VDSP)["BindingStatus"] == "Unbound"
    body.update(LatencyEntryBaseUnit=1000, LatencyEntry=7)
    started = pid_fabric.post(f"{VDSP}/Actions/Oem/Cxl.BindPID", body)
    assert pid_fabric.finish(started).status_code == 204
    binding = pid_fabric.get(DS_ES_VCS)["Oem"]["Cxl"]["PBR"]["PIDBinding"]
    assert (binding["LatencyEntry"], binding["BWEntry"]) == (7, 64000)


# POST Connection of the host of the Host ES and the SLD on port 2 of the
# Downstream ES, pbr_sw2: the device is bound to a vPPB of the Downstream
# ES VCS bound to the host's VCS by PID (Bind vPPB, 5201h, to pbr_sw2), and
# the Connection has the host as its initiator. A Connection needs a host:
# that of the Host ES VCS the Downstream ES VCS is bound to.
REMOTE_CONNECTION = {"Links": {
    "InitiatorEndpoints": [{"@odata.id": f"{FABRIC}/Endpoints/pbr_sw0_host0"}],
    "TargetEndpoints": [{"@odata.id": f"{FABRIC}/Endpoints/pbr_sw2_dev0"}]}}
REMOTE_ID = f"{FABRIC}/Connections/pbr_sw2_vcs0_vppb1_p2"


def free_remote_sld(topology):
    """vPPB 1 of the Downstream ES VCS unbound: the SLD on port 2 is free"""
    topology["switches"][2]["vcs"][0]["vppbs"][1] = {
        "vppb_id": 1, "binding_status": "unbound"}


def test_connection_into_a_downstream_es_vcs(make_pid_fabric):
    """Under --pbr-manage the SLD on the Downstream ES is bound to vPPB 1,
    the lowest unbound vDSP of the Downstream ES VCS: 201, the Connection
    of pbr_sw0_host0. The same POST again is that Connection (200)."""
    fabric = make_pid_fabric(bound=True, change=free_remote_sld)
    connections = f"{FABRIC}/Connections"
    assert REMOTE_ID not in [m["@odata.id"] for m in
                             fabric.get(connections)["Members"]]
    response = fabric.post(connections, REMOTE_CONNECTION)
    assert response.status_code == 201, response.text
    assert response.headers["Location"] == REMOTE_ID
    conn = response.json()
    assert conn["@odata.id"] == REMOTE_ID
    assert conn["Links"]["InitiatorEndpoints"] == \
        REMOTE_CONNECTION["Links"]["InitiatorEndpoints"]
    assert conn["Links"]["TargetEndpoints"] == \
        REMOTE_CONNECTION["Links"]["TargetEndpoints"]
    vppb = fabric.get(f"{DS_ES_VCS}/VPPBs/1")
    assert (vppb["BindingStatus"], vppb["BoundPortId"]) == \
        ("BoundPhysicalPort", 2)
    assert REMOTE_ID in [m["@odata.id"] for m in
                         fabric.get(connections)["Members"]]
    again = fabric.post(connections, REMOTE_CONNECTION)
    assert again.status_code == 200, again.text
    assert again.json()["@odata.id"] == REMOTE_ID


def test_connection_into_a_downstream_es_vcs_that_is_bound_already(
        make_pid_fabric):
    """mock/pbr-fabric.json as it is: the SLD is bound in the Downstream
    ES VCS already, and the POST is that Connection (200)."""
    fabric = make_pid_fabric(bound=True)
    response = fabric.post(f"{FABRIC}/Connections", REMOTE_CONNECTION)
    assert response.status_code == 200, response.text
    assert response.json()["@odata.id"] == REMOTE_ID


@pytest.mark.parametrize("manage, bound, status, text", [
    # Bind vPPB on a switch reached through the PBR fabric is a write
    # cxl-fmd makes only under --pbr-manage
    (False, True, 400, "--pbr-manage"),
    # the Downstream ES VCS is bound to no PID: it has no host, and the
    # host has no VCS on pbr_sw2
    (True, False, 400, "bound by PID"),
])
def test_connection_into_a_downstream_es_vcs_refused(make_pid_fabric, manage,
                                                     bound, status, text):
    """Refused, and nothing bound"""
    fabric = make_pid_fabric(manage=manage, bound=bound,
                             change=free_remote_sld)
    response = fabric.post(f"{FABRIC}/Connections", REMOTE_CONNECTION)
    assert response.status_code == status, response.text
    assert text in response.json()["error"]["message"]
    assert fabric.get(f"{DS_ES_VCS}/VPPBs/1")["BindingStatus"] == "Unbound"
    assert fabric.get("/redfish/v1/TaskService/Tasks")["Members"] == []


def renumber_remote_vcs(topology):
    """the Downstream ES VCS is VCS 1 of pbr_sw2, and its SLD free: its
    VCS ID is not the host's VCS's, VCS 0 of pbr_sw0"""
    free_remote_sld(topology)
    topology["switches"][2]["vcs"][0]["vcs_id"] = 1


def test_connection_into_a_downstream_es_vcs_names_its_vcs(make_pid_fabric):
    """Bind vPPB names the Downstream ES VCS, VCS 1 of pbr_sw2, not the
    host's VCS 0: the SLD is bound to vPPB 1 of VCS 1, and the Connection
    is named after it"""
    fabric = make_pid_fabric(bound=True, change=renumber_remote_vcs)
    remote_id = f"{FABRIC}/Connections/pbr_sw2_vcs1_vppb1_p2"
    response = fabric.post(f"{FABRIC}/Connections", REMOTE_CONNECTION)
    assert response.status_code == 201, response.text
    assert response.headers["Location"] == remote_id
    vppb = fabric.get(f"{SWITCHES}/pbr_sw2/VCSs/1/VPPBs/1")
    assert (vppb["BindingStatus"], vppb["BoundPortId"]) == \
        ("BoundPhysicalPort", 2)


@pytest.mark.parametrize("manage", [True, False])
def test_connection_in_a_downstream_es_vcs_deleted(make_pid_fabric, manage):
    """DELETE of the Connection in the Downstream ES VCS, Unbind vPPB to
    pbr_sw2: a write to the PBR fabric as the bind is, made only under
    --pbr-manage (204); without it, 400, and the vPPB still bound"""
    fabric = make_pid_fabric(manage=manage, bound=True)
    response = fabric.delete(REMOTE_ID)
    vppb = fabric.get(f"{DS_ES_VCS}/VPPBs/1")
    if manage:
        assert response.status_code == 204, response.text
        assert vppb["BindingStatus"] == "Unbound"
        return
    assert response.status_code == 400, response.text
    assert "--pbr-manage" in response.json()["error"]["message"]
    assert vppb["BindingStatus"] == "BoundPhysicalPort"
    assert fabric.get("/redfish/v1/TaskService/Tasks")["Members"] == []

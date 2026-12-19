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
its CXL.PIDTargetList. No mock topology gives a port a link partner or a
switch a PID target yet, so here those are checked to be absent, and their
shapes, as tests/discovery-tests.c has the handler serve them, against the
DMTF schemas and against each other: the two ends of a link name each
other.

tests/discovery-tests.c has the discovery itself (test_pbr_probe*) and the
handlers byte for byte (test_pbr_redfish, test_pbr_redfish_links).
"""

import copy
import json

import pytest

SWITCHES = "/redfish/v1/Fabrics/CXL/Switches"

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

    def test_no_link_partner_and_no_pid_target_unless_read(self, api_client):
        """The topology says nothing of what its ports received and of its
        PID targets: none is served, not an empty one."""
        ports = self.ports(api_client)
        fabric = ports[f"{SWITCHES}/pbr_sw0/Ports/pbr_sw0_dsp4"]
        assert fabric["PortType"] == "InterswitchPort"
        for port in ports.values():
            assert "LinkPartnerReceived" not in port
            assert "LinkPartnerTransmit" not in port
            assert "ConnectedSwitches" not in port.get("Links", {})
            assert "ConnectedSwitchPorts" not in port.get("Links", {})
            assert "Oem" not in port
        assert "PIDTargetList" not in switch(api_client, "pbr_sw0")["CXL"]
        assert link_problems(ports) == []

    def test_pid_of_a_target_is_not_written(self, api_client):
        """PID of a PID target is read-write in Switch.v1_11_0; cxl-fmd
        assigns no PID through it, and a Switch has no PATCH."""
        status, _ = api_client.patch(
            f"{SWITCHES}/pbr_sw0",
            {"CXL": {"PIDTargetList": [{"PID": 0x030}]}})
        assert status == 405
        assert "PIDTargetList" not in switch(api_client, "pbr_sw0")["CXL"]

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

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

tests/discovery-tests.c has the discovery itself (test_pbr_probe*) and the
handler byte for byte (test_pbr_redfish).
"""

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

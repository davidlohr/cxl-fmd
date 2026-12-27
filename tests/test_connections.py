# SPDX-License-Identifier: LGPL-2.1
"""
Tests for CXL memory binding via Connections API.

Validates the Connection lifecycle including vPPB binding/unbinding
for switch-attached topologies per DMTF DSP0288 and OCP CMS specifications.

Memory Model:
- Chunks exist after discovery (created for existing LD allocations)
- Tests use existing chunks for connections
- DELETE chunk frees capacity, POST allocates from remaining
"""

import json
import http.client
import re
import time

import pytest
import requests

from redfish_messages import check_error
from test_health import daemon  # noqa: F401  (the fixture)


# =============================================================================
# Connection Collection Tests
# =============================================================================

@pytest.mark.mock_topology("mock/switch-attached.json")
class TestConnectionCollection:
    """Tests for Connections collection access."""

    def test_connections_collection_accessible(self, api_client):
        """Verify Connections collection endpoint is accessible."""
        status, data = api_client.get("/redfish/v1/Fabrics/CXL/Connections")
        assert status == 200
        assert "@odata.type" in data
        assert "ConnectionCollection" in data["@odata.type"]

    def test_connections_collection_has_count(self, api_client):
        """Verify collection has Members@odata.count."""
        status, data = api_client.get("/redfish/v1/Fabrics/CXL/Connections")
        assert status == 200
        assert "Members@odata.count" in data
        assert "Members" in data


# =============================================================================
# Connections are the switch's bindings
# =============================================================================

def chunks_of(api_client, dev, ld=None):
    """Every memory chunk of a device (of LD @ld, if given), by URI."""
    status, data = api_client.get(f"/redfish/v1/Chassis/{dev}/MemoryDomains")
    assert status == 200
    out = []
    for domain in data["Members"]:
        status, chunks = api_client.get(domain["@odata.id"] + "/MemoryChunks")
        assert status == 200
        out += [m["@odata.id"] for m in chunks["Members"]
                if ld is None or f"_ld{ld}_" in m["@odata.id"]]
    return sorted(out)


def post(api_client, host, target, chunks=None, access=None):
    body = {
        "ConnectionType": "Memory",
        "Links": {
            "InitiatorEndpoints": [{"@odata.id": f"/redfish/v1/Fabrics/CXL/Endpoints/{host}"}],
            "TargetEndpoints": [{"@odata.id": f"/redfish/v1/Fabrics/CXL/Endpoints/{target}"}]}}
    if chunks is not None:
        body["MemoryChunkInfo"] = [{"MemoryChunk": {"@odata.id": c}} for c in chunks]
        if access is not None:
            for entry in body["MemoryChunkInfo"]:
                entry["AccessCapabilities"] = access
    return api_client.post(CONNECTIONS, body)


CONNECTIONS = "/redfish/v1/Fabrics/CXL/Connections"
HOST0 = "cxl_switch_0_host0"


@pytest.mark.mock_topology("mock/switch-attached.json")
class TestPreboundConnections:
    """switch-attached.json binds every device to vPPBs of VCS 0 before
    cxl-fmd starts. Each binding is a Connection of host0, though cxl-fmd
    did not make it: the FM "issues Get Virtual CXL Switch Info for each
    enabled VCS to check for all bound vPPBs in the system and create a list
    of binding targets" (CXL r4.0 Section 7.6.6.2)."""

    def test_prebound_sld_connection(self, api_client):
        """vPPB 1 is bound to port 1, dev0: Connection
        cxl_switch_0_vcs0_vppb1_p1, with every chunk of dev0, and a
        MemoryDomain of host0 with the same ID."""
        cid = "cxl_switch_0_vcs0_vppb1_p1"
        status, data = api_client.get(CONNECTIONS)
        assert {"@odata.id": f"{CONNECTIONS}/{cid}"} in data["Members"]
        status, conn = api_client.get(f"{CONNECTIONS}/{cid}")
        assert status == 200
        assert conn["Status"] == {"State": "Enabled", "Health": "OK"}
        assert conn["Links"]["InitiatorEndpoints"] == [
            {"@odata.id": f"/redfish/v1/Fabrics/CXL/Endpoints/{HOST0}"}]
        assert conn["Links"]["TargetEndpoints"] == [
            {"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/cxl_switch0_dev0"}]
        assert sorted(i["MemoryChunk"]["@odata.id"] for i in conn["MemoryChunkInfo"]) == \
            chunks_of(api_client, "cxl_switch0_dev0")
        assert all(i["AccessCapabilities"] == ["Read", "Write"] for i in conn["MemoryChunkInfo"])
        status, domain = api_client.get(f"/redfish/v1/Systems/{HOST0}/MemoryDomains/{cid}")
        assert status == 200

    def test_one_connection_per_binding(self, api_client):
        """Six bindings: four SLDs bound whole and two LDs of the MLD."""
        status, data = api_client.get(CONNECTIONS)
        ids = sorted(m["@odata.id"].rsplit("/", 1)[1] for m in data["Members"])
        assert ids == sorted([
            "cxl_switch_0_vcs0_vppb1_p1", "cxl_switch_0_vcs0_vppb2_p2",
            "cxl_switch_0_vcs0_vppb3_p3", "cxl_switch_0_vcs0_vppb4_p4_ld0",
            "cxl_switch_0_vcs0_vppb5_p4_ld1", "cxl_switch_0_vcs0_vppb6_p5"])
        status, domains = api_client.get(f"/redfish/v1/Systems/{HOST0}/MemoryDomains")
        assert domains["Members@odata.count"] == 6

    def test_post_of_a_bound_target_is_that_connection(self, api_client):
        """Idempotent: the host has dev0 already, whoever bound it. The
        answer is 200 with that Connection, and nothing is bound."""
        before = api_client.get(CONNECTIONS)[1]["Members"]
        status, data, location = post(api_client, HOST0, "cxl_switch0_dev0",
                                      chunks_of(api_client, "cxl_switch0_dev0"))
        assert status == 200
        assert location.endswith("/cxl_switch_0_vcs0_vppb1_p1")
        assert data["@odata.id"] == location
        assert api_client.get(CONNECTIONS)[1]["Members"] == before

    def test_post_of_a_bound_ld(self, api_client):
        """LD 1 of the MLD, as its Endpoint and in the old form (the MLD's
        ID and a chunk of LD 1): the same Connection."""
        for target, chunks in (("cxl_switch0_mld_ld1", None),
                               ("cxl_switch0_mld", chunks_of(api_client, "cxl_switch0_mld", 1))):
            status, data, location = post(api_client, HOST0, target, chunks)
            assert status == 200, target
            assert data["Id"] == "cxl_switch_0_vcs0_vppb5_p4_ld1"
            assert data["Links"]["TargetEndpoints"] == [
                {"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/cxl_switch0_mld_ld1"}]

    def test_delete_unbinds_a_binding_cxl_fmd_did_not_make(self, api_client):
        cid = "cxl_switch_0_vcs0_vppb3_p3"
        assert api_client.delete(f"{CONNECTIONS}/{cid}") == 204
        assert api_client.get(f"{CONNECTIONS}/{cid}")[0] == 404
        assert api_client.get(f"/redfish/v1/Systems/{HOST0}/MemoryDomains/{cid}")[0] == 404
        status, vppb = api_client.get(
            "/redfish/v1/Fabrics/CXL/Switches/cxl_switch_0/VCSs/0/VPPBs/3")
        assert vppb["BindingStatus"] == "Unbound"
        # and it can be bound again: a new Connection, on the lowest free vPPB
        status, data, location = post(api_client, HOST0, "cxl_switch0_dev2")
        assert status == 201
        assert data["Id"] == "cxl_switch_0_vcs0_vppb3_p3"


@pytest.mark.mock_topology("mock/switch-attached.json")
class TestChunkIdsInConnections:
    """A Connection lists each chunk of its target once (review F10): with
    a chunk Id reused after a DELETE, two chunks of dev0 had one URI, and
    MemoryChunkInfo listed it twice."""

    def test_no_duplicate_chunk_after_delete_and_rebind(self, api_client):
        dev = "cxl_switch0_dev0"
        chunks = f"/redfish/v1/Chassis/{dev}/MemoryDomains/{dev}_domain0/MemoryChunks"
        assert api_client.delete(f"{CONNECTIONS}/cxl_switch_0_vcs0_vppb1_p1") == 204
        assert api_client.delete(f"{chunks}/{dev}_chunk0") == 204
        made = []
        for _ in range(3):
            status, data, _ = api_client.post(chunks, {"MemoryChunkSizeMiB": 1024})
            assert status == 201, data
            made.append(data["@odata.id"])
        assert api_client.delete(made[1]) == 204
        status, data, _ = api_client.post(chunks, {"MemoryChunkSizeMiB": 1024})
        assert status == 201, data
        assert data["@odata.id"] not in made

        status, conn, _ = post(api_client, HOST0, dev)
        assert status == 201, conn
        listed = [i["MemoryChunk"]["@odata.id"] for i in conn["MemoryChunkInfo"]]
        assert len(listed) == len(set(listed)) == 3
        assert sorted(listed) == chunks_of(api_client, dev)


@pytest.mark.mock_topology("mock/switch-attached.json")
class TestChunksNamedAreTheWholeTarget:
    """A binding gives the whole SLD or LD (Bind vPPB has no smaller unit,
    CXL r4.0 Table 7-35), so a POST whose MemoryChunkInfo names some of the
    target's chunks and not all would be answered with more than it asked
    for: it is 400, and nothing is bound."""

    MLD = "cxl_switch0_mld"
    CHUNKS = f"/redfish/v1/Chassis/{MLD}/MemoryDomains/{MLD}_domain0/MemoryChunks"

    def two_chunks_on_ld2(self, api_client):
        """Free LD3's allocation, and give LD2 a second chunk."""
        assert api_client.delete(f"{self.CHUNKS}/{self.MLD}_ld3_chunk") == 204
        status, data, _ = api_client.post(self.CHUNKS, {
            "MemoryChunkSizeMiB": 4096,
            "Links": {"CXLLogicalDevices": [{"@odata.id":
                f"/redfish/v1/Chassis/{self.MLD}/PCIeDevices/{self.MLD}"
                "/CXLLogicalDevices/2"}]}})
        assert status == 201, data
        first, second = f"{self.CHUNKS}/{self.MLD}_ld2_chunk", data["@odata.id"]
        assert first != second
        return first, second

    def count(self, api_client):
        return api_client.get(CONNECTIONS)[1]["Members@odata.count"]

    @pytest.mark.parametrize("target", ["cxl_switch0_mld_ld2", "cxl_switch0_mld"])
    def test_some_of_an_lds_chunks_is_400(self, api_client, target):
        first, second = self.two_chunks_on_ld2(api_client)
        before = self.count(api_client)
        for named in ([first], [second], [second, second]):
            status, data, _ = post(api_client, HOST0, target, named)
            assert status == 400, data
            assert check_error(data) == ["PropertyValueError"]
            assert "MemoryChunkInfo" in json.dumps(data)
        assert self.count(api_client) == before

    @pytest.mark.parametrize("target", ["cxl_switch0_mld_ld2", "cxl_switch0_mld"])
    def test_all_of_an_lds_chunks_is_taken(self, api_client, target):
        first, second = self.two_chunks_on_ld2(api_client)
        status, conn, location = post(api_client, HOST0, target, [second, first])
        assert status == 201, conn
        listed = sorted(i["MemoryChunk"]["@odata.id"] for i in conn["MemoryChunkInfo"])
        assert listed == sorted([first, second])
        # the host has it now: the same question, asked of a binding
        status, again, where = post(api_client, HOST0, target, [first, second, first])
        assert status == 200 and where == location
        status, data, _ = post(api_client, HOST0, target, [first])
        assert status == 400, data
        assert api_client.get(location)[0] == 200

    def test_no_chunks_named_is_the_whole_ld(self, api_client):
        first, second = self.two_chunks_on_ld2(api_client)
        for chunks in (None, []):
            status, conn, location = post(api_client, HOST0, "cxl_switch0_mld_ld2", chunks)
            assert status in (201, 200), conn
            assert len(conn["MemoryChunkInfo"]) == 2

    def test_some_of_an_slds_chunks_is_400(self, api_client):
        dev = "cxl_switch0_dev0"
        chunks = f"/redfish/v1/Chassis/{dev}/MemoryDomains/{dev}_domain0/MemoryChunks"
        cid = "cxl_switch_0_vcs0_vppb1_p1"
        assert api_client.delete(f"{CONNECTIONS}/{cid}") == 204
        assert api_client.delete(f"{chunks}/{dev}_chunk0") == 204
        made = []
        for _ in range(2):
            status, data, _ = api_client.post(chunks, {"MemoryChunkSizeMiB": 1024})
            assert status == 201, data
            made.append(data["@odata.id"])
        status, data, _ = post(api_client, HOST0, dev, made[:1])
        assert status == 400, data
        assert api_client.get(f"{CONNECTIONS}/{cid}")[0] == 404
        status, conn, _ = post(api_client, HOST0, dev, made)
        assert status == 201, conn
        # and of a binding the host has
        status, data, _ = post(api_client, HOST0, dev, made[1:])
        assert status == 400, data


@pytest.mark.mock_topology("mock/background-bind.json")
class TestChunksNamedBeforeABackgroundBind:

    def test_some_chunks_is_400_and_no_task(self, api_client):
        """Checked before Bind vPPB is sent: no Task is made for it. With
        every chunk named the bind is sent (202, as the switch binds in
        the background)."""
        chunks = "/redfish/v1/Chassis/mld_0/MemoryDomains/mld_0_domain0/MemoryChunks"
        tasks = "/redfish/v1/TaskService/Tasks"
        assert api_client.delete(f"{chunks}/mld_0_ld3_chunk") == 204
        status, data, _ = api_client.post(chunks, {
            "MemoryChunkSizeMiB": 4096,
            "InterleaveSets": [{"Memory": {
                "@odata.id": "/redfish/v1/Chassis/mld_0/Memory/mld_0_ld0"}}]})
        assert status == 201, data
        new = data["@odata.id"]
        before = api_client.get(tasks)[1]["Members@odata.count"]
        status, data, _ = post(api_client, "switch_0_host1", "mld_0_ld0", [new])
        assert status == 400, data
        assert check_error(data) == ["PropertyValueError"]
        assert api_client.get(tasks)[1]["Members@odata.count"] == before
        status, data, _ = post(api_client, "switch_0_host1", "mld_0_ld0",
                               chunks_of(api_client, "mld_0", 0) + [new])
        assert status == 202, data


@pytest.mark.mock_topology("mock/fm-boots-first.json")
class TestPostIdempotent:

    def test_post_idempotent_enabled(self, api_client):
        """A POST of a target the host has is answered with its Connection:
        201 the first time, then 200 with the same Location."""
        status, first, location = post(api_client, "switch_0_host0", "sld_0")
        assert status == 201
        assert first["Status"]["State"] == "Enabled"
        for _ in range(3):
            status, again, where = post(api_client, "switch_0_host0", "sld_0",
                                        chunks_of(api_client, "sld_0"))
            assert status == 200
            assert where == location and again["Id"] == first["Id"]
        status, data = api_client.get(CONNECTIONS)
        assert data["Members"] == [{"@odata.id": location}]

    def test_duplicate_post_then_delete_leaves_nothing(self, api_client):
        """Review F05: two POSTs of sld_0 with its chunk for host0 made two
        Connections, and a DELETE of the first unbound the vPPB while the
        second stayed Enabled, and in host0's MemoryDomains. A Connection
        is the switch's binding: the second POST is the same Connection,
        and after a DELETE nothing of it is left."""
        chunks = chunks_of(api_client, "sld_0")
        status, first, location = post(api_client, "switch_0_host0", "sld_0", chunks)
        assert status == 201, first
        status, again, where = post(api_client, "switch_0_host0", "sld_0", chunks)
        assert status == 200, again
        assert where == location and again["Id"] == first["Id"]
        path = location[location.index("/redfish/v1"):]
        assert api_client.delete(path) == 204
        assert api_client.get(path)[0] == 404
        status, data = api_client.get(CONNECTIONS)
        assert (data["Members@odata.count"], data["Members"]) == (0, [])
        status, data = api_client.get("/redfish/v1/Systems/switch_0_host0/MemoryDomains")
        assert status == 200
        assert (data["Members@odata.count"], data["Members"]) == (0, [])
        for p in (1, 2, 3):
            status, vppb = api_client.get(
                f"/redfish/v1/Fabrics/CXL/Switches/switch_0/VCSs/0/VPPBs/{p}")
            assert status == 200
            assert vppb["BindingStatus"] == "Unbound", p

    def test_post_validation_400(self, api_client):
        """A chunk of another device, an MLD's chunks on two LDs, and
        AccessCapabilities other than Read and Write are bad requests, and
        nothing is bound."""
        before = api_client.get(CONNECTIONS)
        cases = [
            ("sld_0", chunks_of(api_client, "sld_1"), None),
            ("mld_0", chunks_of(api_client, "mld_0", 0) + chunks_of(api_client, "mld_0", 1), None),
            ("mld_0_ld0", chunks_of(api_client, "mld_0", 1), None),
            ("sld_0", chunks_of(api_client, "sld_0"), ["Read"]),
            ("sld_0", chunks_of(api_client, "sld_0"), ["Read", "Write", "Execute"]),
        ]
        for target, chunks, access in cases:
            status, data, _ = post(api_client, "switch_0_host0", target, chunks, access)
            assert status == 400, (target, chunks, access)
        assert api_client.get(CONNECTIONS) == before

    VOLUME = {"Volume": {"@odata.id": "/redfish/v1/Storage/1/Volumes/1"},
              "AccessCapabilities": ["Read", "Write"]}

    @pytest.mark.parametrize("info", [[VOLUME], [], None])
    def test_volume_info_400(self, api_client, info):
        """Review F04.6c: VolumeInfo has no Read permission in
        Connection_v1, and its initiators "shall be given access to this
        volume". cxl-fmd serves no Volume and cannot: a POST with
        VolumeInfo, even empty, is 400 and binds nothing, a target the host
        has already included (it was 201, or 200, with VolumeInfo
        ignored)."""
        body = {"Links": {"InitiatorEndpoints": [{"@odata.id": self.EP + "switch_0_host0"}],
                          "TargetEndpoints": [{"@odata.id": self.EP + "sld_0"}]},
                "VolumeInfo": info}
        before = (api_client.get(CONNECTIONS), self.vppbs(api_client))
        status, data, _ = api_client.post(CONNECTIONS, body)
        assert status == 400, data
        assert check_error(data) == ["PropertyValueError"]
        assert data["error"]["@Message.ExtendedInfo"][0]["RelatedProperties"] == ["/VolumeInfo"]
        assert (api_client.get(CONNECTIONS), self.vppbs(api_client)) == before

        status, conn, _ = post(api_client, "switch_0_host0", "sld_0")
        assert status == 201, conn
        status, data, _ = api_client.post(CONNECTIONS, body)
        assert status == 400, data

    @pytest.mark.parametrize("state", ["NonOptimized", "Standby", "Unavailable",
                                       "Transitioning", "optimized", 1, None])
    def test_access_state_400(self, api_client, state):
        """Review F04.6d: AccessState is ReadWrite in Connection_v1, and a
        Connection cxl-fmd makes is Optimized once bound: any other value
        in a POST is 400, nothing bound, a target the host has already
        included (it was 201, or 200, with the value ignored)."""
        chunks = chunks_of(api_client, "sld_0")
        body = {"Links": {"InitiatorEndpoints": [{"@odata.id": self.EP + "switch_0_host0"}],
                          "TargetEndpoints": [{"@odata.id": self.EP + "sld_0"}]},
                "MemoryChunkInfo": [{"MemoryChunk": {"@odata.id": chunks[0]},
                                     "AccessState": state}]}
        before = (api_client.get(CONNECTIONS), self.vppbs(api_client))
        status, data, _ = api_client.post(CONNECTIONS, body)
        assert status == 400, data
        assert check_error(data) == ["PropertyValueError"]
        assert data["error"]["@Message.ExtendedInfo"][0]["MessageArgs"] == ["AccessState"]
        assert (api_client.get(CONNECTIONS), self.vppbs(api_client)) == before

        status, conn, _ = post(api_client, "switch_0_host0", "sld_0")
        assert status == 201, conn
        status, data, _ = api_client.post(CONNECTIONS, body)
        assert status == 400, data

    def test_access_state_optimized_201(self, api_client):
        """Optimized, what the Connection is once bound, is taken."""
        chunks = chunks_of(api_client, "sld_0")
        body = {"Links": {"InitiatorEndpoints": [{"@odata.id": self.EP + "switch_0_host0"}],
                          "TargetEndpoints": [{"@odata.id": self.EP + "sld_0"}]},
                "MemoryChunkInfo": [{"MemoryChunk": {"@odata.id": c},
                                     "AccessCapabilities": ["Read", "Write"],
                                     "AccessState": "Optimized"} for c in chunks]}
        status, conn, _ = api_client.post(CONNECTIONS, body)
        assert status == 201, conn
        assert {i["AccessState"] for i in conn["MemoryChunkInfo"]} == {"Optimized"}
        status, again, _ = api_client.post(CONNECTIONS, body)
        assert status == 200, again

    def test_two_initiators_400(self, api_client):
        status, _, _ = api_client.post(CONNECTIONS, {
            "Links": {
                "InitiatorEndpoints": [
                    {"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/switch_0_host0"},
                    {"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/switch_0_host1"}],
                "TargetEndpoints": [{"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/sld_0"}]}})
        assert status == 400

    EP = "/redfish/v1/Fabrics/CXL/Endpoints/"

    def vppbs(self, api_client):
        out = {}
        for vcs in (0, 1):
            status, coll = api_client.get(
                f"/redfish/v1/Fabrics/CXL/Switches/switch_0/VCSs/{vcs}/VPPBs")
            assert status == 200
            for m in coll["Members"]:
                out[m["@odata.id"]] = api_client.get(m["@odata.id"])[1]
        return out

    @pytest.mark.parametrize("initiator,target,chunks", [
        # I: a target URI that is no URI of the service, with a valid last segment
        ("switch_0_host0", "/bogus/sld_0", None),
        # J: a Chassis, not an Endpoint
        ("switch_0_host0", "/redfish/v1/Chassis/sld_1", None),
        # K: an initiator under no Endpoint URI
        ("/nothing/here/switch_0_host1", "mld_0_ld2", None),
        # L: a chunk of mld_0's LD 3 under sld_1's domain
        ("switch_0_host1", "mld_0_ld3",
         ["/redfish/v1/Chassis/sld_1/MemoryDomains/sld_1_domain0/MemoryChunks/mld_0_ld3_chunk"]),
        # the canonical URI with something after it
        ("switch_0_host0", "/redfish/v1/Fabrics/CXL/Endpoints/sld_0/", None),
        ("switch_0_host0", "/redfish/v1/Fabrics/CXL/Endpoints/sld_0/x", None),
        # a relative one
        ("switch_0_host0", "Endpoints/sld_0", None),
        # the Systems view of a host, not its Endpoint
        ("/redfish/v1/Systems/switch_0_host0", "sld_0", None),
        # a chunk: with a trailing "/", as a Chassis, and in the Systems view
        ("switch_0_host0", "sld_0",
         ["/redfish/v1/Chassis/sld_0/MemoryDomains/sld_0_domain0/MemoryChunks/sld_0_chunk0/"]),
        ("switch_0_host0", "sld_0", ["/redfish/v1/Chassis/sld_0"]),
        ("switch_0_host0", "sld_0",
         ["/redfish/v1/Systems/switch_0_host0/MemoryDomains/d/MemoryChunks/sld_0_chunk0"]),
    ], ids=["I-bogus-target", "J-chassis-target", "K-bogus-initiator",
            "L-chunk-under-another-chassis", "trailing-slash", "trailing-segment",
            "relative", "systems-initiator", "chunk-trailing-slash", "chunk-chassis",
            "chunk-systems-view"])
    def test_link_not_canonical_400(self, api_client, initiator, target, chunks):
        """Each link is the URI the service serves the resource at (review
        F04): "This property shall contain an array of links to resources
        of type `Endpoint`" (Connection_v1). One whose last segment names
        a resource, under another path, is a bad request, and nothing is
        bound. A chunk is named by its Chassis URI only, not by the
        Systems view of a host's MemoryDomain (cxl-fmd's choice)."""
        def uri(x):
            return x if x.startswith("/") or "/" in x else self.EP + x
        body = {"Links": {"InitiatorEndpoints": [{"@odata.id": uri(initiator)}],
                          "TargetEndpoints": [{"@odata.id": uri(target)}]}}
        if chunks is not None:
            body["MemoryChunkInfo"] = [{"MemoryChunk": {"@odata.id": c}} for c in chunks]
        before = (api_client.get(CONNECTIONS), self.vppbs(api_client))
        status, data, _ = api_client.post(CONNECTIONS, body)
        assert status == 400, data
        assert (api_client.get(CONNECTIONS), self.vppbs(api_client)) == before

    @pytest.mark.parametrize("groups", [
        {"TargetEndpointGroups": [{"@odata.id": "/redfish/v1/Fabrics/CXL/EndpointGroups/g"}]},
        {"InitiatorEndpointGroups": [{"@odata.id": "/redfish/v1/Fabrics/CXL/EndpointGroups/g"}]},
        {"TargetEndpointGroups": []},
    ], ids=["target-groups", "initiator-groups", "empty-groups"])
    def test_endpoint_groups_400(self, api_client, groups):
        """TargetEndpoints "shall not be present if `TargetEndpointGroups`
        is present", and InitiatorEndpoints likewise (Connection_v1);
        cxl-fmd serves no EndpointGroup, so a body with either is a bad
        request, and nothing is bound."""
        body = {"Links": {"InitiatorEndpoints": [{"@odata.id": self.EP + "switch_0_host0"}],
                          "TargetEndpoints": [{"@odata.id": self.EP + "sld_0"}]}}
        body["Links"].update(groups)
        before = (api_client.get(CONNECTIONS), self.vppbs(api_client))
        status, data, _ = api_client.post(CONNECTIONS, body)
        assert status == 400, data
        assert (api_client.get(CONNECTIONS), self.vppbs(api_client)) == before

    def test_canonical_links_201(self, api_client):
        """The same requests with the URIs the service serves are taken."""
        status, data, _ = post(api_client, "switch_0_host1", "mld_0_ld3",
                               chunks_of(api_client, "mld_0", 3))
        assert status == 201, data

    def test_patch_is_not_allowed(self, api_client):
        """Everything in a Connection is what the switch says (cxl-fmd's
        choice): 405, with Allow."""
        status, data, location = post(api_client, "switch_0_host0", "sld_0")
        assert status == 201
        response = requests.patch(api_client.base_url + location, json={"Name": "x"}, timeout=30)
        assert response.status_code == 405
        assert "GET" in response.headers["Allow"]


# =============================================================================
# Connection Error Handling
# =============================================================================

@pytest.mark.mock_topology("mock/switch-attached.json")
class TestConnectionErrors:
    """Tests for connection error handling."""

    def test_reject_missing_initiator_endpoint(self, api_client):
        """Test that missing InitiatorEndpoints is rejected."""
        status, _, _ = api_client.post(
            "/redfish/v1/Fabrics/CXL/Connections",
            {
                "Links": {
                    "TargetEndpoints": [
                        {"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/cxl_switch0_dev0"}
                    ]
                },
                "MemoryChunkInfo": [{
                    "MemoryChunk": {"@odata.id": "/fake/chunk"}
                }]
            }
        )
        assert status == 400

    def test_reject_missing_target_endpoint(self, api_client):
        """Test that missing TargetEndpoints is rejected."""
        status, _, _ = api_client.post(
            "/redfish/v1/Fabrics/CXL/Connections",
            {
                "Links": {
                    "InitiatorEndpoints": [
                        {"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/cxl_switch_0_host0"}
                    ]
                },
                "MemoryChunkInfo": [{
                    "MemoryChunk": {"@odata.id": "/fake/chunk"}
                }]
            }
        )
        assert status == 400

    def test_reject_invalid_host_endpoint(self, api_client):
        """Test that invalid host endpoint is rejected."""
        # Use existing chunk
        chunk_path = "/redfish/v1/Chassis/cxl_switch0_dev0/MemoryDomains/cxl_switch0_dev0_domain0/MemoryChunks/cxl_switch0_dev0_chunk0"

        status, _, _ = api_client.post(
            "/redfish/v1/Fabrics/CXL/Connections",
            {
                "Links": {
                    "InitiatorEndpoints": [
                        {"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/nonexistent_host"}
                    ],
                    "TargetEndpoints": [
                        {"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/cxl_switch0_dev0"}
                    ]
                },
                "MemoryChunkInfo": [{
                    "MemoryChunk": {"@odata.id": chunk_path}
                }]
            }
        )
        assert status in [400, 404]

    def test_reject_invalid_device_endpoint(self, api_client):
        """Test that invalid device endpoint is rejected."""
        status, _, _ = api_client.post(
            "/redfish/v1/Fabrics/CXL/Connections",
            {
                "Links": {
                    "InitiatorEndpoints": [
                        {"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/cxl_switch_0_host0"}
                    ],
                    "TargetEndpoints": [
                        {"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/nonexistent_device"}
                    ]
                },
                "MemoryChunkInfo": [{
                    "MemoryChunk": {"@odata.id": "/fake/chunk"}
                }]
            }
        )
        assert status in [400, 404]


# =============================================================================
# ForceUnbind and Origin (cxl-fmd's Oem)
# =============================================================================

def force_unbind_target(conn):
    return conn["Actions"]["Oem"]["#Cxl.ForceUnbind"]["target"]


@pytest.mark.mock_topology("mock/switch-attached.json")
class TestForceUnbind:
    """#Cxl.ForceUnbind unbinds the vPPB with Unbind Option 2h, Simulate
    Surprise Hot-Remove (CXL r4.0 Table 7-36), which the FM "can" use to
    force an unbind (Section 7.6.6.7); DELETE uses 1h, Simulate Managed
    Hot-Remove. Oem.Cxl.Origin says whether this run of cxl-fmd made the
    binding: advisory, and lost on restart."""

    def test_force_unbind_sends_option_2(self, api_client, cxl_fmd_daemon):
        cid = "cxl_switch_0_vcs0_vppb2_p2"
        status, conn = api_client.get(f"{CONNECTIONS}/{cid}")
        assert status == 200
        target = force_unbind_target(conn)
        assert target == f"{CONNECTIONS}/{cid}/Actions/Oem/Cxl.ForceUnbind"
        status, data, _ = api_client.post(target, {})
        assert status == 204
        assert api_client.get(f"{CONNECTIONS}/{cid}")[0] == 404
        status, vppb = api_client.get(
            "/redfish/v1/Fabrics/CXL/Switches/cxl_switch_0/VCSs/0/VPPBs/2")
        assert vppb["BindingStatus"] == "Unbound"
        assert "unbind vPPB 2 in VCS 0 (surprise hot-remove)" in cxl_fmd_daemon["output"]()
        # nothing left to force
        assert api_client.post(target, {})[0] == 404

    def test_delete_sends_option_1(self, api_client, cxl_fmd_daemon):
        assert api_client.delete(f"{CONNECTIONS}/cxl_switch_0_vcs0_vppb2_p2") == 204
        assert "unbind vPPB 2 in VCS 0 (managed hot-remove)" in cxl_fmd_daemon["output"]()

    def test_origin_discovered_then_service(self, api_client):
        """vPPB 3 was bound before cxl-fmd started: Discovered. Bound
        again by a POST: Service."""
        cid = "cxl_switch_0_vcs0_vppb3_p3"
        status, conn = api_client.get(f"{CONNECTIONS}/{cid}")
        assert conn["Oem"] == {"Cxl": {"@odata.type": "#Cxl.v1_0_0.Connection", "Origin": "Discovered"}}
        assert api_client.delete(f"{CONNECTIONS}/{cid}") == 204
        status, data, location = post(api_client, HOST0, "cxl_switch0_dev2")
        assert status == 201 and data["Id"] == cid
        assert data["Oem"] == {"Cxl": {"@odata.type": "#Cxl.v1_0_0.Connection", "Origin": "Service"}}
        assert api_client.get(f"{CONNECTIONS}/{cid}")[1]["Oem"]["Cxl"]["Origin"] == "Service"


# =============================================================================
# A Connection's entity tag, and If-Match on what unbinds it
# =============================================================================

def etag_of(api_client, cid):
    """The ETag header of a GET of Connection @cid, which the body's
    @odata.etag repeats."""
    r = requests.get(f"{api_client.base_url}{CONNECTIONS}/{cid}", timeout=30)
    assert r.status_code == 200, r.text
    tag = r.headers["ETag"]
    assert r.json()["@odata.etag"] == tag
    return tag


def is_412(response):
    assert response.status_code == 412, response.text
    info = response.json()["error"]["@Message.ExtendedInfo"]
    assert [m["MessageId"] for m in info] == ["Base.1.24.GeneralError"]


@pytest.mark.mock_topology("mock/switch-attached.json")
class TestConnectionETag:
    """A Connection's ID is computed from the binding, so a binding made
    again has the ID, and the URI, of the one before it. Its entity tag
    is the binding's own: If-Match with it keeps a DELETE or a
    #Cxl.ForceUnbind meant for an earlier binding from undoing this one
    (RFC 9110 Section 13.1.1)."""

    CID = "cxl_switch_0_vcs0_vppb3_p3"
    DEV = "cxl_switch0_dev2"

    def url(self, api_client, cid=None):
        return f"{api_client.base_url}{CONNECTIONS}/{cid or self.CID}"

    def rebind(self, api_client):
        """Unbind the Connection and bind it again: the same ID"""
        assert api_client.delete(f"{CONNECTIONS}/{self.CID}") == 204
        status, data, _ = post(api_client, HOST0, self.DEV)
        assert status == 201 and data["Id"] == self.CID, data
        return data

    def test_get_gives_a_strong_entity_tag(self, api_client):
        tag = etag_of(api_client, self.CID)
        assert re.fullmatch(r'"[0-9a-f]{16}"', tag), tag
        assert etag_of(api_client, self.CID) == tag
        # each Connection its own
        assert etag_of(api_client, "cxl_switch_0_vcs0_vppb2_p2") != tag

    def test_only_a_connection_has_one(self, api_client):
        for path in (CONNECTIONS, "/redfish/v1/Fabrics/CXL",
                     "/redfish/v1/Fabrics/CXL/Switches/cxl_switch_0/VCSs/0/VPPBs/3"):
            r = requests.get(api_client.base_url + path, timeout=30)
            assert r.status_code == 200
            assert "ETag" not in r.headers and "@odata.etag" not in r.json()

    def test_post_answers_with_it(self, api_client):
        assert api_client.delete(f"{CONNECTIONS}/{self.CID}") == 204
        body = {"ConnectionType": "Memory", "Links": {
            "InitiatorEndpoints": [{"@odata.id": f"/redfish/v1/Fabrics/CXL/Endpoints/{HOST0}"}],
            "TargetEndpoints": [{"@odata.id": f"/redfish/v1/Fabrics/CXL/Endpoints/{self.DEV}"}]}}
        made = requests.post(api_client.base_url + CONNECTIONS, json=body, timeout=30)
        assert made.status_code == 201, made.text
        assert made.headers["ETag"] == made.json()["@odata.etag"]
        assert etag_of(api_client, self.CID) == made.headers["ETag"]
        # the host has it: 200, and the tag it has
        again = requests.post(api_client.base_url + CONNECTIONS, json=body, timeout=30)
        assert again.status_code == 200
        assert again.headers["ETag"] == made.headers["ETag"]

    def test_a_binding_made_again_has_another(self, api_client):
        """Not told apart by anything else in the Connection: the same
        ID, host, target and Origin."""
        first = self.rebind(api_client)
        tag = etag_of(api_client, self.CID)
        second = self.rebind(api_client)
        assert etag_of(api_client, self.CID) != tag
        first.pop("@odata.etag"), second.pop("@odata.etag")
        assert first == second

    def test_delete_meant_for_an_earlier_binding_is_412(self, api_client):
        self.rebind(api_client)
        stale = etag_of(api_client, self.CID)
        self.rebind(api_client)
        is_412(requests.delete(self.url(api_client), headers={"If-Match": stale},
                               timeout=30))
        status, vppb = api_client.get(
            "/redfish/v1/Fabrics/CXL/Switches/cxl_switch_0/VCSs/0/VPPBs/3")
        assert vppb["BindingStatus"] != "Unbound"
        # with the tag of the binding there is, it is carried out
        tag = etag_of(api_client, self.CID)
        r = requests.delete(self.url(api_client), headers={"If-Match": tag}, timeout=30)
        assert r.status_code == 204, r.text
        assert api_client.get(f"{CONNECTIONS}/{self.CID}")[0] == 404

    def test_force_unbind_meant_for_an_earlier_binding_is_412(self, api_client):
        """An action of a Connection is evaluated against the Connection
        (cxl-fmd's choice): it is what the action undoes."""
        self.rebind(api_client)
        stale = etag_of(api_client, self.CID)
        self.rebind(api_client)
        target = self.url(api_client) + "/Actions/Oem/Cxl.ForceUnbind"
        is_412(requests.post(target, json={}, headers={"If-Match": stale}, timeout=30))
        assert api_client.get(f"{CONNECTIONS}/{self.CID}")[0] == 200
        tag = etag_of(api_client, self.CID)
        r = requests.post(target, json={}, headers={"If-Match": tag}, timeout=30)
        assert r.status_code == 204, r.text
        assert api_client.get(f"{CONNECTIONS}/{self.CID}")[0] == 404

    def test_if_match_star_on_the_action(self, api_client):
        """True while the Connection is there, as on the Connection"""
        target = self.url(api_client) + "/Actions/Oem/Cxl.ForceUnbind"
        r = requests.post(target, json={}, headers={"If-Match": "*"}, timeout=30)
        assert r.status_code == 204, r.text

    def test_lists_and_weak_tags(self, api_client):
        """If-Match: any of the list, compared strongly, so a weak tag
        matches nothing (RFC 9110 Sections 13.1.1 and 8.8.3.2); a value
        that is not a list of entity tags is false."""
        tag = etag_of(api_client, self.CID)
        for value in ("W/" + tag, tag.strip('"'), f'*, {tag}', f'{tag} "x"', '"x", "y"'):
            is_412(requests.delete(self.url(api_client), headers={"If-Match": value},
                                   timeout=30))
            assert api_client.get(f"{CONNECTIONS}/{self.CID}")[0] == 200
        r = requests.delete(self.url(api_client),
                            headers={"If-Match": f'"x" ,\t{tag}, W/"y"'}, timeout=30)
        assert r.status_code == 204, r.text

    def test_if_none_match(self, api_client):
        """False if one of the listed tags matches, compared weakly
        (Section 13.1.2): the request is not carried out."""
        tag = etag_of(api_client, self.CID)
        for value in (tag, "W/" + tag, f'"x", W/{tag}'):
            is_412(requests.delete(self.url(api_client),
                                   headers={"If-None-Match": value}, timeout=30))
        r = requests.delete(self.url(api_client),
                            headers={"If-Match": tag, "If-None-Match": '"x"'},
                            timeout=30)
        assert r.status_code == 204, r.text

    def test_another_connections_tag_does_not_match(self, api_client):
        other = etag_of(api_client, "cxl_switch_0_vcs0_vppb2_p2")
        is_412(requests.delete(self.url(api_client), headers={"If-Match": other},
                               timeout=30))

    def test_without_a_condition_nothing_changes(self, api_client):
        assert api_client.delete(f"{CONNECTIONS}/{self.CID}") == 204

    def test_a_write_elsewhere_leaves_the_tag(self, api_client):
        """A binding there was at the start has its tag from the start:
        another Connection of the switch undone, which has the switch
        read again, does not change it, and If-Match with it holds."""
        tag = etag_of(api_client, self.CID)
        assert api_client.delete(f"{CONNECTIONS}/cxl_switch_0_vcs0_vppb9_p9") == 404
        assert etag_of(api_client, self.CID) == tag
        assert api_client.delete(f"{CONNECTIONS}/cxl_switch_0_vcs0_vppb2_p2") == 204
        assert etag_of(api_client, self.CID) == tag
        r = requests.delete(self.url(api_client), headers={"If-Match": tag}, timeout=30)
        assert r.status_code == 204, r.text

    def test_if_none_match_on_the_action(self, api_client):
        """Against the Connection too: false while it is there, with *
        and with its tag."""
        target = self.url(api_client) + "/Actions/Oem/Cxl.ForceUnbind"
        tag = etag_of(api_client, self.CID)
        for value in ("*", tag, "W/" + tag):
            is_412(requests.post(target, json={}, headers={"If-None-Match": value},
                                 timeout=30))
        assert api_client.get(f"{CONNECTIONS}/{self.CID}")[0] == 200
        r = requests.post(target, json={}, headers={"If-None-Match": '"x"'}, timeout=30)
        assert r.status_code == 204, r.text

    def test_an_action_it_does_not_have_is_404(self, api_client):
        """Whatever the condition, as without one (RFC 9110 Section
        13.2.1): only the action it has is evaluated against it."""
        target = self.url(api_client) + "/Actions/Bogus"
        tag = etag_of(api_client, self.CID)
        for headers in ({}, {"If-Match": '"x"'}, {"If-Match": "*"}, {"If-Match": tag},
                        {"If-None-Match": "*"}, {"If-None-Match": tag}):
            r = requests.post(target, json={}, headers=headers, timeout=30)
            assert r.status_code == 404, (headers, r.text)

    def test_the_message_names_what_is_false(self, api_client):
        tag = etag_of(api_client, self.CID)

        def message(headers):
            r = requests.delete(self.url(api_client), headers=headers, timeout=30)
            is_412(r)
            return r.json()["error"]["message"]

        assert "none of its entity tags is the one" in message({"If-Match": '"x"'})
        for value in (f"*, {tag}", f"{tag}, junk", ","):
            assert "neither * nor a list of entity tags" in message({"If-Match": value})
        assert "one of its entity tags is the one" in message({"If-None-Match": tag})
        assert "has a current representation" in message({"If-None-Match": "*"})

    def test_a_list_on_two_field_lines(self, api_client):
        """One list (RFC 9110 Section 5.3): the tag on the second line
        matches, and * with a tag is no value If-Match has."""
        tag = etag_of(api_client, self.CID)
        host, port = api_client.base_url.split("//")[1].split(":")

        def delete(first, second):
            c = http.client.HTTPConnection(host, int(port), timeout=30)
            c.putrequest("DELETE", f"{CONNECTIONS}/{self.CID}")
            c.putheader("If-Match", first)
            c.putheader("If-Match", second)
            c.endheaders()
            status = c.getresponse().status
            c.close()
            return status

        assert delete("*", tag) == 412
        assert delete('"x"', '"y"') == 412
        assert delete('"x"', tag) == 204

    def test_get_is_not_conditional(self, api_client):
        """A GET with If-None-Match is answered as one without: the
        conditional GET is "If supported by the service" (DSP0266 1.25.0
        Section 7.2.1), and cxl-fmd does not (it is no 304)."""
        tag = etag_of(api_client, self.CID)
        for value in (tag, "*"):
            r = requests.get(self.url(api_client), headers={"If-None-Match": value},
                             timeout=30)
            assert r.status_code == 200 and r.headers["ETag"] == tag


@pytest.mark.mock_topology("mock/background-bind.json")
class TestConnectionETagBackground:

    def test_a_bind_in_the_background_has_a_tag_of_its_own(self, api_client):
        """The Connection is there while the switch binds (Starting): its
        tag is not the one it has once bound, as its Status is another."""
        status, data, location = post(api_client, "switch_0_host1", "mld_0_ld1",
                                      ["/redfish/v1/Chassis/mld_0/MemoryDomains/"
                                       "mld_0_domain0/MemoryChunks/mld_0_ld1_chunk"])
        assert status == 202, data
        members = api_client.get(CONNECTIONS)[1]["Members"]
        cid = [m["@odata.id"].rsplit("/", 1)[1] for m in members
               if "_ld1" in m["@odata.id"]][0]
        starting = etag_of(api_client, cid)
        for _ in range(100):
            if api_client.get(f"{CONNECTIONS}/{cid}")[1]["Status"]["State"] == "Enabled":
                break
            time.sleep(0.1)
        assert api_client.get(f"{CONNECTIONS}/{cid}")[1]["Status"]["State"] == "Enabled"
        assert etag_of(api_client, cid) != starting
        r = requests.delete(f"{api_client.base_url}{CONNECTIONS}/{cid}",
                            headers={"If-Match": starting}, timeout=30)
        is_412(r)


@pytest.mark.mock_topology("mock/unit/unit-direct-sld.json")
class TestForceUnbindDirect:

    def test_not_offered_on_a_direct_attached_connection(self, api_client):
        """A direct-attached Connection has no vPPB to unbind: no action,
        an Origin that is not a binding's, and the action URI is 400."""
        cid = "local_direct_sld_0"
        status, conn = api_client.get(f"{CONNECTIONS}/{cid}")
        assert status == 200
        assert "Actions" not in conn
        assert conn["Oem"] == {"Cxl": {"@odata.type": "#Cxl.v1_0_0.Connection", "Origin": "Inferred"}}
        status, data, _ = api_client.post(
            f"{CONNECTIONS}/{cid}/Actions/Oem/Cxl.ForceUnbind", {})
        assert status == 400
        assert api_client.get(f"{CONNECTIONS}/{cid}")[0] == 200

    def test_a_condition_does_not_change_the_400(self, api_client):
        """It has an entity tag, and no request to send it with: the
        action it does not offer is 400 whatever the condition (RFC 9110
        Section 13.2.1), and a DELETE 405."""
        uri = f"{api_client.base_url}{CONNECTIONS}/local_direct_sld_0"
        tag = etag_of(api_client, "local_direct_sld_0")
        for headers in ({"If-Match": '"x"'}, {"If-Match": tag}, {"If-None-Match": "*"}):
            r = requests.post(uri + "/Actions/Oem/Cxl.ForceUnbind", json={},
                              headers=headers, timeout=30)
            assert r.status_code == 400, (headers, r.text)
            assert requests.delete(uri, headers=headers, timeout=30).status_code == 405


# =============================================================================
# Direct-Attached Connection Tests
# =============================================================================

@pytest.mark.mock_topology("mock/mld-device.json")
class TestDirectAttachedConnections:
    """mld-device.json has two direct-attached hosts and devices on no
    switch. A device on no switch has one link, and nothing says which of
    the two hosts it is to: neither has a Connection to it (cxl-fmd's
    choice), and one cannot be made, there being no vPPB to bind."""

    def test_no_connection_without_a_known_host(self, api_client):
        status, data = api_client.get(CONNECTIONS)
        assert status == 200 and data["Members"] == []

    def test_direct_attached_connection_400(self, api_client):
        chunk_path = "/redfish/v1/Chassis/cxl_mld_0/MemoryDomains/cxl_mld_0_domain0/MemoryChunks/cxl_mld_0_ld0_chunk"
        status, data, _ = post(api_client, "host0", "cxl_mld_0", [chunk_path])
        assert status == 400


# =============================================================================
# What a host's MemoryDomain and a direct-attached Connection prove
# =============================================================================

HOST_STATE = {"Cxl": {"@odata.type": "#Cxl.v1_0_0.MemoryDomain",
                      "HostState": "NotObserved"}}


@pytest.mark.mock_topology("mock/single-sld.json")
class TestInferredDirect:
    """Review F04 claim 4 and F13: a device on no switch port is given to
    the only direct-attached host, 'local' on hardware, with no evidence of
    a CXL.mem link: it answered on a management interface, which says
    nothing of the root port it is linked to. Its Connection is Origin
    Inferred, with Health Warning, and still Enabled, so that the host has
    its MemoryDomain. A host's MemoryDomain is what the fabric makes
    reachable, not what the host has mapped, which the FM does not see:
    Oem.Cxl.HostState NotObserved. These are cxl-fmd's Oem."""

    CID = "local_direct_cxl_mem0"

    def test_direct_connection_is_inferred(self, api_client):
        status, data = api_client.get(CONNECTIONS)
        assert data["Members"] == [{"@odata.id": f"{CONNECTIONS}/{self.CID}"}]
        status, conn = api_client.get(f"{CONNECTIONS}/{self.CID}")
        assert status == 200
        assert conn["Status"] == {"State": "Enabled", "Health": "Warning"}
        assert conn["Oem"] == {"Cxl": {"@odata.type": "#Cxl.v1_0_0.Connection", "Origin": "Inferred"}}
        # the POST of the pair answers the same
        status, again, _ = post(api_client, "local", "cxl_mem0")
        assert status == 200 and again["Oem"] == conn["Oem"]
        assert again["Status"] == conn["Status"]

    def test_direct_post_volume_info_or_access_state_400(self, api_client):
        """Review F04.6c and F04.6d: the POST of a direct-attached pair
        with VolumeInfo, or with an AccessState other than Optimized, is
        400, not the 200 of the pair's Connection."""
        ep = "/redfish/v1/Fabrics/CXL/Endpoints/"
        links = {"InitiatorEndpoints": [{"@odata.id": ep + "local"}],
                 "TargetEndpoints": [{"@odata.id": ep + "cxl_mem0"}]}
        chunk = chunks_of(api_client, "cxl_mem0")[0]
        status, data, _ = api_client.post(CONNECTIONS, {"Links": links, "VolumeInfo": []})
        assert status == 400, data
        info = [{"MemoryChunk": {"@odata.id": chunk}, "AccessState": "Standby"}]
        status, data, _ = api_client.post(CONNECTIONS, {"Links": links,
                                                        "MemoryChunkInfo": info})
        assert status == 400, data
        info[0]["AccessState"] = "Optimized"
        status, data, _ = api_client.post(CONNECTIONS, {"Links": links,
                                                        "MemoryChunkInfo": info})
        assert status == 200, data

    def test_host_domain_is_not_observed(self, api_client):
        status, data = api_client.get("/redfish/v1/Systems/local/MemoryDomains")
        assert data["Members"] == [
            {"@odata.id": f"/redfish/v1/Systems/local/MemoryDomains/{self.CID}"}]
        status, domain = api_client.get(
            f"/redfish/v1/Systems/local/MemoryDomains/{self.CID}")
        assert status == 200
        assert domain["Oem"] == HOST_STATE


def mixed_direct_topology(project_root):
    """fm-boots-first.json, with a direct-attached host 'dhost' and an SLD
    on no switch port, 'sld_direct' (review F04, mixed-dhost.json)."""
    with open(project_root / "mock" / "fm-boots-first.json") as f:
        topology = json.load(f)
    topology["id"] = "mixed_dhost"
    topology["hosts"] = [{"id": "dhost", "direct_attached": True}]
    topology["devices"].append({
        "id": "sld_direct", "vendor_id": "0x8086", "device_id": "0x0d93",
        "serial_number": "0x534c443030309999", "component_type": 3, "ld_count": 1,
        "identify_memory_device": {"fw_revision": "1.0.0", "total_capacity_mb": 16384,
                                   "volatile_capacity_mb": 16384,
                                   "persistent_capacity_mb": 0},
        "health_info": {"health_status": 0, "media_status": 0}})
    return topology


def test_mixed_direct_and_switch(daemon, project_root):
    """On a fabric with a switch and a direct-attached host: the direct
    Connection is Inferred, with a Warning; a binding cxl-fmd makes is
    Origin Service, OK; and both hosts' MemoryDomains are NotObserved."""
    base = daemon(mixed_direct_topology(project_root))

    def get(uri):
        response = requests.get(base + uri, timeout=30)
        assert response.status_code == 200, uri
        return response.json()

    cid = "dhost_direct_sld_direct"
    conn = get(f"{CONNECTIONS}/{cid}")
    assert conn["Status"] == {"State": "Enabled", "Health": "Warning"}
    assert conn["Oem"] == {"Cxl": {"@odata.type": "#Cxl.v1_0_0.Connection", "Origin": "Inferred"}}
    assert get(f"/redfish/v1/Systems/dhost/MemoryDomains/{cid}")["Oem"] == HOST_STATE

    ep = "/redfish/v1/Fabrics/CXL/Endpoints/"
    response = requests.post(base + CONNECTIONS, json={"Links": {
        "InitiatorEndpoints": [{"@odata.id": ep + "switch_0_host0"}],
        "TargetEndpoints": [{"@odata.id": ep + "sld_0"}]}}, timeout=30)
    assert response.status_code == 201, response.text
    bound = response.json()
    assert bound["Status"] == {"State": "Enabled", "Health": "OK"}
    assert bound["Oem"] == {"Cxl": {"@odata.type": "#Cxl.v1_0_0.Connection", "Origin": "Service"}}
    domain = get(f"/redfish/v1/Systems/switch_0_host0/MemoryDomains/{bound['Id']}")
    assert domain["Oem"] == HOST_STATE


@pytest.mark.mock_topology("mock/unit/unit-direct-mhsld.json")
def test_head_connection_is_configured(api_client):
    """The host of a head of a Multi-Headed device is the one the topology
    names (attached_host, a mock topology's only): Origin Configured, OK."""
    status, conn = api_client.get(f"{CONNECTIONS}/host0_direct_mhsld_0_h0")
    assert status == 200
    assert conn["Status"] == {"State": "Enabled", "Health": "OK"}
    assert conn["Oem"] == {"Cxl": {"@odata.type": "#Cxl.v1_0_0.Connection", "Origin": "Configured"}}

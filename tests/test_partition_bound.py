# SPDX-License-Identifier: LGPL-2.1
"""
PATCH of a Memory resource, which sends Set Partition Info (4101h), while
a binding exposes the device or LD.

A chunk POST or DELETE that changes a partition or an LD's allocation is
409 while a vPPB is bound to the device or LD (cxl-fmd's choice: the
specification does not say whether Set Partition Info may be used on what
is bound). The PATCH sent the same command with no such check: it staged a
partition for the next reset of memory a host has: "Using this command to
change the size of the persistent capacity shall result in the loss of
data stored" (CXL r4.0 Section 8.2.10.9.2.2). It is refused as the chunk
requests are, before anything is sent.
"""

import copy
import json
from pathlib import Path

import requests

from test_health import daemon  # noqa: F401  (the fixture)

ROOT = Path(__file__).resolve().parent.parent
BOOTS_FIRST = json.loads((ROOT / "mock" / "fm-boots-first.json").read_text())
SWITCH_MLD = json.loads((ROOT / "mock" / "unit" / "unit-switch-mld.json").read_text())
CONNECTIONS = "/redfish/v1/Fabrics/CXL/Connections"
SLD_MEMORY = "/redfish/v1/Chassis/sld_0/Memory/sld_0"
STAGE = {"CXL": {"StagedVolatileSizeMiB": 1024}}
# Set Partition Info is not sent to a mock's devices unless allowed
FLAG = "--allow-mctp-restricted"


def partitionable_sld():
    """fm-boots-first.json with all of sld_0's capacity partitionable, and
    volatile now"""
    topology = copy.deepcopy(BOOTS_FIRST)
    dev = topology["devices"][0]
    assert dev["id"] == "sld_0"
    dev["identify_memory_device"].update({"volatile_capacity_mb": 0,
                                          "persistent_capacity_mb": 0,
                                          "partition_align_mb": 256})
    dev["partition_info"] = {"active_volatile_mb": 16384, "active_persistent_mb": 0,
                             "next_volatile_mb": 0, "next_persistent_mb": 0}
    return topology


def bind_sld(base):
    response = requests.post(base + CONNECTIONS, json={
        "ConnectionType": "Memory",
        "Links": {
            "InitiatorEndpoints": [{"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/switch_0_host0"}],
            "TargetEndpoints": [{"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/sld_0"}]}},
        timeout=30)
    assert response.status_code == 201, response.text
    return response.headers["Location"]


def patch(base, uri, body=None):
    return requests.patch(base + uri, json=body or STAGE, timeout=30)


def staged(base, uri):
    response = requests.get(base + uri, timeout=30)
    assert response.status_code == 200, uri
    return response.json().get("CXL", {}).get("StagedVolatileSizeMiB")


def refused_as_bound(response):
    assert response.status_code == 409, response.text
    error = response.json()["error"]
    assert "A binding exposes the logical device" in error["message"]
    assert "nothing was sent" in error["message"]
    assert error["@Message.ExtendedInfo"][0]["MessageId"].endswith("ResourceInUse")


def test_unbound_sld_is_partitioned(daemon):
    base = daemon(partitionable_sld(), FLAG)
    assert patch(base, SLD_MEMORY).status_code == 200
    assert staged(base, SLD_MEMORY) == 1024


def test_bound_sld_is_refused(daemon):
    """and nothing is staged; once the Connection is deleted, it goes"""
    base = daemon(partitionable_sld(), FLAG)
    before = staged(base, SLD_MEMORY)
    connection = bind_sld(base)
    refused_as_bound(patch(base, SLD_MEMORY))
    refused_as_bound(patch(base, SLD_MEMORY,
                           {"CXL": {"StagedNonVolatileSizeMiB": 1024}}))
    assert staged(base, SLD_MEMORY) == before
    assert requests.delete(base + connection, timeout=30).status_code == 204
    assert patch(base, SLD_MEMORY).status_code == 200
    assert staged(base, SLD_MEMORY) == 1024


def test_what_is_refused_first(daemon):
    """A body that is not valid, or a capacity the device cannot be
    partitioned to, is 400 and a Memory that is not there 404, bound or
    not: the binding is looked at when there is something to send."""
    base = daemon(partitionable_sld(), FLAG)
    bind_sld(base)
    assert patch(base, SLD_MEMORY, {"CXL": {"StagedVolatileSizeMiB": 100}}).status_code == 400
    assert patch(base, SLD_MEMORY, {"CXL": {}}).status_code == 400
    # more than the device has, and not on its Partition Alignment
    assert patch(base, SLD_MEMORY, {"CXL": {"StagedVolatileSizeMiB": 16640}}).status_code == 400
    assert patch(base, SLD_MEMORY, {"CXL": {"StagedNonVolatileSizeMiB": 16640}}).status_code == 400
    assert patch(base, "/redfish/v1/Chassis/sld_0/Memory/none").status_code == 404


def test_bound_sld_without_the_flag(daemon):
    """Set Partition Info that may not be sent is said first, as before"""
    base = daemon(partitionable_sld())
    bind_sld(base)
    response = patch(base, SLD_MEMORY)
    assert response.status_code == 409
    assert "Table 8-308" in response.json()["error"]["message"]


def test_bound_sld_with_no_partitionable_capacity(daemon):
    """sld_0 of fm-boots-first.json has no Partition Alignment: nothing
    would be sent, and the answer is the 400 it was, bound or not"""
    base = daemon(BOOTS_FIRST, FLAG)
    unbound = patch(base, SLD_MEMORY)
    assert unbound.status_code == 400
    bind_sld(base)
    bound = patch(base, SLD_MEMORY)
    assert bound.status_code == 400
    assert bound.json()["error"]["message"] == unbound.json()["error"]["message"]


def test_bound_ld_is_refused_and_another_is_not(daemon):
    """unit-switch-mld.json: LD 0 and LD 1 of mld_0 are bound. Each is
    refused while its own binding stands, whatever the other LD's is."""
    topology = copy.deepcopy(SWITCH_MLD)
    for ld in topology["devices"][0]["logical_devices"]:
        ld["partition_align_mb"] = 256
    base = daemon(topology, FLAG)
    memory = "/redfish/v1/Chassis/mld_0/Memory/mld_0_ld%d"
    members = requests.get(base + CONNECTIONS, timeout=30).json()["Members"]
    ld0 = [m["@odata.id"] for m in members if m["@odata.id"].endswith("_ld0")]
    assert len(ld0) == 1, members
    refused_as_bound(patch(base, memory % 0))
    refused_as_bound(patch(base, memory % 1))
    assert requests.delete(base + ld0[0], timeout=30).status_code == 204
    assert patch(base, memory % 0).status_code == 200
    assert staged(base, memory % 0) == 1024
    refused_as_bound(patch(base, memory % 1))


def test_sld_bound_since_the_switch_was_last_read(daemon):
    """Another Fabric Manager has bound a vPPB to sld_0's port since
    cxl-fmd read the switch ("on_read"): no Connection is there yet. The
    PATCH reads the switch again, and is refused on what it reads."""
    topology = partitionable_sld()
    topology["external"] = [{"switch": "switch_0", "vcs": 1, "vppb": 2,
                             "action": "bind", "port": 2, "on_read": True}]
    base = daemon(topology, FLAG)
    assert requests.get(base + CONNECTIONS, timeout=30).json()["Members"] == []
    before = staged(base, SLD_MEMORY)
    refused_as_bound(patch(base, SLD_MEMORY))
    assert staged(base, SLD_MEMORY) == before
    members = requests.get(base + CONNECTIONS, timeout=30).json()["Members"]
    assert [m["@odata.id"] for m in members] == [CONNECTIONS + "/switch_0_vcs1_vppb2_p2"]


def test_sld_whose_vppb_is_busy(daemon):
    """A vPPB that is Busy names no port: it may be binding sld_0. It has
    no Connection."""
    topology = partitionable_sld()
    topology["switches"][0]["vcs"][1]["vppbs"][3]["binding_status"] = "busy"
    base = daemon(topology, FLAG)
    assert requests.get(base + CONNECTIONS, timeout=30).json()["Members"] == []
    refused_as_bound(patch(base, SLD_MEMORY))


def test_bound_sld_with_an_alignment_and_nothing_partitionable(daemon):
    """A Partition Alignment and no partitionable capacity: the one size
    Set Partition Info would be sent for, the Volatile Only capacity, is
    refused while bound as any other; a size it cannot have is 400."""
    topology = copy.deepcopy(BOOTS_FIRST)
    topology["devices"][0]["identify_memory_device"]["partition_align_mb"] = 256
    base = daemon(topology, FLAG)
    whole = {"CXL": {"StagedVolatileSizeMiB": 16384}}
    assert patch(base, SLD_MEMORY, whole).status_code == 200
    bind_sld(base)
    refused_as_bound(patch(base, SLD_MEMORY, whole))
    refused_as_bound(patch(base, SLD_MEMORY, {"CXL": {"StagedNonVolatileSizeMiB": 0}}))
    assert patch(base, SLD_MEMORY).status_code == 400

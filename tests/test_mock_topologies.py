# SPDX-License-Identifier: LGPL-2.1
"""
Mock topologies are valid CXL fabrics, and invalid ones are refused.

`cxl-fmd --mock FILE --check` loads a topology, checks it against the rules
of the CXL specification (src/validate.c) and exits: 0 if it could be a real
fabric, non-zero with the broken rule on stderr if not.

Two things are tested here:

 - Every topology shipped in mock/ passes. A test that runs on a topology
   that could not exist tests nothing.
 - Each rule the checker enforces rejects a topology that breaks it. Each
   case below takes a valid topology, breaks exactly one rule, and expects
   the refusal to name it. Without these, a checker that accepted
   everything would pass.
"""

import copy
import json
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parent.parent
TOPOLOGIES = sorted(ROOT.glob("mock/*.json")) + sorted(ROOT.glob("mock/unit/*.json"))


def check(executable, path):
    proc = subprocess.run([str(executable), "--mock", str(path), "--check"],
                          capture_output=True, text=True, timeout=30)
    return proc.returncode, proc.stdout + proc.stderr


@pytest.mark.parametrize("path", TOPOLOGIES, ids=lambda p: p.name)
def test_shipped_topology_is_valid(cxl_fmd_executable, path):
    rc, output = check(cxl_fmd_executable, path)
    assert rc == 0, output


def test_there_are_topologies():
    assert len(TOPOLOGIES) >= 20


# ---------------------------------------------------------------------------
# One broken rule each
# ---------------------------------------------------------------------------

def vppb(vppb_id, status, port=None, ld=None):
    out = {"vppb_id": vppb_id, "binding_status": status}
    if port is not None:
        out["bound_port_id"] = port
    if ld is not None:
        out["bound_ld_id"] = ld
    return out


def port(t, number):
    return next(p for p in t["switches"][0]["ports"] if p["port_number"] == number)


def device(t, dev_id):
    return next(d for d in t["devices"] if d["id"] == dev_id)


# multi-host-vcs.json: VCS 0 has port 2 (dev0), port 3 (dev1) and LDs 0-1 of
# the MLD on port 5; VCS 1 has port 4 (dev2) and LDs 2-3; its vPPB 4 is unbound.
def set_spare_vppb(t, binding):
    t["switches"][0]["vcs"][1]["vppbs"][4] = binding


def port_bound_twice(t):
    set_spare_vppb(t, vppb(4, "bound_physical_port", port=2))


def ld_bound_twice(t):
    set_spare_vppb(t, vppb(4, "bound_ld", port=5, ld=0))


def mld_port_bound_whole(t):
    set_spare_vppb(t, vppb(4, "bound_physical_port", port=5))


def ld_of_a_port_without_mld(t):
    t["switches"][0]["vcs"][0]["vppbs"][1] = vppb(1, "bound_ld", port=2, ld=0)


def bound_to_a_missing_port(t):
    set_spare_vppb(t, vppb(4, "bound_physical_port", port=99))


def bound_to_a_missing_ld(t):
    set_spare_vppb(t, vppb(4, "bound_ld", port=5, ld=9))


def bound_to_another_vcs_usp(t):
    set_spare_vppb(t, vppb(4, "bound_physical_port", port=0))


def port_bound_twice_in_one_vcs(t):
    set_spare_vppb(t, vppb(4, "bound_physical_port", port=4))


# vPPB 0 is "the USP vPPB" (Section 7.1.4): VCS 1's vPPB 0 and vPPB 1 swapped
def usp_vppb_bound_to_a_dsp(t):
    vppbs = t["switches"][0]["vcs"][1]["vppbs"]
    vppbs[0] = vppb(0, "bound_physical_port", port=4)
    vppbs[1] = vppb(1, "bound_physical_port", port=1)


def usp_is_not_upstream(t):
    t["switches"][0]["vcs"][1]["upstream_port_id"] = 2


def two_vcs_one_usp(t):
    t["switches"][0]["vcs"][1]["upstream_port_id"] = 0


def duplicate_vppb_id(t):
    t["switches"][0]["vcs"][1]["vppbs"][4]["vppb_id"] = 3


def port_type_is_not_the_device(t):
    port(t, 2)["conn_dev_type"] = "mld"


def duplicate_serial(t):
    device(t, "dev1")["serial_number"] = device(t, "dev0")["serial_number"]


def serial_too_long(t):
    device(t, "dev0")["serial_number"] = "0x4445563030303030ff"


def vendor_is_not_a_number(t):
    device(t, "dev0")["vendor_id"] = "Intel"


def device_on_a_missing_switch(t):
    device(t, "dev0")["parent_switch"] = "no_such_switch"


def duplicate_device_id(t):
    device(t, "dev1")["id"] = "dev0"


def misspelt_binding_status(t):
    # used to load as unbound
    t["switches"][0]["vcs"][0]["vppbs"][1]["binding_status"] = "bound_port"


def unknown_port_device_type(t):
    port(t, 2)["conn_dev_type"] = "ssd"


def misspelt_port_type(t):
    # used to load as a downstream port
    port(t, 5)["type"] = "fabrik"


# single-sld.json
def capacity_not_256mb(t):
    ident = t["devices"][0]["identify_memory_device"]
    ident["total_capacity_mb"] = 1000
    ident["persistent_capacity_mb"] = 1000


def capacity_parts_exceed_total(t):
    ident = t["devices"][0]["identify_memory_device"]
    ident["volatile_capacity_mb"] = ident["total_capacity_mb"]


# mld-device.json
def mld_with_17_lds(t):
    dev = t["devices"][0]
    dev["ld_count"] = 17
    dev["logical_devices"] = [{"ld_id": i, "memory_size_mb": 1024} for i in range(17)]


def mld_ld_not_a_granule(t):
    # granularity 4 x 256 MB = 1 GB
    t["devices"][0]["logical_devices"][0]["memory_size_mb"] = 32768 + 256


def mld_bad_granularity(t):
    t["devices"][0]["memory_granularity"] = 3


def mld_duplicate_ld_id(t):
    t["devices"][0]["logical_devices"][1]["ld_id"] = 0


# mhd-device.json
def mhd(t):
    return device(t, "cxl_mhd_partial")


def head_without_lds(t):
    mhd(t)["heads"][1]["lds"] = []


def mhd_with_one_head(t):
    dev = mhd(t)
    dev["num_heads"] = 1
    del dev["heads"][1]


def head_presents_wrongly(t):
    # one LD mapped: the head presents an SLD
    mhd(t)["heads"][0]["presentation"] = "MLD"


# unit/unit-switch-mhsld.json: an MH-SLD with head 0 on port 2 and head 1 on
# port 3 of a switch. A head is a port of the device.
def whole_mhd_on_one_port(t):
    dev = t["devices"][0]
    dev["parent_switch"], dev["parent_port"] = "switch_0", 2
    for head in dev["heads"]:
        del head["parent_switch"], head["parent_port"]


def two_heads_on_one_port(t):
    t["devices"][0]["heads"][1]["parent_port"] = 2


def head_on_a_missing_port(t):
    t["devices"][0]["heads"][1]["parent_port"] = 9


def mld_head_on_a_switch(t):
    dev = t["devices"][0]
    dev["heads"][0]["presentation"] = "MLD"
    dev["heads"][0]["lds"] = [0, 1]
    dev["heads"][1]["lds"] = []


def head_port_is_not_an_sld_port(t):
    port(t, 3)["conn_dev_type"] = "mld"


# hot-removal.json
def unplug_twice(t):
    t["unplug"] = ["sld_0", "sld_0"]


def unplug_a_switch(t):
    t["unplug"] = ["switch_0"]


def unplug_nothing_there(t):
    t["unplug"] = ["sld_9"]


# event-logs.json
def records(t, dev):
    return device(t, dev)["event_records"]


def event_in_no_log(t):
    records(t, "dev0")[0]["log"] = "debug"


def event_of_no_kind(t):
    records(t, "dev0")[0]["kind"] = "thermal"


def event_ld_on_an_sld(t):
    records(t, "dev0")[0]["ld_id"] = 0


def event_for_a_missing_ld(t):
    records(t, "mld0")[0]["ld_id"] = 9


def event_data_too_long(t):
    records(t, "dev0")[0]["data"] = "00" * 0x51


# dcd-device.json
def dcd(t):
    return t["devices"][0]["dcd"]


def extent_outside_its_region(t):
    dcd(t)["extents"][0]["start_mb"] = 1024


def extent_not_block_aligned(t):
    dcd(t)["regions"][0]["block_size_mb"] = 1024
    dcd(t)["extents"][0]["len_mb"] = 4096 + 256


def region_base_not_256mb(t):
    dcd(t)["extents"] = []      # so that the base is all that is wrong
    dcd(t)["regions"][0]["base_mb"] = 16384 + 100


def extents_overlap(t):
    extents = dcd(t)["extents"]
    extents.append(dict(extents[0], start_mb=extents[0]["start_mb"] + 256))


# A region with no length is unavailable (Table 8-347): nothing can be in it
def extent_in_a_region_with_no_length(t):
    dcd(t)["regions"].append({"region_id": 2, "base_mb": 65536,
                              "region_len_mb": 0, "block_size_mb": 0})
    dcd(t)["extents"].append({"start_mb": 65536, "len_mb": 256})


def region_without_a_length(t):
    del dcd(t)["regions"][1]["region_len_mb"]


# switch-dcd.json: region 0 of the MLD is Sharable, region 1 is not
def shared_extent_in_a_region_that_is_not_sharable(t):
    extent = t["devices"][0]["dcd"]["extents"][1]      # in region 1, host 1's
    extent["hosts"] = [0, 1]


# dcd-shared-perhost.json: region 0 of host 0 at 8192 MB, host 1 at 16384 MB,
# host 2 at 0 MB; tag ...c1 at offset 0 of it on hosts 0 and 1
def perhost(t):
    return t["devices"][0]["dcd"]


def per_host_of_no_host(t):
    perhost(t)["extents"][0]["per_host"][1]["host_id"] = 7


def per_host_with_hosts(t):
    perhost(t)["extents"][0]["hosts"] = [0]


def host_base_of_no_host(t):
    perhost(t)["regions"][2]["host_base_mb"] = {"5": 36864}


def per_host_outside_its_hosts_region(t):
    # 8192 MB is in host 0's region 0, and in none of host 1's
    perhost(t)["extents"][0]["per_host"][1]["start_mb"] = 8192


# Host 2's untagged extent moved to offset 0 of region 0, where tag ...c1 is
def capacity_of_two_hosts_with_different_tags(t):
    perhost(t)["extents"][2]["per_host"][0]["start_mb"] = 0


# What the FM reference keeps moved onto tag ...c1's capacity
def fm_held_capacity_on_a_hosts(t):
    perhost(t)["extents"][3]["start_mb"] = 8192


def extent_twice_on_a_host(t):
    perhost(t)["extents"][1]["per_host"][1]["start_mb"] = 16384


def tags_entry_pending_on_no_host(t):
    perhost(t)["tags"][0]["pending_hosts"] = [3]


# The rules of the Shared Extent Sequence, Table 8-230
def seq_in_a_region_that_is_not_sharable(t):
    dcd(t)["extents"][0]["shared_seq"] = 1


def seq_twice_on_a_host(t):
    # host 0 has tag ...c1 a second time, at offset 3072 MB: sequence 0 again
    perhost(t)["extents"].append({
        "len_mb": 256, "tag": "6f1a2c3e-0000-4000-8000-0000000000c1", "shared_seq": 0,
        "per_host": [{"host_id": 0, "start_mb": 8192 + 3072}]})


def seq_past_the_extents(t):
    perhost(t)["extents"][0]["shared_seq"] = 1


# switch-dcd.json: host 1's tag of region 1 (not Sharable) given to host 0
# too, at another offset, so that only the validator sees it
def unsharable_tag_on_two_hosts(t):
    extent = t["devices"][0]["dcd"]["extents"][1]
    del extent["hosts"]
    extent["per_host"] = [{"host_id": 1, "start_mb": 24576},
                          {"host_id": 0, "start_mb": 24576 + 1024}]


def host_base_not_256mb(t):
    perhost(t)["regions"][2]["host_base_mb"] = {"2": 32768 + 100}


BROKEN = [
    # (base topology, what to break, part of the message that names the rule)
    ("multi-host-vcs.json", port_bound_twice, "is bound to vPPB"),
    ("multi-host-vcs.json", port_bound_twice_in_one_vcs,
     "port 4 is bound to vPPB 1 of VCS 1 and to vPPB 4 of VCS 1"),
    ("multi-host-vcs.json", usp_vppb_bound_to_a_dsp,
     "vPPB 0 of VCS 1, the USP vPPB, is bound to port 4, not to its USP 1"),
    ("multi-host-vcs.json", ld_bound_twice, "(same LD) is bound to vPPB"),
    ("multi-host-vcs.json", mld_port_bound_whole, "it is bound by LD"),
    ("multi-host-vcs.json", ld_of_a_port_without_mld, "which has no MLD"),
    ("multi-host-vcs.json", bound_to_a_missing_port, "which the switch does not have"),
    ("multi-host-vcs.json", bound_to_a_missing_ld, "which has no such LD"),
    ("multi-host-vcs.json", bound_to_another_vcs_usp, "the upstream port of another VCS"),
    ("multi-host-vcs.json", usp_is_not_upstream, "is not an upstream port"),
    ("multi-host-vcs.json", two_vcs_one_usp, "have the same upstream port"),
    ("multi-host-vcs.json", duplicate_vppb_id, "has two vPPBs with ID"),
    ("multi-host-vcs.json", port_type_is_not_the_device, "and Connected Device Type"),
    ("multi-host-vcs.json", duplicate_serial, "have the same serial number"),
    ("multi-host-vcs.json", serial_too_long, "is not a number that fits"),
    ("multi-host-vcs.json", vendor_is_not_a_number, "is not a number that fits"),
    ("multi-host-vcs.json", device_on_a_missing_switch, "which the topology does not have"),
    ("multi-host-vcs.json", duplicate_device_id, "two components with ID"),
    ("multi-host-vcs.json", misspelt_binding_status, "is not unbound, busy"),
    ("multi-host-vcs.json", unknown_port_device_type, "is not none, pcie"),
    ("multi-host-vcs.json", misspelt_port_type,
     "port 5: type \"fabrik\" is not upstream, downstream or fabric"),
    ("single-sld.json", capacity_not_256mb, "is not a multiple of 256 MB"),
    ("single-sld.json", capacity_parts_exceed_total, "is more than the total capacity"),
    ("mld-device.json", mld_with_17_lds, "more than 16 LDs in an MLD"),
    ("mld-device.json", mld_ld_not_a_granule, "is not a multiple of the memory granularity"),
    ("mld-device.json", mld_bad_granularity, "is not 256 MB, 512 MB or 1 GB"),
    ("mld-device.json", mld_duplicate_ld_id, "two LDs with LD-ID"),
    ("mhd-device.json", head_without_lds, "a head has 1 to 16"),
    ("mhd-device.json", mhd_with_one_head, "has more than one"),
    ("mhd-device.json", head_presents_wrongly, "does not present as an SLD"),
    ("unit/unit-switch-mhsld.json", whole_mhd_on_one_port, "is not on one switch port"),
    ("unit/unit-switch-mhsld.json", two_heads_on_one_port, "which already has a device"),
    ("unit/unit-switch-mhsld.json", head_on_a_missing_port, "which the topology does not have"),
    ("unit/unit-switch-mhsld.json", mld_head_on_a_switch, "presents an MLD on a switch port"),
    ("unit/unit-switch-mhsld.json", head_port_is_not_an_sld_port, "which presents an SLD"),
    ("hot-removal.json", unplug_twice, "sld_0 is pulled out twice"),
    ("hot-removal.json", unplug_a_switch, "switch_0 is not an SLD or an MLD"),
    ("hot-removal.json", unplug_nothing_there, "sld_9 is not an SLD or an MLD"),
    ("event-logs.json", event_in_no_log, "log is not informational"),
    ("event-logs.json", event_of_no_kind, "no known kind"),
    ("event-logs.json", event_ld_on_an_sld, "ld_id is for an MLD"),
    ("event-logs.json", event_for_a_missing_ld, "no LD 9"),
    ("event-logs.json", event_data_too_long, "data is not up to"),
    ("dcd-device.json", extent_outside_its_region, "is outside region base"),
    ("dcd-device.json", extent_not_block_aligned, "is not aligned to the block size"),
    ("dcd-device.json", region_base_not_256mb, "is not aligned to 256 MB"),
    ("dcd-device.json", extents_overlap, "overlap"),
    ("dcd-device.json", extent_in_a_region_with_no_length,
     "is empty or is outside region base"),
    ("dcd-device.json", region_without_a_length, "no region_len_mb"),
    ("switch-dcd.json", shared_extent_in_a_region_that_is_not_sharable,
     "is not Sharable"),
    ("dcd-shared-perhost.json", per_host_of_no_host, "host_id is not one of the 3 hosts"),
    ("dcd-shared-perhost.json", per_host_with_hosts, "is given with hosts or host_id"),
    ("dcd-shared-perhost.json", host_base_of_no_host, "\"5\" is not a host of the region"),
    ("dcd-shared-perhost.json", per_host_outside_its_hosts_region,
     "every region of host 1"),
    ("dcd-shared-perhost.json", capacity_of_two_hosts_with_different_tags,
     "they have different tags, or none"),
    ("dcd-shared-perhost.json", fm_held_capacity_on_a_hosts,
     "they have different tags, or none"),
    ("dcd-shared-perhost.json", extent_twice_on_a_host, "already has an extent at 16384 MB"),
    ("dcd-shared-perhost.json", tags_entry_pending_on_no_host,
     "pending host 3 is not one of the 3 hosts"),
    ("dcd-device.json", seq_in_a_region_that_is_not_sharable,
     "has Shared Extent Sequence 1 in region 0, which is not Sharable"),
    ("dcd-shared-perhost.json", seq_twice_on_a_host,
     "which is not one of 0 to 1 once each for its 2 extents of the tag"),
    ("dcd-shared-perhost.json", seq_past_the_extents,
     "which is not one of 0 to 0 once each for its 1 extents of the tag"),
    ("switch-dcd.json", unsharable_tag_on_two_hosts, "and region 1 is not Sharable"),
    ("dcd-shared-perhost.json", host_base_not_256mb,
     "host 2 region 2 base 0x806400000 is not aligned to 256 MB"),
]


@pytest.mark.parametrize("base,breakage,message", BROKEN,
                         ids=[b[1].__name__ for b in BROKEN])
def test_broken_topology_is_refused(cxl_fmd_executable, tmp_path, base, breakage, message):
    topology = json.loads((ROOT / "mock" / base).read_text())
    broken = copy.deepcopy(topology)
    breakage(broken)
    assert broken != topology, "the case changes nothing"

    path = tmp_path / "broken.json"
    path.write_text(json.dumps(broken))

    rc, output = check(cxl_fmd_executable, path)
    assert rc != 0, f"accepted a topology with {breakage.__name__}\n{output}"
    assert message in output, output


# ---------------------------------------------------------------------------
# Valid fabrics the checker once refused
# ---------------------------------------------------------------------------

# multi-host-vcs.json: a third VCS, disabled. Its USP ID is "Valid only when
# the VCS is enabled" (Table 7-34), so a stale one names VCS 0's USP.
def disabled_vcs_with_a_stale_usp(t):
    t["switches"][0]["vcs"].append(
        {"vcs_id": 2, "state": 0, "upstream_port_id": 0, "vppbs": []})


# A device, or a head, on a port whose link is down: after a surprise Link
# Down "the presence pin ... will remain asserted" (Section 7.6.6.8), and
# Table 7-21 does not tie Connected Device Type to the link.
def device_on_a_port_that_is_down(t):
    port(t, 2)["link_status"] = "down"


# unit/unit-switch-mhsld.json
def head_on_a_port_that_is_down(t):
    port(t, 3)["link_status"] = "down"


# dcd-device.json: Region Length "Report 0 if the region is unavailable for
# Dynamic Capacity", and Region Block Size too (Table 8-347)
def region_with_no_length(t):
    t["devices"][0]["dcd"]["regions"].append(
        {"region_id": 2, "base_mb": 65536, "region_len_mb": 0, "block_size_mb": 0})


# dcd-shared-perhost.json: host 2's extent at host 0's DPA of tag ...c1 is
# other capacity, with a tag of its own: the DPAs of two hosts are not one
# space (Section 9.13.3)
def same_dpa_two_hosts_different_tags(t):
    perhost(t)["extents"][2]["tag"] = "6f1a2c3e-0000-4000-8000-0000000000d0"


# multi-host-vcs.json: a Fabric Port, Current Port Configuration State 5h,
# with a PBR component on it, Connected Device Type 06h (Table 7-21)
def fabric_port(t):
    t["switches"][0]["ports"].append(
        {"port_number": 6, "type": "fabric", "link_status": "up",
         "conn_dev_type": "pbr"})


# A VCS whose USP ID is that port: "the current VCS's fabric physical Port ID
# of a Downstream ES VCS" (Table 7-34). A downstream port there is refused,
# so this passes only if the port is loaded as a Fabric Port.
def vcs_on_a_fabric_port(t):
    t["switches"][0]["ports"].append(
        {"port_number": 6, "type": "fabric", "link_status": "up"})
    t["switches"][0]["vcs"].append(
        {"vcs_id": 2, "upstream_port_id": 6, "vppbs": []})


ACCEPTED = [
    # (base topology, what to change)
    ("multi-host-vcs.json", disabled_vcs_with_a_stale_usp),
    ("multi-host-vcs.json", fabric_port),
    ("multi-host-vcs.json", vcs_on_a_fabric_port),
    ("multi-host-vcs.json", device_on_a_port_that_is_down),
    ("unit/unit-switch-mhsld.json", head_on_a_port_that_is_down),
    ("dcd-device.json", region_with_no_length),
    ("dcd-shared-perhost.json", same_dpa_two_hosts_different_tags),
]


@pytest.mark.parametrize("base,change", ACCEPTED,
                         ids=[a[1].__name__ for a in ACCEPTED])
def test_valid_topology_is_accepted(cxl_fmd_executable, tmp_path, base, change):
    topology = json.loads((ROOT / "mock" / base).read_text())
    changed = copy.deepcopy(topology)
    change(changed)
    assert changed != topology, "the case changes nothing"

    path = tmp_path / "changed.json"
    path.write_text(json.dumps(changed))

    rc, output = check(cxl_fmd_executable, path)
    assert rc == 0, f"refused a topology with {change.__name__}\n{output}"


def test_broken_topology_does_not_serve(cxl_fmd_executable, tmp_path):
    """Without --check, a topology that is not valid is still refused: the
    daemon exits instead of serving it."""
    broken = json.loads((ROOT / "mock" / "multi-host-vcs.json").read_text())
    port_bound_twice(broken)
    path = tmp_path / "broken.json"
    path.write_text(json.dumps(broken))

    proc = subprocess.run([str(cxl_fmd_executable), "--mock", str(path),
                           "--port", "65010"],
                          capture_output=True, text=True, timeout=30)
    assert proc.returncode != 0
    assert "is not a valid CXL topology" in proc.stdout + proc.stderr


# ---------------------------------------------------------------------------
# Doubtful, and still valid: a warning, and the topology loads
# ---------------------------------------------------------------------------

# "Within sharable regions ... this field is required" (Table 8-230)
def sharable_extent_without_a_tag(t):
    perhost(t)["extents"].append({"len_mb": 256, "per_host": [
        {"host_id": 0, "start_mb": 32768}]})


# the same Tag and sequence, of another length on host 1
def shared_sequence_of_two_lengths(t):
    perhost(t)["extents"][1]["per_host"][1]["len_mb"] = 256


# multi-host-vcs.json: VCS 1 disabled, its bindings kept: no Connection
def bound_vppb_of_a_disabled_vcs(t):
    t["switches"][0]["vcs"][1]["state"] = 0


# A vPPB bound to an LD of a head that presents an MLD is warned of too, but
# the mock loader does not load such a head on a switch port: discovery-tests
# test_validate_bindings checks it.


# unit/unit-direct-mhsld.json: a head on no host and no switch port
def head_on_no_port_and_no_host(t):
    t["devices"][0]["heads"][1].pop("attached_host")


DOUBTFUL = [
    ("multi-host-vcs.json", bound_vppb_of_a_disabled_vcs,
     "vPPB 1 of VCS 1 is bound, and the VCS is not enabled: it gives no Connection"),
    ("unit/unit-direct-mhsld.json", head_on_no_port_and_no_host,
     "mhsld_0: head 1 is on no switch port and no host cxl-fmd knows"),
    ("dcd-shared-perhost.json", sharable_extent_without_a_tag,
     "in Sharable region 2 has no tag"),
    ("dcd-shared-perhost.json", shared_sequence_of_two_lengths,
     "and Shared Extent Sequence 0, and lengths 0x20000000 and 0x10000000"),
]


@pytest.mark.parametrize("base,change,message", DOUBTFUL,
                         ids=[d[1].__name__ for d in DOUBTFUL])
def test_doubtful_topology_is_accepted(cxl_fmd_executable, tmp_path, base, change, message):
    topology = json.loads((ROOT / "mock" / base).read_text())
    changed = copy.deepcopy(topology)
    change(changed)
    assert changed != topology, "the case changes nothing"

    path = tmp_path / "changed.json"
    path.write_text(json.dumps(changed))

    rc, output = check(cxl_fmd_executable, path)
    assert rc == 0, f"refused a topology with {change.__name__}\n{output}"
    assert "doubtful topology: " in output and message in output, output


# ---------------------------------------------------------------------------
# Normalised on load: a warning, and the value the specification gives
# ---------------------------------------------------------------------------

def test_bound_ld_id_of_a_whole_port_is_ffh(cxl_fmd_executable, tmp_path):
    """Bound LD ID is "Valid only when vPPB[Start vPPB] Binding Status is
    03h; otherwise, the value is FFh" (Table 7-34). A bound_ld_id on a vPPB
    that is not bound_ld is warned of and loaded as 255, so the topology
    is still valid."""
    t = json.loads((ROOT / "mock" / "multi-host-vcs.json").read_text())
    entry = next(v for v in t["switches"][0]["vcs"][0]["vppbs"]
                 if v["binding_status"] == "bound_physical_port" and v["vppb_id"])
    entry["bound_ld_id"] = 3
    path = tmp_path / "changed.json"
    path.write_text(json.dumps(t))

    rc, output = check(cxl_fmd_executable, path)
    assert rc == 0, output
    assert (f"vPPB {entry['vppb_id']} is bound_physical_port with bound_ld_id 3"
            in output), output

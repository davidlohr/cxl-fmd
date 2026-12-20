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


# Device Temperature is a 16-bit 2's complement value (CXL r4.0 Table 8-315)
def temperature_past_16_bits(t):
    t["devices"][0]["health_info"]["temperature"] = 40000


def temperature_below_16_bits(t):
    t["devices"][0]["health_info"]["temperature"] = -32769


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


# pbr-foreign.json: pbr_sw0 is this FM's, with the PID 010h; pbr_sw1, behind
# its Fabric Port 4, is another FM's, with the PID 011h. pbr-unmanaged.json:
# one switch with no primary FM.
def pbr(t, n=0):
    return t["switches"][n]["pbr"]


def foreign_switch_with_ports(t):
    t["switches"][1]["ports"] = [{"port_number": 0, "type": "upstream"}]


def foreign_switch_with_a_vcs(t):
    t["switches"][1]["vcs"] = [{"vcs_id": 0, "state": 0, "vppbs": []}]


def foreign_switch_with_a_device(t):
    device(t, "pbr_sw0_dev0")["parent_switch"] = "pbr_sw1"


def unowned_switch_with_ports(t):
    t["switches"][0]["ports"] = [{"port_number": 4, "type": "fabric"}]


def unowned_switch_with_a_port_count(t):
    t["switches"][0]["physical_ports"] = 4


def own_switch_without_an_fm(t):
    del t["fm"]


def no_drts(t):
    pbr(t)["drts"] = 0


def counts_of_a_foreign_switch(t):
    pbr(t, 1)["drts"] = 1


def routing_modes_of_a_foreign_switch(t):
    pbr(t, 1)["routing_modes"] = ["random"]


def routing_mode_of_no_kind(t):
    pbr(t)["routing_modes"] = ["random", "fastest"]


def gae_map_of_65_bits(t):
    pbr(t)["gae_support_map"] = "0x10000000000000000"


def owner_misspelt(t):
    pbr(t)["owner"] = "mine"


def pbr_is_not_an_object(t):
    t["switches"][0]["pbr"] = True


def switch_pid_fffh(t):
    pbr(t)["pid"] = "0xfff"


def switch_pid_of_13_bits(t):
    pbr(t)["pid"] = 4096


def fm_pid_fffh(t):
    t["fm"]["pid"] = "0xfff"


def fm_without_a_pid(t):
    del t["fm"]["pid"]


def fm_without_a_uuid(t):
    del t["fm"]["uuid"]


def fm_uuid_malformed(t):
    t["fm"]["uuid"] = "6c1f0a4e-93d2-4b7a-8e15-2f6d0c9b7a3"


def fm_uuid_nil(t):
    t["fm"]["uuid"] = "00000000-0000-0000-0000-000000000000"


def fm_is_not_an_object(t):
    t["fm"] = [t["fm"], dict(t["fm"], pid=2)]


def fm_on_a_missing_switch(t):
    t["fm"]["switch"] = "pbr_sw9"


def fm_on_a_switch_that_is_not_pbr(t):
    t["fm"]["switch"] = "hbr_sw"
    t["switches"].append({"id": "hbr_sw", "serial_number": "0x4842525357303030"})


def fm_on_no_switch(t):
    del t["fm"]["switch"]


def fm_pid_is_the_switch_pid(t):
    t["fm"]["pid"] = "0x010"


def foreign_fm_pid_is_the_switch_pid(t):
    pbr(t, 1)["primary_fm"]["pid"] = "0x011"


def foreign_switch_without_its_fm(t):
    del pbr(t, 1)["primary_fm"]


def foreign_fm_has_this_fm_uuid(t):
    pbr(t, 1)["primary_fm"]["uuid"] = t["fm"]["uuid"].upper()


def foreign_fm_without_a_pid(t):
    del pbr(t, 1)["primary_fm"]["pid"]


def primary_fm_of_an_own_switch(t):
    pbr(t)["primary_fm"] = {"pid": 2, "uuid": "d2a8c5f0-1b3e-4c6d-9f47-5e8a0b1c2d3e"}


def primary_fm_of_an_unowned_switch(t):
    pbr(t)["primary_fm"] = {"pid": 2, "uuid": "d2a8c5f0-1b3e-4c6d-9f47-5e8a0b1c2d3e"}


def own_switch_without_a_pid(t):
    del pbr(t)["pid"]


def foreign_switch_without_a_pid(t):
    del pbr(t, 1)["pid"]


def reached_through_a_missing_switch(t):
    pbr(t, 1)["reached_through"]["switch"] = "pbr_sw9"


def reached_through_a_missing_port(t):
    pbr(t, 1)["reached_through"]["port"] = 5


def reached_through_a_downstream_port(t):
    pbr(t, 1)["reached_through"]["port"] = 8


def reached_through_without_a_port(t):
    del pbr(t, 1)["reached_through"]["port"]


def reached_through_itself(t):
    pbr(t, 1)["reached_through"]["switch"] = "pbr_sw1"


# a third switch, behind pbr_sw1, which this FM cannot read
def reached_through_a_foreign_switch(t):
    t["switches"].append(
        {"id": "pbr_sw2", "serial_number": "0x5042525357303032",
         "pbr": {"owner": "none",
                 "reached_through": {"switch": "pbr_sw1", "port": 4}}})


# a second switch of this FM's on an endpoint of its own, and pbr_sw1 behind
# it: not a switch the FM of "fm" reaches from the switch it is on
def own_switch(pid, **more):
    return {"id": "pbr_sw2", "serial_number": "0x5042525357303032",
            "pbr": dict({"owner": "self", "pid": pid}, **more),
            "ports": [{"port_number": 4, "type": "fabric", "link_status": "up",
                       "conn_dev_type": "pbr"}]}


def reached_from_another_switch_than_the_fm_is_on(t):
    t["switches"].append(own_switch("0x012"))
    pbr(t, 1)["reached_through"]["switch"] = "pbr_sw2"


def fm_switch_reached_through_another(t):
    t["switches"].append(own_switch("0x012"))
    pbr(t)["reached_through"] = {"switch": "pbr_sw2", "port": 4}


# two switches of this FM's, each behind the other
def reached_through_each_other(t):
    t["switches"].append(own_switch(
        "0x012", reached_through={"switch": "pbr_sw3", "port": 4}))
    t["switches"].append(dict(own_switch(
        "0x013", reached_through={"switch": "pbr_sw2", "port": 4}),
        id="pbr_sw3", serial_number="0x5042525357303033"))


# pbr-fabric.json: three switches of this FM's in a line. pbr_sw0 has the
# USP 0 (Host Edge PID 100h), the Fabric Ports 4 and 5 (PID 020h, shared) and
# the DSP 8 (PID 030h); pbr_sw1 the Fabric Ports 4 and 5 (040h) and 6 (041h);
# pbr_sw2 the Fabric Port 4 (060h) and the DSPs 2 (050h) and 3 (no PID).
# Links: sw0:4 to sw1:4, sw0:5 to sw1:5, sw1:6 to sw2:4. vPPB 2 of VCS 0 of
# pbr_sw0 is bound to the PID 060h.
def fab_port(t, sw, number):
    return next(p for p in t["switches"][sw]["ports"]
                if p["port_number"] == number)


def fabric_port_of(t, sw, number, **more):
    t["switches"][sw]["ports"].append(dict(
        {"port_number": number, "type": "fabric", "link_status": "up",
         "conn_dev_type": "pbr"}, **more))


def end(sw, number):
    return {"switch": f"pbr_sw{sw}", "port": number}


def link_end_is_a_downstream_port(t):
    t["links"][2]["b"]["port"] = 2


def port_in_two_links(t):
    fabric_port_of(t, 1, 7)
    t["links"].append({"a": end(0, 4), "b": end(1, 7)})


def link_inside_one_switch(t):
    fabric_port_of(t, 1, 7)
    fabric_port_of(t, 1, 9)
    t["links"].append({"a": end(1, 7), "b": end(1, 9)})


def link_to_a_missing_switch(t):
    t["links"][0]["b"]["switch"] = "pbr_sw9"


def link_to_a_switch_that_is_not_pbr(t):
    t["switches"].append({"id": "hbr_sw", "serial_number": "0x4842525357",
                          "ports": [{"port_number": 4, "type": "downstream"}]})
    t["links"][0]["b"] = {"switch": "hbr_sw", "port": 4}


def link_to_a_missing_port(t):
    t["links"][0]["b"]["port"] = 9


def link_without_an_end(t):
    del t["links"][0]["b"]


def link_end_without_a_port(t):
    del t["links"][0]["a"]["port"]


def link_is_not_an_object(t):
    t["links"][0] = ["pbr_sw0", 4, "pbr_sw1", 4]


def links_is_not_an_array(t):
    t["links"] = {"a": end(0, 4), "b": end(1, 4)}


# the Link Partner ID of a switch with no serial number names no switch
def link_to_a_switch_with_no_serial(t):
    del t["switches"][1]["serial_number"]


def link_end_pid_of_a_port_that_is_read(t):
    t["links"][0]["a"]["pid"] = "0x021"


def link_end_pid_fffh(t):
    t["links"] = [{"a": end(0, 4), "b": {"switch": "pbr_sw1", "port": 2,
                                         "pid": "0xfff"}}]


# pbr-foreign.json: a second switch that is not this FM's, and a link between
# the two: no port this FM reads has received anything on it
def link_between_two_switches_that_are_not_read(t):
    t["switches"].append(
        {"id": "pbr_sw2", "serial_number": "0x5042525357303032",
         "pbr": {"owner": "none"}})
    t["links"] = [{"a": {"switch": "pbr_sw1", "port": 1},
                   "b": {"switch": "pbr_sw2", "port": 1}}]


def port_pid_fffh(t):
    fab_port(t, 0, 4)["pids"] = ["0xfff"]


def port_pid_of_13_bits(t):
    fab_port(t, 0, 8)["pids"] = [0x1000]


def port_pids_is_not_an_array(t):
    fab_port(t, 0, 4)["pids"] = "0x020"


# Instance ID is one byte (Table 7-122)
def port_with_257_pids(t):
    fab_port(t, 0, 0)["pids"] = [0x200 + i for i in range(257)]


# multi-host-vcs.json: a switch that is not a PBR switch
def pids_of_a_port_of_a_switch_that_is_not_pbr(t):
    port(t, 2)["pids"] = ["0x030"]


def fabric_pid_of_two_switches(t):
    fab_port(t, 1, 4)["pids"] = ["0x020"]
    fab_port(t, 1, 5)["pids"] = ["0x020"]


def fabric_pid_twice_on_a_port(t):
    fab_port(t, 2, 4)["pids"] = ["0x060", "0x060"]


def two_equal_host_edge_pids(t):
    fab_port(t, 0, 0)["pids"] = ["0x100", "0x101", "0x100"]


# a second USP, with the PID of the first
def host_edge_pid_of_two_ports(t):
    t["switches"][0]["ports"].append(
        {"port_number": 1, "type": "upstream", "link_status": "up",
         "pids": ["0x100"]})


def downstream_edge_pid_of_two_ports(t):
    fab_port(t, 2, 2)["pids"] = ["0x030"]


def downstream_edge_pid_is_a_host_edge_pid(t):
    fab_port(t, 0, 8)["pids"] = ["0x100"]


def downstream_edge_pid_is_a_fabric_pid(t):
    fab_port(t, 0, 8)["pids"] = ["0x020"]


def port_pid_is_a_switch_pid(t):
    fab_port(t, 0, 8)["pids"] = ["0x011"]


def port_pid_is_the_fm_pid(t):
    fab_port(t, 2, 2)["pids"] = ["0x001"]


def two_switches_with_one_pid(t):
    pbr(t, 1)["pid"] = "0x010"


# pbr-unmanaged.json: no switch names the FM of the file, which has a PID
# all the same
def switch_pid_is_the_pid_of_the_fm(t):
    pbr(t)["pid"] = "0x010"
    t["fm"] = {"uuid": "6c1f0a4e-93d2-4b7a-8e15-2f6d0c9b7a31", "pid": "0x010",
               "switch": "pbr_sw0"}


# pbr-foreign.json
def switch_pid_is_the_pid_of_another_fm(t):
    pbr(t)["pid"] = "0x002"


def two_fms_with_one_pid(t):
    pbr(t, 1)["primary_fm"]["pid"] = "0x001"


def vppb_with_a_pid(t):
    t["switches"][0]["vcs"][0]["vppbs"][1]["pid"] = "0x070"


def vdsp(t):
    return t["switches"][0]["vcs"][0]["vppbs"][2]


def bound_to_a_pid_nothing_has(t):
    vdsp(t)["bound_pbr_id"] = "0x061"


def bound_to_a_fabric_pid_of_its_own_switch(t):
    vdsp(t)["bound_pbr_id"] = "0x020"


def bound_to_a_downstream_edge_pid(t):
    vdsp(t)["bound_pbr_id"] = "0x050"


def bound_to_the_pid_of_a_switch(t):
    vdsp(t)["bound_pbr_id"] = "0x012"


def bound_to_no_pid(t):
    del vdsp(t)["bound_pbr_id"]


def bound_to_pid_fffh(t):
    vdsp(t)["bound_pbr_id"] = "0xfff"


# vPPB 0 of pbr_sw2's VCS 0, a Downstream ES VCS: its vUSP. "A binding command
# is sent to the Downstream ES, assigning the PID of the Host edge port to a
# Downstream ES VCS" (Section 7.7.12.3), which Get VCS Info may report as the
# Bound PID of its vUSP (Table 7-34): a Host Edge PID, not a Fabric Port's
def vusp(t):
    return t["switches"][2]["vcs"][0]["vppbs"][0]


def vusp_bound_to_a_fabric_pid(t):
    vusp(t).update(binding_status="bound_pbr", bound_pbr_id="0x020")


def vusp_bound_to_a_downstream_edge_pid(t):
    vusp(t).update(binding_status="bound_pbr", bound_pbr_id="0x030")


# vPPB 0 of pbr_sw0's VCS 0, a Host ES VCS, is its USP vPPB (Section 7.1.4):
# bound to the PID of a Fabric Port of another switch, as a vDSP is. Only a
# vDSP of a Host ES and the vUSP of a Downstream ES VCS are bound to a PID
# (Section 7.7.12.3)
def usp_vppb_of_a_host_es_vcs_bound_to_a_pid(t):
    t["switches"][0]["vcs"][0]["vppbs"][0] = {
        "vppb_id": 0, "binding_status": "bound_pbr", "bound_pbr_id": "0x060"}


# pbr_sw2's VCS 0 disabled, its vUSP still bound to a PID. The USP ID is
# "Valid only when the VCS is enabled" (Table 7-34), so whether it is a
# Downstream ES VCS is not known; its Binding Status is still read. vPPB 0 is
# its USP vPPB whatever its state (Section 7.1.4), never a vDSP, and the only
# binding that gives a USP vPPB a PID is that of a Downstream ES VCS, to "the
# PID of the Host edge port" (Section 7.7.12.3)
def disabled_vcs(t):
    vcs = t["switches"][2]["vcs"][0]
    vcs["state"] = 0
    vcs.pop("pid_binding", None)
    return vcs


def usp_vppb_of_a_disabled_vcs_bound_to_a_fabric_pid(t):
    disabled_vcs(t)
    vusp(t).update(binding_status="bound_pbr", bound_pbr_id="0x020")


# pbr_sw2's VCS 0 on a USP ID that names no port of the switch: whether it is
# a Downstream ES VCS is not known, so its vPPB 0 is not said to be the USP
# vPPB of a VCS that is not one (the USP ID is refused for itself)
def usp_vppb_of_a_vcs_on_no_port_bound_to_a_pid(t):
    vcs = t["switches"][2]["vcs"][0]
    vcs["upstream_port_id"] = 9
    vcs.pop("pid_binding", None)
    vusp(t).update(binding_status="bound_pbr", bound_pbr_id="0x100")


def host_on_a_downstream_es_vcs(t):
    t.setdefault("hosts", []).append({"id": "far_host", "switch": "pbr_sw2",
                                      "vcs_id": 0, "usp_port_id": 4})


def ds_es_vcs(t):
    return t["switches"][2]["vcs"][0]


def pid_binding_of_a_host_es_vcs(t):
    t["switches"][0]["vcs"][0]["pid_binding"] = {"pid": "0x060"}


def pid_binding_to_a_downstream_edge_pid(t):
    ds_es_vcs(t)["pid_binding"]["pid"] = "0x030"


def pid_binding_to_a_pid_nothing_has(t):
    ds_es_vcs(t)["pid_binding"]["pid"] = "0x101"


def pid_binding_to_pid_fffh(t):
    ds_es_vcs(t)["pid_binding"]["pid"] = "0xfff"


def pid_binding_latency_entry_of_17_bits(t):
    ds_es_vcs(t)["pid_binding"]["latency"]["entry"] = 0x10000


def pid_binding_is_not_an_object(t):
    ds_es_vcs(t)["pid_binding"] = "0x100"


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
    ("single-sld.json", temperature_past_16_bits,
     "temperature: 40000 is not from -32768 to 32767"),
    ("single-sld.json", temperature_below_16_bits,
     "temperature: -32769 is not from -32768 to 32767"),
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
    ("pbr-foreign.json", foreign_switch_with_ports,
     "pbr_sw1 has 1 port(s) and 0 VCS(s), and this FM is not its primary FM"),
    ("pbr-foreign.json", foreign_switch_with_a_vcs,
     "pbr_sw1 has 0 port(s) and 1 VCS(s), and this FM is not its primary FM"),
    ("pbr-foreign.json", foreign_switch_with_a_device,
     "pbr_sw1 has 1 port(s) and 0 VCS(s), and this FM is not its primary FM"),
    ("pbr-unmanaged.json", unowned_switch_with_ports,
     "pbr_sw0 has 1 port(s) and 0 VCS(s), and this FM is not its primary FM"),
    ("pbr-unmanaged.json", unowned_switch_with_a_port_count,
     "pbr_sw0: physical_ports is of a switch this FM is the primary FM of"),
    ("pbr-foreign.json", own_switch_without_an_fm,
     "pbr_sw0: owner is self, and the topology has no fm"),
    ("pbr-foreign.json", no_drts,
     "pbr_sw0 has 0 DRTs: \"This value shall be greater than 0\""),
    ("pbr-foreign.json", counts_of_a_foreign_switch,
     "pbr_sw1: drts is of a switch this FM is the primary FM of"),
    ("pbr-foreign.json", routing_modes_of_a_foreign_switch,
     "pbr_sw1: routing_modes is of a switch this FM is the primary FM of"),
    ("pbr-foreign.json", routing_mode_of_no_kind,
     "pbr_sw0: routing mode \"fastest\" is not random"),
    ("pbr-foreign.json", gae_map_of_65_bits, "is not a number that fits"),
    ("pbr-foreign.json", owner_misspelt,
     "pbr_sw0: owner \"mine\" is not self, other or none"),
    ("pbr-foreign.json", pbr_is_not_an_object, "pbr_sw0: pbr is not an object"),
    ("pbr-foreign.json", switch_pid_fffh,
     "pbr_sw0: pid 0xfff is not a PID, 000h to FFEh"),
    ("pbr-foreign.json", switch_pid_of_13_bits,
     "pbr_sw0: pid 0x1000 is not a PID, 000h to FFEh"),
    ("pbr-foreign.json", fm_pid_fffh, "fm: pid 0xfff is not a PID, 000h to FFEh"),
    ("pbr-foreign.json", fm_without_a_pid, "fm: no pid"),
    ("pbr-foreign.json", fm_without_a_uuid, "fm: no uuid"),
    ("pbr-foreign.json", fm_uuid_malformed, "fm: uuid \"6c1f0a4e-93d2-4b7a-8e15-"
     "2f6d0c9b7a3\" is not a UUID"),
    ("pbr-foreign.json", fm_uuid_nil, "is not a UUID"),
    ("pbr-foreign.json", fm_is_not_an_object, "fm is not an object"),
    ("pbr-foreign.json", fm_on_a_missing_switch,
     "fm: switch pbr_sw9 is not a PBR switch of the topology"),
    ("pbr-foreign.json", fm_on_a_switch_that_is_not_pbr,
     "fm: switch hbr_sw is not a PBR switch of the topology"),
    ("pbr-foreign.json", fm_on_no_switch,
     "pbr_sw1 is reached through pbr_sw0, and fm names no switch"),
    ("pbr-foreign.json", fm_pid_is_the_switch_pid,
     "pbr_sw0 has the PID 010h, which is the PID of its primary FM"),
    ("pbr-foreign.json", foreign_fm_pid_is_the_switch_pid,
     "pbr_sw1 has the PID 011h, which is the PID of its primary FM"),
    ("pbr-foreign.json", foreign_switch_without_its_fm,
     "pbr_sw1: owner is other, and it has no primary_fm"),
    ("pbr-foreign.json", foreign_fm_has_this_fm_uuid,
     "pbr_sw1: owner is other, and primary_fm has the UUID of fm"),
    ("pbr-foreign.json", foreign_fm_without_a_pid, "pbr_sw1 primary_fm: no pid"),
    ("pbr-foreign.json", primary_fm_of_an_own_switch,
     "pbr_sw0: primary_fm is of a switch whose owner is other"),
    ("pbr-unmanaged.json", primary_fm_of_an_unowned_switch,
     "pbr_sw0: primary_fm is of a switch whose owner is other"),
    ("pbr-foreign.json", own_switch_without_a_pid,
     "pbr_sw0 has a primary FM and no PID"),
    ("pbr-foreign.json", foreign_switch_without_a_pid,
     "pbr_sw1 has a primary FM and no PID"),
    ("pbr-foreign.json", reached_through_a_missing_switch,
     "pbr_sw1 is reached through switch pbr_sw9, which the topology does not have"),
    ("pbr-foreign.json", reached_through_a_missing_port,
     "pbr_sw1 is reached through port 5 of pbr_sw0, which is not a Fabric Port of it"),
    ("pbr-foreign.json", reached_through_a_downstream_port,
     "pbr_sw1 is reached through port 8 of pbr_sw0, which is not a Fabric Port of it"),
    ("pbr-foreign.json", reached_through_without_a_port,
     "pbr_sw1: reached_through names no switch or no port"),
    ("pbr-foreign.json", reached_through_itself,
     "pbr_sw1 is reached through pbr_sw1, and this FM is not its primary FM"),
    ("pbr-foreign.json", reached_through_a_foreign_switch,
     "pbr_sw2 is reached through pbr_sw1, and this FM is not its primary FM"),
    ("pbr-foreign.json", reached_from_another_switch_than_the_fm_is_on,
     "pbr_sw1 is reached from pbr_sw2, not from pbr_sw0, the switch the FM is on"),
    ("pbr-foreign.json", fm_switch_reached_through_another,
     "pbr_sw0 is reached from pbr_sw2, not from pbr_sw0, the switch the FM is on"),
    ("pbr-foreign.json", reached_through_each_other,
     "pbr_sw2 is reached through itself"),
    ("pbr-fabric.json", link_end_is_a_downstream_port,
     "link 2: port 2 of pbr_sw2 is not a Fabric Port"),
    ("pbr-fabric.json", port_in_two_links,
     "link 3: port 4 of pbr_sw0 is an end of link 0 as well"),
    ("pbr-fabric.json", link_inside_one_switch,
     "link 3: both ends are ports of pbr_sw1"),
    ("pbr-fabric.json", link_to_a_missing_switch,
     "link 0: switch pbr_sw9 is not a PBR switch of the topology"),
    ("pbr-fabric.json", link_to_a_switch_that_is_not_pbr,
     "link 0: switch hbr_sw is not a PBR switch of the topology"),
    ("pbr-fabric.json", link_to_a_missing_port,
     "link 0: pbr_sw1 has no port 9"),
    ("pbr-fabric.json", link_without_an_end, "link 0: no b"),
    ("pbr-fabric.json", link_end_without_a_port,
     "link 0: a names no switch or no port"),
    ("pbr-fabric.json", link_is_not_an_object, "link 0 is not an object"),
    ("pbr-fabric.json", links_is_not_an_array, "links is not an array"),
    ("pbr-fabric.json", link_to_a_switch_with_no_serial,
     "link 0: pbr_sw1 has no serial_number"),
    ("pbr-fabric.json", link_end_pid_of_a_port_that_is_read,
     "link 0: a gives a pid, and pbr_sw0 is this FM's"),
    ("pbr-foreign.json", link_end_pid_fffh,
     "link 0 b: pid 0xfff is not a PID, 000h to FFEh"),
    ("pbr-foreign.json", link_between_two_switches_that_are_not_read,
     "link 0: neither end is a port of a switch of this FM's"),
    ("pbr-fabric.json", port_pid_fffh,
     "pbr_sw0 port 4: pid 0xfff is not a PID, 000h to FFEh"),
    ("pbr-fabric.json", port_pid_of_13_bits,
     "pbr_sw0 port 8: pid 0x1000 is not a PID, 000h to FFEh"),
    ("pbr-fabric.json", port_pids_is_not_an_array,
     "pbr_sw0 port 4: pids is not an array"),
    ("pbr-fabric.json", port_with_257_pids,
     "pbr_sw0 port 0: more than 256 pids"),
    ("multi-host-vcs.json", pids_of_a_port_of_a_switch_that_is_not_pbr,
     "port 2: pids are of a port of a PBR switch"),
    ("pbr-fabric.json", fabric_pid_of_two_switches,
     "PID 020h is used by Fabric Port 4 of pbr_sw0 and by Fabric Port 4 of pbr_sw1"),
    ("pbr-fabric.json", fabric_pid_twice_on_a_port,
     "PID 060h is assigned twice to Fabric Port 4 of pbr_sw2"),
    ("pbr-fabric.json", two_equal_host_edge_pids,
     "PID 100h is assigned twice to Host Edge Port 0 of pbr_sw0"),
    ("pbr-fabric.json", host_edge_pid_of_two_ports,
     "PID 100h is used by Host Edge Port 0 of pbr_sw0 and by Host Edge Port 1 of pbr_sw0"),
    ("pbr-fabric.json", downstream_edge_pid_of_two_ports,
     "PID 030h is used by Downstream Edge Port 8 of pbr_sw0 and by "
     "Downstream Edge Port 2 of pbr_sw2"),
    ("pbr-fabric.json", downstream_edge_pid_is_a_host_edge_pid,
     "PID 100h is used by Host Edge Port 0 of pbr_sw0 and by "
     "Downstream Edge Port 8 of pbr_sw0"),
    ("pbr-fabric.json", downstream_edge_pid_is_a_fabric_pid,
     "PID 020h is used by Fabric Port 4 of pbr_sw0 and by "
     "Downstream Edge Port 8 of pbr_sw0"),
    ("pbr-fabric.json", port_pid_is_a_switch_pid,
     "PID 011h is used by Downstream Edge Port 8 of pbr_sw0 and by switch pbr_sw1"),
    ("pbr-fabric.json", port_pid_is_the_fm_pid,
     "PID 001h is used by the primary FM of pbr_sw0 and by "
     "Downstream Edge Port 2 of pbr_sw2"),
    ("pbr-fabric.json", two_switches_with_one_pid,
     "PID 010h is used by switch pbr_sw0 and by switch pbr_sw1"),
    ("pbr-unmanaged.json", switch_pid_is_the_pid_of_the_fm,
     "PID 010h is used by this Fabric Manager and by switch pbr_sw0"),
    ("pbr-foreign.json", switch_pid_is_the_pid_of_another_fm,
     "PID 002h is used by switch pbr_sw0 and by the primary FM of pbr_sw1"),
    ("pbr-foreign.json", two_fms_with_one_pid,
     "PID 001h is used by the primary FM of pbr_sw0 and by the primary FM of pbr_sw1"),
    ("pbr-fabric.json", host_on_a_downstream_es_vcs,
     "host far_host is on VCS 0 of switch pbr_sw2, a Downstream ES VCS"),
    ("pbr-fabric.json", vppb_with_a_pid,
     "pbr_sw0 VCS 0 vPPB 1: a vPPB has no pid"),
    ("pbr-fabric.json", bound_to_a_pid_nothing_has,
     "pbr_sw0: vPPB 2 of VCS 0 is bound to the PID 061h, which is not the PID "
     "of a Fabric Port of another switch"),
    ("pbr-fabric.json", bound_to_a_fabric_pid_of_its_own_switch,
     "pbr_sw0: vPPB 2 of VCS 0 is bound to the PID 020h, which is not the PID "
     "of a Fabric Port of another switch"),
    ("pbr-fabric.json", bound_to_a_downstream_edge_pid,
     "pbr_sw0: vPPB 2 of VCS 0 is bound to the PID 050h, which is not the PID "
     "of a Fabric Port of another switch"),
    ("pbr-fabric.json", bound_to_the_pid_of_a_switch,
     "pbr_sw0: vPPB 2 of VCS 0 is bound to the PID 012h, which is not the PID "
     "of a Fabric Port of another switch"),
    ("pbr-fabric.json", bound_to_no_pid,
     "pbr_sw0 VCS 0 vPPB 2: bound_pbr, and no bound_pbr_id"),
    ("pbr-fabric.json", bound_to_pid_fffh,
     "pbr_sw0 VCS 0 vPPB 2: bound_pbr_id 0xfff is not a PID, 000h to FFEh"),
    ("pbr-fabric.json", vusp_bound_to_a_fabric_pid,
     "pbr_sw2: vPPB 0 of VCS 0, the vUSP of a Downstream ES VCS, is bound to "
     "the PID 020h, which is not the PID of a Host Edge Port of another switch"),
    ("pbr-fabric.json", vusp_bound_to_a_downstream_edge_pid,
     "pbr_sw2: vPPB 0 of VCS 0, the vUSP of a Downstream ES VCS, is bound to "
     "the PID 030h, which is not the PID of a Host Edge Port of another switch"),
    ("pbr-fabric.json", usp_vppb_of_a_host_es_vcs_bound_to_a_pid,
     "pbr_sw0: vPPB 0 of VCS 0, the USP vPPB of a VCS that is not a "
     "Downstream ES VCS, is bound to the PID 060h"),
    ("pbr-fabric.json", usp_vppb_of_a_disabled_vcs_bound_to_a_fabric_pid,
     "pbr_sw2: vPPB 0 of VCS 0, a USP vPPB, is bound to the PID 020h, which "
     "is not the PID of a Host Edge Port of another switch"),
    ("pbr-fabric.json", pid_binding_of_a_host_es_vcs,
     "pbr_sw0 VCS 0: pid_binding of a VCS that is not a Downstream ES VCS"),
    ("pbr-fabric.json", pid_binding_to_a_downstream_edge_pid,
     "pbr_sw2: VCS 0 is bound to the PID 030h, which is not the PID of a Host "
     "Edge Port of another switch"),
    ("pbr-fabric.json", pid_binding_to_a_pid_nothing_has,
     "pbr_sw2: VCS 0 is bound to the PID 101h, which is not the PID of a Host "
     "Edge Port of another switch"),
    ("pbr-fabric.json", pid_binding_to_pid_fffh,
     "pbr_sw2 VCS 0: pid_binding: pid 0xfff is not a PID, 000h to FFEh"),
    ("pbr-fabric.json", pid_binding_latency_entry_of_17_bits,
     "pbr_sw2 VCS 0: pid_binding: latency: entry: 0x10000 is more than 0xffff"),
    ("pbr-fabric.json", pid_binding_is_not_an_object,
     "pbr_sw2 VCS 0: pid_binding is not an object"),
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


def test_a_downstream_es_vcs_bound_to_a_wrong_pid_is_said_once(
        cxl_fmd_executable, tmp_path):
    """Get PID Binding (5705h) and the Bound PID of the vUSP (5200h) are one
    binding, read twice: when both have the same PID that is not a Host Edge
    PID, that is one error, said of the VCS."""
    broken = json.loads((ROOT / "mock" / "pbr-fabric.json").read_text())
    ds_es_vcs(broken)["pid_binding"]["pid"] = "0x030"
    vusp_bound_to_a_downstream_edge_pid(broken)
    path = tmp_path / "broken.json"
    path.write_text(json.dumps(broken))

    rc, output = check(cxl_fmd_executable, path)
    assert rc != 0, output
    assert ("pbr_sw2: VCS 0 is bound to the PID 030h, which is not the PID "
            "of a Host Edge Port of another switch") in output, output
    assert "the vUSP of a Downstream ES VCS" not in output, output
    assert "1 error(s)" in output, output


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


# pbr-unmanaged.json: a switch with a PID and no primary FM, as one that is
# initialized statically has (Section 7.7.12.1.1)
def unowned_switch_with_a_pid(t):
    pbr(t)["pid"] = "0x020"


# pbr-foreign.json: a switch with no primary FM behind one of this FM's
def unowned_switch_behind_an_own_one(t):
    t["switches"][1]["pbr"] = {"owner": "none", "reached_through":
                               {"switch": "pbr_sw0", "port": 4}}


# its own switch with what 5700h answers left to the defaults, 1 DRT
def own_switch_with_no_counts(t):
    for key in ("drts", "rgts", "gae_support_map", "routing_modes"):
        del pbr(t)[key]


# a third switch, of this FM's, behind a second Fabric Port of pbr_sw0, and
# a fourth behind that one: read, so with ports
def own_switches_in_a_line(t):
    t["switches"][0]["ports"].append(
        {"port_number": 5, "type": "fabric", "link_status": "up",
         "conn_dev_type": "pbr"})
    t["switches"].append(own_switch(
        "0x012", reached_through={"switch": "pbr_sw0", "port": 5}))
    t["switches"].append(dict(own_switch(
        "0x013", reached_through={"switch": "pbr_sw2", "port": 4}),
        id="pbr_sw3", serial_number="0x5042525357303033"))


# an FM, and no PBR switch: multi-host-vcs.json
def fm_and_no_pbr_switch(t):
    t["fm"] = {"uuid": "6c1f0a4e-93d2-4b7a-8e15-2f6d0c9b7a31", "pid": 1}


# pbr-fabric.json: "A fabric port may be assigned one PID that can be shared
# among multiple fabric ports" (Get PID Target List, Section 7.7.13.4): the
# three Fabric Ports of pbr_sw1 with one PID
def fabric_pid_shared_by_three_ports(t):
    fab_port(t, 1, 6)["pids"] = ["0x040"]


# "A Host Edge Port may be assigned more than one PID, each of which must be
# unique" (Section 7.7.13.4)
def host_edge_port_with_two_pids(t):
    fab_port(t, 0, 0)["pids"] = ["0x100", "0x101"]


# "The Downstream ES FPorts may have one or more PIDs assigned" (Section
# 7.7.6.5)
def fabric_port_with_two_pids(t):
    fab_port(t, 2, 4)["pids"] = ["0x060", "0x061"]


def port_with_no_pid(t):
    del fab_port(t, 0, 8)["pids"]


# a link partner is what a port received last, whatever its link is now
def link_of_a_port_that_is_down(t):
    fab_port(t, 0, 5)["link_status"] = "down"


# pbr-foreign.json: a fabric that was initialized statically (Section
# 7.7.12.1.1), as far as an FM that claimed only its own switch is told:
# pbr_sw1 has a PID and no primary FM, so nothing of its ports and tables
# but the port, and the PID of the port, that pbr_sw0 received from it
def static_switch_behind_an_own_one(t):
    t["switches"][1]["pbr"] = {"owner": "none", "pid": "0x011",
                               "reached_through":
                               {"switch": "pbr_sw0", "port": 4}}
    t["links"] = [{"a": {"switch": "pbr_sw0", "port": 4},
                   "b": {"switch": "pbr_sw1", "port": 2, "pid": "0x031"}}]


# a link to a port of a switch of another FM's: the port is only a number
def link_to_a_switch_of_another_fm(t):
    t["links"] = [{"a": {"switch": "pbr_sw1", "port": 7},
                   "b": {"switch": "pbr_sw0", "port": 4}}]


# a vDSP bound to a PID that no port this FM reads has: pbr_sw1 is not read
def bound_to_a_pid_of_a_switch_that_is_not_read(t):
    t["switches"][0]["vcs"][0]["vppbs"][2] = {
        "vppb_id": 2, "binding_status": "bound_pbr", "bound_pbr_id": "0x0aa"}


# the vUSP of pbr_sw2's Downstream ES VCS bound to the PID of the Host Edge
# Port of pbr_sw0, as QEMU reports a Downstream ES VCS that is bound
def vusp_bound_to_a_host_edge_pid(t):
    vusp(t).update(binding_status="bound_pbr", bound_pbr_id="0x100")


# the same, in a disabled VCS: a USP vPPB bound to a Host Edge PID is what a
# vUSP of a Downstream ES VCS has, and is not judged as a vDSP
def usp_vppb_of_a_disabled_vcs_bound_to_a_host_edge_pid(t):
    disabled_vcs(t)
    vusp_bound_to_a_host_edge_pid(t)


ACCEPTED = [
    # (base topology, what to change)
    ("multi-host-vcs.json", disabled_vcs_with_a_stale_usp),
    ("multi-host-vcs.json", fabric_port),
    ("multi-host-vcs.json", vcs_on_a_fabric_port),
    ("multi-host-vcs.json", device_on_a_port_that_is_down),
    ("unit/unit-switch-mhsld.json", head_on_a_port_that_is_down),
    ("dcd-device.json", region_with_no_length),
    ("dcd-shared-perhost.json", same_dpa_two_hosts_different_tags),
    ("pbr-unmanaged.json", unowned_switch_with_a_pid),
    ("pbr-foreign.json", unowned_switch_behind_an_own_one),
    ("pbr-foreign.json", own_switch_with_no_counts),
    ("pbr-foreign.json", own_switches_in_a_line),
    ("multi-host-vcs.json", fm_and_no_pbr_switch),
    ("pbr-fabric.json", fabric_pid_shared_by_three_ports),
    ("pbr-fabric.json", host_edge_port_with_two_pids),
    ("pbr-fabric.json", fabric_port_with_two_pids),
    ("pbr-fabric.json", port_with_no_pid),
    ("pbr-fabric.json", link_of_a_port_that_is_down),
    ("pbr-foreign.json", static_switch_behind_an_own_one),
    ("pbr-foreign.json", link_to_a_switch_of_another_fm),
    ("pbr-foreign.json", bound_to_a_pid_of_a_switch_that_is_not_read),
    ("pbr-fabric.json", vusp_bound_to_a_host_edge_pid),
    ("pbr-fabric.json", usp_vppb_of_a_disabled_vcs_bound_to_a_host_edge_pid),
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


def test_usp_vppb_of_a_vcs_whose_role_is_not_known(cxl_fmd_executable, tmp_path):
    """A VCS whose USP ID names no port of the switch, as on a switch whose
    ports were not read, may be a Downstream ES VCS: its vPPB 0 bound to a
    Host Edge PID is not refused as the USP vPPB of a VCS that is not one,
    and only the USP ID is."""
    changed = json.loads((ROOT / "mock" / "pbr-fabric.json").read_text())
    usp_vppb_of_a_vcs_on_no_port_bound_to_a_pid(changed)
    path = tmp_path / "changed.json"
    path.write_text(json.dumps(changed))

    rc, output = check(cxl_fmd_executable, path)
    assert rc != 0, output
    assert "pbr_sw2: VCS 0: USP ID 9 is not an upstream port" in output, output
    assert "not a Downstream ES VCS" not in output, output
    assert "1 error(s)" in output, output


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


# pbr-fabric.json: "A Downstream Edge Port may be assigned one PID that must
# be unique" (Get PID Target List, Section 7.7.13.4), and "A DSP usually has
# one PID but may be assigned multiple PIDs when needed for CacheID or BI-ID
# translation" (Section 7.7.6.5)
def downstream_edge_port_with_two_pids(t):
    fab_port(t, 0, 8)["pids"] = ["0x030", "0x031"]


# "MLDs are not supported by PBR switches" (Section 14.7.4.1)
def mld_on_a_pbr_switch(t):
    fab_port(t, 2, 3)["conn_dev_type"] = "mld"


# pbr-fabric.json: the Downstream ES VCS of pbr_sw2 bound to the PID 100h
# of the Host Edge Port of pbr_sw0 (Get PID Binding, 5705h), and its vUSP to
# the other PID 101h of that port (the Bound PID of Get VCS Info, 5200h):
# each a Host Edge PID, and one binding read twice ("PID of the bound vPPB,
# as defined in Section 7.7.12.3", Table 7-34) that does not agree
def vusp_and_pid_binding_disagree(t):
    fab_port(t, 0, 0)["pids"] = ["0x100", "0x101"]
    vusp(t).update(binding_status="bound_pbr", bound_pbr_id="0x101")


# the Downstream ES VCS of pbr_sw2 unbound (Get PID Binding: "FFFh if
# unbound", Table 7-126), and its vUSP bound to the PID 100h of the Host Edge
# Port of pbr_sw0 (Get VCS Info): the same binding, read twice, that does not
# agree
def vusp_bound_and_pid_binding_unbound(t):
    del ds_es_vcs(t)["pid_binding"]["pid"]
    vusp_bound_to_a_host_edge_pid(t)


DOUBTFUL = [
    ("multi-host-vcs.json", bound_vppb_of_a_disabled_vcs,
     "vPPB 1 of VCS 1 is bound, and the VCS is not enabled: it gives no Connection"),
    ("unit/unit-direct-mhsld.json", head_on_no_port_and_no_host,
     "mhsld_0: head 1 is on no switch port and no host cxl-fmd knows"),
    ("dcd-shared-perhost.json", sharable_extent_without_a_tag,
     "in Sharable region 2 has no tag"),
    ("dcd-shared-perhost.json", shared_sequence_of_two_lengths,
     "and Shared Extent Sequence 0, and lengths 0x20000000 and 0x10000000"),
    ("pbr-fabric.json", downstream_edge_port_with_two_pids,
     "Downstream Edge Port 8 of pbr_sw0 has 2 PIDs"),
    ("pbr-fabric.json", mld_on_a_pbr_switch,
     "pbr_sw2: port 3 has an MLD, and it is a PBR switch"),
    ("pbr-fabric.json", vusp_and_pid_binding_disagree,
     "pbr_sw2: VCS 0 is bound to the PID 100h (Get PID Binding), and its "
     "vUSP, vPPB 0, to the PID 101h (Get VCS Info)"),
    ("pbr-fabric.json", vusp_bound_and_pid_binding_unbound,
     "pbr_sw2: VCS 0 is unbound (Get PID Binding), and its vUSP, vPPB 0, is "
     "bound to the PID 100h (Get VCS Info)"),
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


# ---------------------------------------------------------------------------
# One FM: a key given twice
# ---------------------------------------------------------------------------

def test_two_fm_objects_are_refused(cxl_fmd_executable, tmp_path):
    """A JSON object with one key twice is read as its last value alone, and
    a file is read strictly: two "fm" objects, of which one would be dropped
    without a word, are an error, and so is any other key given twice."""
    text = (ROOT / "mock" / "pbr-foreign.json").read_text()
    assert text.count('"fm": {') == 1
    second = '"fm": {"uuid": "d2a8c5f0-1b3e-4c6d-9f47-5e8a0b1c2d3e", "pid": 2},\n'
    path = tmp_path / "broken.json"
    path.write_text(text.replace('"fm": {', second + '"fm": {'))
    assert len(json.loads(path.read_text())["switches"]) == 2

    rc, output = check(cxl_fmd_executable, path)
    assert rc != 0, output
    assert "duplicate object key" in output, output

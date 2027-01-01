# Testing Guide

This document describes the testing infrastructure for cxl-fmd, including the DMTF Redfish Service Validator, pytest test suite, and QEMU-based hardware emulation testing.

## Overview

cxl-fmd has three levels of testing:

| Level | Description | Hardware Required |
|-------|-------------|-------------------|
| **Unit/API Tests** | pytest tests against mock topologies | None |
| **DMTF Validator** | Schema compliance validation | None |
| **QEMU Tests** | Real CXL device emulation | None (uses QEMU) |

## Quick Start

```bash
# Run all meson tests
meson test -C build

# Run all pytest tests directly
pytest tests/ -v

# Run DMTF validator on default topology
python scripts/run_redfish_validator.py

# Run QEMU ioctl test (requires kernel with CXL support)
./scripts/qemu/qemu-cxl-test.sh --kernel /boot/vmlinuz-$(uname -r)

# Run QEMU PBR switch test (requires QEMU with cxl-pbr-switch, see below)
./scripts/qemu/qemu-mctp-test.sh --pbr --kernel bzImage --qemu qemu-system-x86_64
```

## The libcxlmi Version

libcxlmi is built as a Meson subproject from upstream's head
(`revision = head` in `subprojects/libcxlmi.wrap`). Meson does not fetch it
again in an existing build tree; to build against what upstream has now:

```bash
meson subprojects update libcxlmi
```

## Meson Test Integration

Tests are integrated with meson's test framework for easy CI integration.

### Prerequisites

Install Python dependencies:

```bash
pip install pytest requests
```

The DMTF Redfish Service Validator and Redfish-Protocol-Validator run from
their own virtual environment, `.venv-validator` in the source tree, at the
versions `tests/conftest.py` names (`VALIDATOR_VERSION`,
`PROTOCOL_VALIDATOR_VERSION`). The tests of each run when it is installed
there, or when asked for with `-Dvalidator=enabled`, in which case the
first of them installs what is missing, which needs network:

```bash
meson setup build -Dvalidator=enabled
# Shows: Test Dependencies
#   pytest                     : YES
#   requests                   : YES
#   redfish_service_validator  : YES
#   redfish_protocol_validator : YES
```

`-Dvalidator=disabled` leaves them out. CI runs them in a job of their own.

### Running Meson Tests

```bash
# Run all tests
meson test -C build

# Run with verbose output
meson test -C build -v

# Run specific test suite
meson test -C build --suite redfish
meson test -C build --suite api
meson test -C build --suite validator

# Run specific test by name
meson test -C build redfish-endpoints
meson test -C build topology-inventory
meson test -C build connections

# List available tests
meson test -C build --list
```

### Test Suites

| Suite | Tests | Description | Dependencies |
|-------|-------|-------------|--------------|
| `redfish` | redfish-endpoints | Basic endpoint accessibility | pytest |
| `api` | topology-inventory, pbr-fabric, orchestration, tasks, hot-removal, event-logs, concurrency, allocation-model, memory-lifecycle, connections, cxl-business-rules, error-handling, dcd, mock-bindings, mock-faults | Full API tests | pytest, requests |
| `security` | fuzzing, adversarial | Input fuzzing and security tests | pytest, requests |
| `unit` | discovery, pbr-sim, mock-topologies, manpage, lock-file, journal, kill-points, pbr-options, config-file, docs, unit-topologies, redfish-validator-gate, redfish-protocol-validator-gate | The discovery harness (`discovery-tests`), its PBR fabric simulator (`discovery-tests pbr-sim`, skipped with a libcxlmi whose mock has no request handler), the checks of the mock topologies, the man page and the README's options against `--help`, one cxl-fmd per lock file (`test_lock_file.py`), a bind under way taken up again after a restart with the operation journal (`test_journal.py`), the daemon dying at each step of its journal I/O and started again (`test_kill_points.py`, see "The kill-point sweep"), the options for a PBR fabric and the FM UUID kept in the state directory (`test_pbr_options.py`), the configuration file (`test_config_file.py`), statements the docs must keep (`test_docs.py`: one cxl-fmd per fabric, a lock file that fences one host only, the DCD `DELETE` and zero-Tag contracts, the deferred TLS, authentication and listen address, how MCTP Event Notifications are received before Linux 6.17), 7 combinations of attachment and device type (all but a Multi-Headed MLD on a switch), and what fails a run of either validator (below) | pytest, requests (the pytest ones) |
| `validator` | redfish-validator-sld, redfish-validator-mld, redfish-validator-event-logs, redfish-validator-hot-removal, redfish-validator-dcd, redfish-validator-dcd-perhost, redfish-validator-degraded, redfish-validator-all, redfish-protocol-validator | The DMTF Redfish Service Validator over `single-sld.json`, `mld-device.json`, `event-logs.json` (a switch, its VCSs, connections, tasks and log services), `hot-removal.json` after a device with a connection has been pulled out, `dcd-device.json`, `dcd-shared-perhost.json`, `degraded-device.json` (`Status.Conditions` and the `CxlHealth` registry), and (`redfish-validator-all`) every other topology in `mock/` and `mock/unit/`. Oem extensions are checked (no `--nooemcheck`), against cxl-fmd's Oem schema `Cxl_v1.xml`, which the validator fetches from `/redfish/v1/Schemas` through `$metadata` (the copy it saves in `schema/dmtf/csdl` is removed after each run). A run fails on any `FAIL`, and on any `WARN` but the deprecated `TemporaryThroughputReductionSupported` cxl-fmd still serves: the validator reports a bad Oem extension only as a `WARN`. `redfish-protocol-validator` runs the DMTF Redfish-Protocol-Validator over every topology in `mock/` and `mock/unit/` (see "DMTF Redfish-Protocol-Validator") | pytest, `.venv-validator` |

### Test Timeouts

| Suite | Timeout |
|-------|---------|
| redfish | 120s |
| api | 180s; 360s (mock-faults) |
| security | 180s (fuzzing), 300s (adversarial) |
| unit | 60s (manpage), 120s (mock-topologies, lock-file, journal, pbr-options, config-file), 300s (kill-points, unit-topologies) |
| validator | 600s; 1800s (redfish-validator-all, redfish-protocol-validator) |

Override timeouts:

```bash
meson test -C build --timeout-multiplier 2
```

## Discovery Tests

The pytest suites run the daemon in `--mock` mode, which builds the topology
straight from JSON and never executes `src/discovery.c` or any libcxlmi
command. `tests/discovery-tests.c` covers that code: each device is a libcxlmi
mock endpoint (`cxlmi_open_mock()`) that answers CCI commands with responses
the test queued, and `fmd_discover()` and the functions that act on its result
are the daemon's own.

```bash
meson test -C build discovery
./build/tests/discovery-tests
```

The responses are written byte by byte from the payload tables of the CXL
specification, with the table number next to each, so the decoding is checked
against the specification and not against libcxlmi's structures.

The harness can make a fault where cxl-fmd's own code would meet it, one at
a time: an allocation (`calloc()`, `realloc()`, `malloc()`, `strdup()`,
which it is linked with the linker's `--wrap` for, in `tests/meson.build`,
leaving those of the libraries alone, and jansson's, through its own
allocator hook), or a device command, whose reply the mock endpoint's
handler loses or answers Internal Error. `fault_sweep()` runs a flow with
the first of a kind failing, then the second, and so on until a run has
none left to fail, for each kind in turn; a flow is a state made anew for
each case, the step the fault is made in, and what must hold whichever one
failed, then what a retry with nothing failing must come to:

| Test | The step | What must hold |
|------|----------|----------------|
| `test_dc_read_again_nomem` | the tick that judges a Dynamic Capacity add | no add ends on less than its host has, nor while its host is pending |
| `test_fault_dcrel` | a release: the request, and the tick that judges it | none ends that its host has not made, and none the device was sent is lost, across a restart too, its record in the journal whole |
| `test_fault_dcadd` | the request of an add, and the drain that clears an event record read before it | an add the device was sent is followed, with its record whole in the journal, and one it was not leaves nothing behind |
| `test_fault_bind` | a bind and an unbind: the request, and what ends the task | no task ends on what was not read, and the Connections served are what the switch last said |
| `test_fault_disc` | discovery of an SLD, a DCD, an MLD, a Multi-Headed device and a switch | nothing is served that the device did not say, and the next re-scan finds it whole |
| `test_fault_jrec` | a restart with an operation under way, or two | each operation is taken up again or the start is refused, with the journal's file as it was; a start that is not refused has no boot id of a run the journal names |
| `test_fault_events` | a drain of an event log | no record is lost, and no task its answer |
| `test_fault_pbr_journal` (with `pbr-sim`) | the journal record of a Set DRT, a Set RGT and an Assign PID | the record is written whole, or is not written and the caller is told |

With a linker that has no `--wrap` these tests are left out, with a warning
from `meson setup`; the CI jobs check that they ran.

### The kill-point sweep

The fault sweeps make a call fail and go on; the kill-point sweep
(`tests/test_kill_points.py`, `meson test -C build kill-points`) has the
whole process die, and starts it again. A kill point is a step whose
interruption leaves a state of its own on the disk or before a client:
`FMD_KILL_POINT()` (`include/killpoint.h`) names one in `write_line()`
before a journal line is written, with half of it written, written and not
synced, and synced; in `compact_locked()` before the temporary file, before
and after `rename()`, and after the directory is synced; in
`fmd_journal_open()` around the boot record and after a line cut short is
cut off; in `journal_intent()` once the record is on the disk and before
the command is sent; and in `src/redfish/server.c` when a request that
changes something has been carried out and not answered, and when
libmicrohttpd has sent its response.

The macro is nothing unless `FMD_KILL_POINTS` is defined, and only
`cxl-fmd-killpoints` is built with it: a second executable, in
`tests/meson.build`, of the daemon's own sources and `tests/killpoint.c`,
never installed. It counts the points it passes and dies by `SIGKILL` at the
one `CXL_FMD_KILL_AT` numbers (of those named `CXL_FMD_KILL_NAME`, if it is
given: a request's thread and the event loop's both pass points, and only
the order of one thread's is the same from a run to the next), lists them in
the file `CXL_FMD_KILL_LOG`
names, and with `CXL_FMD_KILL_LOSE` cuts each journal file back to its last
sync as it dies: `SIGKILL` leaves in the page cache what a power failure may
lose. The `cxl-fmd` that is installed has no code, symbol or string of any
of it (`test_the_installed_daemon_has_no_kill_point`), and is the daemon the
sweep starts again after each death.

What is lost with `CXL_FMD_KILL_LOSE` (a death "with what was not synced
lost", died at wherever a journal file has bytes no sync covers) is the end
of each journal file, back to its last `fmd_journal_sync()`. A file is
known from the first line written to it, not from its first sync, with what
it had then counted as synced: nothing for `journal.tmp`, and for
`journal.jsonl` what an earlier run left, less a line cut short. So a boot
record written and not synced is lost, an end record is, and a
`journal.tmp` that was never synced is lost whole. The file is followed by
its inode, not its name: once `journal.tmp` is renamed over `journal.jsonl`
it is the journal that is cut, to an empty file if it was renamed without
being synced, which loses every record under way and fails the sweep. Not
lost: a directory entry (a rename or a file made, whose directory was not
synced, stays; the state without the rename is that of the point before
it), part of what was not synced, or anything but the end of a file. A
`half-written` point is never died at with what was not synced lost, and
`CXL_FMD_KILL_LOSE` does nothing there: the point before it, `before-write`,
is the one died at with everything not synced lost.

For each operation with a journal record that a mock topology can be asked
for (a Connection `POST` and `DELETE`, each with a switch that answers at
once and one that works in the background, `DynamicCapacityAdd`,
`DynamicCapacityRelease`, a `MemoryExtent` `DELETE`, a `MemoryChunk`
`DELETE` and `POST` on an MLD, a `Memory` `PATCH`), the points it passes
from its request to its end record are learnt from a run that is not
killed, and the operation is run again to die at each. Deaths during a
start are swept the same way: on a new state directory, on one with a bind
under way, on one whose last line a death cut short, and on one with the
record of a Set LD Allocations (a `MemoryChunk` `DELETE`) or of a Set
Partition Info (a `Memory` `PATCH`) whose daemon died before the command
was sent, which the start reads the device for and ends: the points of
that end record are died at too, and the record is gone only once its end
is written. After each death (`check_restart()`):

| What must hold | |
|----------------|---|
| An answer is kept | the operation a client was answered for (`202`, or `201`, `200`, `204`) has its record on the disk; while it has no end record it is its `Task` again, under the Id and URIs the client was given, `Interrupted`, with `Oem.Cxl.OperatorDecision` `Required` |
| No answer, no surprise | the Tasks served are those of the records with no end, each with its hold (the Connection `Starting` or `Updating`; a second add or release for the host and Tag `409`), and nothing is held without one |
| The start is not refused | nor is the one after the operator's `DELETE` of each monitor, which finds no task and writes a journal of one line |
| The file is one a start takes | every line of `journal.jsonl` whole but a last one cut short, at the death and after each start, and no `journal.tmp` left by a start |
| The request can be made again | answered as the first was, and leaving one hold |

A mock topology is loaded again from its file at each start, so what the
device did is not what is checked: that the record of a command is on the
disk before the command is sent is `test_journal_fail_closed` of the
discovery harness. Not swept: Set Partition Info for a chunk of an SLD,
which a mock is not sent; the records of a PBR fabric (`--pbr-manage`),
which hold nothing; and the journal written again past 1 MiB, which is the
code every start runs.

The harness links `src/options.c` too: `test_opts_from_json` checks what a
setting of the configuration file is turned into (an integer through the
command line's own parser, so one out of range is refused rather than cut
short; `fm-pid` 16 the same as `"0x010"`; `false` as the flag not given),
and `test_opts_mock_skips_default` that the default file, which it points
at one of its own through `fmd_config_default`, is not read with `--mock`
unless `--config` is given, and that a default file that is not there is no
configuration.

An endpoint is taken as opened through the kernel's mailbox (`/dev/cxl`)
when the test says so with `fmd_endpoint_attach_ioctl()`, before
`fmd_discover()`, naming the node and its sysfs directory: the scan of
`/dev/cxl` (`scan_ioctl_nodes()`, which has `/dev/cxl` written in) is not
run, and sysfs is a directory the test makes (`sysfs_tree_new()`), with
the files the kernel has for a memory device and its PCI function. The
endpoint is a libcxlmi mock, which has no name under `/dev/cxl`
(`cxlmi_endpoint_get_devname()` gives none): the scan's check that a node
is open already is not covered. `mark_ioctl()` does the same for an
endpoint that is discovered already, as `mailbox0`, a name that is not a
memory device's.
The scan looks for `/sys/dev/char`; the tests call
`fmd_sysfs_char_dir()` with a root of their own instead. A memory
device's tests queue an Identify and a Get Response Message Limit that
would make it a switch of another serial number and a limit of 2^8
(`answer_poisoned()`). Identify being sent shows in each; Get Response
Message Limit only in those that expect a limit above 2^8.

A reply that lists more entries than were asked for is answered by a mock
that queues a count past the request's limit (`test_overcount_mld`,
`test_overcount_mhd`): libcxlmi fails the command with `-EOVERFLOW`, and
the device is still added, without that list. One cut short fails with
`-EPROTO` and keeps the device from being added for now: a count within
the limit and fewer entries carried
(`test_mld_ld_allocations_cut_short`), or, from a strict mock
(`cxlmi_mock_set_strict()`), which checks a reply's length as a transport
does, a payload shorter than the command's least
(`test_mhd_info_cut_short`).

Limits, from the libcxlmi mock endpoint:

- It matches a command by opcode only, so the tunnel a command is sent through
  (to an LD, or through a switch port) is not verified.
- A queued response is used once. A command the code sends twice needs two
  responses; one that has none gets "Unsupported".
- It keeps only the last command it received.

### The PBR fabric simulator

A fabric of several PBR switches cannot be answered from a queue: what a
switch answers depends on who owns it, and whether a command reaches it at
all depends on the tunnel it is sent through and on the routes the fabric
manager has written so far. `tests/pbr-sim.c` is such a fabric behind one
mock endpoint, as the endpoint's request handler
(`cxlmi_mock_set_handler()`, in libcxlmi's `cxlmi/mock.h`). Its tests are in
`tests/discovery-tests.c` too, and run with an argument:

```bash
meson test -C build pbr-sim
./build/tests/discovery-tests pbr-sim
```

They need a libcxlmi whose mock endpoint has a request handler. With one that
has not, `meson setup` prints a warning, `tests/pbr-sim.c` is left out of the
build, and the test is reported as skipped (exit status 77), not as passed.
`meson setup` looks for the declaration in the header of the libcxlmi
subproject, which is not built yet when it asks.

What the simulator models, each from the CXL r4.0 text it names:

- **Ownership** (Section 7.7.12.2): a switch whose primary FM is not the one
  that sends answers Identify, Get Supported Logs, Get Log (a Command Effects
  Log of those five commands), Identify PBR Component and Claim Ownership,
  and Unsupported for everything else. Nor does it carry a command
  further: Fabric Crawl Out is not one of the five.
- **Claim Ownership** (0701h, Section 8.2.10.8.2): the four operations and
  each Invalid Input condition.
- **PIDs**, of a switch (0700h) and of its ports (5703h), and the DRT
  descriptors (5707h) with the ports that use each DRT.
- **Configure PID Assignment** (5704h, Tables 7-123 and 7-124): Assign PID
  and Clear PID of the ports, with its two Invalid Input conditions (a
  target that is invalid, a PID that another target of the switch has). No
  DRT entry changes with it, and the far end of a link is sent the PID its
  port has now.
- **DRT entries**: Get DRT (5708h) and Set DRT (5709h), with the entry of
  Table 7-133. A test can set one with `sim_drt_set()` as well, as a fabric
  that was routed before its FM started has them.
- **Fabric Ports and links**: what each end received in the latest Link
  Partner Info VDM (5702h), sent again when something in it changes and not
  over a link that is down.
- **Where a request ends.** The tunnel of a request is never read: the
  simulator makes the libcxlmi tunnel of each path a request could have come
  along (`fmd_path_tunnel()`) and compares it whole with the request's. A
  hop out a port (Fabric Crawl Out, Target Type 0) ends at the switch on the
  far end of the link; a hop to a PID (Target Type 1) is walked through the
  DRTs, DRT 0 at the switch that sends and the DRT of the ingress port at
  each switch after it. A request of more than two hops is answered
  Unsupported (Section 7.7.13.2).
- **Faults**: the Nth request of an opcode to a switch is dropped, or carried
  out with its reply dropped, or answered a return code, or answered by
  another switch, as a message that is led to the wrong component is.
- **Message Payload limits** (Tables 8-216 and 8-218): a request over the
  Maximum Supported Message Size of a switch it comes to, the one it is for
  or one that is to tunnel it, is answered Invalid Payload Length. A
  Fabric Crawl Out adds 18 bytes a hop to a request and 16 to a response
  (Tables 7-115 and 7-116, and a CCI message header).
- **The ports of a switch**, as its primary FM reads them: Identify Switch
  Device (5100h), Get Physical Port State (5101h), where a Fabric Port
  whose link is up has a PBR component on it, and Get Virtual CXL Switch
  Info (5200h) of the VCSs a test gives it (`sim_add_vcs()`), with their
  vPPBs and what each is bound to; a switch has no VCS unless it is given
  one.
- **PID bindings**: Get PID Binding (5705h, Tables 7-125 and 7-126) gives
  what a Downstream ES VCS, one whose USP ID is a Fabric Port, is bound
  to, with the latency and the bandwidth of the path, and the Bound PID of
  a vPPB of any other VCS. It is answered at once: a test has it answered
  Background Command Started with a fault. A test sets the bindings, or
  Configure PID Binding (5706h, Table 7-127) binds and unbinds them, at
  once or, with `pid_bg`, in the background, which Background Operation
  Status (0002h, Table 8-217) reports.
- **The event logs of a switch**: Get Event Records (0100h, Table 8-232)
  and Clear Event Records (0101h, Table 8-233) of its four logs. A test puts
  a record in one with `sim_event()`; the handles of each log of each switch
  count up from 1, so two switches give the same handle, and a log that is
  full reports Overflow.

Where the specification leaves something open the simulator takes a choice of
its own, listed at the top of `tests/pbr-sim.c`. The ones a test of cxl-fmd
can depend on: a hop out a port that is not a PBR link fails with Invalid
Input, as one out a port that does not exist; a hop to a PID with no valid
entry in the DRT of the switch that is asked fails with Invalid Input, and a
message a later switch cannot route is dropped, so the command times out; and
the reply to a hop by PID is routed back to the PID of the switch that sent
it, so a route that leads there and not back gives a command that is carried
out and never answered; and Get DRT and Set DRT of a table the switch has
not, or of entries past the 4096 of a table, fail with Invalid Input; a
switch has a Response Message Limit too, which no command reads, and a
command whose response would be over it, there or at a switch that tunnelled
the request, fails with Invalid Input. A switch is made with 1024 bytes for
both limits, and a test of how cxl-fmd holds to the 256 it can count on
gives the switches those (`sim_small()`).
A test can ask for one thing more than the text does (`fm_route`): that the
switch that answers a hop by PID routes the PID of the FM back to the first
switch too, so that the entries cxl-fmd writes for its own PID are needed
for an answer.
A switch has no Dynamic Capacity Event Log, holds 8 records in a log and
returns 3 of them at a time.
A Configure PID Assignment is carried out whole or not at all, a port is
one target with the Instance ID 0, and two Fabric Ports are not let share a
PID. A test can give a switch targets that are not ports, a second PID of a
port or one of a reserved type (`sim_add_target()`).
The vUSP of a Downstream ES VCS, its vPPB 0, reads Bound PID with the PID
the VCS is bound to, and Get PID Binding of such a VCS does not look at
Target vPPB: Table 7-125 has that field reserved for a Host ES VCS, and
Table 7-127 of Configure PID Binding for a Downstream ES VCS.

`sim_check_invariants()` says what has to hold of a fabric whatever its FM
did to it, and counts what does not: every request came along a path the
simulator looks for; none was sent through a switch that is not the FM's,
and no switch refused a command as one of an FM that is not its primary; no
request made a hop to a PID that the DRTs did not carry there and back; the
forwarding dependencies of the DRTs form no closed loop (Section 7.7.5.1),
where a switch takes what is for its PID, and a Fabric Port what comes in by
it for the PID of that port (Section 7.7.6.4);
each switch of the FM that the first switch routes to routes the PID of
the first switch, and that of the FM, back to it; no two of the FM's,
itself, its switches and their ports, have one PID, but for Fabric Ports of
one switch; and the PID of a port that the first switch has an entry for is
carried to the port, not into a switch that has none for it.

A switch a test gives RGTs (`sim_set_rgts()`) counts them in Identify PBR
Switch, lists them in Get Table Descriptors after its DRTs, gives each DRT
one as its Associated RGT Index, and answers Get RGT and Set RGT, which its
CEL lists (Set RGT not, with `no_set_rgt`; neither, with no RGT). An RGT has
16 entries. A DRT entry that is an RGT index sends a message out Egress
Port[0] of the entry, as static routing does (Section 7.7.6.3), and its
forwarding dependencies are those of every valid port of the entry;
`sim_check_invariants()` also says where such an entry of several ports
that a switch of the FM has names a port that is no link.

Not modelled yet: Unbind vPPB (5202h), devices, Get Response
Message Limit (0003h), the MCTP Event Interrupt Policy (0104h, 0105h),
background operations (0002h), GFDs, and hops made with the Tunnel
Management Command (5300h).
A command the simulator does not have is answered Unsupported and counted,
and so is a request whose tunnel is no path it looks for.

The first tests are the simulator's own, which send commands with libcxlmi.
The others run cxl-fmd's discovery and re-scan on a simulated fabric
(`test_crawl_*`): the switches behind its own are found by the Link Partner
ID a port received, asked who they are along the path out that port, and
only observed unless they are this FM's; a switch of its own is reached by
its PID once the DRTs route there and back, and only while it is the one that
answers there; nothing is asked out a port whose link partner is a GFD or has
no serial number; no command is sent through more than two layers of
tunnelling; a pass that has spent its budget is taken up by the next where it
stopped; a link partner that does not answer is asked less and less often,
never given up, and asked at once when the port receives another Link
Partner ID; a switch that turns incomplete is no longer `Read`, and nothing
is sent through it; a switch that is no longer behind the port it was found
behind is sent nothing there, and is found again behind another;
a component that answers and is not the one
the port named makes no switch; and a switch found behind another, then on
an endpoint of its own, is reached there. With `--pbr-manage`
(`test_crawl_claim*`) a switch behind its own that has no primary FM is
claimed along the path out the port, the request checked byte by byte
against Table 8-304, recorded in the journal first and ended on what the
switch says after it, and then read; one whose claim failed is claimed again,
and one whose claim was not read back is not; a switch that is another FM's
is not claimed, and nothing is sent through it; and a switch with no PID is
assigned one that no switch found in the same pass has, and by no pass that
stopped on its budget before it had looked at every port; no claim is sent
along a path that no longer leads to the switch, or through a switch that
turned incomplete; and a switch that cannot be added, as a component has its
serial number, is not claimed. With `--pbr-manage` as well (`test_drt_*`),
the routes of a switch behind another are written: in a line of four
switches each is routed far side first, every Set DRT checked byte by byte
against Table 7-134 and recorded in the journal before it is sent, then
asked by its PID and reached by it, with `sim_check_invariants()` holding of
the fabric after it; without the option, or without a journal, no Get DRT
and no Set DRT is sent; an entry for a PID that another component has too
is left as it is, and the switch is served with the condition
`RouteConflict`; a Set DRT that is lost on the way leaves the switch reached
out the port, and the next pass writes only what is missing; a fabric that
is routed already keeps its routes and its PIDs, unless a route goes out a
port with no link or the switch does not answer by it; and a Set DRT under
way when cxl-fmd stops ends, at the next start, on what Get DRT shows.
No Set DRT is sent when its record cannot be synced; a switch is not taken as
routed when what answers Identify PBR Component by its PID has another PID,
another primary FM or none, or when the Identify that follows gets lost; an
entry that the DRTs of a switch do not all have, or that closes a loop, is
written and not adopted, the latter before a command is sent round the loop;
each Get DRT and Set DRT counts against what a pass may spend; and a switch
with no PID is not given one that a DRT of a switch cxl-fmd reads has a
valid entry for, which stays as it was.
The
event logs of the switches behind its own (`test_events_path`) are read and
cleared along the path of each, by its PID or out the ports it was found
behind: the Clear Event Records checked byte by byte against Table 8-233,
with a record of the same handle left in the log of the first switch when
that one could not be read; the port a record names is read again along the
path; a notification of the endpoint has only the first switch read; a
switch that does not answer is not asked for its other logs; one whose log
overflowed is read again along its path; and nothing is sent along the path
of a switch that is no longer where it was found. Out a port, what is there
is asked who it is before a log is read (`test_events_moved`): with the
links of two switches swapped and no re-scan since, no record of the one is
cleared or kept as the other's. And only no answer along a path keeps the
other logs of a switch from being asked for (`test_events_other_logs`): not
Busy, and not a switch on its own endpoint.
With `--pbr-manage`
again (`test_pids_*`), the targets of its switches that have no PID are
assigned one: by a pass with nothing else to do, the lowest PIDs that
nothing has, the Configure PID Assignment checked byte by byte against
Tables 7-123 and 7-124 (the byte at 1h, which Table 7-123 has no field
for, is 0), recorded in the journal before it is sent, and the list read
again after it, the switch writing no DRT entry for the PIDs; in as many commands
as the message limit asks for, and no more of them than the pass may spend;
none without the option, without a journal, with no PID free or with a
record that cannot be synced; a request refused for a PID that a target got
unseen is followed by one request for each target, with PIDs that are free
then; a target whose PID is refused three times is left with none, and the
PIDs refused are not asked for again; Retry Required is followed by the
same request, with backoff; a reply that is lost is made up for by the list
read after it; and a Configure PID Assignment under way when cxl-fmd stops
ends, at the next start, on what Get PID Target List shows. Only a port
with the Instance ID 0 is assigned one, a command refused does not keep the
next one of the same pass from being sent, and a switch without the command
is asked once (`test_pids_policy`); a PID that a DRT has a valid entry for
is not given to a port, and none is assigned while a table cannot be read
(`test_pids_routed`); and none is assigned while a switch may still be
found, in the passes between two tries of one that does not answer
(`test_pids_pending`, `test_pids_pending_port`), which is not waited for
without end.
And the DRTs
of every switch that is reached are brought to the routes of the whole
fabric (`test_drt_ring`, `test_drt_idempotent`, `test_drt_sync_*`): in a
ring of four switches every DRT ends as `fmd_route_compute()` has the 67
routes, and the link that is not of the tree carries nothing but the PID
of the Fabric Port at its far end, with `sim_check_invariants()` holding;
an entry the fabric had over that link for the PID of a switch is kept, and
one out an edge port is written over; a line of four switches brought up
from nothing (0701h, 5704h, 5709h) is then read by three more passes that
write nothing, counted in the simulator's log, and an entry that is lost or
changed is written again alone, as Table 7-134 has a Set DRT, with what it
replaced in its record; with 1 to spend a pass reads the DRTs of one
switch, the farthest first, and the next goes on; an entry for a PID that a
switch of another FM has too is left on both switches, which are served
with `RouteConflict`, while their other entries are written; a Get DRT that
gets no answer ends the pass, as a Set DRT that gets none does, and a Set
DRT answered Busy is sent again by the next; and no entry is written for a
PID of a switch that is not reached by its PID yet. An entry that is made
Invalid again after each Set DRT, as on a switch that does not keep what it
is written, is found by the next pass and written with backoff, 7 times in
40 re-scans, with `RouteUnverified` until it holds (`test_drt_sync_unheld`);
the entry for the PID of the FM is written again when it is lost
(`test_drt_sync_ours`); an entry is kept only if every DRT of the switch has
it (`test_drt_sync_adopt`); a switch is not written a route through one that
keeps the PID coming back, which is written over first
(`test_drt_sync_kept`); and entries for PIDs that nothing known has, the
routes of another FM's part of the fabric, are as they were once the fabric
is brought up, no switch or port having been given one of those PIDs
(`test_drt_sync_foreign`). Without `--pbr-manage` or without a journal a
port PID that is there gets no Get DRT and no Set DRT (`test_drt_off`).
`sim_check_routed()` says what holds once a fabric is routed: each switch
PID and each edge port PID is carried from the first switch, and each
Fabric Port PID from the far end of its link.

An Inter-Switch Link that goes down is reported, and, without
`--pbr-manage`, nothing is written (`test_isl_down`, which turns the option
off while the link is down): on the ring above, with each of three links down in
turn, told by a Physical Switch Event Record or found by a re-scan, the
switches at its ends are served with `ISLDown`; a switch whose PID the
DRTs lead out the link, or whose way back to the FM goes over it, is
`Unreachable` with the Health `Critical` and no command reaches it (only
an Identify along its PID, lost at the link, asks whether it is back); one
that is two layers away out a port of another is found there and read; no
Set DRT, Configure PID Assignment or claim is sent while the link is down,
with `--pbr-manage`; and the link up again, every switch is reached by its
PID with the routes it had. While an ISL between the Host ES and the
Downstream ES is down, with another up that the computed routes go round
it by, a bind is refused, and nothing is sent (`test_pid_bind_isl_down`); a
vDSP bound over an ISL that goes down, and its Downstream ES VCS, are
served with the Health Warning and a `PIDBindingISLDown` Condition, and a
vPPB bound to a port is not (`test_pid_bind_isl_conditions`).

With `--pbr-manage` an ISL that goes down is resolved. On the ring, each
of the five links of `test_isl_down` down in turn, and the first again with
two DRTs in each switch (`test_isl_reroute`):
the routes go round it, every Set DRT for the PID of a switch cut off to
another switch comes after one to that switch (far side first), every Set
DRT has its record, nothing but the Identify that asks whether a switch
cut off is back is lost, no forwarding dependency makes a loop, the ends
keep `ISLDown`, and nothing holds once it is resolved. Up again, nothing
is written for `FMD_ISL_DAMP_FIRST` re-scans; then no re-scan leaves a
closed loop of forwarding dependencies, only reads along the PID of a
switch cut off by the entries made Invalid first, and the Set DRT that
made an entry its answer takes Invalid, are lost, and every PID is routed
again, the link taken back and two re-scans writing nothing. Two ISLs
between the Host ES and the Downstream ES, the one the
tree and a binding take down (`test_isl_unbind`): both 5706h come after
every Set DRT, the vDSP's first, then the Downstream ES VCS's along its
new path, two `pid_unbind` records, the conditions gone and a vPPB bound
to a port untouched. Three switches in a line cut in two
(`test_isl_partition`): no request reaches the switch past the cut, the
switches before it have the entries for its PID and its port's PID made
Invalid, only the vDSP is unbound, and the Downstream ES VCS is once the
link is up again. A link that goes down and up at every re-scan
(`test_isl_flap`) has the routes written once, adds nothing to the
journal while it flaps, is not in the routes last written if it goes down
while it is left out, and is taken back after more re-scans than the first
time, with no loop on the way. A link that is up and being taken back holds
binds as one that is down does: a bind is refused, and nothing is sent
(`test_pid_bind_isl_down`).

Routing Groups over the ISLs between two switches (`test_rgt_*`): two
switches with RGTs and two or three links, one mode with two DRTs and two
RGTs in the second, brought up under `--pbr-manage` (`test_rgt_parallel`):
the PID of each switch, of its edge port and of the FM goes out an RGT
entry of every link, the PID of a Fabric Port out its own link alone,
every Set RGT has its record and comes before a Set DRT that names its
entry, and, byte by byte against Table 7-137, has every port of the group
primary (Highest Primary Entry the Highest Valid Entry), a Mix Setting of 0
and the first Dynamic Routing Mode the switch supports (Congestion
Avoidance in the mode whose switches do not support Random), the
invariants hold and three more re-scans write nothing; an RGT
entry the switch has with the ports of the group in another order is
adopted, and a DRT entry out one link of the group is written over as the
group. A link of the group that goes down (`test_rgt_isl_down`), the tree's
or another, is taken out of the RGT entries by the first write after it
goes down, the routes then each out the group of what is left (one link
alone: out that port); up again, it is in the group once it is taken back.
Where Set RGT is not in the CEL (`test_rgt_fallback`), the requests and
their order are those of the same fabric with no RGT, and the DRTs are
those of one port an entry; without `--pbr-manage` nothing is written and
no RGT is read; a Set RGT answered Invalid Input leaves that switch's
routes each out one port, and a Get RGT answered Retry Required does not.
A Set RGT left open by a stop ends on one Get RGT of its entry, done or
failed, and is kept if that fails (`test_rgt_journal`). The route
computation and checker of Routing Groups are tested apart
(`test_route_groups`, `test_route_check_groups`).

A switch of its own is asked whose it is at each re-scan. In a line of
three under `--pbr-manage`, the simulator makes another FM the primary FM
of the second (`test_rescan_lost`): the next re-scan sends it 0700h before
anything else, and from then on, counting every command sent, it gets
nothing but 0001h and 0700h through six re-scans, event polls and task
polls, a bind on it fails with nothing sent, nothing reaches the switch
behind it, and no journal record of it is added; a PID binding under way
on it is sent no 0002h (`test_rescan_lost_task`). On a switch reached
along a path (`test_switch_path_task_other`), a bind task under way when
another FM takes it is Interrupted with nothing sent, and a bind or unbind
of another of its vPPBs sends nothing. The simulator resets the
second (`test_rescan_reset`, `sim_reset()`): it is claimed again out the
port with the PID it had, or with a new one when that PID is a port's by
then, and the routes are written again; without `--pbr-manage` it is only
observed. The one request lost is the Identify along the PID it had,
before anything says it was reset. Two switches of its own with one PID
(`test_rescan_pid`): the second is given another with Claim Ownership,
Operation 02h, recorded as `pbr_update_pid`, and the DRTs are then the
routes; with a switch of another FM's no Claim Ownership is sent, whether
it is the second or a third that shares the PID of the two. A PID
the simulator changes on a switch of its own is routed, and the entries for
the PID it had made Invalid. A re-scan asks each switch after the one it
was found behind, though each is reached by its PID along one hop and the
topology lists it first (`test_rescan_order`).

PID bindings are read and resolved, and made with Configure PID Binding.
The simulator's own test is `test_sim_bindings`: the VCSs in Identify Switch Device and Get
Virtual CXL Switch Info, and Get PID Binding byte by byte against Table
7-126. On a fabric of a Host ES and a Downstream ES behind it
(`test_binding_fabric`), Get PID Binding is sent once, to the Downstream ES
along its path, out the port or by its PID, and never to the Host ES; the
vPPB with the Bound PID is resolved to the Downstream ES VCS, which then
has the host of the Host ES VCS, and its bound vPPB is a Connection of that
host; a Get PID Binding answered Background Command Started leaves the
binding unread and the VCS with no host until the next re-scan reads it;
and nothing of a Downstream ES that is another FM's is read or resolved.
The decoding against Table 7-126 with the reserved bits set, the request
(Target VCS, Target vPPB 0), Busy, Retry Required and Unsupported, and
no Get PID Binding for a VCS whose 5200h failed
(`test_pbr_pid_binding`, `test_pbr_pid_binding_unread`), and what is and is
not resolved on fabrics built by hand, with two candidates among them
(`test_pbr_resolve_binding`), are tests of the queue harness.

A bind and an unbind are two Configure PID Binding commands, byte by byte
against Table 7-127 and in the order of Sections 7.7.12.3 and 7.7.11.4.1,
each with its journal record first (`test_pid_bind_steps`); a second step
that fails is undone (`test_pid_bind_undo`); steps run in the background
are followed with 0002h (`test_pid_bind_background`). A step with no
answer (its reply lost, or 0002h lost) is followed with 0002h until the
switch has nothing under way, and only then judged on what it reads;
0002h lost five times ends the task with the outcome not known, nothing
undone and the record open (`test_pid_bind_unanswered`). Nothing is sent
to, or read of, a switch that is no longer reached or is another FM's once
a task has started (`test_pid_bind_unreachable`). Half a binding is
finished with the Host ES step alone, and never undone
(`test_pid_bind_half`). Retry Required is sent again once, a background
operation that ended Success on something else is not the step's, and a
second bind while one runs is `-EBUSY` (`test_pid_bind_answers`). A record
left open at a stop ends on what both switches read, or is kept, with
nothing sent, when a switch is not reached or is another FM's
(`test_pid_bind_journal`). Every refusal of the bind rule is reached, each
for its own reason, with nothing sent (`test_pid_bind_rule`). The latency
and bandwidth computed for the path are in `test_pid_bind_hmat`, and the
mock's Configure PID Binding refuses what the simulator does
(`test_mock_pid_binding`).

A Connection of the host of a Host ES and a device on the Downstream ES
behind it (`test_conn_remote`, an SLD the test puts on a Downstream Edge
Port of the second switch, which the simulator has no device on) is one
Bind vPPB to that switch along its path, byte by byte against Table 7-35,
of the lowest unbound vDSP of the Downstream ES VCS bound to the host's
VCS, VCS 1 of the switch while the host's is VCS 0, with its journal
record; the Connection has the host as its
initiator, and the same `POST` again is that Connection with no command
sent. Before it, each refusal sends nothing at all: without
`--pbr-manage`, without a journal, the switch another FM's, refusing, no longer reached or
incomplete, the Downstream ES VCS bound to no PID, two Downstream ES
VCSs of the host on the switch, a PID binding task of the Downstream ES
VCS under way, and its binding over an ISL that is down. A `DELETE`, or a
`#Cxl.ForceUnbind`, of that Connection sends nothing at all, and writes no
record, without `--pbr-manage`, without a journal, the switch another FM's,
refusing, no longer reached or incomplete. The simulator carries Bind vPPB
out at once.

## Mock Topologies

A mock topology is a JSON file in `mock/`. Whatever is tested on one only
means something if the topology could be a real CXL fabric, so two things
stand between a file and the daemon:

- **The file is read strictly** (`src/mock.c`). A value that is present and
  cannot be used as what it is meant to be is an error: a number that does not
  parse or does not fit its field, a capacity that is not a multiple of
  256 MB, more entries than a list can hold, a device on a switch or port the
  file does not have, an extent outside every region, a key given twice in
  one object, a PID of FFFh. None of these is rounded,
  truncated, dropped or replaced by a default.
- **The topology is checked against the CXL specification**
  (`src/validate.c`). A check that comes from CXL r4.0 names its section or
  table when it fails; the few that are consistency checks of cxl-fmd's own
  model, or its limits, say so. Among them: a port or an LD bound to more
  than one vPPB, an MLD port bound as a whole, an enabled VCS whose USP ID is
  not an upstream port or a Fabric Port, a device on a port whose Connected
  Device Type is another, capacities that do not add up, an MLD with no LDs
  or more than 16, a head of a Multi-Headed device with no LD mapped, DC
  regions and extents that are not aligned, extents of one host that
  overlap, a Shared Extent Sequence out of place, a tag two hosts hold
  through a region that is not Sharable, two devices with one serial
  number, vPPB 0 of an enabled VCS (the USP vPPB, Section 7.1.4, as
  cxl-fmd reads it) bound to anything but its USP, a PBR switch with ports
  or VCSs whose primary FM is not this one, with a primary FM and no PID or
  the PID of its FM, with no DRT, or reached through a switch this FM
  could not send through. Some are only doubtful:
  logged as a warning, and the topology is still valid. Among them, those
  that give a binding no Connection, or an unresolved one: a vPPB bound in
  a VCS that is not enabled, a vPPB bound to an LD of a head that presents
  an MLD (which pool LD that is, is not known, Section 2.5.1), and a head of
  a Multi-Headed device on no switch port and no host cxl-fmd knows.

A topology that fails either is refused: the daemon exits instead of serving
it. To check one without serving it:

```bash
./build/cxl-fmd --mock mock/multi-host-vcs.json --check    # exit status 0: valid
```

`tests/test_mock_topologies.py` (`meson test -C build mock-topologies`) checks
that every topology in `mock/` is valid, and that each rule rejects a topology
that breaks it: every case takes a valid topology, breaks one rule, and
expects the refusal to name it. **A new check needs a case there**, or nothing
shows that it can fail.

The same checks run on a discovered topology, where a failure is a warning in
the log: it says something about the hardware or about discovery, and the
daemon still serves what it found.

## DMTF Redfish Service Validator

The [DMTF Redfish Service Validator](https://github.com/DMTF/Redfish-Service-Validator) validates that cxl-fmd's Redfish responses conform to the official DMTF schemas.

### Running the Validator

The `run_redfish_validator.py` script handles everything automatically:
- Creates a Python virtual environment
- Installs the validator package
- Starts cxl-fmd with a mock topology
- Runs validation against all endpoints
- Reports results

```bash
# Basic usage (uses mock/single-sld.json)
python scripts/run_redfish_validator.py

# Test specific topology
python scripts/run_redfish_validator.py --mock-topology mock/mld-device.json
python scripts/run_redfish_validator.py --mock-topology mock/switch-attached.json

# Save detailed logs
python scripts/run_redfish_validator.py --output-dir ./validator-logs

# Verbose daemon output
python scripts/run_redfish_validator.py --verbose

# Custom build directory
python scripts/run_redfish_validator.py --build-dir build-debug
```

### Command Line Options

| Option | Description |
|--------|-------------|
| `--mock-topology, -m` | Mock topology JSON file (default: mock/single-sld.json) |
| `--build-dir, -b` | Build directory containing cxl-fmd |
| `--output-dir, -o` | Output directory for validator logs |
| `--port, -p` | Port for Redfish service (0 = auto) |
| `--timeout, -t` | Validation timeout in seconds (default: 300) |
| `--verbose, -v` | Show daemon output |

### Validating All Topologies

```bash
# Validate all mock topologies
for f in mock/*.json mock/unit/*.json; do
    echo "=== Validating: $f ==="
    python scripts/run_redfish_validator.py --mock-topology "$f"
done
```

### Exit Codes

| Code | Meaning |
|------|---------|
| 0 | Validation passed |
| 1 | Validation failed (schema errors) |
| 2 | Executable not found |
| 3 | Daemon startup timeout |
| 4 | Other error |

## DMTF Redfish-Protocol-Validator

The [DMTF Redfish-Protocol-Validator](https://github.com/DMTF/Redfish-Protocol-Validator)
checks the protocol of DSP0266: methods, request and response headers,
status codes, error responses, and the security requirements, each
reported as an assertion that passes, fails, warns or is not tested.
`tests/test_protocol_validator.py` runs it, at `PROTOCOL_VALIDATOR_VERSION`,
over each topology in `mock/` and `mock/unit/` (`redfish-protocol-validator`
in the `validator` suite, and the CI validator job). A run takes about 20
seconds; all 23 about 8 minutes.

A run fails on any `FAIL` or `WARN` the table below does not name, and on
an entry of the table the run no longer reports, so that the list cannot
outlive what it excuses (`redfish-protocol-validator-gate` tests this).
Each entry is matched on its assertion, method, status, URI and message.
It fails each because cxl-fmd has no authentication, login sessions,
accounts, roles or TLS, which the maintainer has deferred (see
"Authentication" in [Redfish-API.md](Redfish-API.md)), or because the
validator tests the requirement only through them. The requirement is the
validator's text of it:

| Assertion | Requirement | What cxl-fmd does |
|-----------|-------------|-------------------|
| `PROTO_HTTP_SUPPORTED_METHODS` (POST) | "Services shall support the POST, GET, PATCH, and DELETE HTTP methods." | The validator POSTs only to the Sessions and Accounts collections. cxl-fmd takes POST on its Connections and MemoryChunks collections and on actions (`test_connections.py`, `test_memory_lifecycle.py`, `test_protocol.py`) |
| `REQ_POST_CREATE_TO_MEMBERS_PROP` | "Submitting a POST request to a resource collection is equivalent to submitting the same request to the Members property of that resource collection. Services that support the addition of Members to a resource collection shall support both forms." | Tried on `SessionService/Sessions/Members` only (`404`): cxl-fmd has no sessions. Its own collections that take POST take it on `Members` too (`test_protocol.py`) |
| `REQ_POST_CREATE_VIA_COLLECTION` | "To create a resource, services shall support the POST method on resource collections." | Tried on `SessionService/Sessions` only, which is `405`: no sessions |
| `SEC_REQUIRE_LOGIN_SESSIONS` | "Service shall provide login sessions that conform with this specification." | No sessions: a POST to `SessionService/Sessions` is `405` |
| `SEC_BASIC_AUTH_OVER_HTTPS` | "All requests that use HTTP Basic authentication shall require HTTPS." | No TLS, and no authentication: a request with Basic credentials is served over HTTP |
| `SEC_PRIV_SUPPORT_PREDEFINED_ROLES` (three: Administrator, Operator, ReadOnly) | "Services shall support the Administrator, Operator, and ReadOnly standard roles." | No `AccountService`, accounts or roles |
| `SEC_READ_REQUIRES_AUTH` (each URI it tries) | "Resources shall not be available as unauthenticated, with some exceptions." | No authentication: every GET is served |
| `SEC_WRITE_REQUIRES_AUTH` | "Services shall authenticate all write requests to Redfish resources, with some exceptions." | No authentication; tried as a POST to `SessionService/Sessions`, `405` |

What it reports `NOT_TESTED` does not fail a run. On a mock topology that
is, by what it says it lacks:

- Sessions, accounts and their ETags (deferred): the `PROTO_ETAG_*`
  assertions ("Failed to create an account"), `REQ_HEADERS_IF_MATCH`,
  `RESP_HEADERS_ETAG`, `RESP_HEADERS_X_AUTH_TOKEN`,
  `REQ_POST_CREATE_NOT_IDEMPOTENT`, `REQ_POST_CREATE_URI_IN_LOCATION_HDR`,
  `RESP_HEADERS_LOCATION`, `RESP_HEADERS_WWW_AUTHENTICATE`, and the `SEC_*`
  assertions of sessions, accounts, passwords, privileges, cookies and
  certificates (`SEC_CERTS_CONFORM_X509V3`: the service is not HTTPS).
  `REQ_GET_COLLECTION_COUNT_PROP_*`, `REQ_HEADERS_X_AUTH_TOKEN` and
  `SEC_BOTH_AUTH_TYPES` say no successful GET of
  `/redfish/v1/SessionService/Sessions` was found: the validator GETs
  that collection only through the service root's `SessionService`, which
  cxl-fmd does not serve (it serves the empty collection the service
  root's `Links.Sessions` names, answered `200`).
- The PATCH and DELETE it would make, of an account it could not create:
  `PROTO_HTTP_SUPPORTED_METHODS` (PATCH, DELETE), `REQ_DELETE_METHOD_REQUIRED`,
  `REQ_PATCH_*`, `REQ_HEADERS_CONTENT_TYPE`, `REQ_DATA_MOD_ERRORS`; and
  `RESP_STATUS_BAD_REQUEST` and `RESP_STATUS_INTERNAL_SERVER_ERROR`, which
  look for a `400` or a `500` among the responses to its own requests and
  found none. cxl-fmd's PATCH, DELETE and errors are tested in the api
  suite.
- Optional features cxl-fmd does not provide: `HEAD` ("Services may
  support the HEAD method", DSP0266 Section 7.4: `REQ_HEAD_DIFFERS_FROM_GET`,
  and the `HEAD` half of `RESP_HEADERS_LINK_REL_DESCRIBED_BY`); an OpenAPI
  document (`REQ_HEADERS_ACCEPT`, `RESP_HEADERS_CONTENT_TYPE` for
  `openapi.yaml`); query parameters (`REQ_QUERY_PROTOCOL_FEATURES_SUPPORTED`:
  the service root has no `ProtocolFeaturesSupported`); an EventService,
  with subscriptions and Server-Sent Events (`SERV_EVENT_*`, `SERV_SSE_*`,
  `SEC_SESSION_TERMINATION_SIDE_EFFECTS`); SSDP (`SERV_SSDP_*`: the
  service root has no `UUID`); HTTP redirects
  (`PROTO_REDIRECT_ENFORCES_TARGET_PRIVS`).

The headers it checks that cxl-fmd did not send, and the `OData-Version`
it did not check, are fixed (`Cache-Control`, `Allow` and `Link` on a
`GET`, `412` for an `OData-Version` other than `4.0`; see "Headers" in
[Redfish-API.md](Redfish-API.md)), as is a POST to a collection's
`Members`; `test_protocol.py` tests each without the validator.

## pytest Test Suite

The pytest test suite provides comprehensive API testing against mock topologies.

### Test Files

| File | Description | Tests |
|------|-------------|-------|
| `test_redfish_validator.py` | Basic endpoint accessibility, and the DMTF validator runs | 35 |
| `test_topology_inventory.py` | Device/switch/host/MHD discovery | 102 |
| `test_orchestration.py` | Provisioning on the larger mock topologies | 15 |
| `test_tasks.py` | Binds and unbinds in the background | 10 |
| `test_hot_removal.py` | Devices pulled out of a switch port | 3 |
| `test_event_logs.py` | Event records as log entries | 8 |
| `test_concurrency.py` | Requests served on several threads | 24 |
| `test_memory_lifecycle.py` | Memory chunk CRUD operations | 68 |
| `test_allocation_model.py` | Sequences of allocations and frees against a model of the test's own: the chunks of a memory domain against a bitmap, the adds and releases of a Dynamic Capacity region against a budget | 7 |
| `test_connections.py` | Connection management | 80 |
| `test_cxl_business_rules.py` | CXL-specific rules (VCS, LD limits, health) | 34 |
| `test_error_handling.py` | Error responses (404, 400, 409) | 31 |
| `test_fuzzing.py` | Input fuzzing and boundary tests | 28 |
| `test_adversarial.py` | Security and adversarial tests | 59 |
| `test_dcd.py` | Dynamic capacity, the tasks of an add or a release, and when each DC read was made | 116 |
| `test_mock_topologies.py` | The mock topologies, and the checker refusing invalid ones | 219 |
| `test_manpage.py` | The man page against `--help`, the settings of the configuration file in its CONFIGURATION FILE section, and the README's table of options against `--help` | 7 |
| `test_lock_file.py` | A second cxl-fmd with the same lock file exits; the default lock file, taken before discovery | 9 |
| `test_journal.py` | The operation journal: a bind under way served again under its Task Id after a restart, a mock Dynamic Capacity add not answered kept waiting after one, one daemon per state directory, a journal of another version refused | 6 |
| `test_kill_points.py` | The kill-point sweep: the daemon killed at each step of its journal I/O during each journaled operation a mock can be asked for, and during a start, then started again: an answer kept, no task or hold without the other, no start refused, a journal of whole lines, the request made again; and the installed daemon free of kill points | 16 |
| `test_config_file.py` | The configuration file: its port served, the command line overriding it, every setting taken and the set of settings that of `--help`, unknown keys, command-line-only keys, wrong types, values out of range refused with the command line's message, the two ends of the `--event-poll` range taken and a value past it, or past a long, named, syntax errors and duplicate keys placed, a file `--config` names that is not there, a default one that need not be, files others can write, of another owner or that are not regular refused, an unknown option reported once, an argument that is no option refused, the last `--config` the one read, the transports of the command line replacing the file's, the checks across options on the two together, `--pbr-manage`, `lock-file` and `state-dir` of the file used, relative paths refused, `--help` not reading it, `--check` reporting it, and `docs/cxl-fmd.conf.example` naming every setting and valid | 115 |
| `test_pbr_options.py` | `--pbr-manage`, `--fm-pid`, `--pbr-pids` and `--no-pbr`: the values refused, `--check` managing nothing, and the FM UUID drawn once, kept across restarts, and a malformed one refusing the start | 83 |
| `test_unit_topologies.py` | 7 combinations of attachment and device type | 83 |
| `test_mock_bindings.py` | The mock switch's bind and unbind outcomes, and binds made outside cxl-fmd | 29 |
| `test_mock_faults.py` | `faults` of a mock topology: each command a mock stands in for answered with a return code, not answered, carried out with its response lost, answered with a short response or answered late, the reads among them that fail, and what cxl-fmd makes of each, what it marks as not read until it is and the reads it counts; the entries the loader refuses, and the table of commands in `docs/mock-topology.md` against the loader, for every opcode and a component of each kind | 219 |
| `test_conditions.py` | `Status.Conditions` from Get Health Info, and the `CxlHealth` registry | 20 |
| `test_pbr_fabric.py` | A PBR fabric as it is served from the mock topologies that have one: a switch with no primary FM or another's only observed, with no ports and no VCSs, its own read, and the FM of the topology as the identity; the PID targets of a switch from the `pids` of its ports, unassigned where a port has none, and what each end of a link of `links` received, with the two ends of every link naming each other; a Downstream ES VCS with no host, its Fabric Port and its targets; the role of a VCS and the PID binding of a Downstream ES VCS, the VCS a vPPB bound to a PID leads to, the Zone of a Host ES VCS with the switch and the targets of the Downstream ES VCS bound to it, and a vPPB bound in that VCS a Connection of the Host ES's host, none of which is so when the binding is missing or unbound; their shapes against `Port.v1_20_0` and `Switch.v1_11_0`; `#Cxl.BindPID` and `#Cxl.UnbindPID` of a vDSP with `--pbr-manage`: their ActionInfo, a task whose monitor is 204 and the binding then resolved, in the background too, 400 for a parameter missing or out of range and for a binding the bind rule refuses, `ActionNotSupported` without `--pbr-manage`, a second step that fails (`pbr_faults`) undone, a first refused Busy at once, half a binding finished with the Host ES step alone, 409 for a second bind while one runs and 503 for one the switch is Busy for, and the latency and bandwidth computed when they are left out, the latency only with `--pbr-isl-latency-ns`; a Connection of the host and the SLD on the Downstream ES with `--pbr-manage`, bound in the Downstream ES VCS (201, then 200), named after that VCS when its ID is not the host's VCS's, and 200 for one bound there already, 400 without `--pbr-manage` and when that VCS is bound to no PID, nothing bound; its `DELETE` 204 with `--pbr-manage`, and 400 without, the vPPB still bound | 57 |
| `test_oem_schema.py` | Every `Oem.Cxl` object and Oem action against cxl-fmd's Oem schema `Cxl_v1.xml`, and `Oem.Cxl.PBR` of a PBR switch, of a port and of a VCS of one, and `Links.Oem.Cxl` of a vPPB, from the mock topologies and as the discovery harness has it served | 13 |
| `test_protocol_validator.py` | The DMTF Redfish-Protocol-Validator over every mock topology, and what fails a run of it | 27 |
| `test_protocol.py` | Query parameters, methods a resource does not take (`405`, `Allow`), conditional requests, and the request and response headers the Protocol Validator checks | 95 |
| `test_bound_actions.py` | Security actions, Scan Media and Reset PPB of what a binding exposes | 11 |
| `test_ld_security.py` | The security actions of a `CXLLogicalDevice` | 15 |
| `test_health.py` | Status from Get Health Info, the same in every view of a device | 14 |
| `test_errors.py` | Error responses and their `@Message.ExtendedInfo` | 11 |
| `test_docs.py` | What the docs must keep saying, `schema/dmtf/json-schema`, and this table against collection | 10 |
| `test_range_type.py` | `AddressRangeType` of a `MemoryChunk`, the same in every view | 7 |
| `test_mctp_restricted.py` | Commands not sent as MCTP messages unless `--allow-mctp-restricted` | 5 |
| `test_partition_bound.py` | `PATCH` of a `Memory` refused while a binding exposes the device or LD | 9 |
| `test_qemu.py` | cxl-fmd on QEMU's CXL devices, from scripts/qemu, and on a PBR switch only observed, then claimed with `--pbr-manage` (skipped without a guest) | 11 |
| **Total** | | **1711** |

The counts are those of `pytest --collect-only -q tests`: a module added
without a row, a count that drifts or a Total that does not add up fails
`test_docs.py::test_testing_md_counts_match_collection`, so a commit that
adds or removes a test edits its row.

### Running Tests

```bash
# Run all tests
pytest tests/ -v

# Run specific test file
pytest tests/test_connections.py -v

# Run specific test class
pytest tests/test_topology_inventory.py::TestSwitchInventory -v

# Run tests matching pattern
pytest tests/ -k "MHD" -v
pytest tests/ -k "connection" -v

# Run with specific topology marker
pytest tests/ -m "mock_topology" -v

# Skip slow tests
pytest tests/ -m "not slow" -v

# Show test durations
pytest tests/ -v --durations=10
```

### Test Fixtures

The `conftest.py` provides these fixtures:

#### `cxl_fmd_daemon`

Starts cxl-fmd with a mock topology and provides connection info:

```python
def test_example(cxl_fmd_daemon):
    url = cxl_fmd_daemon['url']
    # daemon auto-starts and stops
```

#### `api_client`

HTTP client with JSON handling:

```python
def test_get_chassis(api_client):
    status, data = api_client.get("/redfish/v1/Chassis")
    assert status == 200
    assert "Members" in data

def test_create_chunk(api_client):
    status, data, location = api_client.post(
        "/redfish/v1/Chassis/dev0/MemoryDomains/dom0/MemoryChunks",
        {"AddressRangeType": "PMEM", "MemoryChunkSizeMiB": 1024}
    )
    assert status == 201
```

### Custom Markers

Use markers to customize test behavior:

```python
@pytest.mark.mock_topology("mock/mld-device.json")
def test_mld_specific(api_client):
    # Uses MLD topology instead of default
    pass

@pytest.mark.slow
def test_expensive_operation(api_client):
    # Can be skipped with -m "not slow"
    pass
```

### Test Categories

#### Discovery Tests
Verify correct resource hierarchy after topology loading:
- Chassis collection and members
- PCIe devices and CXL logical devices
- Switch ports and VCS configuration
- Host systems and endpoints

#### Memory Lifecycle Tests
Test dynamic memory management:
- Initial chunk discovery
- DELETE existing chunks
- POST new chunks with various sizes
- Capacity constraint enforcement
- InterleaveSets for MLD chunks

#### Connection Tests
Test host-to-device binding:
- Connections of vPPBs bound before cxl-fmd started, and of direct-attached
  links, with their IDs, targets, chunks and host MemoryDomains
- POST of a free target binds (201, or 202 and a Task); a repeated POST is
  200 with the same Connection, or 202 with the same Task while it binds
- POST validation: one initiator and one target, chunks of the target on
  one LD, `AccessCapabilities` `Read` and `Write` only (400)
- DELETE unbinds whoever made the binding (option 1h), a direct-attached
  Connection is 405, and `#Cxl.ForceUnbind` sends option 2h
- Elsewhere: a stale ID is 404 after a bind made outside cxl-fmd
  (`test_mock_bindings.py`), and IDs and `Oem.Cxl.Origin` across a
  restart of the daemon (`test_orchestration.py`)
- System MemoryDomains updates
- Error handling for invalid endpoints

#### Error Handling Tests
Verify proper error responses:
- 404 for non-existent resources
- 400 for malformed requests
- 409 for capacity conflicts
- Proper error JSON structure

#### Adversarial Tests
Security and robustness testing:
- Concurrent request handling
- Long strings and buffer limits
- Special characters (null, unicode, format strings)
- HTTP protocol abuse
- JSON edge cases
- Resource exhaustion
- Integer overflow
- Malformed resource IDs

## QEMU Testing

QEMU testing validates cxl-fmd against emulated CXL hardware without requiring physical devices.

The guest only starts cxl-fmd. The tests, `tests/qemu/test_qemu.py`, run on
the host with pytest, against the guest's port 8080, which QEMU's user
network forwards to a free port on 127.0.0.1. They check the devices QEMU was
told to emulate (their serial numbers, capacities, the switch and its
downstream ports), that every link from the service root resolves, and run
the DMTF Redfish Service Validator. When they are over, the host tells the
guest, on its second serial port, to stop cxl-fmd: a cxl-fmd that crashed or
did not shut down cleanly fails the run even if every test passed. Under
`meson test`, with no guest, these tests are skipped.

What the tests expect of each script is `TOPOLOGIES` in
`tests/qemu/test_qemu.py`: a change to a script's QEMU devices changes it.

On a failure the work directory, with the guest's console (`serial.log`) and
QEMU's output (`qemu.log`), is kept and named; `KEEP_WORKDIR=1` keeps it
always.

### Prerequisites

- QEMU with CXL support (cxl-type3 device) and user networking
- Linux kernel with CXL support and `CONFIG_VIRTIO_NET=y`
- KVM enabled
- python3 with pytest and requests on the host (`tests/requirements-test.txt`)

### ioctl Transport Test

Tests cxl-fmd's ioctl-based discovery against QEMU CXL Type3 devices.

```bash
./scripts/qemu/qemu-cxl-test.sh --kernel /boot/vmlinuz-$(uname -r)
```

#### What It Does

1. Builds cxl-fmd
2. Creates minimal initramfs with cxl-fmd
3. Boots QEMU with:
   - Two CXL Type3 memory devices (256MB + 512MB)
   - CXL host bridge and root ports
4. Waits for both memory devices, then runs cxl-fmd with `--ioctl` discovery
5. Runs `tests/qemu` on the host (topology `ioctl`)
6. Stops cxl-fmd, and reports PASS when the tests passed and cxl-fmd exited 0

#### Options

| Option | Description |
|--------|-------------|
| `--kernel, -k` | Path to kernel bzImage (required) |
| `--qemu, -q` | Path to QEMU binary |
| `--timeout, -t` | Seconds for cxl-fmd to be ready (default: 120) |
| `--verbose, -v` | Verbose output |

#### QEMU Topology

```
pxb-cxl (CXL host bridge)
├── cxl-rp (root port 0)
│   └── cxl-type3 (256MB volatile)
└── cxl-rp (root port 1)
    └── cxl-type3 (512MB volatile)
```

### MCTP Transport Test

Tests cxl-fmd's MCTP-based discovery against QEMU CXL switch topology with I2C MCTP transport.

```bash
./scripts/qemu/qemu-mctp-test.sh --kernel /boot/vmlinuz-$(uname -r)
```

#### Additional Requirements

- QEMU with CXL switch support (cxl-upstream, cxl-downstream)
- QEMU with i2c_mctp_cxl device support
- Kernel with MCTP and aspeed-i2c support:
  ```
  CONFIG_MCTP=y
  CONFIG_MCTP_TRANSPORT_I2C=y
  CONFIG_I2C_ASPEED=y
  ```
- mctp-tools (mctp, mctpd)
- D-Bus (dbus-daemon)

#### What It Does

1. Builds cxl-fmd with codeconstruct mctpd support
2. Creates initramfs with MCTP tools and D-Bus
3. Boots QEMU with:
   - CXL switch with upstream port
   - Two CXL Type3 devices on downstream ports
   - I2C MCTP transport via aspeed-i2c
4. Configures MCTP network and endpoint IDs
5. Runs cxl-fmd with `--mctp` discovery
6. Runs `tests/qemu` on the host (topology `mctp`)
7. Stops cxl-fmd, and reports PASS when the tests passed and cxl-fmd exited 0

#### QEMU Topology

```
pxb-cxl (CXL host bridge)
└── cxl-rp (root port)
    └── cxl-upstream (switch)
        ├── cxl-downstream port 0 → cxl-type3 (256MB)
        ├── cxl-downstream port 1 → virtio-rng
        └── cxl-downstream port 2 → cxl-type3 (512MB)

aspeed.i2c.bus.0 (MCTP transport)
├── i2c_mctp_cxl @ 0x4 → switch (EID 8)
├── i2c_mctp_cxl @ 0x5 → type3-1 (EID 9)
└── i2c_mctp_cxl @ 0x6 → type3-2 (EID 10)
```

#### MCTP Configuration

| Component | I2C Address | EID |
|-----------|-------------|-----|
| Local (cxl-fmd) | - | 50 |
| Switch | 0x4 | 8 |
| Type3 Device 1 | 0x5 | 9 |
| Type3 Device 2 | 0x6 | 10 |

### PBR Switch Test

Tests cxl-fmd against a QEMU PBR switch (CXL r4.0 Section 7.7): what it
observes of a switch with no primary Fabric Manager, and that with
`--pbr-manage` it claims the switch, which then takes the commands it
refused before.

```bash
./scripts/qemu/qemu-mctp-test.sh --pbr --kernel bzImage \
    --qemu ~/qemu/build/qemu-system-x86_64
```

QEMU upstream has no PBR switch. The `cxl-pbr-switch` device, which gives a
switch Identify PBR Component (0700h), Claim Ownership (0701h) and Read
CDAT (0702h) and refuses an FM that is not its primary every other command
(Section 7.7.12.2), and the `usb-cxl-mctp` device, an MCTP-over-USB CCI that
the PBR switch takes requests on, are on the branch `cxl-pbr-mctp-usb-test`.
That branch has no `i2c_mctp_cxl`, so the switch is reached over USB.
The script checks that the QEMU it is given has both. Nothing of this runs
under `meson test`: without a guest the tests are skipped.

#### Additional Requirements

- QEMU with the `cxl-pbr-switch` and `usb-cxl-mctp` devices (it needs no
  `i2c_mctp_cxl`)
- Kernel with MCTP over USB and EHCI, instead of MCTP over I2C:
  ```
  CONFIG_MCTP=y
  CONFIG_MCTP_TRANSPORT_USB=y
  CONFIG_USB_EHCI_HCD=y
  CONFIG_USB_EHCI_PCI=y
  ```
- mctp-tools (mctp, mctpd) and D-Bus, as for the MCTP test

#### What It Does

1. Builds cxl-fmd and the initramfs as the MCTP test does
2. Boots QEMU with the topology below. The guest brings the MCTP-over-USB
   interface up and has mctpd set up its endpoint (`SetupEndpoint`), then
   runs cxl-fmd with `--mctp` only. Runs `tests/qemu` on the host
   (topology `pbr`): the switch is served as it answered Identify PBR
   Component, with no PID and no Fabric Manager, `Unowned`, and with no
   ports and no VCSs, as nothing else is sent to it
3. Boots the same QEMU again, so that the switch is nobody's again, and
   runs cxl-fmd with `--pbr-manage --fm-pid 0x001`. Runs `tests/qemu`
   (topology `pbr-manage`): the switch is `Self`, with the PID 002h the
   claim assigned it and this Fabric Manager as its primary, and its ports
   are served (Identify Switch Device and Get Physical Port State answered)
4. Restarts cxl-fmd in that guest, with the same state directory, so the
   same FM UUID and journal, and runs `tests/qemu` (topology `pbr-manage`)
   again. The switch is recognised as this Fabric Manager's by its Primary
   FM UUID, and claimed no second time (`check_claimed_once`): the console
   has one Claim Ownership (Operation 00h) in all, one claim ended with the
   switch its own, one FM UUID made and the same in both runs, and the
   switch this Fabric Manager's in both. The journal's `pbr_claim` record
   is not looked at: each start-up writes the journal again, once discovery
   is over, with only the operations not ended, which a claim that ended
   is not; the discovery tests check the record
5. Reports PASS when both runs passed, the second with its restart, and
   cxl-fmd exited 0 each time. The work directory has the logs of each in
   `observe/` and `manage/`

What needs the PBR Switch command set (57xxh: the routing tables, the PID
targets) is checked only when the switch has it. A switch that fails a 57xxh
command cxl-fmd reads it with is served `Incomplete`, with that command as
its `LastError`, and `test_pbr_switch_commands` is then skipped with that
reason: the check is of what the switch answered in the run, not of a QEMU
version. The switch of `cxl-pbr-mctp-usb-test` has none on its MCTP CCI:
its Command Effects Log does not list them, and it answers Identify PBR
Switch (5700h) Unsupported, so it stays `Owned` once claimed. A QEMU whose
PBR switch has the set on that CCI answers them: cxl-fmd reads the switch,
its `State` goes past `Owned` to `Read`, and `test_pbr_switch_commands`
runs. `test_pbr_switch_claimed` takes any `State` from `Owned` on, in the
order of the steps cxl-fmd has (`enum fmd_pbr_state`).

The switch's MCTP CCI on that branch has no Get Virtual CXL Switch Info
(5200h), so no VCS is served, and no host. There is no Type 3 device: its
MCTP CCI answers no Identify Memory Device, and the switch reports one on
its port as an MLD. So the design's check that the Type 3s behind the
switch are found with `--pbr-manage`, and not without it (their tunnel,
5300h, is a command the switch refuses an FM that is not its primary), is
not made: a known gap until the branch's Type 3 answers over MCTP.

#### QEMU Topology

```
cxl-pbr-switch (sn 0x5000), the PBR switch of us0
pxb-cxl (CXL host bridge)
└── cxl-rp (root port)
    └── cxl-upstream us0 (port 2, sn 1234, pbr-switch=pbr0)
        ├── cxl-downstream port 0 (nothing on it)
        └── cxl-downstream port 1 → virtio-rng

usb-ehci (MCTP transport)
└── usb-cxl-mctp → us0
```

## Memory Safety Testing

### Address Sanitizer (ASan)

Build with ASan to detect memory errors:

```bash
# Configure with sanitizers
meson setup build-asan -Db_sanitize=address,undefined -Db_lundef=false

# Build
meson compile -C build-asan

# Run tests (ASan is automatic)
pytest tests/ -v
```

ASan detects:
- Buffer overflows
- Use-after-free
- Memory leaks
- Undefined behavior

### Valgrind

Run with Valgrind for detailed memory analysis:

```bash
# Start daemon under Valgrind
valgrind --leak-check=full --show-leak-kinds=all \
    ./build/cxl-fmd --mock mock/single-sld.json -v &

# Run tests
pytest tests/test_redfish_validator.py -v

# Stop daemon and check output
kill %1
```

### Valgrind Test Script

```bash
#!/bin/bash
for topology in mock/unit/*.json; do
    name=$(basename "$topology" .json)
    echo "Testing: $name"

    valgrind --leak-check=full --error-exitcode=1 \
        ./build/cxl-fmd --mock "$topology" &
    PID=$!
    sleep 2

    curl -s http://localhost:8080/redfish/v1 > /dev/null
    kill $PID 2>/dev/null
    wait $PID 2>/dev/null

    [ $? -eq 0 ] && echo "  OK" || echo "  LEAK DETECTED"
done
```

## Continuous Integration

`.github/workflows/ci.yml` runs on every push to `main` and on pull requests.
Nothing in it needs hardware:

| Job | What it runs |
|-----|--------------|
| Build and test (gcc, clang) | A warnings-as-errors build, `--check` on every topology in `mock/`, then `meson test`: the discovery harness, the mock topology checks and the pytest suites |
| ASan and UBSan | The same `meson test` on a build with `-Db_sanitize=address,undefined` |
| TSan | The same `meson test` on a build with `-Db_sanitize=thread` |

The pytest fixture that starts the daemon fails the test if the daemon exits
during it, or does not shut down with status 0 afterwards. A crash, a failed
assertion or a sanitizer report in the daemon is therefore a test failure,
even when every request the test made was answered; under the sanitizer job
that includes memory the daemon still holds at exit.

The HTTP server serves requests on a pool of threads (`-N`, `--threads`,
8 by default). Requests that only read
(GET) run together; a request that changes the fabric, and the event loop when
it brings dynamic capacity up to date, has it exclusively (`fabric_lock` in
`struct fmd_ctx`). `tests/test_concurrency.py` sends requests at once, and
under the TSan job a data race anywhere in the daemon fails the test that was
running. Its `TestStress` and `TestStressInTheBackground` send rounds of
POSTs and DELETEs of the same and of different targets at once, and check
that each 201 sent one Bind vPPB and each 204 one Unbind vPPB, that no LD or
vPPB is bound twice, and that no bind or unbind is left under way.

To run what CI runs:

```bash
meson setup build -Dtests=enabled -Dwerror=true && meson test -C build
CC=clang meson setup build-asan -Dtests=enabled \
    -Db_sanitize=address,undefined -Db_lundef=false
ASAN_OPTIONS=detect_leaks=1 meson test -C build-asan --timeout-multiplier 4
```

## Troubleshooting

### Daemon Won't Start

```bash
# Check if port is in use
lsof -i :8080

# Try different port
./build/cxl-fmd --mock mock/single-sld.json --port 8081

# Enable verbose logging
./build/cxl-fmd --mock mock/single-sld.json -vv
```

### Tests Timeout

```bash
# Increase timeout
pytest tests/ -v --timeout=120

# Run single test for debugging
pytest tests/test_connections.py::TestConnectionLifecycle::test_create_basic_connection -v -s
```

### QEMU Test Fails

```bash
# Check QEMU CXL support
qemu-system-x86_64 -device help | grep cxl

# Check kernel CXL support
zcat /proc/config.gz | grep CXL

# Run with verbose output
./scripts/qemu/qemu-cxl-test.sh --kernel /boot/vmlinuz -v

# The guest's console, cxl-fmd's log in it, of the failed run
less /tmp/cxl-fmd-qemu-test.*/serial.log
```

### Validator Reports Failures

```bash
# Save detailed logs
python scripts/run_redfish_validator.py --output-dir ./logs

# Check specific endpoint
curl -s http://localhost:8080/redfish/v1/Chassis | jq

# Compare against schema
cat schema/dmtf/json-schema/Chassis.v1_29_0.json | jq
```

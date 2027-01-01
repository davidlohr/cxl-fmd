# Mock topologies

Each file here is a CXL fabric that `cxl-fmd --mock FILE` serves in place of
hardware. Every one is read strictly and checked against the CXL specification
before it is served (see *Mock Topologies* in [docs/testing.md](../docs/testing.md)):
`cxl-fmd --mock FILE --check` says whether a file is valid, and
`meson test -C build mock-topologies` checks all of them.

## What each topology is for

From the simplest to the largest. "Bound" is what the hosts already have;
"unbound" is what an orchestrator can still give them.

| File | Fabric | Use it for |
|------|--------|-----------|
| `single-sld.json` | One SLD, no switch | The smallest case |
| `multi-device.json` | Three SLDs, no switch | Several devices on one host |
| `degraded-device.json` | Seven SLDs, each in a different health or media state | Status reporting |
| `mld-device.json` | Four MLDs (3, 4, 4 and 16 LDs) and an SLD, no switch | LD inventory, LD allocations, granularity, QoS |
| `mhd-device.json` | Four Multi-Headed devices, each head to a host of its own | MH-SLD, MH-MLD, heads of mixed presentation, pool LDs mapped to no head |
| `dcd-device.json` | An SLD and an MLD with dynamic capacity, no switch | DC regions, extents, add and release, tags, a Sharable region |
| `dcd-shared-perhost.json` | A three-host MLD with dynamic capacity whose hosts see its regions at different DPAs, no switch | Shared capacity at a different DPA on each host, the same DPA on two hosts, capacity only an FM reference keeps, an add no host has answered |
| `dcd-prescriptive-release.json` | A two-host MLD with dynamic capacity that releases Prescriptive only, no switch | DELETE of shared capacity on a device with no Tag-based release |
| `switch-attached.json` | One switch, one host: five SLDs and an MLD, two ports empty | A single VCS |
| `multi-host-vcs.json` | One switch, two hosts: three SLDs and an MLD, everything bound | Two VCSs sharing an MLD by LD |
| `fm-boots-first.json` | One switch, two hosts: two SLDs, an MLD, an empty port, a PCIe device; **nothing bound** | Where an orchestrator starts (Section 7.2.1.2) |
| `background-bind.json` | `fm-boots-first.json` with a switch that takes 1.5 s over a bind or unbind | Binds and unbinds in the background: 202 Accepted, tasks, a switch that is busy |
| `hot-removal.json` | `fm-boots-first.json` with `sld_0`, then `mld_0`, pulled out of their switch ports, one each time the daemon is sent `SIGUSR1` | Devices removed from a switch, and what becomes of their connections |
| `event-logs.json` | `multi-host-vcs.json` with records in the event logs of the switch and of two devices | CXL event records as Redfish log entries |
| `switch-dcd.json` | One switch, two hosts: an MLD and an SLD with dynamic capacity | Dynamic capacity through a switch, an extent shared by two hosts |
| `pbr-unmanaged.json` | One PBR switch with no primary Fabric Manager: no ports, no VCSs | A PBR switch that is only observed (`Unowned`) |
| `pbr-foreign.json` | Two PBR switches: one of this Fabric Manager's with a host, an SLD and a Fabric Port, and behind that port one of another Fabric Manager's | Whose a PBR switch is (`Self`, `OtherFM`), and what is served of each |
| `pbr-fabric.json` | Three PBR switches of this Fabric Manager's in a line, the first two on two parallel links: a host and an SLD on the first, an SLD and a Downstream ES VCS on the last, bound to the host, every port with its PID | The PID targets of a switch, the link partner of each end of an Inter-Switch Link, a vPPB bound to a PID and the Downstream ES VCS it leads to |
| `large-fabric.json` | Two switches, six hosts: six SLDs, MLDs of 4, 8 and 16 LDs; bound and unbound capacity; links down and training | Scale, more than one switch, partly provisioned pools |
| `unit/unit-direct-*.json`, `unit/unit-switch-{sld,mld}.json` | One device each | One device type at a time |
| `unit/unit-switch-mhsld.json` | One switch, two hosts: an MH-SLD with each head on a port of its own | A Multi-Headed device through a switch |

## What a fabric is

The checker enforces these; they are also what to keep to when writing a new
topology. Section and table numbers are CXL r4.0. What is cxl-fmd's own model
or reading, not the specification's, says so.

- **Hosts and switches (cxl-fmd's model).** cxl-fmd models the hierarchy of
  each VCS as a host: a VCS "Includes entities within the physical switch
  belonging to a single VH" (glossary), a VH being "Everything from the CXL RP
  down". So a host is on one VCS of one switch, through that VCS's upstream
  port, and is given only devices on that switch. The specification does not
  limit a machine to one VCS or one switch: a machine with several root
  ports, on several VCSs or switches, appears as several hosts.
- **SLD ports.** A port with an SLD is bound to only one VCS, as a whole
  (Section 7.2.3.1). "The Fabric Manager can bind any unused physical port to
  the unbound vPPB."
- **MLD ports.** An MLD has up to 16 LDs for hosts and one for the FM
  (Section 2.4). Its port is bound by LD: each LD to one host, or to none, in
  which case it is FM-owned (Section 7.3.4). The LDs of one MLD can be on
  different VCSs.
- **Multi-Headed devices.** A head is a CXL port of the device, on a host or
  on a switch port of its own. Each LD is mapped to at most one head and each
  head has 1 to 16 LDs; a head with one LD presents an SLD, with more an MLD
  (Section 2.5). The port a head is on sees what the head presents.
- **PBR switches.** A PBR switch names the Fabric Manager registered as its
  primary by a PID and a UUID (Table 8-303), and "A PBR device shall accept
  only the following commands from an FM that is not registered as the
  primary FM: Identify, Get Supported Logs, Get Log, Identify PBR Component,
  Claim Ownership" (Section 7.7.12.2). So a switch whose `owner` is not
  `self` has no ports and no VCSs: cxl-fmd could not have read them. A switch
  with a primary FM has a PID, which Claim Ownership assigns with the
  registration (Section 8.2.10.8.2), and that PID is not the FM's: an FM
  consumes a PID of its own (Section 7.7.6.5). Its own switch has at least
  one DRT (Table 7-114). A switch behind another (`reached_through`) is
  behind a Fabric Port of a switch of this FM's, as only the primary FM of a
  switch is told what is on its ports and sends through them, and is reached
  from the switch the FM is on (cxl-fmd's reading and model).
- **PIDs and links of a PBR fabric.** Each port of a switch of this FM's is
  a PID target (Get PID Target List, Table 7-122), with the `pids` the file
  gives it. A PID is a destination, so no two things have one: a switch, an
  FM, a port. Section 7.7.13.4 has the exceptions and the limits: "A fabric
  port may be assigned one PID that can be shared among multiple fabric
  ports" (cxl-fmd reads: of one switch), "A Downstream Edge Port may be
  assigned one PID that must be unique", "A Host Edge Port may be assigned
  more than one PID, each of which must be unique". A Downstream Edge Port
  with several PIDs is only warned of, as Section 7.7.6.5 has "A DSP usually
  has one PID but may be assigned multiple PIDs when needed for CacheID or
  BI-ID translation". A vPPB has no PID of its own ("vDSPs and vUSPs are
  never assigned PIDs", Section 7.7.6.4); one that is bound to a PID is
  bound to "the PID of the desired Downstream ES FPort" (Section 7.7.12.3),
  a Fabric Port of another switch, but for vPPB 0, the USP vPPB whatever
  the state of its VCS, which is bound to a PID only as the vUSP of a
  Downstream ES VCS, to "the PID of the Host edge port", a Host Edge Port
  of another switch. A link (`links`) joins a Fabric Port to
  one of another switch: "PBR FPort may be connected only to a PBR FPort of
  a different PBR switch" (Section 7.7.5), and a port is one end of one
  link. An MLD on a port of a PBR switch is warned of: "MLDs are not
  supported by PBR switches" (Section 14.7.4.1).
- **PID bindings.** A mock PBR switch carries out Configure PID Binding
  (5706h) of `#Cxl.BindPID` and `#Cxl.UnbindPID` on what the file gave it,
  and `pbr_faults` has it answer one with a return code instead (see
  [docs/mock-topology.md](../docs/mock-topology.md)); so does `faults`,
  for this command and the others of the table there. What it does is
  cxl-fmd's reading of Table 7-127: a Downstream ES VCS is bound whole, by
  its PID binding, and another VCS by the vPPB Target vPPB names.
- **Dynamic capacity.** The Host ID of an LD-FAM device is the LD-ID of the
  host interface (Table 7-66). On a Multi-Headed device cxl-fmd takes it to be
  the pool LD index; the specification does not say (see
  [docs/DCD-FM-API.md](../docs/DCD-FM-API.md)). An extent is one host's, in
  that host's DPA space: "The DPA ranges exposed by the device to each host are
  independent of one another" (Section 9.13.3). It lies in a region of its
  host, aligned to its block size. Capacity several hosts share is one extent
  of each, with the same Tag, and only in a Sharable region (Sections 7.6.7.6.5
  and 9.13.3.2). A region may be at a different DPA on each host
  (`host_base_mb`, the mock's means). Capacity an FM reference keeps that no
  host holds is no extent: it is a row of the 5608h tag list only.

## Not represented

- **A head that presents an MLD, on a switch port.** A head is a CXL port of
  the device, so each head of a Multi-Headed device is on a port of its own:
  a head gives its `parent_switch` and `parent_port`, and the device itself is
  on no port. A head that presents an SLD is bound as a whole port, like any
  SLD. A head that presents an MLD is bound by LD, with LD-IDs "relative to
  that head" (Section 2.5.1), and no command reports which LD of the pool each
  of them is: such a head on a switch is refused when the file is loaded.
  MH-MLDs are represented with their heads on hosts, in `mhd-device.json`.
- **Where the heads of a discovered Multi-Headed device are.** This is a
  property of mock topologies only. Get Head Info gives the port number of a
  head as the device sees it, not the switch port it is plugged into, so on
  hardware a head is not placed on a port.
- **A PBR fabric as cxl-fmd would bring it up.** A topology says whose each
  PBR switch is (`fm`, and `pbr` of a switch), through which switch it is
  reached, the PIDs of its ports (`pids`) and the links between Fabric Ports
  (`links`) and the PID binding of a Downstream ES VCS (`pid_binding`), and
  that is all: no routing tables. Nothing is claimed, assigned or routed in a mock, with
  `--pbr-manage` or without.
- **G-FAM devices.**
- **Cascaded switches.**
- **A bind or unbind that fails in the background.** `background-bind.json`
  has a switch that takes its time and then succeeds. One that fails is tested
  against Background Operation Status answers in `tests/discovery-tests.c`.

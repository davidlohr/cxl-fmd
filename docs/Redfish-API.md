# Redfish API Reference

This document describes the CXL to Redfish mapping implemented by cxl-fmd, based on [DMTF DSP0288 v1.4.0](https://www.dmtf.org/dsp/DSP0288) (CXL to Redfish Mapping Specification).

DSP0288 v1.4.0 does not cover the FM-API DCD Management (56h) or MHD (55h) command sets. The DCD mapping cxl-fmd implements (Table 3) is in [DCD-FM-API.md](DCD-FM-API.md).

## Quick Start

Start cxl-fmd with a mock topology:

```bash
./build/cxl-fmd --mock mock/single-sld.json -v
```

Test basic endpoints:

```bash
# Service root
curl -s http://localhost:8080/redfish/v1 | jq

# List CXL devices
curl -s http://localhost:8080/redfish/v1/Chassis | jq

# Get device details
curl -s http://localhost:8080/redfish/v1/Chassis/cxl_mem0 | jq

# Get logical devices
curl -s http://localhost:8080/redfish/v1/Chassis/cxl_mem0/PCIeDevices/cxl_mem0/CXLLogicalDevices | jq

# Get memory domain
curl -s http://localhost:8080/redfish/v1/Chassis/cxl_mem0/MemoryDomains/cxl_mem0_domain0 | jq

# List memory chunks
curl -s http://localhost:8080/redfish/v1/Chassis/cxl_mem0/MemoryDomains/cxl_mem0_domain0/MemoryChunks | jq
```

For switch topologies:

```bash
./build/cxl-fmd --mock mock/switch-attached.json -v

# List switches
curl -s http://localhost:8080/redfish/v1/Fabrics/CXL/Switches | jq

# Get VCS configuration
curl -s http://localhost:8080/redfish/v1/Fabrics/CXL/Switches/switch_0/VCSs/0 | jq

# List connections
curl -s http://localhost:8080/redfish/v1/Fabrics/CXL/Connections | jq
```

## Authentication

cxl-fmd does not currently implement authentication, nor TLS, and it listens on every interface: the maintainer has deferred all three (Known Gaps, item 13). All endpoints are accessible without credentials, and credentials that are sent are not checked. Only the `Sessions` collection, `/redfish/v1/SessionService/Sessions`, is served, linked from the service root's `Links/Sessions`; there is no `/redfish/v1/SessionService` resource, and no session is created or required.

For production deployments, place cxl-fmd behind a reverse proxy (e.g., nginx) that handles TLS and authentication, and keep its own port out of reach of anything else.

---

## Table 1 - CXL CCI to Redfish Mapping

DSP0288 1.4.0 Section 3, Table 1 — CXL CCI to Redfish mapping. The first
five columns are DSP0288's rows as it gives them, with its property names
even where DSP8010 has none by that name. The last column is cxl-fmd's:
whether it serves the mapping, and where it serves it under another name.

| CXL Command | CXL Field | Redfish Resource | Redfish Property | Comment | Implemented (cxl-fmd) |
|-------------|-----------|------------------|------------------|---------|-----------------------|
| Get Log Capabilities | Parameter Flags[3]: Persistent across cold reset | `LogService` | `Persistency` | See Comment 1. | No |
| Get Event Records | Flags[0]: Overflow | `LogService` | `Overflow` | See Comment 1. | Yes |
| Get Event Records | Overflow Error Count | `LogEntry` | `OverflowErrorCount` | See Comment 1. | Yes |
| Get Event Records | First Overflow Event Timestamp | `LogEntry` | `FirstOverflowTimestamp` | See Comment 1. | Yes |
| Get Event Records | Last Overflow Event Timestamp | `LogEntry` | `LastOverflowTimestamp` | See Comment 1. | Yes |
| Get FW Info | FW Slot Info | `PCIeDevice` | `StagedVersion` | | No |
| Get Timestamp | Timestamp | `PCIeDevice` | `CXLDevice/Timestamp` | | Yes |
| Set Timestamp | Timestamp | `PCIeDevice` | `CXLDevice/Timestamp` | | Yes |
| Identify Memory Device | Informational, Warning, Failure, and Fatal Event Log Size | `LogService` | `MaxNumberOfRecords` | See Comment 2. | Yes, on the `LogService` of a `CXLLogicalDevice` (see "Where cxl-fmd puts CXL event records") |
| Identify Memory Device | Poison List Maximum Media Error Records | `Memory` | `PoisonListMaxMediaErrorRecords` | | No |
| Identify Memory Device | Poison Handling Capabilities | `Memory` | `PoisonHandlingCapabilities` | | No. DSP8010 has no property of this name |
| Identify Memory Device | QoS Telemetry Capabilities[0]: Egress Port Congestion Supported | `PCIeDevice` | `CXLDevice/EgressPortCongestionSupported` | | Yes, as `CXLDevice/EgressPortCongestionSupport`: DSP8010 has no property named as DSP0288 names it |
| Identify Memory Device | QoS Telemetry Capabilities[1]: Temporary Throughput Reduction Supported | `PCIeDevice` | `CXLDevice/TemporaryThroughputReductionSupported` | | Yes |
| Identify Memory Device | LSA Size | `Memory` | `LabelStorageSizeBytes` | | No. DSP8010 has it as `CXL/LabelStorageSizeBytes` |
| Get SLD QoS Control | QoS Telemetry Control[1]: Temporary Throughput Reduction Enable | `PCIeDevice` | `CXLDevice/TemporaryThroughputReductionEnabled` | | No |
| Set SLD QoS Control | QoS Telemetry Control[1]: Temporary Throughput Reduction Enable | `PCIeDevice` | `CXLDevice/TemporaryThroughputReductionEnabled` | | No |
| Get Partition Info | Active Volatile Capacity | `Memory` | `VolatileSizeLimitMiB` | | Yes |
| Get Partition Info | Next Volatile Capacity | `Memory` | `StagedVolatileSizeMiB` | | Yes, as `CXL/StagedVolatileSizeMiB`, where DSP8010 has it |
| Get Partition Info | Next Persistent Capacity | `Memory` | `StagedPersistentSizeMiB` | | Yes, as `CXL/StagedNonVolatileSizeMiB`: DSP8010 has no `StagedPersistentSizeMiB` (see "Set Partition Info" below) |
| Set Partition Info | Next Volatile Capacity | `Memory` | `StagedVolatileSizeMiB` | | Yes, as `CXL/StagedVolatileSizeMiB` (see "Set Partition Info" below) |
| Set Partition Info | Next Persistent Capacity | `Memory` | `StagedPersistentSizeMiB` | | Yes, as `CXL/StagedNonVolatileSizeMiB` (see "Set Partition Info" below) |
| Get Health Info | Health Status | Many | `Status` | See Comment 3. | Yes: `Status/Health`, `Status/State`, and `Status/Conditions` for each bit set (see "Status from Get Health Info") |
| Get Health Info | Life Used | `MemoryMetrics` | `CapacityUtilizationPercent` | | No (deviation, see "Life Used" below) |
| Get Health Info | Corrected Volatile Error Count | `MemoryMetrics` | `CorrectedVolatileErrorCount` | | Yes |
| Get Health Info | Corrected Persistent Error Count | `MemoryMetrics` | `CorrectedPersistentErrorCount` | | Yes |
| Get Health Info | Additional Status[4]: Corrected Volatile Error Count | `Memory` | `Status/Conditions` | See Comment 4. | Yes, `CxlHealth.1.0.CorrectedVolatileErrorCount` (see "Status from Get Health Info") |
| Get Health Info | Additional Status[5]: Corrected Persistent Error Count | `Memory` | `Status/Conditions` | See Comment 4. | Yes, `CxlHealth.1.0.CorrectedPersistentErrorCount` (see "Status from Get Health Info") |
| Get Health Info | Dirty Shutdown Count | `MemoryMetrics` | `DirtyShutdownCount` | | Yes |
| Get Alert Configuration | Valid Alerts and Programmable Alerts | `MemoryMetrics` | `CXL/AlertCapabilities` | | No |
| Scan Media | N/A | `Memory` | `ScanMedia` action | | Yes |
| Get Security State | Security State | `Memory` | `SecurityStates` | | Yes |
| Set Passphrase | All | `CXLLogicalDevice` | `SetPassphrase` action | | Yes, when the LD's CEL lists it (see "Security actions" below) |
| Disable Passphrase | All | `CXLLogicalDevice` | `DisablePassphrase` action | | Yes, likewise |
| Freeze Security State | N/A | `CXLLogicalDevice` | `FreezeSecurityState` action | | Yes, likewise |
| Passphrase Secure Erase | All | `CXLLogicalDevice` | `PassphraseSecureErase` action | | Yes, likewise |
| Unlock | All | `CXLLogicalDevice` | `Unlock` action | | Yes, likewise |

### Comments for Table 1

**Comment 1:** A `LogEntry` resource is used to capture CXL event records. The `CXLEntryType` property shall contain the specific CXL entry type, and the `EntryType` property shall contain `CXL`. Overflow information is captured in properties of the `LogEntry` prior to the overflow condition.

**Comment 2:** A `Memory` resource can only contain a single `LogService`. This `LogService` resource shall contain the informational, warning, failure, and fatal event records as `LogEntry` resources. The `MaxNumberOfRecords` shall contain the sum of the informational, warning, failure, and fatal log sizes.

**Comment 3:** Redfish resources contain a `Status` property to show the health and state of a device. The `Conditions` property within the `Status` property is used to show why the `Health` property contains a value other than `OK`.

**Comment 4:** The `Conditions` property within the `Status` property of the `Memory` resource shall contain messages to indicate either the Corrected Volatile Error Count or Corrected Persistent Error Count flags are set.

### Security actions

DSP0288 1.4.0 Table 1 maps Set Passphrase, Disable Passphrase, Freeze
Security State, Passphrase Secure Erase and Unlock (CXL r4.0 Section
8.2.10.9.6) to the `SetPassphrase`, `DisablePassphrase`,
`FreezeSecurityState`, `PassphraseSecureErase` and `Unlock` actions of
`CXLLogicalDevice`; 1.3.0 moved the first four there from `Memory` and
added Unlock (DSP0288 Annex A). Get Security State stays on `Memory`
(`SecurityStates`). cxl-fmd serves them at
`/redfish/v1/Chassis/{id}/PCIeDevices/{id}/CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.{action}`,
on LD 0 of an SLD and on each LD of an MLD (through the tunnel to the LD),
with the parameters of `CXLLogicalDevice_v1`:

| Action | Parameters | Command and payload |
|--------|------------|---------------------|
| `SetPassphrase` | `PassphraseType`, `Passphrase`, `NewPassphrase` | Set Passphrase (4501h, Table 8-336) |
| `DisablePassphrase` | `PassphraseType`, `Passphrase` | Disable Passphrase (4502h, Table 8-337) |
| `Unlock` | `PassphraseType` (`User` only), `Passphrase` | Unlock (4503h, Table 8-338) |
| `FreezeSecurityState` | none (the body is not read) | Freeze Security State (4504h), no payload |
| `PassphraseSecureErase` | `PassphraseType`, `Passphrase` | Passphrase Secure Erase (4505h, Table 8-339) |

`PassphraseType` `Master` is Passphrase Type 00h and `User` 01h. Unlock
"supplies the user passphrase" (Section 8.2.10.9.6.4) and its payload has
no Passphrase Type, so `Master` is `400` there. A passphrase field is 20h
bytes: a `Passphrase` or `NewPassphrase` of more than 32 bytes (of UTF-8)
is `400`, not cut, and a shorter one is padded with zero bytes (cxl-fmd's
choices: CXL gives the field no encoding).

An action is in the LD's `Actions`, and carried out, only when

- the LD's Command Effects Log lists its command: an SLD's CEL, or the
  LD's own, read through the tunnel. One whose CEL could not be read is
  taken to support none of them (cxl-fmd's choice), and so is a mock
  device whose `cel_commands` does not list them; the `POST` is then
  `501`;
- the command may be sent: these commands are O4 for MCTP (see "Commands
  restricted on MCTP"), so without `--allow-mctp-restricted` they are
  served only on an SLD on the kernel's mailbox, and the `POST` is `409`
  elsewhere.

The pool LDs of a Multi-Headed device have none: cxl-fmd sends no Memory
Device command to one (`501`). What the device answers is mapped by
cxl-fmd's choice: Invalid Input, Incorrect Passphrase and Invalid Payload
Length `400`; Invalid Security State `409`; Unsupported and Unsupported
Mailbox or CCI `501`; Retry Required and Busy `503`; any other, or a
response that cannot be read, `500`. Success is `200` with no body.

The actions DSP0288 1.2.0 mapped to `Memory` (`SetPassphrase` and
`DisablePassphrase` for the user passphrase, `SetMasterPassphrase` and
`DisableMasterPassphrase` for the master one, `FreezeSecurityState`, and
`SecureEraseUnit` for Passphrase Secure Erase) are deprecated aliases of
these, on the `Memory` of the LD. They take the request they took
(`Passphrase` and `NewPassphrase`; `PassphraseType` and `Passphrase` for
`SecureEraseUnit`), are served and answered as the `CXLLogicalDevice`
action is, and will be removed. The deprecation is cxl-fmd's: the
`Memory` schema does not deprecate them. There is no `Memory` alias of
`Unlock`, and `Memory.UnlockUnit` is not served (`404`).

### Life Used

DSP0288 maps Life Used to `MemoryMetrics` `CapacityUtilizationPercent`,
which DSP8010 defines as "the memory capacity utilization as a
percentage", not the life of the media. cxl-fmd does not serve it.
Instead it serves `HealthData/PredictedMediaLifeLeftPercent` ("an
indicator of the percentage, `0` to `100`, of life remaining in the
media") as 100 - Life Used. That is cxl-fmd's choice. Life Used is "a
percentage value (0 to 100)" that "Returns FFh if not implemented" (CXL
r4.0 Table 8-315). When it is not 0 to 100, `HealthData` is left out
rather than reporting 0% life left.

### Set Partition Info

DSP0288 maps Next Persistent Capacity to `StagedPersistentSizeMiB`, which
the `Memory` schema does not have; cxl-fmd uses `CXL/StagedNonVolatileSizeMiB`
("Total device non-volatile memory capacity in MiB staged for next
activation") in its place. That is cxl-fmd's choice. Next Volatile
Capacity is served as `CXL/StagedVolatileSizeMiB`, where the schema has
`StagedVolatileSizeMiB`.

`StagedVolatileSizeMiB` and `StagedNonVolatileSizeMiB` are totals, as Get
Partition Info's Next Volatile and Next Persistent Capacity are. Each
"shall become the Active Volatile Capacity" (or "the Active Persistent
Capacity") "on the next reset", and Active Volatile Capacity "is the sum
of the device's Volatile Only capacity and the capacity that is
partitioned for volatile use", Active Persistent Capacity "the sum of the
device's Persistent Only capacity and the capacity that is partitioned
for persistent use" (CXL r4.0 Table 8-310). Set Partition
Info's Volatile Capacity is not: it is "The amount of partitionable
capacity that shall be allocated to volatile capacity, in multiples of
256 MB aligned to the partition alignment requirement reported in the
Identify Memory Device command" (Table 8-311), where "Partitionable
capacity is equal to (Total Capacity – Volatile Only Capacity –
Persistent Only Capacity)" (Section 8.2.10.9.2.2). A `PATCH` of either
property sends the requested total less the Volatile Only Capacity, and
is refused with 400, with nothing sent, when:

- the value is not a multiple of 256 MiB;
- it is less than the Volatile Only Capacity, or leaves less than the
  Persistent Only Capacity;
- the partitionable part is not a multiple of the Partition Alignment;
- the Partition Alignment is 0: "This command shall fail with an
  Unsupported error if there is no partitionable capacity (i.e., Identify
  Memory Device reports Partition Alignment as zero)".

The change is sent with Immediate cleared, so it "shall become the
"next" configuration, to become active on the next reset" (Table 8-311),
and it can destroy data: "Using this command to change the size of the
persistent capacity shall result in the loss of data stored" (Section
8.2.10.9.2.2). Set Partition Info is not sent as an MCTP message unless
cxl-fmd was started with `--allow-mctp-restricted`: without it, the
`PATCH` is `409`, but on an SLD on the kernel's mailbox (see "Commands
restricted on MCTP").

#### Staged chunks

A `"Volatile"` chunk `POST` on a directly attached SLD with partitionable
capacity sends Set Partition Info for the volatile capacity staged, or
else active, plus the chunk, with Immediate cleared as above. The chunk
is then of the next configuration, not of the active one, and until Get
Partition Info shows it active (cxl-fmd's choices):

- its `Status.State` is `StandbyOffline`, "a resource is temporarily
  unavailable but may become available through an external action"
  (`Resource_v1`), in the `201` and on a `GET`; its `AddressRangeType` is
  `Volatile`;
- it is in no Connection's `MemoryChunkInfo`, nor in a host's
  `MemoryDomains` and their `MemoryChunks`, and a Connection `POST` naming
  it is `409`;
- its range of the domain stays its own: no other chunk is given it;
- a `DELETE` of it sends Set Partition Info for the volatile capacity
  staged less the chunk, as for any `"Volatile"` chunk, and removes it;
  every chunk staged after it then waits for that much less (Next
  Volatile Capacity is one total for the whole plan: without this a
  chunk staged after a deleted one would wait for more than the device
  will have, and be removed at the reset);
- it has `Oem.Cxl.PendingPartition` (`#Cxl.v1_0_0.MemoryChunk`, in the
  `201` and on a `GET`): `NextVolatileCapacityBytes`, the volatile
  capacity in all it was staged with, and `ActivationResets`, the resets
  the device names for Set Partition Info. The change is "to become active
  on the next reset (as specified in the command effects)" (CXL r4.0 Table
  8-311), and the Command Effect of 4101h in the device's Command Effects
  Log, read at discovery, has "Configuration Change after Cold Reset"
  (Bit[0], `ColdReset`), "Configuration Change after Conventional Reset"
  (Bit[10], `ConventionalReset`) and "Configuration Change after CXL
  Reset" (Bit[11], `CXLReset`), these two valid only when Bit[9],
  "CEL[11:10] Valid", is set (Table 8-254). Each is "The change takes
  effect after a ..." reset: whether one of those listed is enough or all
  are needed, the table does not say, and cxl-fmd does not either.
  `ActivationResets` is empty when the CEL lists 4101h with none of them,
  and absent when the CEL could not be read or does not list 4101h. The
  names are cxl-fmd's (see "Oem schema"). `Removal` is `false`.

A `DELETE` of an active `"Volatile"` chunk stages a decrease the same
way: the capacity stays active until the reset. The chunk is kept,
removing, until a read shows no change pending, and is served and held
as a staged one is (`StandbyOffline`, in no Connection, its range its
own), with `Oem.Cxl.PendingPartition.Removal` `true` and
`NextVolatileCapacityBytes` the volatile capacity in all the decrease was
staged with. Every staged chunk then waits for that much less. A
`DELETE` of a chunk that is removing sends nothing and is `204`. That
`204` departs from RFC 9110 Section 9.3.5, under which the server
"SHOULD send ... a 202 (Accepted) status code if the action will likely
succeed but has not yet been enacted": a `202` here would carry no
`Task` to follow, and the chunk's `StandbyOffline` and
`PendingPartition` say what is pending (cxl-fmd's choice). Once
no change is pending, a removing chunk goes, whatever is active (Next
Volatile Capacity, one total, does not say which part of a plan that was
withdrawn or replaced was kept); these are cxl-fmd's choices.

Get Partition Info of an SLD that has a staged chunk, or whose partition
as last read or set has a change pending (a Next Volatile or Next
Persistent Capacity that is not 0: a chunk `DELETE`, or a `PATCH` of
`Memory`, staged one), and of no other, is read on each `--rescan`, and
when a read of the SLD's event logs finds a record in any of them, or an
overflow. Only a read shows that a pending change has become active;
until one does, `Memory` serves the partition as last read or set. No
event record is defined to say that a memory device was reset, and
taking any record as one that may is cxl-fmd's choice. An SLD whose logs are the host's (one on the kernel's
mailbox) is read only on a `--rescan`. While Next Volatile or Next Persistent Capacity
is not 0 ("If both this field and the Next Persistent Capacity field are
0, there is no pending change to the partitioning", Table 8-310), it
stays staged. With no change pending, a chunk whose Next Volatile
Capacity the Active Volatile Capacity has reached is `Enabled`, and in
the Connection; one it has not reached is removed, and its range is free.
A read that fails changes nothing. In a mock no Set Partition Info is
sent, nor is anything staged: a `"Volatile"` chunk is `Enabled` at once.
Such a `POST` and `DELETE` are `409`, in a mock too, unless the SLD is on
the kernel's mailbox or cxl-fmd was started with `--allow-mctp-restricted`
(see "Commands restricted on MCTP").

### Commands restricted on MCTP

CXL r4.0 Table 8-308 marks these Memory Device commands "O4" in its MCTP
column: Set Partition Info (4101h), Set LSA (4103h), Clear Poison (4302h),
Scan Media (4304h), Sanitize (4400h), Secure Erase (4401h), Set Passphrase
(4501h), Disable Passphrase (4502h), Unlock (4503h), Freeze Security State
(4504h), Passphrase Secure Erase (4505h), Security Send (4600h) and Set SLD
QoS Control (4701h). Note 4 of the table reads:

> Systems capable of management from Mailbox registers and an MCTP-based
> CCI shall ensure that these commands are not issued as MCTP messages
> while a device's mailboxes are operational.

No CCI command tells an FM whether a device's mailboxes are operational:
Mailbox Interfaces Ready ("When set, the device is ready to accept
commands through the mailbox register interfaces", Table 8-212) is a bit
of the Memory Device Status Register, which the host reads. So cxl-fmd
does not send any of these as an MCTP message unless the operator, who can
know that no host drives the devices, starts it with
`--allow-mctp-restricted` (cxl-fmd's choice, by the maintainer's
decision). Of them, cxl-fmd sends Set Partition Info, Scan Media and the
security commands. Without the option:

- a request that would send one of them is `409`, with nothing sent or
  changed: `PATCH` of a `Memory` (Set Partition Info), its `ScanMedia` and
  security actions, the security actions of a `CXLLogicalDevice` (see
  "Security actions"), a `"Volatile"` chunk `POST` on an SLD with
  partitionable capacity and the `DELETE` of such a chunk (see "Staged
  chunks"). The check comes after the resource is found (`404`, or `400`
  for an action of a `Memory` that is not there), before the body is read.
  A chunk `POST` that a Connection refuses is `409` for that first;
- the `Memory` and the `CXLLogicalDevice`s of such a device have none of
  these actions in `Actions` (no `Actions` at all if none is left).
  `SecurityStates` (Get Security State, 4500h, "O" for MCTP) is served.

Which routes count as MCTP messages is cxl-fmd's reading:

- only an SLD attached directly through the kernel's mailbox (`--ioctl`)
  is sent these commands without the option: they are not MCTP messages
  there;
- an SLD on an MCTP endpoint of its own is not;
- an LD of an MLD is reached with the Tunnel Management Command, and is not
  either, whatever the endpoint. A switch tunnels a command "to the
  FM-owned LD of the MLD on the specified port, using the transport defined
  in Section 7.6.3.1" (Section 7.6.7.3.1), which is the MCTP PCIe VDM
  binding (DSP0238); the specification does not say what a tunnel within an
  MLD is carried on, and cxl-fmd takes every tunnelled command as MCTP;
- a mock topology's devices are taken as on MCTP, cxl-fmd's default
  transport, so that a mock answers as such a device would. An SLD on a
  switch port is sent none of these commands on hardware (see "HTTP Method
  Mapping"), and is refused as before there.

With `--allow-mctp-restricted` the requests are carried out as before, and
cxl-fmd logs a warning when it starts: making sure that no host drives the
devices is the operator's.

### Where cxl-fmd puts CXL event records

Comment 2 puts the records of a memory device in the `LogService` of its
`Memory` resource. The schema (DSP8010 2026.2) allows that `LogService`, at the
URI segment `DeviceLog`, only under `/redfish/v1/Systems/{id}/Memory/{id}`;
cxl-fmd's `Memory` resources are under `Chassis`, where it allows none. It
does allow one under each `CXLLogicalDevice`, and this is cxl-fmd's mapping:

| Records of | `LogService` |
|------------|--------------|
| A memory device | `/redfish/v1/Chassis/{dev}/PCIeDevices/{dev}/CXLLogicalDevices/{ld}/DeviceLog`: LD 0 of an SLD; for an MLD, the LD a record names with its LD-ID Valid Flag, or every LD for a record about the whole device. `MaxNumberOfRecords` is the sum of the four log sizes, as Comment 2 says |
| A switch | `/redfish/v1/Chassis/{switch}/LogServices/EventLog`. The `Switch` resource has `LogServices`, but the schema allows no URI for them; the switch's `Chassis` is where it allows one. `MaxNumberOfRecords` is the 256 records cxl-fmd keeps: no command reports a size |

- Records are read with Get Event Records and then cleared, so what cxl-fmd
  keeps is the only copy: each record is kept before it is cleared, whatever
  its kind, with these exceptions, which are cleared and lost:
  - a record of an MLD whose LD-ID Valid Flag names an LD that cxl-fmd does
    not have;
  - a record of a DCD's Dynamic Capacity Event Log other than Add Capacity
    Response (04h) and Capacity Released (05h); of each of the event types
    00h to 03h, CXL r4.0 Table 8-229 says "This event shall only be reported
    to the host";
  - every record of a Multi-Headed device's Dynamic Capacity Event Log, which
    is drained to refresh its hosts' capacity, and whose records are not kept
    (a known gap).

  `LogService.ClearLog` drops cxl-fmd's copies.
- Only logs that are the FM's are read: a component's own MCTP CCI, and the
  FM-owned LD of an MLD behind a switch port, if its LDs could be read: the
  records of one whose LDs could not have nothing to be kept on. The logs of a component reached
  through the kernel's mailbox are shared with the kernel's driver (CXL r4.0
  Section 9.20.1) and are left to it; its `DeviceLog` has `ServiceEnabled`
  `false`. So does that of a pool LD of a Multi-Headed device: cxl-fmd does
  not read a Multi-Headed device's logs (a known gap). A record of an MH-MLD
  with its LD-ID Valid Flag set names an LD-ID "from 0 to n-1 relative to
  that head" (Section 2.5.1), and the specification gives no map from it to
  the LD of the pool; records about the whole device, or about a whole head
  (Table 8-221), could be placed, and are not read either.
- `Severity` is cxl-fmd's: `OK` for the Informational log, `Warning` for the
  Warning log, `Critical` for the Failure and Fatal logs.
- `EventTimestamp` is the record's Timestamp, left out when it is 0;
  `Created` is when cxl-fmd read the record. `Message` decodes the Physical
  Switch, Virtual CXL Switch and MLD Port Event Records, and names the kind of
  the others.
- The records of a DCD's Dynamic Capacity Event Log that are the FM's, Add
  Capacity Response (04h) and Capacity Released (05h), are in the `DeviceLog`
  of the LD whose host they are about: their Host ID is, "for an LD-FAM
  device, the LD-ID of the host interface that triggered the generation of the
  event" (CXL r4.0 Table 8-229). Their `CXLEntryType` is `DynamicCapacity`
  and their `Severity` `OK`: every one is Informational (Section
  8.2.10.2.1.6). They count towards the same `MaxNumberOfRecords`, the sum of
  the four log sizes Comment 2 names; DSP0288 does not add the Dynamic
  Capacity Event Log's. Those of a Multi-Headed device are not kept (see
  above).
- `Overflow` comes from the Overflow flag of Get Event Records (Table 1
  above),
  which the device keeps set only "until the host has consumed one or more
  events and returned the event handles to the device" (Table 8-232), and
  cxl-fmd returns them as it reads. Once a log has reported it, cxl-fmd keeps
  `Overflow` `true` until `LogService.ClearLog`: that is cxl-fmd's choice,
  not DSP0288's.
- The overflow is put on the last record of the first page of Get Event
  Records that said Overflow: cxl-fmd reads Table 8-232 as saying that no
  record is stored while the flag is set (it is set "when errors occur that
  the device cannot log without overwriting an existing log event"), so
  every record of that page was stored before the overflow, as Comment 1
  asks. It is not always the last record before the overflow: more of those
  can follow on later pages. An LD of an MLD that did not keep that record
  has none tagged; its `LogService` still says `Overflow`. The Dynamic
  Capacity Event Log puts it on the newest record kept of each LD.
  `OverflowErrorCount` is left out when the device gives an Overflow Error
  Count of 0, which "indicates the device does not have a count of errors
  that occurred after the overflow was established" (Table 8-232); each
  overflow timestamp is left out when it is 0.
- Each log is read until a Get Event Records comes back empty, which re-arms
  its MCTP Event Notification (Section 8.2.10.2.8), for at most 32 pages (16
  for the Dynamic Capacity Event Log): under a Response Message Limit of 256
  to 1024 bytes (Table 8-218), a page holds from 1 to 7 records of 128
  bytes after its 32-byte header. A log with more than that is
  emptied by the next reads, on the `--event-poll` timer. With
  `--event-poll 0` it is emptied only when that component's logs are read
  for another reason, a notification for another of its logs or a re-scan
  that finds a new device; until then its notification is not re-armed. A switch is asked for notifications of its four logs and of a
  completed background operation (Set MCTP Event Interrupt Policy,
  Bits[3:0] and Bit[15]), and a memory device on an MCTP endpoint of its own
  for the logs that are read (Bits[3:0], and Bit[4] for a DCD), unless its
  logs are the host's. The policy is set even when those bits are set
  already, as "The subsequent enabled events shall be sent to that address"
  (Section 8.2.10.2.7), with the reserved bits cleared. A memory device
  behind a switch is not: no route is defined for its notifications to reach
  the FM, and its logs are read on the `--event-poll` timer.
- A switch behind another, in a PBR fabric, is reached through the endpoint
  of the first one along a path, and its four logs are read and cleared
  along that path (Get Event Records, Clear Event Records). It is not asked
  for notifications, since the endpoint is the first switch's and a
  notification from it is taken as that switch's: its logs are read on the
  `--event-poll` timer, at the start, and after a re-scan that found
  something new, and with `--event-poll 0` only then. That a PBR switch with
  no MCTP endpoint of its own is polled is cxl-fmd's choice. Only the logs
  of a `Self` switch are read (Get Event Records is not one of the commands
  a PBR switch accepts from an FM that is not its primary, Section 7.7.12.2).
  A switch that does not answer a Get Event Records sent along its path
  is not asked for its other logs until the next time. A switch that is
  no longer where it was found is not asked at all: its path may lead to
  another component, whose records a Clear Event Records would take. A
  re-scan finds that; between two of them, a switch that is reached out a
  port of the one it is behind is sent Identify along its path before its
  logs are read, each time, and is asked for no log if another component
  answers there (it is then not where it was found, until a re-scan finds
  it again) or if nothing does. A switch reached by its PID is not asked:
  that path leads to what has the PID. A
  bind or unbind under way on a switch behind another is followed along
  the path too (Background Operation Status, 0002h), and not on one that
  is no longer where it was found: its `Task` is `Interrupted` (see "Binds
  and unbinds in the background").
- A notification says only which logs have records; the endpoint it came
  on says who sent it. libcxlmi listens to each endpoint cxl-fmd asks for
  notifications, from before the Set MCTP Event Interrupt Policy is sent,
  with an AF_MCTP socket bound to that endpoint alone, and acknowledges each
  notification (Section 8.2.10.2.8). The logs read are those of the switch
  or memory device on that endpoint, and every component's when no
  component whose logs are read is on it. libcxlmi listens on MCTP message
  type 08h (CXL CCI), the type it sends Set MCTP Event Interrupt Policy on,
  and, on an endpoint with FM-API such as a switch's, on 07h (CXL FM-API)
  too: which type a component sends Event Notification on is the DMTF
  bindings' to say. With libcxlmi's listeners, a notification from an
  endpoint cxl-fmd did not ask is not received.
  On Linux before 6.17, which cannot listen to one endpoint, cxl-fmd listens
  itself, as it did before libcxlmi could, and says so once: with wildcard
  sockets of its own, one for MCTP message type 08h and one for 07h, on
  every network, opened before the first Set MCTP Event Interrupt Policy,
  which it then sends itself, only to a component whose types, as
  libcxlmi would listen on them, are open: 08h, and 07h too for one with
  FM-API. One that could not be opened for another reason than a missing
  CAP_NET_BIND_SERVICE is tried again for the next component asked, and
  at the end of each `--rescan`, which then asks the components it was
  missing for, once it opens: until then they are sent nothing. With
  `--rescan 0` they are not asked again, and their logs are read on the
  `--event-poll` timer. It acknowledges each notification that libcxlmi would
  take, drops the others, and tells its sender by the network and EID it
  came from, an endpoint on that network before one opened on any: one from
  an address that is none of cxl-fmd's endpoints has every log read. Such a kernel does
  not refuse a second socket bound to the same type: the newest binder wins,
  and another program that binds one after cxl-fmd takes its notifications,
  with no error to either.
  Binding an AF_MCTP socket, libcxlmi's or cxl-fmd's, needs
  CAP_NET_BIND_SERVICE: without it no component is asked, cxl-fmd warns
  once, and the logs are then read on the `--event-poll` timer.
  A component behind a switch is not asked: through an HBR switch it has no
  defined way to send one, and through a PBR switch the FM's PID directs
  them to the FM (Section 7.7.6.5) but the specification says neither from
  which MCTP EID nor on which type; its logs are read on the timer.

---

## Table 2 - CXL FM-API to Redfish Mapping

DSP0288 1.4.0 Section 4, Table 2 — CXL FM-API to Redfish mapping, given as
Table 1 is above: DSP0288's rows and names, and a last column that is
cxl-fmd's.

| CXL Command | CXL Field | Redfish Resource | Redfish Property | Comment | Implemented (cxl-fmd) |
|-------------|-----------|------------------|------------------|---------|-----------------------|
| Identify Switch Device | All | `Switch` | `SwitchType` | Shall contain `CXL`. | Yes |
| Identify Switch Device | Number of VCSs | `Switch` | `CXL/MaxVCSSupported` | | Yes, as `CXL/MaxVCSsSupported`: DSP8010 has no property named as DSP0288 names it |
| Identify Switch Device | Total Number of vPPBs | `Switch` | `CXL/TotalNumbervPPBs` | | Yes |
| Identify Switch Device | Total Number of Bound vPPBs | `Switch` | `CXL/NumberOfBoundvPPBs` | | Yes |
| Identify Switch Device | Number of HDM Decoders available per USP | `Switch` | `CXL/HDMDecoders` | | Yes, as `CXL/TotalHDMDecoders` ("The total number of HDM (Host Device Memory) decoders available per upstream port", Switch_v1): DSP8010's `Switch` has no `CXL/HDMDecoders`. Which property to use is cxl-fmd's reading |
| Get Physical Port State | Port Information List, PBR Capable | `Switch` | `CXL/PBRCapable` | | Yes |
| Get Physical Port State | Port Information List, Current Port Configuration State | `Port` | `CXL/CurrentPortConfigurationState` | | Yes |
| Get Physical Port State | Port Information List, Connected Device Mode | `Port` | `CXL/ConnectedDeviceMode` | | Yes |
| Get Physical Port State | Port Information List, Connected Device Type | `Port` | `CXL/ConnectedDeviceType` | | Yes |
| Get Physical Port State | Port Information List, Supported CXL Modes | `Port` | `CXL/SupportedCXLModes` | | Yes |
| Get Physical Port State | Port Information List, Supported LD Count | `Port` | `CXL/MaxLogicalDeviceCount` | | Yes |
| Get Physical Port State | Port Information List, Negotiated Link Width | `Port` | `ActiveWidth` | | Yes |
| Get Physical Port State | Port Information List, Supported Link Speeds Vector | `Port` | `LinkConfiguration/CapableLinkSpeedGbps` | | Yes |
| Get Physical Port State | Port Information List, Max Link Speed | `Port` | `MaxSpeedGbps` | | Yes |
| Get Physical Port State | Port Information List, Current Link Speed | `Port` | `CurrentSpeedGbps` | | Yes |
| Physical Port Control | Port Opcode 02h: Reset PPB | `Port` | `ResetPPB` action | | Yes, on a DSP only (cxl-fmd's choice, see below) |
| Physical Port Control | Port Opcode 00h and 01h: Assert and Deassert PERST | `Port` | `Reset` action | ForceRestart shall assert then deassert PERST. | No |
| Get Virtual CXL Switch Info | Virtual CXL Switch ID | `VirtualCXLSwitch` | `VCSId` | | Yes |
| Get Virtual CXL Switch Info | VCS State | `VirtualCXLSwitch` | `Status` | | Yes |
| Get Virtual CXL Switch Info | vPPB Array Index | `VirtualPCI2PCIBridge` | `VPPBId` | | Yes |
| Get Virtual CXL Switch Info | vPPB[Array Index] Binding Status | `VirtualPCI2PCIBridge` | `BindingStatus` | | Yes |
| Get Virtual CXL Switch Info | vPPB[Array Index] Bound Port Id | `VirtualPCI2PCIBridge` | `BoundPortId` | | Yes |
| Get Virtual CXL Switch Info | vPPB[Array Index] Bound LD Id | `VirtualPCI2PCIBridge` | `BoundLDId` | | Yes |
| Get Virtual CXL Switch Info | vPPB[Array Index] Bound PID | `VirtualPCI2PCIBridge` | `BoundPBRId` | | Yes |
| Get Virtual CXL Switch Info | vPPB[Array Index] PCIe Device Serial Number + Bound LD Id | `VirtualPCI2PCIBridge` | `GCXLID` | | Yes |
| Get LD Info | Memory Size | `MemoryDomain` | `MemorySizeMiB` | | Yes |
| Get LD Info | LD Count | `PCIeDevice` | `CXLDevice/MaxNumberLogicalDevices` | | Yes; absent for an MLD whose Get LD Info failed at discovery (its LDs are not known, and the checker holds no LD count or Memory Granularity against it) |
| Get LD Info | QoS Telemetry Capabilities[0]: Egress Port Congestion Supported | `Port` | `CXL/QoSTelemetryCapabilities/EgressPortBackpressureSupported` | See Comment 1. | Yes, for an MLD on a switch port. An MLD that is not on one has no `Port`: cxl-fmd serves it on its `PCIeDevice` as `CXLDevice/EgressPortCongestionSupport` (cxl-fmd's choice). Absent, on either, for an MLD whose Get LD Info failed at discovery |
| Get LD Info | QoS Telemetry Capabilities[1]: Temporary Throughput Reduction Supported | `PCIeDevice` | `CXLDevice/TemporaryThroughputReductionSupported` | | Yes; absent for an MLD whose Get LD Info failed at discovery |
| Get LD Allocations | Memory Granularity | `MemoryDomain` | `MemoryChunkIncrementMiB` | | Yes |
| Get LD Allocations | Memory Granularity, LD Allocation List | `CXLLogicalDevice` | `MemorySizeMiB` | On a DCD, plus the extents the LD's host holds: the schema has it "equate to the sum of the dynamic capacity extents and the static capacity assigned to this logical device" ([DCD-FM-API.md](DCD-FM-API.md), Table 3). | Yes |
| Get QoS Control | QoS Telemetry Control[0]: Egress Port Congestion Enable | `Port` | `CXL/Congestion/CongestionTelemetryEnabled` | | Yes; absent for an MLD whose Get LD Info failed at discovery, to which Get QoS Control is not sent |
| Get QoS Control | QoS Telemetry Control[1]: Temporary Throughput Reduction Enable | `PCIeDevice` | `CXLDevice/TemporaryThroughputReductionEnabled` | | Yes; absent for an MLD whose Get LD Info failed at discovery, to which Get QoS Control is not sent |
| Get QoS Control | Egress Moderate Percentage | `Port` | `CXL/Congestion/EgressModeratePercentage` | | Yes; absent for an MLD whose Get LD Info failed at discovery, to which Get QoS Control is not sent |
| Get QoS Control | Egress Severe Percentage | `Port` | `CXL/Congestion/EgressSeverePercentage` | | Yes; absent for an MLD whose Get LD Info failed at discovery, to which Get QoS Control is not sent |
| Get QoS Control | Backpressure Sample Interval | `Port` | `CXL/Congestion/BackpressureSampleInterval` | | Yes; absent for an MLD whose Get LD Info failed at discovery, to which Get QoS Control is not sent |
| Get QoS Control | ReqCmpBasis | `Port` | `CXL/Congestion/MaxSustainedRequestCmpBias` | | Yes; absent for an MLD whose Get LD Info failed at discovery, to which Get QoS Control is not sent |
| Get QoS Control | Completion Collection Interval | `Port` | `CXL/Congestion/CompletionCollectionInterval` | | Yes; absent for an MLD whose Get LD Info failed at discovery, to which Get QoS Control is not sent |
| Get QoS Status | Backpressure Average Percentage | `PortMetrics` | `CXL/BackpressureAveragePercentage` | | Yes |
| Get QoS Allocated BW | QoS Allocation Fraction | `CXLLogicalDevice` | `QoS/AllocatedBandwidth` | | Yes |
| Get QoS BW Limit | QoS Limit Fraction | `CXLLogicalDevice` | `QoS/LimitPercent` | | Yes |
| Set QoS Control | QoS Telemetry Control[1]: Temporary Throughput Reduction Enable | `PCIeDevice` | `CXLDevice/TemporaryThroughputReductionEnabled` | | No |
| Get PBR Link Partner Info | Port ID - ID of requested Port | `Port` | `LinkPartnerTransmit/PortId` | | Yes, when the far end is a port cxl-fmd reads and it received this port (see "PBR links and PID targets") |
| Get PBR Link Partner Info | Far End Port ID - Port ID of Far End Device | `Port` | `LinkPartnerReceived/PortId` | | Yes |
| Get PBR Link Partner Info | Device UUID | `Port` | `LinkPartnerReceived/LinkPartnerId` | | Yes: the Link Partner ID (CXL r4.0 Table 7-119 has no field named Device UUID) |
| Get PBR Link Partner Info | Device UUID | `Port` | `LinkPartnerReceived/LinkPartnerId` | | Yes (DSP0288 1.4.0 lists this row twice) |
| MLD Port Event Record | All | `LogEntry` | | See Comment 2. | Yes |

### Comments for Table 2

**Comment 1:** For an MLD, implementations shall represent Egress Port Congestion Supported in the `Port` resource. For an SLD, implementations shall represent Egress Port Congestion Supported in the `PCIeDevice` resource.

**Comment 2:** A `LogEntry` resource is used to capture CXL event records. The `CXLEntryType` property shall contain the specific CXL entry type, and the `EntryType` property shall contain `CXL`. Overflow information is captured in properties of the `LogEntry` prior to the overflow condition.

### Reset PPB

Physical Port Control "is used by the FM to control unbound ports and MLD
ports, including issuing resets and controlling sidebands" (CXL r4.0
Section 7.6.7.1.3). cxl-fmd offers `ResetPPB` only on a DSP, and answers
400 for any other port, without sending anything; that is cxl-fmd's
choice. Whether the DSP is unbound or has an MLD is left to the switch.

## cxl-fmd mapping (not in DSP0288)

DSP0288 maps none of these commands. The mapping is cxl-fmd's own:

| CXL Command | Redfish Resource | Redfish Operation |
|-------------|------------------|-------------------|
| Set LD Allocations (5402h) | `MemoryChunks` | `POST` and `DELETE` of a chunk of an MLD, or of a pool LD of a Multi-Headed device (see "Memory Provisioning") |
| Set Partition Info (4101h) | `MemoryChunks` | `POST` and `DELETE` of a `"Volatile"` chunk of an SLD with partitionable capacity (see "Memory Provisioning") |
| Bind vPPB (5201h) | `Connection` | `POST /redfish/v1/Fabrics/CXL/Connections` |
| Unbind vPPB (5202h) | `Connection` | `DELETE /redfish/v1/Fabrics/CXL/Connections/{id}`, with Unbind Option 1h, Simulate Managed Hot-Remove |
| Unbind vPPB (5202h) | `Connection` | `POST /redfish/v1/Fabrics/CXL/Connections/{id}/Actions/Oem/Cxl.ForceUnbind`, with Unbind Option 2h, Simulate Surprise Hot-Remove (cxl-fmd's Oem action) |
| Identify PBR Component (0700h) | `Switch` | `GET`: `Oem.Cxl.PBR` (`Ownership`, `PID`, `PrimaryFM`, `SecondaryFM`) and `Status/State` (see "PBR switches") |
| Identify PBR Switch (5700h) | `Switch` | `GET`: `Oem.Cxl.PBR` (`NumberOfDRTs`, `NumberOfRGTs`, `GAESupportVCSs`, `DynamicRoutingModes`), of a switch whose primary FM is cxl-fmd |
| Get PBR Link Partner Info (5702h) | `Port` | `GET`: the rest of `LinkPartnerReceived` and `LinkPartnerTransmit` (`PBRId`, `DeviceType`, `PrimaryFMId`, `SecondaryFMId`), `Links/ConnectedSwitches`, `Links/ConnectedSwitchPorts` and `Oem.Cxl.PBR/Asymmetric` (see "PBR links and PID targets") |
| Get PID Target List (5703h) | `Switch`, `Port` | `GET`: `CXL/PIDTargetList` of the switch and `Oem.Cxl.PBR/PIDs` of each port (see "PBR links and PID targets") |
| Get PID Binding (5705h) | `VirtualCXLSwitch`, `VirtualPCI2PCIBridge`, `Zone` | `GET`: `Oem.Cxl.PBR/PIDBinding` of a Downstream ES VCS; with the Bound PID of a vPPB (5200h), its `Links/Oem/Cxl/BoundVCS`, and `Links/InvolvedSwitches` and `Links/Endpoints` of the Zone of the Host ES VCS (see "Systems Model") |
| Configure PID Binding (5706h) | `VirtualPCI2PCIBridge` | `POST .../VPPBs/{vppb}/Actions/Oem/Cxl.BindPID` and `Cxl.UnbindPID`, one command to each switch, with `--pbr-manage` (cxl-fmd's Oem actions; see "PID bindings") |

DSP0288 1.4.0 is silent on Bind vPPB and Unbind vPPB: it names neither
command, nor a `Connection`, and of Get Virtual CXL Switch Info it maps
only the Binding Status, to `VirtualPCI2PCIBridge.BindingStatus`. That a
`Connection` is a vPPB binding, made by a `POST` and removed by a `DELETE`,
follows the OCP white paper "CMS: Memory Fabric Orchestration
Architecture", Version 1.0, Section 4.2.5, "Manage Memory Binding for
VHS", which is informative, not a standard: "To assign the composed memory
chunk to a host is by POST a connection to the endpoints between the
memory chunk and the target host endpoint in the fabric", and "To remove
the existing binding, the user issues DELETE method to the connection to
be unbinded." How cxl-fmd does it is its own choice throughout.

Bind vPPB has no action, and Unbind vPPB only the Oem `#Cxl.ForceUnbind`:
a `POST` to `/redfish/v1/Fabrics/CXL/Connections` for a host on a switch
binds a vPPB of the host's VCS, and a `DELETE` of the connection unbinds it
(see "Memory Binding (Connections)").

### PBR switches

DSP0288 1.4.0 maps neither Identify PBR Component (0700h) nor Identify PBR
Switch (5700h), and DSP8010's `Switch` has no property for who manages a
PBR switch. A switch that is a PBR switch (see item 15 of "Known Gaps" for
how cxl-fmd tells) has `Oem.Cxl.PBR`, of cxl-fmd's Oem schema; a switch
that is not has no `Oem`. Every property is what discovery, or the last
re-scan, read: a `GET` sends nothing.

| `Oem.Cxl.PBR` | From | Value |
|---------------|------|-------|
| `Ownership` | 0700h, Primary FM PID and Primary FM UUID (CXL r4.0 Table 8-303) | `Unowned`: the PID is FFFh, "no primary FM is registered". `Self`: the UUID is cxl-fmd's own, the one in `fm-uuid` of the state directory. `OtherFM`: any other, and any at all when cxl-fmd has no UUID |
| `PID` | 0700h, PID, Bits[11:0] | The PID of the switch; `null` for FFFh, "no PID has been assigned" |
| `PrimaryFM`, `SecondaryFM` | 0700h, the PID and UUID of each | `{"PID", "UUID"}`: the UUID as RFC 4122 writes it, bytes in the order of the field. Both `null` when the PID is FFFh, no such FM being registered: the UUID field then names nobody (cxl-fmd's reading: the table does not say what it holds) |
| `FMPIDMismatch` | 0700h and `--fm-pid` | `true` when the primary FM has cxl-fmd's UUID and a PID that is not `--fm-pid`. Only reported: no operation of Claim Ownership changes the PID of a registered FM (Table 8-304). `false` without `--fm-pid` |
| `State` | cxl-fmd | How far cxl-fmd is with the switch, in steps of its own naming after "PBR Fabric Discovery" (Section 7.7.12.2): `Seen`, `Identified` (0001h and 0700h read), `Owned` (`Self`, and the switch has a PID: found so, or claimed with `--pbr-manage`), `Routed` (it answers along the path of its PID alone: where the routing tables carried it already or, with `--pbr-manage`, once cxl-fmd has written them), `Read` (its ports, link partners, PID targets and table descriptors were read). `Seen` is not served yet |
| `Incomplete` | 5700h, 5702h, 5703h, 5705h, 5707h | `true` for a `Self` switch that answered 5700h, or one of the four commands it is then read with, Unsupported: each is "MPSW = Mandatory for PBR Switches" (Table 8-397). `LastError` says which, and for 5700h why. No command of the PBR Switch command set is sent to it again |
| `NumberOfDRTs`, `NumberOfRGTs` | 5700h, Number of DRTs and Number of RGTs (Table 7-114) | Absent unless 5700h was read: it is sent only to a `Self` switch |
| `GAESupportVCSs` | 5700h, GAE Support Map | The VCS ID of each bit set, "bit position corresponds to VCS ID". Absent as above |
| `DynamicRoutingModes` | 5700h, byte Bh | `Random` (Bit[0]), `CongestionAvoidance` (Bit[1], "Mix with CA"), `AdvancedCongestionAvoidance` (Bit[2], "Advanced CA"), `VendorSpecific1` (Bit[6]), `VendorSpecific2` (Bit[7]), each when set. Absent as above |
| `LastError` | cxl-fmd | `{"Opcode", "ReturnCode", "Message"}` of the last command the switch failed that keeps cxl-fmd from managing it: the opcode as a number (22272 is 5700h, and 22274, 22275, 22277 and 22279 are 5702h, 5703h, 5705h and 5707h, of an `Incomplete` switch; 1793 is 0701h, a Claim Ownership that left an `Unowned` switch with no primary FM, which stands until the next claim of it), the Return Code of Table 8-208 (0, Success, for a claim that returned it and did not take; `null` if no response was read), and cxl-fmd's reading of it. With `--pbr-manage` it is also what keeps a switch behind another from being reached by its PID, or the routing tables of a switch that is reached from being brought to the routes of the fabric (`Conditions`): 22280 or 22281 (5708h Get DRT, 5709h Set DRT) with the switch, the DRT and the entry or entries in `Message`, or 1792 (0700h) when the switch does not answer by its PID with its entries written. Absent when there is none |
| `Conditions` | cxl-fmd | With `--pbr-manage`, why a `Self` switch behind another is not reached by its PID, as one of: `RouteConflict` (an entry of a DPID Routing Table it needs is for a PID that another component has too, and is not what cxl-fmd would write: cxl-fmd leaves the entry, and writes no other for the switch), `RouteUnverified` (an entry could not be read or written, or the switch does not answer Identify PBR Component by its PID as itself: tried again at later re-scans), `RouteDependencyCycle` (the routes would close a loop of forwarding dependencies, Section 7.7.5.1: none is written). The switch is still read, out the port of the switch it is behind. Of a `Self` switch that is reached, on its endpoint or by its PID, it is what the last re-scan that read its DPID Routing Tables found: `RouteConflict` (an entry of its own tables is for such a PID and is not what cxl-fmd would write: that entry is left, and its others are written), `RouteUnverified` (its entries could not be read or written: tried again), `RouteDependencyCycle` (the routes of the fabric, with the entries its tables have, would close such a loop: none is written to it). Of any PBR switch, with or without `--pbr-manage`, also: `ISLDown` (a Fabric Port of the switch is one end of an Inter-Switch Link, both ends of which named each other in 5702h, whose link this end or the far end read as not up in 5101h when it was read last: Section 7.7.11.4.1. Without `--pbr-manage` reported only, and no route is written while one is down; with it, resolved: see "Known Gaps") and `Unreachable` (a switch behind another that is no longer where its path leads: it is sent nothing, and what is served of it is what it was last read as). Absent when there is nothing to report |

Of a `Self` switch cxl-fmd also reads, at discovery and at each re-scan,
what each port that is one end of a PBR link received from the far end
(Get PBR Link Partner Info, 5702h, Table 7-119: for a Fabric Port, and for
a DSP whose Connected Device Type is 06h, "PBR component"), the targets a
PID can be assigned to (Get PID Target List, 5703h, Table 7-122) and its
routing tables (Get Table Descriptors, 5707h, Table 7-130; as many
descriptors as 5700h counts DRTs and RGTs, the response having no total).
And, of each Downstream ES VCS it has, the PID that VCS is bound to with
the latency and the bandwidth of the path (Get PID Binding, 5705h, Table
7-126, sent with Target vPPB 0). A binding that a background operation
keeps back, the command being answered Background Command Started or Busy,
is not read, whatever was read of it before, and is asked for again at the
next re-scan: cxl-fmd does not wait for it.
The link partners and the PID targets are served (see "PBR links and PID
targets"), and so are the PID bindings and what they resolve to (see
"Systems Model"); the routing tables are not yet. The PIDs
among it count as in use when cxl-fmd assigns one (item 15 of "Known
Gaps").

`Status` of a PBR switch says whose it is, and the mapping is cxl-fmd's:

| `Ownership` | `Status/State` | Why |
|-------------|----------------|-----|
| `Unowned` | `StandbyOffline` | "This function or resource is enabled but awaits an external action to activate it" (Resource_v1): a primary FM has to register, "Management of a PBR device requires that a primary FM is registered" (Section 7.7.12.2) |
| `OtherFM` | `UnavailableOffline` | "This function or resource is present but cannot be used": it accepts from cxl-fmd only the commands that section lists |
| `Self` | `Enabled` | |

`Status/Health` is `Critical` while the switch is `Unreachable`
("A critical condition requires immediate attention", Resource_v1: what
is served of it may not be what it is now), `Warning` while there is a
`LastError` or another member of `Oem.Cxl.PBR/Conditions`, and `OK`
otherwise; `Status` has no `Conditions`
for it, `LastError` being where the cause is. An `Unowned` or `OtherFM` switch, and a `Self` one that
refuses cxl-fmd all the same (`LastError/Message` "lists this FM as
primary but refuses it"), has empty `Ports` and `VCSs` collections:
nothing that would fill them may be sent to it. The `Chassis` of a switch
is not changed by any of this.

`Switch` is served as `Switch.v1_11_0`, `Port` as `Port.v1_20_0` and
`Zone` as `Zone.v1_6_3`: the versions of `Switch` and `Port` that add
`CXL/PIDTargetList` and `LinkPartnerReceived`.

### PBR links and PID targets

What cxl-fmd read of a `Self` switch with Get PBR Link Partner Info
(5702h) and Get PID Target List (5703h) is served from what discovery and
the last re-scan read: a `GET` sends nothing. A mock topology is loaded
with what the two commands would have answered: a PID target for each port
of a `Self` switch, with the `pids` the file gives the port, and a link
partner for each end of a link of its `links` (see
[mock-topology.md](mock-topology.md), *PBR Switches*).

A `Port` that received a Link Partner Info VDM (Section 7.7.11.5.1) has
`LinkPartnerReceived`, from the block of Table 7-119 the switch returned
for it:

| `LinkPartnerReceived` | From | Value |
|-----------------------|------|-------|
| `PortId` | Far End Port ID | The number of the port that sent the VDM, as a string: the property is one in Port_v1 |
| `PBRId` | PID, Bits[11:0] | The PID of the sending port; `null` for FFFh, "the sending port's PID is un-initialized" |
| `DeviceType` | Device Type, Bits[15:12] | `Switch` for "0 = PBR switch", `Endpoint` for "1 = GFD"; absent for the other encodings, which are reserved |
| `LinkPartnerId` | Link Partner ID | The 16 bytes as 32 hexadecimal digits, the byte at the lowest offset first: "the first 16 bytes of the Identify Output Payload" of the sender (Table 8-216), so the PCIe Vendor ID, Device ID, Subsystem Vendor ID and Subsystem ID, each low byte first, then the Device Serial Number. The order is cxl-fmd's choice, Port_v1 giving the property no format |
| `PrimaryFMId`, `SecondaryFMId` | Primary FM UUID, Secondary FM UUID | As RFC 4122 writes a UUID, bytes in the order of the field; `null` when all zeros, "If this value has not been initialized, this value shall read all 0s" |

It is what the switch has of "the latest" VDM (Section 7.7.13.3), served
whatever the state of the link; the Standard FC VC List and UIO FC VC List
of the block are not served. The far end is taken as a switch port when
`DeviceType` is `Switch` and a switch cxl-fmd knows has that Link Partner
ID (one whose Device Serial Number is 0 is never matched) and a port of
that number. While the link of the port is up (`LinkStatus` `LinkUp`),
that port is the one member of `Links/ConnectedSwitchPorts`, and its
switch of `Links/ConnectedSwitches`; a port with the link down, or whose
partner is a GFD, a switch cxl-fmd does not know or a port that switch
has not, has neither.

No command reads what a port sends. `LinkPartnerTransmit` is the
`LinkPartnerReceived` of the port in `Links/ConnectedSwitchPorts`, and is
served only when that port received this switch's Link Partner ID and this
port's number in turn: the far end has to be a port of a `Self` switch,
and to agree. The two ports then name each other in
`Links/ConnectedSwitchPorts`, and each has in `LinkPartnerTransmit` what
the other has in `LinkPartnerReceived`. When the far end has not received
this port (its switch is not read, or it reports another partner) the
link is asymmetric: this port has the link to it, no
`LinkPartnerTransmit`, and `Oem.Cxl.PBR/Asymmetric` `true`.
`LinkPartnerExpected` and `LinkPartnerValidation` are not served: nothing
in the CXL specification corresponds.

A `Switch` whose PID targets were read has `CXL/PIDTargetList`, one member
for each entry of Table 7-122, in the order of the switch's list, and `[]`
if it has no target; the property is absent when the list was not read (a
switch that is not `Self`, or is `Incomplete`):

| `PIDTargetList` member | From | Value |
|------------------------|------|-------|
| `TargetID` | Target ID | "ID of PID Target for use in Configure PID Assignment" |
| `TargetType` | Target Type, Bits[2:0] | `FabricPort` (000b), `HostEdgePort` (001b, "Host Edge Port (USP/GAE)"), `DownstreamEdgePort` (010b); absent for the encodings that are reserved |
| `InstanceID` | Instance ID | "Index of PID for targets that can support multiple PIDs" |
| `VcsID` | VCS ID | Only of a `HostEdgePort`: "Valid only when Target Type is 1" |
| `PortID` | Physical Port ID | The number of the port, which is `PortId` of the `Port` |
| `PID` | PID, Bits[11:0] | The PID assigned; 4095 (FFFh) "if unassigned", as the property is not nullable in Switch_v1 |

`PID` is read-write in Switch_v1, and cxl-fmd does not assign a PID
through it: a `PATCH` of a `Switch` is `405`. With `--pbr-manage` cxl-fmd
assigns one itself to each target that has none (see item 15 of "Known
Gaps"), and the list is served as read after that. `CXL/MaxSupportedPIDs` is not
served, no field of the CXL specification giving it.

A `Port` of a switch whose PID targets were read, or that received a link
partner, has `Oem.Cxl.PBR` (`#Cxl.v1_0_0.Port`):

| `Oem.Cxl.PBR` | Value |
|---------------|-------|
| `PIDs` | `{"PID", "InstanceID", "TargetType"}` of each PID target whose Physical Port ID is this port and that has a PID, in the order of `PIDTargetList`; a target with no PID is only there. One for a Fabric Port or a Downstream Edge Port, and "A Host Edge Port may be assigned more than one PID" (Section 7.7.13.4). `[]` when the port has none, absent when the targets were not read |
| `Asymmetric` | `true` when the port has a member in `Links/ConnectedSwitchPorts` and no `LinkPartnerTransmit` (above), `false` otherwise; absent when the port received no link partner |

---

## HTTP Method Mapping

DSP0288 Sections 3 and 4: "Implementations shall map the following to HTTP
operations:"

| CXL Command Type | HTTP Method | Implemented (cxl-fmd) |
|------------------|-------------|:-----------:|
| CXL "get" commands | `GET` | Yes |
| CXL "set" commands (not actions) | `PATCH` or `PUT` | Partial |
| CXL "set" commands (actions) | `POST` | Partial |

Currently implemented write operations:
- `POST /redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks` - Create Memory Chunk (Set LD Allocations / Set Partition Info)
- `DELETE /redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks/{chunk}` - Delete Memory Chunk (Set LD Allocations / Set Partition Info)
- `PATCH /redfish/v1/Chassis/{id}/PCIeDevices/{dev}` - Set Timestamp
- `PATCH /redfish/v1/Chassis/{id}/Memory/{mem}` - Set Partition Info
- `POST /redfish/v1/Chassis/{id}/Memory/{mem}/Actions/Memory.ScanMedia` - Scan Media
- `POST .../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.SetPassphrase` - Set Passphrase
- `POST .../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.DisablePassphrase` - Disable Passphrase
- `POST .../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.Unlock` - Unlock
- `POST .../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.FreezeSecurityState` - Freeze Security State
- `POST .../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.PassphraseSecureErase` - Passphrase Secure Erase
- `POST /redfish/v1/Chassis/{id}/Memory/{mem}/Actions/Memory.SetPassphrase` - Set Passphrase, user (deprecated alias)
- `POST /redfish/v1/Chassis/{id}/Memory/{mem}/Actions/Memory.SetMasterPassphrase` - Set Passphrase, master (deprecated alias)
- `POST /redfish/v1/Chassis/{id}/Memory/{mem}/Actions/Memory.DisablePassphrase` - Disable Passphrase, user (deprecated alias)
- `POST /redfish/v1/Chassis/{id}/Memory/{mem}/Actions/Memory.DisableMasterPassphrase` - Disable Passphrase, master (deprecated alias)
- `POST /redfish/v1/Chassis/{id}/Memory/{mem}/Actions/Memory.FreezeSecurityState` - Freeze Security State (deprecated alias)
- `POST /redfish/v1/Chassis/{id}/Memory/{mem}/Actions/Memory.SecureEraseUnit` - Passphrase Secure Erase (deprecated alias)
- `POST /redfish/v1/Fabrics/CXL/Switches/{sw}/Ports/{port}/Actions/Port.ResetPPB` - Reset PPB
- `PATCH /redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices/{ld}/MemoryRegions/{region}` - Set DC Region Configuration
- `POST .../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.DynamicCapacityAdd` - Initiate Dynamic Capacity Add
- `POST .../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.DynamicCapacityRelease` - Initiate Dynamic Capacity Release
- `DELETE /redfish/v1/Chassis/{id}/PCIeDevices/{dev}/MemoryExtents/{ext}` - Initiate Dynamic Capacity Release from the extent's host only, answered `202` with a `Task` as the two actions above are: for an extent with a tag in a Sharable region, Tag-based, which releases every extent of that host with the tag, not only this one; Prescriptive of this one extent for any other (cxl-fmd's meaning of DELETE, see [DCD-FM-API.md](DCD-FM-API.md#delete-of-a-memoryextent); `DynamicCapacityRelease` for any other release)
- `POST /redfish/v1/Chassis/{id}/PCIeDevices/{dev}/Actions/PCIeDevice.CXLReferenceDCMemory` - DC Add Reference / DC Remove Reference

An SLD that a switch reports on one of its ports (`{switch}_port{n}_dev`)
is sent none of the memory device commands above. It has no MCTP endpoint
of its own, and the switch cannot pass them on: "Valid targets for the
tunneled commands include switch MLD Ports, valid LDs within an MLD, and
the LD Pool CCI in a Multi-Headed device" (CXL r4.0 Section 7.6.7.3.1).
Its `PCIeDevice` has no `CXLDevice/Timestamp`, a `PATCH` of the timestamp
returns 400, and the `Memory` writes and actions fail. An MLD on a switch
port is reached through that port. In mock mode (`--mock`) no command is
sent for any device, and these requests act on the mock's state as for any
other. The `Memory` writes and actions, and the chunk requests that send
Set Partition Info, are `409` unless cxl-fmd was started with
`--allow-mctp-restricted`, on hardware for every device but an SLD on the
kernel's mailbox, and in a mock for every device (see "Commands restricted
on MCTP").

The write operations on a `Connection`, which no DSP0288 rule maps (see
"cxl-fmd mapping (not in DSP0288)" above), are cxl-fmd's:

- `POST /redfish/v1/Fabrics/CXL/Connections` - Bind vPPB for a switch-attached host; for a direct-attached pair, the Connection it has already
- `DELETE /redfish/v1/Fabrics/CXL/Connections/{conn}` - Unbind vPPB, Simulate Managed Hot-Remove (switch-attached only)
- `POST /redfish/v1/Fabrics/CXL/Connections/{conn}/Actions/Oem/Cxl.ForceUnbind` - Unbind vPPB, Simulate Surprise Hot-Remove (cxl-fmd's Oem action)
- `POST /redfish/v1/Fabrics/CXL/Switches/{sw}/VCSs/{vcs}/VPPBs/{vppb}/Actions/Oem/Cxl.BindPID` and `.../Cxl.UnbindPID` - Configure PID Binding (5706h) of a vDSP of a Host ES VCS, with `--pbr-manage` (cxl-fmd's Oem actions; see "PID bindings")

A `POST` to `.../MemoryChunks/Members` or `/redfish/v1/Fabrics/CXL/Connections/Members`
is the same request as one to the collection, and is answered the same:
"Submitting a POST request to a resource collection is equivalent to
submitting the same request to the Members property of that resource
collection. Services that support the addition of Members to a resource
collection shall support both forms." (DSP0266 1.25.0 Section 7.9). The
`Members` of a collection that takes no `POST`, and a `GET` of any
`Members`, are `404`.

### Headers

Every response, errors included, has `OData-Version: 4.0` ("OData version
of the payload to which the response conforms") and `Cache-Control:
no-store`: Cache-Control "Shall be supported and indicates whether a
response can or cannot be cached" (DSP0266 1.25.0 Table 13, both
required). `no-store` is cxl-fmd's choice: a response is the fabric as it
was read, which hosts, switches and other requests change, and cxl-fmd
gives no `ETag` or `Last-Modified` that a cache could check a stored one
against.

A `200` to a `GET` has an `Allow` header, which "Shall be returned with the
HTTP 200 (OK) status code with any GET or HEAD operation to indicate the
other allowable operations for this resource" (Table 13): the methods the
resource takes, the same list a `405` for it has (see "HTTP Status
Codes"). `HEAD` is not supported (DSP0266 Section 7.4: "Services may
support the HEAD method"), and is answered `405`.

A `200` to a `GET` of a resource has a `Link` header to the JSON Schema of
its type: "A Link header containing rel=describedby shall be returned on
GET and HEAD requests for Redfish resources. If the referenced JSON Schema
is a versioned schema, it shall match the version contained in the value
of the @odata.type property returned in this resource" (DSP0266 Section
8.2). It is DMTF's published schema of the version `@odata.type` names, at
the URI that schema has as its `$id`, unversioned for a collection:

```
Link: <http://redfish.dmtf.org/schemas/v1/Chassis.v1_23_0.json>; rel=describedby
Link: <http://redfish.dmtf.org/schemas/v1/ChassisCollection.json>; rel=describedby
```

cxl-fmd serves no JSON Schema itself (cxl-fmd's choice). A body with no
`@odata.type` (`/redfish`, `/redfish/v1/odata`, `$metadata`, the XML
schemas, the message object of a completed Dynamic Capacity task monitor)
has no `Link`. No annotation `Link` is sent (Section 8.2: one "should be
returned").

A request whose `OData-Version` header is other than `4.0` is answered
`412 Precondition Failed`, whatever its method and URI, and nothing is
done: "Services shall reject requests that specify an unsupported OData
version. If a service encounters an unsupported OData version, it should
reject the request with the HTTP 412 Precondition Failed status code"
(DSP0266 Table 12). Its `@Message.ExtendedInfo` is Base `HeaderInvalid`,
whose argument "shall contain the full request header, including the
field name and field value" (Base.1.24.0.json): `OData-Version: 4.1`. A
request with no `OData-Version` is served as one of `4.0`: DSP0266
"Removed requirement for clients to include the OData-Version HTTP header
in all requests" (its change log).

---

## Status from Get Health Info

The `Status` of a memory device's `Chassis`, `PCIeDevice`,
`CXLLogicalDevice`, `Memory`, `MemoryDomain` and `MemoryChunk` comes from
Get Health Info (4200h, CXL r4.0 Table 8-315): an SLD's, or that of each
LD of an MLD or a Multi-Headed device added up. Health Status is a bit
field and Media Status an enumeration; every view maps them the same way
(`fmd_rollup_status()`), and the mapping is cxl-fmd's (DSP0288 maps Health
Status to `Status`, Comment 3, and Media Status to nothing):

- `State` is that of the worst Media Status (see "Media Status" in the
  README): only 03h, All Data Lost, is `UnavailableOffline`. The Health
  Status bits do not change it.
- An LD of an MLD that no command can be sent to is `UnavailableOffline`
  too, as its `CXLLogicalDevice`, its `Memory` and its `MemoryChunk`, with
  no `Health`: Get Health Info was never read from it. That is an LD of an
  MLD on a port of a switch which is itself reached through a PBR fabric
  (Fabric Crawl Out, 5701h). The MLD is two layers of tunnelling from the
  endpoint and is read; an LD of it would be a third, and "Components
  shall terminate the processing of a request that includes more than two
  layers of tunneling and provide an Unsupported return code" (CXL r4.0
  Section 7.7.13.2). Such an LD is known from what the MLD says of it (Get
  LD Allocations and the QoS commands), and its `Memory` writes and
  actions fail with nothing sent. The `Status` of the MLD's `Chassis`,
  `PCIeDevice` and `MemoryDomain` does not change for it: they add up the
  Get Health Info that was read, and none was. No switch is reached that
  way yet (cxl-fmd does not crawl a fabric), so no LD is in this state.
- `Health` is the worse of the Health Status bits, OR-ed then mapped
  (Hardware Replacement Needed is `Critical`; Maintenance Needed,
  Performance Degraded and Memory Capacity Degraded are `Warning`), and of
  the Media Status: 03h is `Critical`; 00h and 01h (Not Ready) add
  nothing; any other is `Warning`.
- Get Health Info is read when a device is discovered, and again
  (cxl-fmd's choice of when): on every `--rescan`, for each device found
  before it, and after a drain of a device's event logs that found a
  record in its Warning, Failure or Fatal Event Log, or an overflow of
  one. A change of Health Status or Media Status adds such a record:
  "When transitioning from 0 to 1, the device shall add an event to the
  Warning or Failure Event Log" (Maintenance Needed; the other bits name
  their logs), and of Media Status "When transitioning from any state to
  any other state, the device shall add an event to the Failure or Fatal
  Event Log" (Table 8-315). A bit going back to 0 adds none, which the
  `--rescan` timer covers. Which record it was is not looked at. A
  Multi-Headed device's logs are not read, nor those of an SLD on a switch
  port, which has no Get Health Info at all: a Multi-Headed device's pool
  LDs are read on the `--rescan` timer only. With `--rescan 0`, only the
  records do it.
- When Get Health Info was not answered Success, `Health` is left out,
  not reported `OK`: nothing is known of it. That is so of a read after
  discovery too: what an earlier read said is not served. Of several LDs, one that was
  not read leaves `Health` out unless another is known to be `Warning` or
  `Critical`, which it is at least. `State` is then that of the LDs that
  were read, `Enabled` if none was.
- A device's `Chassis` has `HealthRollup` too, the same as its `Health`:
  its `PCIeDevice` and `Memory` are views of the same health.
- A switch's `Chassis` is `Enabled` with no `Health`: a switch reads none
  ("It is prohibited for switches to support any commands from the Memory
  Device Command Set", Table 8-308, note 1). Its `HealthRollup` is that of
  every device on its ports, added up as above (Resource_v1: Health "shall
  represent the health state of the resource without considering its
  dependent resources", HealthRollup "the resource and its dependent
  resources").
- `Conditions` say why. DSP0288 1.4.0 Section 3 says implementations
  "shall adhere to the numbered comments referenced in the Comment
  column", and Table 1 maps Health Status to `Status` with Comment 3:
  "The Conditions property within the Status property is used to show why
  the Health property contains a value other than OK". So every view
  above has one Condition for each Health Status bit set, and one for each
  Media Status read that makes `Health` other than `OK` (02h to 09h, and
  a reserved value, with the value as its argument); 00h and 01h have
  none. A `Memory` also has one for each of Additional Status Bit[4],
  Corrected Volatile Error Count, and Bit[5], Corrected Persistent Error
  Count: "The Conditions property within the Status property of the
  Memory resource shall contain messages to indicate either the Corrected
  Volatile Error Count or Corrected Persistent Error Count flags are set"
  (Comment 4). These two do not change `Health` (cxl-fmd's choice:
  DSP0288 maps only Health Status to it, and Resource_v1 says the
  conditions "may affect the `Health`"), so a `Memory` can be `OK` with
  them. Of several LDs (an MLD's `Chassis`, a switch's), the `Conditions`
  are those of every LD read, with no `OriginOfCondition`. A Get Health
  Info that was not read gives none. There is no `Timestamp`: cxl-fmd does
  not know when a condition began.
- The messages, and `PIDBindingISLDown` of a PID binding on an
  Inter-Switch Link that is down (see "Systems Model"), are from cxl-fmd's
  registry `CxlHealth.1.0.0.json`
  (MessageIds `CxlHealth.1.0.<Key>`), served at
  `/redfish/v1/Registries/CxlHealth.1.0.0.json` and listed in
  `/redfish/v1/Registries` ("Local copy of a Redfish registry file", DSP0266
  1.25.0 Table 4). Of the DMTF message registries published at
  https://redfish.dmtf.org/registries/ (the latest of each of the 25,
  Base 1.24.0, ResourceEvent 1.5.0, Platform 1.5.0 and Device 1.0.0
  among them, as of 2026-11-17), none has a message for a CXL Health
  Status bit or Media Status. For Additional Status, ResourceEvent 1.5.0's
  `ResourceWarningThresholdExceeded` takes the threshold's value as an
  argument, which cxl-fmd does not read, and `ResourceErrorsDetected`
  says that errors were detected, not that a count reached its threshold.
  Each message is
  the description Table 8-315 gives (Health Status bits, Media Status);
  those of Additional Status are its "The device's count of total
  corrected errors has risen to or above the user-programmable ...
  threshold" with "volatile" or "persistent" put in. The name is cxl-fmd's
  Oem identifier `Cxl` followed by `Health` ("the defining organization's
  unique OEM identifier ... should be prepended to the registry name",
  Section 9.8.5); see "Oem identifier" under Known Gaps for what that
  identifier is.

| Get Health Info | `Status/Conditions` MessageId (`CxlHealth.1.0.`) | Severity | Views |
|-----------------|-------------------------------------------------|----------|-------|
| Health Status Bit[0] | `MaintenanceNeeded` | Warning | all |
| Health Status Bit[1] | `PerformanceDegraded` | Warning | all |
| Health Status Bit[2] | `HardwareReplacementNeeded` | Critical | all |
| Health Status Bit[3] | `MemoryCapacityDegraded` | Warning | all |
| Media Status 02h | `WritePersistencyLost` | Warning | all |
| Media Status 03h | `AllDataLost` | Critical | all |
| Media Status 04h | `WritePersistencyLossOnPowerLoss` | Warning | all |
| Media Status 05h | `WritePersistencyLossOnShutdown` | Warning | all |
| Media Status 06h | `WritePersistencyLossImminent` | Warning | all |
| Media Status 07h | `AllDataLossOnPowerLoss` | Warning | all |
| Media Status 08h | `AllDataLossOnShutdown` | Warning | all |
| Media Status 09h | `AllDataLossImminent` | Warning | all |
| Media Status 0Ah to FFh | `MediaStatusReserved` (the value, `0Ah`) | Warning | all |
| Additional Status Bit[4] | `CorrectedVolatileErrorCount` | Warning | `Memory` |
| Additional Status Bit[5] | `CorrectedPersistentErrorCount` | Warning | `Memory` |

## Oem schema

cxl-fmd's Oem properties and its one Oem action are described by its own
CSDL schema, `Cxl_v1.xml` (namespaces `Cxl` and `Cxl.v1_0_0`, in
`schema/oem/csdl`). It is served at `/redfish/v1/Schemas/Cxl_v1.xml`
("Local copy of a Redfish schema file", DSP0266 1.25.0 Table 4) and
`$metadata` references it there ("The OData metadata document may
reference additional schema documents that describe OEM-specific
extensions that the service uses", Section 8.4.2.2; a reference may be
"A relative URI to a local copy of the Redfish schema", Section
8.4.2.1). Every `Oem.Cxl` object has `@odata.type` naming its type, each
derived from `Resource.OemObject`, and so has the one `Links.Oem.Cxl`,
`#Cxl.v1_0_0.VirtualPCI2PCIBridgeLinks` of a vPPB bound to a PID, whose
`BoundVCS` links the `VirtualCXLSwitch` it leads to:

| Resource | `Oem.Cxl` `@odata.type` | Properties |
|----------|-------------------------|------------|
| `MemoryDomain` of a host (`/redfish/v1/Systems/{id}/MemoryDomains/{dom}`) | `#Cxl.v1_0_0.MemoryDomain` | `HostState` |
| `Connection` | `#Cxl.v1_0_0.Connection` | `Origin` |
| `Switch` that is a PBR switch | `#Cxl.v1_0_0.Switch` | `PBR` (see "PBR switches") |
| `Port` of a PBR switch whose primary FM is cxl-fmd, once its PID targets or a link partner of the port were read | `#Cxl.v1_0_0.Port` | `PBR` (`PIDs`, `Asymmetric`; see "PBR links and PID targets") |
| `VirtualCXLSwitch` of a PBR switch | `#Cxl.v1_0_0.VirtualCXLSwitch` | `PBR` (`Role`, `PIDBinding`; see "Systems Model") |
| `PCIeDevice` of a DCD | `#Cxl.v1_0_0.PCIeDevice` | `DynamicCapacity` (sizes in bytes) and `DynamicCapacityTags` (with `LastRefreshed`; see [DCD-FM-API.md](DCD-FM-API.md)) |
| `CXLLogicalDevice` of a DCD, once its host's regions or extents have been read | `#Cxl.v1_0_0.CXLLogicalDevice` | `DynamicCapacityRegionsLastRefreshed`, `DynamicCapacityExtentsLastRefreshed` |
| `MemoryChunk` of an SLD staged for a reset, to be added or removed (see "Staged chunks") | `#Cxl.v1_0_0.MemoryChunk` | `PendingPartition` (`NextVolatileCapacityBytes`, `ActivationResets`, `Removal`) |
| `MemoryRegion` of a DCD | `#Cxl.v1_0_0.MemoryRegion` | `RegionBaseOffsetBytes`, `RegionSizeBytes`, `BlockSizeBytes`, `LastRefreshed` |
| `MemoryExtent` | `#Cxl.v1_0_0.MemoryExtent` | `ExtentOffsetBytes`, `ExtentSizeBytes`, `LastRefreshed` |
| `Task` of a Dynamic Capacity add or release, or one taken up again after a restart (see "Operations under way across a restart") | `#Cxl.v1_0_0.Task` | `DynamicCapacity`, for a DC task; `OperatorDecision` (`Required`), while a task taken up again has not ended |

The action `#Cxl.ForceUnbind` of a switch-attached `Connection` is the
`ForceUnbind` action of the `Cxl` namespace, bound to
`Connection.v1_0_0.OemActions`: "#<OEMSchemaName>.<Action>" (Section
9.8.8). `#Cxl.BindPID` and `#Cxl.UnbindPID` of a vPPB are bound to
`VirtualPCI2PCIBridge.v1_0_0.OemActions` the same way (see "PID
bindings"). The schema, its names and every definition in it are cxl-fmd's;
see "Oem identifier" under Known Gaps for `Cxl`. There is no JSON Schema
of it, and no `/redfish/v1/JsonSchemas`.

## Error Responses

All error responses follow the Redfish error format: an `error` object with a `code`, a `message` and `@Message.ExtendedInfo` (see "Error Response Format").

### HTTP Status Codes

| Status | Meaning | When Used |
|--------|---------|-----------|
| 200 OK | Success | GET requests returning data; actions; a `POST` of a Connection the host has already, switch-attached (bound, `Absent` included) or direct-attached, with the Connection and `Location`; `CXLReferenceDCMemory` or a `MemoryRegion` `PATCH` the device accepted whose state could not be read back after it, with an error object whose `code` is `Base.1.24.Success`, with `Base.1.24.Success` in its `@Message.ExtendedInfo`, and whose message says not to send it again (see [DCD-FM-API.md](DCD-FM-API.md), Comment 3); the task monitor of a `DynamicCapacityAdd` or `DynamicCapacityRelease` that is `Completed`, with such an object whose message says what the host accepted or released |
| 201 Created | Resource created | POST to collections (MemoryChunks; a Connection whose bind the switch finished before answering, and the read after it shows); the task monitor of a bind once it has succeeded |
| 202 Accepted | Started, not finished | POST and DELETE of a Connection, and `#Cxl.ForceUnbind`, when the switch binds or unbinds in the background, or answered Success and the read of the VCS after it does not show it done, or its response could not be read (the `Task` `Interrupted`), with a `Task` and its monitor in `Location`; a `POST` of a Connection that is being bound (`Starting`), with the task of that bind; the task monitor while the task runs or is `Interrupted` (see "Binds and unbinds in the background"); `DynamicCapacityAdd`, `DynamicCapacityRelease` and a `MemoryExtent` `DELETE` the device accepted, or whose response could not be read, with a `Task` that follows the host (see [Tasks of an add or a release](DCD-FM-API.md#tasks-of-an-add-or-a-release)) |
| 204 No Content | Success, no body | DELETE requests, and `#Cxl.ForceUnbind`, finished at once (for an unbind, read back unbound); the task monitor of an unbind, or of a `MemoryExtent` `DELETE`, once it has succeeded |
| 400 Bad Request | Invalid request | Malformed JSON, missing required fields, invalid values; a Connection `POST` with other than one initiator and one target, whose host and device are not on the same switch (nor the device on a Downstream ES VCS bound by PID to the host's VCS, or that one without `--pbr-manage` and the operation journal), whose direct-attached host has no Connection to the device or head, whose chunk is not on the target, whose chunks are on more than one LD, whose `MemoryChunkInfo` names some of the target's chunks and not all, whose MLD target names no LD (no chunk), whose `AccessCapabilities` are not `Read` and `Write`, whose `AccessState` is not `Optimized`, that has `VolumeInfo`, or whose target is, or is reached through, a head that presents an MLD; a chunk `POST` that does not name exactly one LD of its device by its URI, or asks for what an allocation cannot be (see "Creating Memory Chunks"); a bind or unbind the switch answered Invalid Input, at once or at the end of the background operation (the task monitor); `#Cxl.ForceUnbind` of a direct-attached Connection; `ResetPPB` on a port that is not a DSP |
| 404 Not Found | Resource not found | Invalid resource ID or path; the initiator, target or chunk a Connection `POST` names; a Connection whose vPPB no longer holds what its ID names (a stale ID), on GET, DELETE and `#Cxl.ForceUnbind`, at the request's read or at the read just before Unbind vPPB (nothing sent); on hardware, an extent a Prescriptive release or `MemoryExtent` `DELETE` names that the read of its host for the task's baseline no longer lists, or, for the whole-tag `DELETE` of a tagged extent in a Sharable region, lists with another Tag, length or region (nothing sent) |
| 405 Method Not Allowed | Method not supported, with an `Allow` header | A method a resource does not take (`PUT` of any, `PATCH` of a Chassis, `POST` to a collection that takes none, `DELETE` of a Chassis, `HEAD`, `OPTIONS`), "If the resource exists but does not support the requested operation" (DSP0266 Section 7.5.3); `Allow` lists the methods it takes: `GET`, and `POST` for the `MemoryChunks` of a Chassis and the Connections, `PATCH` for a `PCIeDevice`, a `Memory` and a DCD `MemoryRegion`, `DELETE` for a Chassis chunk, a DCD `MemoryExtent`, a switch-attached Connection, and the monitor of a Dynamic Capacity task whose response could not be read. `PATCH` of a Connection (`Allow: GET, DELETE`, `GET` for a direct-attached one); `DELETE` of a direct-attached Connection (`Allow: GET`); `DELETE` of a task monitor but that of a Dynamic Capacity task whose response could not be read, while it runs (`Allow: GET`). A URI that is not a resource is `404` whatever the method |
| 409 Conflict | Resource conflict | Capacity exceeded, invalid state transition; a chunk `DELETE` or `POST` on a pool LD whose head has a Connection; a chunk `DELETE` of a chunk larger than its LD's allocation; a Connection to a port or LD bound, or being bound or unbound, for another vPPB (another host's VCS, or the whole port while an LD of it is, or the reverse); for a host whose VCS has no unbound vPPB, or is not read whole (more than 32 vPPBs, or past the 8 VCSs read; nothing sent); a `POST` of a Connection the host has that is being unbound (`Updating`); a Connection `POST` of a device on a Downstream ES that is not this FM's PBR switch, is not read whole as one, or has two Downstream ES VCSs bound to the host's VCS (nothing sent); a chunk `DELETE`, or a chunk `POST` that would change a bound LD or SLD, while a switch-attached Connection exposes it, or a vPPB the switch reads just before binds it or is Busy, or the switch is not read whole, or which head of a Multi-Headed device a binding there reaches cannot be told (see "Deleting Memory Chunks"; nothing sent); a Connection `POST` naming a staged chunk, or a pool LD of a head whose presentation is not known (see "MHD Memory Model"; nothing sent); without `--allow-mctp-restricted`, a request that would send a command Table 8-308 marks O4 for MCTP as an MCTP message (see "Commands restricted on MCTP"); a security action the device answered Invalid Security State; a Dynamic Capacity add, release or `MemoryExtent` `DELETE` for a host and Tag a `Task` already follows, or an add of a Tag whose `PendingLDs` has the host (`ResourceInUse`, nothing sent); the task monitor of an add the host was seen to accept none of |
| 412 Precondition Failed | A precondition that is false | A `POST`, `PATCH` or `DELETE`, that would otherwise be carried out, with an `If-Match` other than `*`, `If-Match: *` on an action, or `If-None-Match: *` on a resource or collection that is there: nothing is done (see "Conditional Requests"); a request of any method, to any URI, with an `OData-Version` other than `4.0`: nothing is done (see "Headers") |
| 413 Payload Too Large | Request body too large | Body exceeds 64KB limit |
| 500 Internal Server Error | The operation failed | A bind or unbind the switch failed (Internal Error, or another code), or another failure; the task monitor of a task that ended in `Exception` with a return code other than Invalid Input, Unsupported, Busy or Retry Required, with none, or whose switch is gone ("Outcome unknown"), or of a Dynamic Capacity task whose device is gone, or that ended with nothing of its command observed ("Outcome unknown"); "Outcome unknown" when a command's response could not be read, so whether the device carried it out is not known (check before sending it again), but for Bind vPPB, Unbind vPPB, 5604h and 5605h, whose requests are answered `202` with a task |
| 501 Not Implemented | Feature not implemented | A query parameter that starts with `$` (`$filter`, `$top`, `$skip`, `$select`, `$expand`, ...), on any method, with an `@Message.ExtendedInfo` entry `Base.1.24.QueryParameterUnsupported` naming each (DSP0266 Section 7.3.1; cxl-fmd supports none, and the service root has no `ProtocolFeaturesSupported`; other query parameters, such as `only` and `excerpt`, are ignored); a chunk `DELETE` whose allocation cxl-fmd cannot give back; a chunk `POST` on a Multi-Headed device whose LD Pool CCI is not known; a bind or unbind the switch answered Unsupported, at once or as the return code of the background operation (the task monitor) (Bind vPPB and Unbind vPPB are optional, "O" in CXL r4.0 Table 7-31); a security action whose command the LD's Command Effects Log does not list, that the device answered Unsupported, or on a pool LD of a Multi-Headed device (see "Security actions") |
| 503 Service Unavailable | Try again (no `Retry-After` header is sent) | A bind or unbind while the switch is Busy (at once, or as the return code of the background operation: the task monitor), after it answered Retry Required twice, or when the vPPB chosen was bound meanwhile; a DELETE or `#Cxl.ForceUnbind` of a Connection whose bind or unbind is under way (see "Forcing an Unbind" for the one exception), or whose vPPB reads 01h at the read just before Unbind vPPB with no unbind of that Connection's under way; a DELETE or `#Cxl.ForceUnbind` of a Connection whose VCS could not be read, at the request's read or at the one just before Unbind vPPB, and a Connection `POST` whose host's VCS could not be read, at the request's read or the one just before Bind vPPB (nothing sent); a Connection `POST` of a device on a Downstream ES that is not where its path leads (nothing sent); a Dynamic Capacity add, release or `MemoryExtent` `DELETE` on hardware whose host could not be read for the task's baseline, and an add of a non-zero Tag whose device's tag list (5608h) could not be read then (nothing sent); a chunk `DELETE`, or a chunk `POST` that would send Set LD Allocations or Set Partition Info, when a VCS of a switch that can expose the chunk could not be read just before (nothing sent; see "Deleting Memory Chunks"); with the operation journal, any request that would send Bind vPPB, Unbind vPPB, Set LD Allocations, Set Partition Info or Initiate Dynamic Capacity Add or Release whose record could not be written and synced, and every such request after one could not be synced (nothing sent; see "Operations under way across a restart") |

Which status each case gets is cxl-fmd's choice; neither DSP0288 nor the CXL
specification sets it.

### Conditional Requests

cxl-fmd returns no `ETag` header and no `@odata.etag`, so no entity tag a
client sends matches one of a resource's. A `POST`, `PATCH` or `DELETE`
with `If-Match` or `If-None-Match` has the condition evaluated before it
is carried out, as RFC 9110 has it ("the origin server MUST evaluate the
If-Match condition per Section 13.2 prior to performing the method",
Section 13.1.1, and the same of If-None-Match, Section 13.1.2), If-Match
first, then If-None-Match (Section 13.2.2):

- `If-Match`: "1. If the field value is "*", the condition is true if the
  origin server has a current representation for the target resource. 2.
  If the field value is a list of entity tags, the condition is true if
  any of the listed tags match the entity tag of the selected
  representation. 3. Otherwise, the condition is false." (Section
  13.1.1). So `If-Match: *` is true on a resource or collection that is
  there, whose `GET` answers `200`, and the request is carried out; it is
  false on an action, which has no representation (a `GET` of it is
  `404`). A list of entity tags is false, and so is any other value
  (`*, "x"`).
- `If-None-Match`: "1. If the field value is "*", the condition is false
  if the origin server has a current representation for the target
  resource. 2. If the field value is a list of entity tags, the condition
  is false if one of the listed tags matches the entity tag of the
  selected representation. 3. Otherwise, the condition is true." (Section
  13.1.2). So `If-None-Match: *` is false on a resource or collection that
  is there, and true on an action; a list of entity tags, which nothing
  matches, is true, and so is any other value.

A condition that is false is answered `412 Precondition Failed`, and
nothing is done or sent: "An origin server that evaluates an If-Match
condition MUST NOT perform the requested method if the condition evaluates
to false" (Section 13.1.1); for If-None-Match, "the 412 (Precondition
Failed) status code for all other request methods" (Section 13.1.2); "412
Precondition Failed: Precondition check, such as check of the
OData-Version, If-Match, or If-None-Match header, failed." (DSP0266 1.25.0
Table 14). Section 13.1.1 lets an origin server answer `2xx` instead when
the change "appears to have already been applied"; cxl-fmd does not (its
choice). Several field lines of one of these headers are one value, "by
appending each subsequent field line value to the initial field line value
in order, separated by a comma" (Section 5.3): `If-Match: *` on one line
and `If-Match: "x"` on another is `*, "x"`, which is false; an empty line
adds nothing. The `If-Unmodified-Since` and `If-Modified-Since` headers
are not evaluated: cxl-fmd keeps no modification dates. DSP0266 asks for
`If-Match` only of a service that returns ETags ("PUT and PATCH requests
for resources for which a service returns ETags shall support If-Match",
Table 6). The error's `@Message.ExtendedInfo` is `GeneralError`, its
message naming the condition that is false: Base `PreconditionFailed` is
for deep operations only ("The use of this message shall only be used in
responses for deep operations, since HTTP status code 412 is typically
used for this", Base.1.24.0.json).

Before follow-up review item 9 (decision 22), every such request was `412`
whatever the value of the header (review F18 claim 4, disposition F18.4a,
`*` included); before that, the header was ignored. A client that sent
`If-Match: *` to keep a write from being carried out now has it carried
out on a resource that is there.

A request answered `404` or `405` without the header is answered so with
it: "A server MUST ignore all received preconditions if its response to
the same request without those conditions, prior to processing the request
content, would have been a status code other than a 2xx (Successful) or
412 (Precondition Failed)" (RFC 9110 Section 13.2.1). An action is judged
there by its resource only: a `POST` with `If-Match` to an action that a
resource that is there does not have is `412`, and `404` without
(cxl-fmd's simplification). A `GET` is answered as one without the
header: a conditional GET is "If supported by the service" (DSP0266
Section 7.2.1), and cxl-fmd does not support it.

An `OData-Version` other than `4.0` is checked before any of this, and is
`412` whatever the method and URI (see "Headers").

### Error Response Format

Every error response is an `error` object with `code`, `message` and
`@Message.ExtendedInfo` ("The @Message.ExtendedInfo property should be
present in all error responses", DSP0266 1.25.0 Section 8.6):

- `code` is always `Base.1.24.GeneralError`: "If no better message exists
  or the ExtendedInfo array contains multiple messages, use GeneralError
  from the Base Message Registry only in the code property of the error
  object" (Section 9.5.11.2). Keeping one code is cxl-fmd's choice.
- `message` is cxl-fmd's own sentence on what went wrong, the same text as
  before `@Message.ExtendedInfo` was added. Table 16 has `message`
  "Displays a human-readable error message that corresponds to the message
  in the message registry": it is not GeneralError's registry text, but
  the sentence existing clients read, which the registry message in
  `@Message.ExtendedInfo` stands beside (cxl-fmd's choice).
- `@Message.ExtendedInfo` holds messages of the DMTF Base registry 1.24.0
  (`Base.1.24.0.json`, a copy of which is in `schema/dmtf/registries`):
  `MessageId` `Base.1.24.<key>` (the format is
  "<MessageRegistryPrefix>.<MajorVersion>.<MinorVersion>.<MessageKey>",
  Section 9.5.11.2), `Message` the registry's with `MessageArgs` put in,
  `MessageSeverity` (and the deprecated `Severity`, the same) the
  registry's, `RelatedProperties` where cxl-fmd knows the property, and
  `Resolution` the registry's unless cxl-fmd has a better one. Where no
  message of the registry fits, it is `GeneralError` with a `Resolution`
  of cxl-fmd's ("When an implementation uses GeneralError from the Base
  Message Registry in ExtendedInfo, the implementation should include a
  service-defined value for the Resolution property", Section 9.5.11.2).

The messages cxl-fmd uses, and when (cxl-fmd's choices):

| MessageId (`Base.1.24.`) | When |
|--------------------------|------|
| `InvalidURI` | `404` for a URI that is not a resource, with the URI; `400` for a chunk `DELETE` whose chunk is not in the MemoryDomain of its URI |
| `OperationNotAllowed` | `405` |
| `MalformedJSON` | `400` for a request body that is not JSON |
| `PropertyMissing` | `400` for a chunk `POST` with no `MemoryChunkSizeMiB`, or no `AddressRangeType` where one has to be named |
| `PropertyValueError` | `400` (and `404` for a Connection `POST` whose initiator, target or chunk is not found) where cxl-fmd knows which property is wrong |
| `ResourceInUse` | `409` for a resource bound, being bound or unbound, or exposed by a Connection, and for a command that may not go as an MCTP message; `503` for a device or switch that is busy or asked for a retry |
| `ResourceExhaustion` | `409` for a chunk its MemoryDomain cannot give, with the domain's URI; a Dynamic Capacity request the device has no room for |
| `ActionNotSupported` | `501` for an action the device does not support; `400` for `ResetPPB` on a port that is not a DSP and `#Cxl.ForceUnbind` of a direct-attached Connection |
| `ResourceCannotBeDeleted` | `501` for a chunk whose allocation cxl-fmd cannot give back, and a Connection the switch cannot unbind (Unsupported) |
| `PayloadTooLarge` | `413` |
| `InternalError` | `500` when cxl-fmd runs out of memory |
| `QueryParameterUnsupported` | `501`, one for each query parameter that starts with `$` |
| `HeaderInvalid` | `412` for an `OData-Version` other than `4.0`, with the header (`OData-Version: 4.1`) |
| `GeneralError` | everything else, with a `Resolution` of cxl-fmd's; a `500` "Outcome unknown" has "Read the resource to learn whether the request was carried out before it is resubmitted: cxl-fmd does not know." |

### Common Errors

**404 Not Found - Invalid Resource ID:**
```bash
curl -s http://localhost:8080/redfish/v1/Chassis/nonexistent | jq
```
```json
{
    "error": {
        "code": "Base.1.24.GeneralError",
        "message": "Resource not found",
        "@Message.ExtendedInfo": [
            {
                "MessageId": "Base.1.24.InvalidURI",
                "Message": "The URI '/redfish/v1/Chassis/nonexistent' was not found.",
                "MessageSeverity": "Critical",
                "Severity": "Critical",
                "Resolution": "Provide a valid URI and resubmit the request.",
                "MessageArgs": ["/redfish/v1/Chassis/nonexistent"]
            }
        ]
    }
}
```

**400 Bad Request - Missing Required Property:**
```bash
curl -s -X POST http://localhost:8080/redfish/v1/Chassis/cxl_mem0/MemoryDomains/cxl_mem0_domain0/MemoryChunks \
  -H "Content-Type: application/json" \
  -d '{}' | jq
```
```json
{
    "error": {
        "code": "Base.1.24.GeneralError",
        "message": "Invalid request body - MemoryChunkSizeMiB required",
        "@Message.ExtendedInfo": [
            {
                "MessageId": "Base.1.24.PropertyMissing",
                "Message": "The property 'MemoryChunkSizeMiB' is a required property and must be included in the request.",
                "MessageSeverity": "Warning",
                "Severity": "Warning",
                "Resolution": "Ensure that the property is in the request body and has a valid value and resubmit the request if the operation failed.",
                "MessageArgs": ["MemoryChunkSizeMiB"],
                "RelatedProperties": ["/MemoryChunkSizeMiB"]
            }
        ]
    }
}
```

**409 Conflict - Capacity Exceeded:**
```bash
curl -s -X POST http://localhost:8080/redfish/v1/Chassis/cxl_mem0/MemoryDomains/cxl_mem0_domain0/MemoryChunks \
  -H "Content-Type: application/json" \
  -d '{"MemoryChunkSizeMiB": 999999999}' | jq
```
```json
{
    "error": {
        "code": "Base.1.24.GeneralError",
        "message": "Insufficient capacity in memory domain",
        "@Message.ExtendedInfo": [
            {
                "MessageId": "Base.1.24.ResourceExhaustion",
                "Message": "The resource '/redfish/v1/Chassis/cxl_mem0/MemoryDomains/cxl_mem0_domain0' was unable to satisfy the request due to unavailability of resources.",
                "MessageSeverity": "Critical",
                "Severity": "Critical",
                "Resolution": "Ensure that the resources are available and resubmit the request.",
                "MessageArgs": ["/redfish/v1/Chassis/cxl_mem0/MemoryDomains/cxl_mem0_domain0"]
            }
        ]
    }
}
```

---

## Endpoint Reference

### Service Root

| Endpoint | Description |
|----------|-------------|
| `GET /redfish/v1` | Service Root |
| `GET /redfish/v1/odata` | OData Service Document |
| `GET /redfish/v1/$metadata` | OData Metadata Document |
| `GET /redfish/v1/Registries` | cxl-fmd's registries (`MessageRegistryFileCollection`) |
| `GET /redfish/v1/Registries/CxlHealth` | The `MessageRegistryFile` of `CxlHealth.1.0` |
| `GET /redfish/v1/Registries/CxlHealth.1.0.0.json` | The registry of the `Status/Conditions` messages (see "Status from Get Health Info") |
| `GET /redfish/v1/Schemas/Cxl_v1.xml` | The CSDL of cxl-fmd's Oem properties and Oem action (see "Oem schema") |

### Systems Model

Host systems that can access CXL memory.

| Endpoint | Description |
|----------|-------------|
| `GET /redfish/v1/Systems` | Systems Collection (hosts) |
| `GET /redfish/v1/Systems/{sys}` | Individual System (host) |
| `GET /redfish/v1/Systems/{sys}/MemoryDomains` | Host-visible Memory Domains (from Connections) |
| `GET /redfish/v1/Systems/{sys}/MemoryDomains/{dom}` | Host Memory Domain |
| `GET /redfish/v1/Systems/{sys}/MemoryDomains/{dom}/MemoryChunks` | Host Memory Chunks |
| `GET /redfish/v1/Systems/{sys}/MemoryDomains/{dom}/MemoryChunks/{chunk}` | Host Memory Chunk |

**Host Discovery:**

| Topology | Host Creation | System ID Format |
|----------|---------------|------------------|
| Switch-attached | One host per VCS (via USP), none for a Downstream ES VCS | `{switch_id}_host{N}` (e.g., `cxl_switch_0_host0`) |
| Direct-attached | Default "local" host | `local` |

For switch-attached topologies, each Virtual CXL Switch (VCS) represents a host connection via its Upstream Switch Port (USP). The FM discovers hosts by enumerating active VCSes.

For direct-attached topologies (no switch), a default "local" host is automatically created representing the system running cxl-fmd. This ensures the Systems collection always contains at least one system when devices are present.

For switch-attached topologies, real discovery makes a host only for a VCS
whose VCS State is Enabled: its USP ID is "Valid only when the VCS is
enabled" (CXL r4.0 Table 7-34). The mock does the same. A host made while
its VCS was enabled is not removed if the VCS is later read as disabled.

A Downstream ES VCS of a PBR switch makes no host either, on hardware and
in a mock topology. It is a VCS that is enabled and whose USP ID names a
Fabric Port (Current Port Configuration State 5h, Table 7-20): the USP ID
is the "Physical Port ID of the current VCS's Upstream Port, or the
current VCS's fabric physical Port ID of a Downstream ES VCS" (Table
7-34). No root port is above it on its switch: "the remote switch presents
a VCS that is connected to one of the Host ES vPPBs" (Section 7.7.6.1), so
its host is the host of the Host ES VCS it is bound to.

Which one that is, cxl-fmd works out on hardware from the two halves of
the binding (Section 7.7.12.3): "a binding command is sent to the
Downstream ES, assigning the PID of the Host edge port to a Downstream ES
VCS", which Get PID Binding (5705h) of that VCS gives, and one "to the Host
ES, assigning the PID of the desired Downstream ES FPort and associating
the binding with a specified vDSP", which is the Bound PID of a vPPB whose
Binding Status is 04h (5200h). A vPPB with a Bound PID leads to the
Downstream ES VCS whose USP ID is a Fabric Port that has that PID (5703h of
its switch), and that is bound to a PID of the Host Edge Port of the
vPPB's VCS (5703h of the Host ES: the target with that VCS ID, on its USP).
The Downstream ES VCS then has the host of that VCS, and a vPPB bound in
it (02h or 03h) is a Connection of that host. It is not resolved, and the
VCS has no initiator, when:

- either list or the binding is not read: a switch that is not cxl-fmd's
  own, or a binding kept back by a background operation;
- two Downstream ES VCSs are what the vPPB may lead to. Fabric Ports may
  share a PID and VCSs a Fabric Port, and "If multiple vDSP bindings use
  the same PID for the Downstream ES, different PIDs for the USP can
  distinguish their bindings" (Section 7.7.6.5): they tell the VCSs apart
  for the switch, and nothing cxl-fmd reads says which vPPB has which. The
  vPPB of the 04h binding is not asked with 5705h, whose answer would be
  that same Bound PID;
- vPPBs of two VCSs lead to the one Downstream ES VCS.

A mock topology gives the PID binding of a Downstream ES VCS in its
`pid_binding` (see [mock-topology.md](mock-topology.md)), and it is
resolved there as on hardware. A host made for a VCS before its USP ID was
read as a Fabric Port is not removed, and is no longer the host of that
VCS.

What is served of a VCS of a PBR switch, and of what it is bound to:

- `VirtualCXLSwitch` `Oem.Cxl.PBR.Role`: `HostES` for an enabled VCS whose
  USP ID names an Upstream Port, of "the single Edge Switch connected to
  the RP"; `DownstreamES` for a Downstream ES VCS, of "an Edge Switch other
  than the Host ES" (Table 1-1); `None` for any other, one that is not
  enabled included. That reading of the two terms for a VCS is cxl-fmd's.
- `Oem.Cxl.PBR.PIDBinding` of a Downstream ES VCS whose binding was read:
  `PID` (null for FFFh, "FFFh if unbound"), `LatencyEntryBaseUnit`,
  `LatencyEntry`, `BWEntryBaseUnit` and `BWEntry`, the fields of Table
  7-126 as read. A base unit is 8 bytes and an `Edm.Int64` is signed: one
  larger than that holds is null.
- A vPPB bound to a PID has `Links.Oem.Cxl.BoundVCS`, the Downstream ES
  VCS it leads to, when that VCS is bound to the vPPB's VCS alone (that
  is, it has the host of that VCS); otherwise it names none.
- While an Inter-Switch Link is down (`ISLDown`), a vPPB whose PID binding
  is on it, and the Downstream ES VCS it leads to, have the `Health`
  `Warning` and the Condition `CxlHealth.1.0.PIDBindingISLDown`, its
  argument the end of the link ("port 4 of" the switch's Id): the Host
  PID the Downstream ES VCS is bound to, routed from the Downstream ES, or
  the PID the vPPB is bound to, routed from the Host ES, goes out a port
  at one end of it, as the routes were last written (the routes cxl-fmd
  computes with the link up). "The FM manages any required topology
  changes associated with an ISL Link Down event, including clearing the
  PID binding between the Upstream ES and Downstream ES VCSs" (Section
  7.7.12.6.3): without `--pbr-manage` nothing is unbound, so the bindings
  that would be are shown; with it, the bindings on the link are listed
  when it goes down, and each half has the Condition until it is unbound
  (see "Known Gaps").
- The `Zone` of a Host ES VCS, and the `Links.Endpoints` of that VCS, have
  the targets bound in each Downstream ES VCS bound to it, after its own;
  the `Zone`'s `Links.InvolvedSwitches` is its switch, then the switch of
  each such VCS. The `Zone` of a Downstream ES VCS involves its own switch
  and has its own targets, and no host. A target Endpoint's `Links.Zones`
  has both Zones. `InvolvedSwitches` is served for a VCS of a PBR switch
  only.

#### PID bindings

With `--pbr-manage` and the operation journal (`--state-dir`), a vDSP (a
vPPB other than vPPB 0) of a `HostES` VCS of a PBR switch whose primary
FM is cxl-fmd has two Oem actions, `#Cxl.BindPID` and `#Cxl.UnbindPID`.
Without them neither is offered, and a `POST` to either is `400`
`ActionNotSupported`: nothing is written. DSP0288 1.4.0 maps no PBR
command, and the explicit actions are cxl-fmd's choice.

`#Cxl.BindPID` binds the vDSP to a Downstream ES VCS of another switch.
Its parameters are in its `@Redfish.ActionInfo`
(`.../VPPBs/{vppb}/BindPIDActionInfo`, `#ActionInfo.v1_6_0.ActionInfo`);
only `DownstreamVCS` is required:

| Parameter | Value |
|-----------|-------|
| `DownstreamVCS` | `{"@odata.id": "/redfish/v1/Fabrics/CXL/Switches/{sw}/VCSs/{vcs}"}`, the Downstream ES VCS |
| `LatencyEntryBaseUnit`, `LatencyEntry`, `BWEntryBaseUnit`, `BWEntry` | The fields of Table 7-127 sent to the Downstream ES, "so that CDAT information can be generated in the Downstream ES" (Section 7.7.12.3): integers, the entries from 0 to 65535, a base unit from 0 to the largest `Edm.Int64` |

A `DownstreamVCS` that is missing, or the entry or the base unit of the
latency or the bandwidth given without the other, is `400`
`PropertyMissing`; one out of its range, or a `DownstreamVCS` that names
no VCS, `400` `PropertyValueError`.

The latency or the bandwidth that is left out, entry and base unit, is
computed for the path the Host PID takes from the Downstream ES to the
Host ES on the routes cxl-fmd computes (cxl-fmd's choice). The entries and
base units are read as those of an ACPI HMAT System Locality Latency and
Bandwidth Information Structure, picoseconds and MB/s, and each base unit
is the least power of 10 times 1000 ps, or 1 MB/s, whose entry fits 16
bits:

- the latency is the number of ISLs of the path times
  `--pbr-isl-latency-ns`; without that option it cannot be computed, and
  a bind that leaves it out is `400`;
- the bandwidth is the least of the ISLs' of the path, each its negotiated
  link width (Get Physical Port State, 5101h) times the rate of its
  current link speed (1h 2.5 GT/s to 6h 64.0 GT/s) over 8 bits a byte,
  with nothing taken off for the encoding; an ISL whose width or speed is
  not read makes a bind that leaves it out `400`.

A bind is two Configure PID Binding (5706h) commands, in the order of
Section 7.7.12.3: "First, a binding command is sent to the Downstream ES,
assigning the PID of the Host edge port to a Downstream ES VCS", with the
latency and bandwidth and Target vPPB 0 ("Reserved when the binding target
is a Downstream ES VCS", Table 7-127); then one "to the Host ES, assigning
the PID of the desired Downstream ES FPort and associating the binding
with a specified vDSP", with the latency and bandwidth 0 ("Reserved when
the binding target is a Host ES VCS"). `#Cxl.UnbindPID` takes no
parameters, and unbinds the other way about, the vDSP first and then the
Downstream ES VCS, as the FM's tasks after an ISL goes down list them
("Unbinding any affected VHs' vDSP" before "Unbinding any affected VHs'
vUSP", Section 7.7.11.4.1); each command names the PID it unbinds.

What may be bound to what (cxl-fmd's rule, so that the binding reads back
as "Systems Model" resolves it), checked before anything is sent, `400`
otherwise with the reason in the message:

- the two switches are PBR switches of cxl-fmd's, read whole, with their
  PID targets (5703h), and are two;
- the vDSP is unbound; for an unbind it is bound to a PID and resolves to
  a Downstream ES VCS bound to its VCS alone (its `BoundVCS`);
- the Downstream ES VCS has its binding read (5705h), and is unbound, or
  bound to the PID this bind gives it with no vDSP leading to it (half a
  binding, whose second step did not happen: the bind then sends only the
  command to the Host ES, and does not undo the Downstream ES half if that
  command fails, as it was there before);
- the Host Edge Port of the vDSP's VCS and the Fabric Port of the
  Downstream ES VCS have PIDs;
- both PIDs are routed, and the Downstream ES sends the Host PID out a
  port that has the Downstream ES PID: traffic "is always transmitted by
  the same Host ES FPort and received by the same Downstream ES FPort"
  (Section 7.7.6.5);
- nothing would make two bindings that cxl-fmd could not tell apart: no
  other vPPB of the VCS is bound to that Downstream ES PID, and no other
  Downstream ES VCS on a Fabric Port with that PID is bound to that Host
  PID.

A PID binding of the vDSP or of the Downstream ES VCS under way is `409`;
Bind vPPB of a vDSP that a PID bind holds is refused. A bind while an
Inter-Switch Link between switches of cxl-fmd's is down (`ISLDown`) is
`503`, with nothing sent: the routes it would be judged on are not those of
the switches (see "Known Gaps"). With `--pbr-manage` that lasts until the
link is resolved, and again while a link that came up is being taken back
into the routes.

Each action answers `202` with a `Task` (`Bind PID` or `Unbind PID`, its
`Payload` the action), even when both commands were answered at once. A
first command the switch refuses is answered at once, with no task, as
`503` (Busy, or Retry Required twice), `501` (Unsupported), `400`
(Invalid Input) or `500`. Configure PID Binding has the Command Effect
Background Operation (Section 7.7.13.7): a command answered Background
Command Started is followed with Background Operation Status (0002h) of
its switch, along its path, and the task runs meanwhile. When the second
command fails, the first is undone, by the inverse command to the same
switch, and the task ends `Exception` with what failed and whether the
undo did. The task ends `Completed` when both switches, read again (5705h
of the Downstream ES VCS, 5200h of the Host ES), show the binding asked
for. Its monitor is then `204`, as the action has no response body; an
`Exception` is answered as the action would have been had the switch
refused it at once, `500` "Outcome unknown" when what a command did is not
known.

A command with no response may have started in the background all the
same: it is followed with Background Operation Status too, and judged on
what its switch reads only once that shows no operation under way, so
that nothing is undone that the switch is still carrying out. What a
command did is not known when its switch does not answer Background
Operation Status five times in a row, cannot be read, or is no longer a
PBR switch of cxl-fmd's that it reaches (another FM's, incomplete, or not
reached by its path): nothing more is sent to it or read of it, nothing
is undone, the task ends `Exception` with that said, and the journal
record of the command is left open, for the next start to end on what
both switches read.

Each command has its record in the journal before it is sent, under the
task's Id (see "Operations under way across a restart"). A mock topology
carries out each command on what it holds, and its `"pbr_faults"` has a
switch answer a Bind or Unbind with a return code (see
[mock-topology.md](mock-topology.md)).

**MemoryDomains from Connections:** A host's MemoryDomains are computed,
when served, from its Connections (see "Memory Binding (Connections)"),
whoever made the binding: one per Connection of the host whose
`Status.State` is `Enabled`. A `Starting`, `Updating` or `Absent`
Connection, or one whose target is not known (`Enabled` with `Health`
`Warning`), gives none: no memory is reachable through it, or none can be
named. Which Connections give one is cxl-fmd's choice.

- `Id`: the Connection's ID (e.g. `cxl_switch_0_vcs0_vppb1_p2`)
- `MemorySizeMiB`: the sum of its chunks; for an LD of an MLD or a
  Multi-Headed device that has none, the LD's size (cxl-fmd's choice)
- `Links.CXLLogicalDevices`: the CXLLogicalDevice(s) the Connection reaches
- `MemoryChunks`: one member per chunk of the target, each with its
  `MemoryChunkSizeMiB` and `AddressRangeType`, `MediaLocation` `Remote`
  ("created using remote media accessible through a fabric",
  MemoryChunks_v1), and `Links.Endpoints` the Connection's targets

This is what a binding makes reachable, not what the host has mapped: the
FM does not see that. "The switch prohibits any CXL.io access from the FM
to a bound SLD port and any CXL.io access from the FM to a bound LD within
an MLD component" (CXL r4.0 Section 7.2.3.1). Each host `MemoryDomain`
says so with `"Oem": {"Cxl": {"@odata.type": "#Cxl.v1_0_0.MemoryDomain",
"HostState": "NotObserved"}}` (cxl-fmd's Oem): what the host has accepted, mapped or put to use is not known to
cxl-fmd (see "What cxl-fmd can see of memory a host is given"). A domain
from a direct-attached Connection that is `Inferred` rests on no evidence
of a link either (see "What a Connection is").

### Chassis Model

CXL devices are modeled in the Chassis hierarchy.

| Endpoint | Description |
|----------|-------------|
| `GET /redfish/v1/Chassis` | Chassis Collection |
| `GET /redfish/v1/Chassis/{id}` | Individual Chassis (device or switch) |
| `GET /redfish/v1/Chassis/{id}/PCIeDevices` | PCIe Devices in Chassis |
| `GET /redfish/v1/Chassis/{id}/PCIeDevices/{dev}` | PCIe Device; a dynamic capacity device has its 5608h tag list in `Oem/Cxl/DynamicCapacityTags` |
| `GET /redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices` | CXL Logical Devices |
| `GET /redfish/v1/Chassis/{id}/PCIeDevices/{dev}/CXLLogicalDevices/{ld}` | CXL Logical Device |
| `GET .../CXLLogicalDevices/{ld}/MemoryRegions` | Dynamic capacity regions visible to the LD's host |
| `GET .../CXLLogicalDevices/{ld}/MemoryRegions/{region}` | DC Region |
| `PATCH .../CXLLogicalDevices/{ld}/MemoryRegions/{region}` | Set DC Region Configuration (`BlockSizeMiB`, `SanitizeOnRelease`) |
| `POST .../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.DynamicCapacityAdd` | Initiate Dynamic Capacity Add |
| `POST .../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.DynamicCapacityRelease` | Initiate Dynamic Capacity Release |
| `GET /redfish/v1/Chassis/{id}/PCIeDevices/{dev}/MemoryExtents` | Dynamic capacity extents on the device, one per host's extent (`ext_<ld>_<hex DPA>`) |
| `GET /redfish/v1/Chassis/{id}/PCIeDevices/{dev}/MemoryExtents/{ext}` | DC Extent |
| `DELETE /redfish/v1/Chassis/{id}/PCIeDevices/{dev}/MemoryExtents/{ext}` | Release the extent from its host only; with a tag in a Sharable region, every extent of that host with the tag goes |
| `POST /redfish/v1/Chassis/{id}/PCIeDevices/{dev}/Actions/PCIeDevice.CXLReferenceDCMemory` | DC Add/Remove Reference |
| `GET /redfish/v1/Chassis/{id}/MemoryDomains` | Memory Domains |
| `GET /redfish/v1/Chassis/{id}/MemoryDomains/{dom}` | Memory Domain |
| `GET /redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks` | Memory Chunks Collection |
| `POST /redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks` | Create Memory Chunk |
| `GET /redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks/{chunk}` | Memory Chunk |
| `DELETE /redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks/{chunk}` | Delete Memory Chunk |
| `GET /redfish/v1/Chassis/{id}/Memory` | Memory Collection |
| `GET /redfish/v1/Chassis/{id}/Memory/{mem}` | Memory Resource |
| `GET /redfish/v1/Chassis/{id}/Memory/{mem}/MemoryMetrics` | Memory Metrics |

### Fabric Model

CXL fabric topology (switches, ports, connections, zones).

| Endpoint | Description |
|----------|-------------|
| `GET /redfish/v1/Fabrics` | Fabric Collection |
| `GET /redfish/v1/Fabrics/CXL` | CXL Fabric |
| `GET /redfish/v1/Fabrics/CXL/Switches` | Switch Collection |
| `GET /redfish/v1/Fabrics/CXL/Switches/{sw}` | CXL Switch |
| `GET /redfish/v1/Fabrics/CXL/Switches/{sw}/Ports` | Port Collection |
| `GET /redfish/v1/Fabrics/CXL/Switches/{sw}/Ports/{port}` | Switch Port |
| `GET /redfish/v1/Fabrics/CXL/Switches/{sw}/Ports/{port}/Metrics` | Port Metrics |
| `GET /redfish/v1/Fabrics/CXL/Switches/{sw}/VCSs` | Virtual CXL Switch Collection |
| `GET /redfish/v1/Fabrics/CXL/Switches/{sw}/VCSs/{vcs}` | Virtual CXL Switch |
| `GET /redfish/v1/Fabrics/CXL/Switches/{sw}/VCSs/{vcs}/VPPBs` | vPPB Collection |
| `GET /redfish/v1/Fabrics/CXL/Switches/{sw}/VCSs/{vcs}/VPPBs/{vppb}` | Virtual PCI-to-PCI Bridge |
| `GET /redfish/v1/Fabrics/CXL/Endpoints` | Endpoint Collection (SLDs, LDs, MH-MLD heads, hosts) |
| `GET /redfish/v1/Fabrics/CXL/Endpoints/{ep}` | Fabric Endpoint (SLD, LD, MH-MLD head or host) |
| `GET /redfish/v1/Fabrics/CXL/Connections` | Connection Collection |
| `GET /redfish/v1/Fabrics/CXL/Connections/{conn}` | Connection (host-to-device binding) |
| `POST /redfish/v1/Fabrics/CXL/Connections` | Create Connection (binds memory to host) |
| `DELETE /redfish/v1/Fabrics/CXL/Connections/{conn}` | Delete Connection (unbinds memory) |
| `POST /redfish/v1/Fabrics/CXL/Connections/{conn}/Actions/Oem/Cxl.ForceUnbind` | Force the unbind (Simulate Surprise Hot-Remove) |
| `GET /redfish/v1/Fabrics/CXL/Zones` | Zone Collection |
| `GET /redfish/v1/Fabrics/CXL/Zones/{zone}` | Zone (VCS access domain) |

### Endpoints

Fabric Endpoints represent entities that participate in CXL communication. There are two types:

**Target Endpoints (Memory Devices)**

A host is bound to an SLD whole and to an MLD one LD at a time ("If the
bind target is a physical port connected to an MLD, then a corresponding
LD-ID must also be specified", CXL r4.0 Section 7.6.7.2.2). A target
Endpoint is what a binding reaches, so there is one Endpoint per logical
device. That is cxl-fmd's choice: Endpoint_v1 allows it and does not
require it.

- An SLD: Id the device's ID (unchanged)
- An LD of an MLD, or a pool LD of a Multi-Headed device: Id the LD's,
  `{dev}_ld{N}`, `N` its LD-ID or pool index. An MLD or a Multi-Headed
  device has no Endpoint of its own
- A head of a Multi-Headed device that presents an MLD: Id
  `{mhd}_head{H}`, `EntityType` `Memory`, no `EntityLink`. Its LDs are
  bound by an LD-ID "from 0 to n-1 relative to that head", which "The
  MH-MLD maps ... to the device-wide LD index in the MH-MLD's LD pool"
  (Section 2.5.1) by no rule the FM is told: a binding of one of them is
  shown to reach the head, not a pool LD
- `EntityType`: `CXLDevice` for an SLD or an LD, "the entity this
  endpoint represents is a CXL logical device" (Endpoint_v1), with
  `EntityLink` to its `CXLLogicalDevices/{N}` (`0` for an SLD), the type
  Endpoint_v1 says it should link to. DMTF names no EntityType for a CXL
  Type 3 target: this is cxl-fmd's choice
- `EntityRole`: `Target` (responds to memory requests)
- `EntityPciId`: Contains VendorId/DeviceId from device
- `Links.ConnectedPorts`: Switch port the device connects to (if
  switch-attached); for a pool LD, the port of the head it is mapped to
- `Links.Zones`: each VCS a vPPB of which is bound to this Endpoint, and the Host ES VCS each such Downstream ES VCS is bound to
- `Links.Connections`: each Connection whose `TargetEndpoints` has this
  Endpoint

What a vPPB is bound to: an SLD for Binding Status 02h on its port, the LD
with the Bound LD ID for 03h on an MLD's port, the pool LD mapped to the
head for 02h on the port of a head that presents an SLD, and the head for
03h on the port of a head that presents an MLD. The vPPB's
`Links.Endpoints` is that Endpoint; a Port's `Links.AssociatedEndpoints`
is each target Endpoint at the other end of its link; a
`CXLLogicalDevice`'s `Links.Endpoints` is its own Endpoint; a
`VirtualCXLSwitch`'s `Links.Endpoints` is its Zone's, with the targets of
each Downstream ES VCS bound to it (see "Systems Model").

A `VirtualCXLSwitch`'s `Links.Port` is the `Port` its USP ID names, found by
its Physical Port ID: "Physical Port ID of the current VCS's Upstream Port,
or the current VCS's fabric physical Port ID of a Downstream ES VCS. Valid
only when the VCS is enabled." (CXL r4.0 Table 7-34). So it is an Upstream
Port or, for a Downstream ES VCS, a Fabric Port, whatever the Id of that
`Port`; a USP ID that names no port of the switch gives no `Links.Port`.

`POST /redfish/v1/Fabrics/CXL/Connections` takes an LD Endpoint as the
target, with no chunks or with every chunk of that LD (400 for a chunk on
another LD, and for some of its chunks and not all), and a head Endpoint is
refused with 400. For compatibility, the ID of an MLD or of a Multi-Headed
device, which have no Endpoint any more, is still accepted as the target,
with `MemoryChunkInfo` naming every chunk of one LD, which is then the
target.

**Initiator Endpoints (Hosts)**
- Represent host systems that issue CXL.mem requests
- `EntityType`: `RootComplex`, with `EntityLink` to the host's
  `/redfish/v1/Systems/{host}`: Endpoint_v1 says the EntityLink of a
  RootComplex "should be of type `ComputerSystem`". What the FM knows of a
  host is the CXL root port its Virtual Hierarchy starts at, "Everything
  from the CXL RP down" (CXL r4.0 Table 1-1, VH). DMTF names no EntityType
  for a CXL host: this is cxl-fmd's choice. Not `Processor`: cxl-fmd serves
  no Processor resource
- `EntityRole`: `Initiator` (issues memory requests)
- `Links.Zones`: VCS the host connects through (if switch-attached)
- `Links.Connections`: each Connection of the host

Example host endpoint:
```json
{
    "@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/cxl_switch_0_host0",
    "EndpointProtocol": "CXL",
    "ConnectedEntities": [{
        "EntityType": "RootComplex",
        "EntityRole": "Initiator",
        "EntityLink": {"@odata.id": "/redfish/v1/Systems/cxl_switch_0_host0"}
    }],
    "Links": {
        "Zones": [{"@odata.id": "/redfish/v1/Fabrics/CXL/Zones/cxl_switch_0_vcs0"}]
    }
}
```

### Zones

Zones represent Virtual CXL Switches (VCS) as access domains. Each Zone contains all endpoints that participate in that VCS - both the host (initiator) and the devices (targets) bound via vPPBs.

- Zone ID format: `{switch_id}_vcs{N}` (e.g., `cxl_switch_0_vcs0`)
- `Links.Endpoints`: Array of all endpoints in this VCS:
  - Host endpoints (EntityRole=Initiator) connected via the VCS USP
  - Target endpoints (EntityRole=Target) bound to the VCS via vPPBs, each
    once: an MLD whose LD 0 is bound to VCS 0 and LD 1 to VCS 1 is its
    `{mld}_ld0` Endpoint in the one Zone and `{mld}_ld1` in the other
  - For a Host ES VCS of a PBR switch, then the targets bound in each
    Downstream ES VCS bound to it (see "Systems Model")
- `Links.InvolvedSwitches`, of a VCS of a PBR switch only: its switch,
  then the switch of each Downstream ES VCS bound to it
- Bidirectional links: Both hosts and devices include `Links.Zones` back-references

### Actions

| Endpoint | Method | Description |
|----------|--------|-------------|
| `.../Ports/{port}/Actions/Port.ResetPPB` | POST | Reset Physical Port PPB (offered on a DSP only) |
| `.../Memory/{mem}/Actions/Memory.ScanMedia` | POST | Scan media for errors |
| `.../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.SetPassphrase` | POST | Set the user or master passphrase (see "Security actions") |
| `.../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.DisablePassphrase` | POST | Disable the user or master passphrase |
| `.../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.Unlock` | POST | Unlock with the user passphrase |
| `.../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.FreezeSecurityState` | POST | Freeze the security state |
| `.../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.PassphraseSecureErase` | POST | Passphrase secure erase |
| `.../Memory/{mem}/Actions/Memory.SetPassphrase` | POST | Set user passphrase (deprecated alias) |
| `.../Memory/{mem}/Actions/Memory.SetMasterPassphrase` | POST | Set master passphrase (deprecated alias) |
| `.../Memory/{mem}/Actions/Memory.DisablePassphrase` | POST | Disable user passphrase (deprecated alias) |
| `.../Memory/{mem}/Actions/Memory.DisableMasterPassphrase` | POST | Disable master passphrase (deprecated alias) |
| `.../Memory/{mem}/Actions/Memory.FreezeSecurityState` | POST | Freeze security state (deprecated alias) |
| `.../Memory/{mem}/Actions/Memory.SecureEraseUnit` | POST | Passphrase secure erase (deprecated alias) |
| `/redfish/v1/Fabrics/CXL/Connections/{conn}/Actions/Oem/Cxl.ForceUnbind` | POST | Unbind vPPB with Simulate Surprise Hot-Remove (cxl-fmd's Oem action, switch-attached Connections only) |

**Note:** vPPB Bind and Unbind are done through the Connections API, a
`POST` binding and a `DELETE` unbinding (see "Memory Binding
(Connections)" below). A vPPB has no action, and a `PATCH` of its
`Links.Port` is not served.

---

## Memory Provisioning

Memory provisioning for CXL devices is performed through the MemoryChunks collection.

**Provisioning Model:** During discovery, cxl-fmd queries existing LD allocations from the device and creates MemoryChunks for already-allocated memory. The remaining (unallocated) capacity is tracked in the MemoryDomain but not represented as chunks until explicitly provisioned via POST. DELETE returns capacity back to the available pool.

On each `--rescan` the allocations of an MLD's or Multi-Headed device's LDs are read again (Get LD Allocations, in pages); when a page after the first cannot be read, the LDs it would have given keep their chunks as they were and are fenced as after an unclear Set LD Allocations (see "Deleting Memory Chunks"): the next chunk `POST` or `DELETE` of the device reads them first (cxl-fmd's choice).

**Domain size of an MLD or Multi-Headed device:** the domain's `MemorySizeMiB` is the Memory Size of Get LD Info (5400h), "Total device memory capacity" (CXL r4.0 Table 7-46), and what is left for a `POST` is that less the allocations of the LDs (Get LD Allocations, 5401h). Table 7-46 gives the field no unit: cxl-fmd reads it as bytes. A Multi-Headed device is sent Get LD Info on its LD Pool CCI, which need not support it (only the Multi-Headed command set "is required on the LD Pool CCI", Section 7.6.7.5); if it does not answer, its domain is the sum of the allocations of its pool LDs, with nothing left (cxl-fmd's choice). A device that reports more allocated than its Memory Size has a domain as large as its allocations, with nothing left, and a warning is logged (cxl-fmd's choice). A device with nothing allocated has a domain, with no chunks; an LD with nothing allocated has no chunk. There is no property for what is left: a `POST` larger than it is `409`.

**Allocations made elsewhere:** CXL has no notification of a change to an LD allocation, so cxl-fmd reads them again (cxl-fmd's choice of when): on the `--rescan` timer, Get LD Info and Get LD Allocations for every MLD and Multi-Headed device found before (a Memory Size that cannot be read is kept, and allocations that cannot be read change nothing); and before a chunk `POST` or `DELETE`, Get LD Allocations for the chunk's LD, whose Range 2 and the Memory Granularity the Set LD Allocations is then built from. Other LDs, and the Memory Size, are read on the timer only: a `POST` the domain has room for that the device has not is refused by the device, as Set LD Allocations "will fail if the device fails to allocate any of the allocations defined in the request" (CXL r4.0 Section 7.6.7.4.3), and is `500`. The chunks of each LD are then made to add up to its allocation (cxl-fmd's choice): what an LD gained is a chunk of its own, `{dev}_ld{N}_chunk` if no chunk has that ID or else `{domain}_chunk{boot}-{M}`, at the lowest offset where it fits (in pieces if no free range is that large), and what it lost comes off its chunks, the newest first, a chunk left with nothing going. A `DELETE` of a chunk that went that way is `404`. A domain whose Memory Size is not known keeps the capacity it had, raised if the allocations are larger.

### Creating Memory Chunks (POST)

**Basic request:**
```http
POST /redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks
Content-Type: application/json

{
    "MemoryChunkSizeMiB": 1024,
    "AddressRangeType": "Volatile"
}
```

**On an MLD or a Multi-Headed device**, the chunk names its LD:
```http
POST /redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks
Content-Type: application/json

{
    "InterleaveSets": [{
        "Memory": {"@odata.id": "/redfish/v1/Chassis/{id}/Memory/{id}_ld{N}"},
        "SizeMiB": 1024
    }]
}
```
or
```http
{
    "MemoryChunkSizeMiB": 1024,
    "Links": {"CXLLogicalDevices": [
        {"@odata.id": "/redfish/v1/Chassis/{id}/PCIeDevices/{id}/CXLLogicalDevices/{N}"}
    ]}
}
```

**Request Body:**
| Property | Type | Required | Description |
|----------|------|:--------:|-------------|
| `MemoryChunkSizeMiB` | integer | Conditional | Size of the chunk in MiB, greater than 0 (required unless InterleaveSets[0].SizeMiB provided; if both are, they are equal) |
| `AddressRangeType` | string | No | `"Volatile"` or `"PMEM"`; any other value is `400`. The device or LD has to have memory of that type, or partitionable capacity (Total Capacity less Volatile Only and Persistent Only, with a Partition Alignment) that could be, else `400`; an LD that did not answer Identify Memory Device takes any. Left out: the type all of its memory is now (see below); on an SLD whose memory is of both types, or of none known, `400`; on an LD, the chunk has none (`null`) |
| `AddressRangeOffsetMiB` | integer | No | Offset of the chunk in its domain, in MiB: from 0 to the domain's `MemorySizeMiB` less `MemoryChunkSizeMiB`. If omitted, the lowest offset where the chunk fits (first fit) |
| `InterleaveSets` | array | No | One entry at most (see below) |
| `Links.CXLLogicalDevices` | array | No | One entry at most: the LD, by the URI of its `CXLLogicalDevice` |

**InterleaveSets Entry:**
| Property | Type | Description |
|----------|------|-------------|
| `Memory` | object | The LD, by the URI of its `Memory` (`{"@odata.id": "/redfish/v1/Chassis/{id}/Memory/{id}_ld{N}"}`, or `.../Memory/{id}` for an SLD) |
| `SizeMiB` | integer | The chunk's size in MiB: `MemoryChunkSizeMiB`, if that is given too |
| `MemoryLevel` | integer | 1, or absent |
| `OffsetMiB` | integer | 0, or absent |
| `RegionId` | string | Absent (or empty) |

A chunk of an MLD, or of a Multi-Headed device's pool, grows the
allocation of one LD (a pool LD for an MHD), and the request names it:
`InterleaveSets[0].Memory` as the URI of its `Memory`,
`Links.CXLLogicalDevices[0]` as the URI of its `CXLLogicalDevice`, or both
if they name the same LD; exactly as cxl-fmd serves them. A request that
names none, an LD the device does not have, another device's, or several,
or that names one in another form (an LD's component ID, a URI with a
trailing `/`, a path that ends in the LD's ID), is `400`. Set LD
Allocations (5402h) gives an LD a "Range 1 Allocation Multiplier" and a
"Range 2 Allocation Multiplier" (CXL r4.0 Table 7-49) and nothing else, so
a request with more than one `InterleaveSets` entry, an `OffsetMiB` other
than 0, a `MemoryLevel` other than 1, a `RegionId`, or a `SizeMiB` other
than `MemoryChunkSizeMiB` is `400` too: an allocation cannot be any of
these. An SLD's chunk is of its one LD; it may name it, and nothing else.
The new size of the LD is a multiple of the domain's
`MemoryChunkIncrementMiB` (the Memory Granularity, Table 7-48), or the
request is `400`: checked before anything is made where cxl-fmd has the
granularity (an MLD; a mock MHD), and on a hardware MHD, whose
granularity discovery does not record, on Get LD Allocations before Set
LD Allocations is sent.

**Response:** Returns the created MemoryChunk resource with HTTP 201 Created.

Every size and offset in MiB, `InterleaveSets` entries included, is an
integer from 0 to 17592186044415 (2^44 - 1, the most MiB a byte count of
64 bits holds); one that is not, is negative or is past it is `400`, as is
a chunk that would not lie within its domain. `AddressRangeOffsetMiB` is
cxl-fmd's coordinate within the domain: DSP0288 maps no CXL field to it,
and no CXL command places an allocation at an offset, so it is never sent
to a device. Nothing is changed or sent for a request refused with `400`.

For a chunk of an MLD or MHD, the response has `Links.CXLLogicalDevices`,
the LD it grows, and one `InterleaveSets` entry, that LD's `Memory` with
the chunk's `SizeMiB`; `GET` of the chunk has the same link, and the LD's
`Links.MemoryChunks` lists the chunk.

**Hardware Behavior:**
- **MLD**: Issues `Set LD Allocations (0x5402h)` to increase the LD's memory allocation.
  The LD's Range 2 is kept as `Get LD Allocations (0x5401h)` reads it just
  before, and Range 1 takes the rest. The new size must be a multiple of
  `MemoryChunkIncrementMiB` (the Memory Granularity, Table 7-48); one that
  is not is refused with 400, as is one smaller than Range 2. The same
  holds for an MHD's pool LDs.
- **SLD**: A `"Volatile"` chunk of an SLD with partitionable capacity
  issues `Set Partition Info (0x4101h)` for the volatile capacity staged
  (or else active) plus the chunk, worked out and checked as in "Set
  Partition Info" above. Immediate is cleared: the device takes the new
  partitioning at its next reset, and the chunk is `StandbyOffline` until
  it does (see "Staged chunks"). Persistent data is lost if the persistent
  capacity changes. A `"PMEM"` chunk sends no command: it only divides
  cxl-fmd's own record of the domain. Nor does a `"Volatile"` chunk of an
  SLD with no partitionable capacity (Partition Alignment 0, or no
  capacity beyond Volatile Only and Persistent Only, Table 8-309), on
  which Set Partition Info "shall fail with an Unsupported error"
  (Section 8.2.10.9.2.2): the chunk is of the Volatile Only capacity,
  and taking them as a division of the domain is cxl-fmd's choice.

### Deleting Memory Chunks (DELETE)

```http
DELETE /redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks/{chunk}
```

**Response:** HTTP 204 No Content on success.

**Hardware Behavior:**
- **MLD**: Issues `Set LD Allocations (0x5402h)` to decrease the allocation
  of the chunk's LD by the chunk's `MemoryChunkSizeMiB`, what its `POST`
  added. The domain gets back what the LD gave back, as the response
  gives the LD's allocation ("The allocations provided in the response
  reflect the state of the LD allocations after the command is
  processed", CXL r4.0 Section 7.6.7.4.3): if that is less than the
  chunk, the chunk stays, with what was not given back, and the request
  is `500`. An LD with less allocated than its chunk is `409`, with
  nothing sent.
- **MHD**: the same, for a pool LD, on the LD Pool CCI (see "MHD Memory
  Model"); `501`, with nothing sent, when no LD Pool CCI is known.

**An unclear Set LD Allocations** (chunk `POST` and `DELETE` of an MLD or
MHD). Invalid Input, Unsupported, Retry Required, Invalid Payload Length
and Unsupported Mailbox or CCI are taken to mean the command was not
carried out: `500`, and the chunk is as it was. Any other outcome (another
return code such as Internal Error, a response libcxlmi cannot read, which
it reports as it reports a message not sent or not answered, or a Success
for another LD) does not say what the LD has, and Get LD Allocations is
sent to read it back (cxl-fmd's choice: the specification says only that a
response's allocations "reflect the state of the LD allocations after the
command is processed", Section 7.6.7.4.3). What it reads decides: the size
asked for is `201` or `204`; the size the LD had is `500` with the chunk as
it was; another size is `500` with the chunks of the LD made to add up to
it. If the read back fails as well the outcome is not known: `500` with a
message that says so, the chunk is kept (a `POST`'s counted as allocated),
and the LD is fenced: the next chunk `POST` or `DELETE` of the device reads
that LD first, and is `500` with nothing sent while it cannot be read. The
`--rescan` timer reads it too. Fencing is kept in memory only.

In mock mode (`--mock`) nothing is sent, and a chunk `POST` or `DELETE` of
an MLD or MHD changes the mock LD's `MemorySizeMiB` as Set LD Allocations
would a device's; a `"Volatile"` chunk of an SLD does not change the
mock's partition.
- **SLD**: A `"Volatile"` chunk of an SLD with partitionable capacity
  issues `Set Partition Info (0x4101h)` for the volatile capacity staged
  (or else active) less the chunk, staged for the next reset as on
  creation; a partition the device cannot be given is `400`, and the
  chunk stays. A staged chunk goes at once; an active one stays active
  until the reset, and is kept, removing, until then (see "Staged
  chunks"). A `"PMEM"` chunk, and a `"Volatile"` one of an SLD with
  no partitionable capacity, send no command.

**An unclear Set Partition Info** (chunk `POST` and `DELETE` of an SLD,
and a `PATCH` of its `Memory`). Of the command's "Possible Command Return
Codes" (CXL r4.0 Section 8.2.10.9.2.2), Unsupported, Invalid Input,
Retry Required, Invalid Payload Length, Media Disabled, Busy and Invalid
Security State, and Unsupported Mailbox or CCI, are taken to mean the
partition was not changed: `500` (`400` for a partition the device
cannot be given, as before), and the chunk is as it was. Any other
outcome (Internal Error, another code, or a response libcxlmi cannot
read, which it reports as it reports a message not sent or not answered)
does not say what the device has staged: with Immediate cleared "the
change in partitioning shall become the "next" configuration" (Table
8-311) whether or not the answer comes back, and Get Partition Info is
sent to read it back (cxl-fmd's choice, as for Set LD Allocations). The
volatile capacity it shows once what is staged takes effect decides: the
total asked for is `201` (the chunk staged) or `204`; any other is `500`
with the chunk as it was. If the read back fails as well the outcome is
not known: `500` with a message that says so; a `POST`'s chunk is kept,
staged, and a `DELETE`'s chunk is kept as it was. The SLD is fenced: the
next `--rescan`, and the next chunk `POST` or `DELETE` that would send
Set Partition Info (before anything else, and `500` with nothing sent
while it cannot be read), read Get Partition Info again. The chunk kept
is then judged as any staged chunk, and a `DELETE`'s chunk is deleted, as
a `DELETE` with the answer would have (staged: gone; active: removing),
when the device has the volatile capacity that `DELETE` asked for. A
`PATCH` of `Memory` with that outcome is `500` "Outcome unknown", and
its SLD is read again on the next `--rescan`. Fencing is kept in memory
only.

**While bound (409 Conflict):** a chunk that a switch-attached Connection
exposes (one that is not Absent: Starting, Updating and Enabled ones
included) is not deleted, and no chunk is created that would change the
allocation of a bound LD (Set LD Allocations) or, `"Volatile"`, the
partition of a bound SLD with partitionable capacity (Set Partition
Info). Delete the Connection
first. The CXL specification does not say whether an LD or SLD that is
bound may be changed; refusing it is cxl-fmd's choice. Direct-attached
Connections, which have no binding to undo, do not hold their chunks.

Before either request sends anything, the VCSs of each switch that can
expose the chunk are read again (Get Virtual CXL Switch Info, `0x5200h`):
the switch an SLD or MLD is on, and for a pool LD of a Multi-Headed device
the switch port its head is placed on and every switch port the device
was found through with no head placed there. Every vPPB read is looked
at, whether or not its VCS has a host and so a Connection (a VCS enabled
since discovery has none until the next rescan). The request is refused,
nothing sent:

- `409` when a vPPB is bound to the device's port (`02h`), or to the port
  and the chunk's LD (`03h`; for an MLD's chunk of no LD, or a head's
  port, any LD), or when a vPPB of such a switch is Busy (`01h`) or bound
  to a PBR ID (`04h`), which name no port (cxl-fmd's choice: such a vPPB
  may be the device's);
- `409` when the switch is not read whole (more than 8 active VCSs, or a
  VCS of more than 32 vPPBs: see "When the switch is read"), when a
  vPPB is bound to a switch port the Multi-Headed device was found
  through whose head cannot be told, or when what a head of the device
  presents is not known (see "MHD Memory Model");
- `503` when a VCS of such a switch could not be read: what it held
  before is not used. No `Retry-After` header is sent.

A fresh read does not fence another FM, or software on another CCI: a
binding made between the read and Set LD Allocations is not seen (see
"Binding").

The exception is a pool LD of a Multi-Headed device: no chunk of it is
deleted or created while the head the LD Map maps it to (Table 7-61) has
any Connection that is not Absent: a direct-attached host, or a vPPB
binding, `Unresolved` ones included. Which LD-ID of a head that presents
an MLD a pool LD is, is not known ("The MH-MLD maps the LD-IDs received
at a head to the device-wide LD index in the MH-MLD's LD pool", Section
2.5.1, by no rule the FM is told), so every pool LD mapped to a head that
has a host or a binding is taken to be in use (cxl-fmd's choice). A pool
LD mapped to no head can be changed.

### MLD Memory Model

For Multi-Logical Devices (MLDs), the memory hierarchy is:
- **MLD Device** → Chassis with `ChassisType: "Component"`
- **Memory Domain** → One domain per MLD, represents the device's total capacity
- **Memory Chunk** → Part of the allocation of one LD: discovery makes one
  per LD, its allocation, and each `POST` another on the LD it names
- **Memory** → Individual LDs as memory resources

What a chunk is, is cxl-fmd's choice: DSP0288 maps Get LD Allocations to
`MemoryChunkIncrementMiB` and an LD's `MemorySizeMiB` (Table 2), and no
CXL command to a chunk `POST`. In cxl-fmd:
- a chunk `POST` grows the allocation of the one LD it names (Set LD
  Allocations), and a `DELETE` shrinks it by the chunk's size; an LD can
  have several chunks;
- a chunk is not a unit of access: a Connection binds a whole LD, and
  exposes every chunk of it (its `MemoryChunkInfo`); a Connection `POST`
  that names some of them and not all is `400`;
- the chunk of an SLD is cxl-fmd's own division of the device: a `"PMEM"`
  one sends nothing, a reservation in cxl-fmd's record only.

**When an allocation takes effect.** cxl-fmd serves the allocation a Set
LD Allocations (5402h) response or a Get LD Allocations (5401h) read
gives as the LD's current one: the chunk of a `POST` is `Enabled`, and
can be in a Connection, at once, with no `StandbyOffline` state as a
staged SLD chunk has. That is cxl-fmd's choice, and it may be wrong for
a device: CXL r4.0 says of 5402h that "The allocations provided in the
response reflect the state of the LD allocations after the command is
processed, which allows the FM to check for partial success" (Section
7.6.7.4.3), and lists among its Command Effects "Configuration Change
after Cold Reset", "Configuration Change after Conventional Reset",
"Configuration Change after CXL Reset", "Immediate Configuration Change"
and "Immediate Data Change". Which of them a device has is
device-specific, and cxl-fmd does not read the Command Effects Log on
the CCI an MLD's 5402h is sent to (its FM-owned LD) or on an LD Pool
CCI, and keeps a Command Effect from any CEL it reads only for 4101h, of
an SLD (an LD's own CEL is read for the commands it lists alone).
Nor could a read show an allocation waiting for a reset: unlike Get
Partition Info, Get LD Allocations has no Next field, only "Number of
LDs", "Memory Granularity", "Start LD ID", "LD Allocation List Length"
and, per LD, "Range 1 Allocation Multiplier" and "Range 2 Allocation
Multiplier" (Tables 7-48 and 7-49). See Known Gaps.

Chunk IDs:

- the chunk of an LD, found at discovery: `{device}_ld{N}_chunk` (e.g.,
  `cxl_mld_0_ld0_chunk`), for an MLD and for a pool LD of a Multi-Headed
  device;
- the chunk of an SLD, found at discovery: `{device}_chunk0`;
- a chunk made with `POST`: `{domain_id}_chunk{boot}-{N}`, {boot} the
  boot id, 8 hexadecimal characters drawn at random each time cxl-fmd
  starts, and N from a counter of the domain that starts at 0 and only
  goes up: an ID a deleted chunk had is not given to another while
  cxl-fmd runs, and a POST never takes an ID some component has. N
  starts again at 0 when cxl-fmd starts, or when the device is
  discovered again; the boot id does not, so the URI of a chunk POSTed
  before a restart is `404` after it, and is not given to another
  allocation (cxl-fmd's choice: chunk IDs are not kept, and an old one
  names nothing; DSP0266 has "A resource tree should remain stable
  across service restarts", a should that these IDs do not meet). The
  IDs of chunks read back from the device, above, are the same after a
  restart;
- in the `{switch}_pool` domain of a switch's Chassis: `{device}_chunk` for
  an SLD on one of its ports, `{device}_ld{N}_chunk` for an LD of an MLD.

### MHD Memory Model

For Multi-Headed Devices (MHDs), the memory hierarchy is:
- **MHD Device** → Chassis with `ChassisType: "Component"`
- **Memory Domain** → One domain covering the entire LD Pool
- **Memory Chunk** → Part of the allocation of one pool LD, as for an MLD:
  discovery makes one per pool LD, and each `POST` another on the pool LD
  it names
- **Memory** → Individual pool LDs as memory resources
- **CXLLogicalDevices** → Pool LDs indexed by pool index (0 to total_lds-1)

Key differences from MLD:
- LD Pool can have **more than 16 LDs** (unlike MLD's 16 max)
- Each head sees **head-local LD-IDs** (0 to n-1), which map to pool indices
- FM uses **pool indices** in Redfish (not head-local IDs)
- A head's Connection reaches only the pool LDs mapped to it (the LD Map,
  Table 7-61): a `POST` naming a pool LD that is not mapped to the host's
  head is 400

**LD-ID Translation:**
```
Host 0 connects to Head 0: sees LDs 0,1,2 → maps to pool LDs 2,3,4
Host 1 connects to Head 1: sees LDs 0,1   → maps to pool LDs 0,5
FM Redfish view: all pool LDs 0-5 visible as CXLLogicalDevices/0 through /5
```

**Hardware Behavior:**
- POST uses LD Pool CCI `Set LD Allocations (0x5402h)` with pool index,
  preceded by `Get LD Allocations (0x5401h)`. The LD Pool CCI "may be
  exposed as an MCTP-based CCI or can be accessed via the Tunnel
  Management Command command through a head's Mailbox CCI" (CXL r4.0
  Section 2.5). cxl-fmd takes the endpoint that answered `Get
  Multi-Headed Info (0x5500h)` with no tunnel, where it discovered the
  device, to be the LD Pool CCI (its inference: the command set "is
  required on the LD Pool CCI", Section 7.6.7.5, which does not say only
  there), and sends both there with no tunnel. A device for which no LD
  Pool CCI is known is sent nothing, and the request is `501`.
- A head with one pool LD on a switch port is bound whole; a head that
  presents an MLD is not bound (see "Memory Binding (Connections)")

**What a head presents:** "A head with one LD mapped shall present itself
as an SLD and a head with more than one LD mapped shall present itself as
an MLD" (CXL r4.0 Section 2.5). cxl-fmd counts the LDs mapped to each head
over the whole LD Map of `Get Multi-Headed Info (0x5500h)` ("Port number
of the head to which each LD is assigned", Table 7-61), pool LDs past the
64 it keeps included. A map of up to 255 entries does not fit the 256-byte
response every CCI supports ("LD Map Length = Min (LD Map List Limit,
(Number of LDs – Start LD ID))", Table 7-61), so it is read a page at a
time from Start LD ID (Table 7-60). What a head presents is not known
(cxl-fmd's rule) when a page of the map could not be read, when `Get Head
Info (0x5501h)` did not give the head's Port Number, which is what the map
names a head by, or when no LD is mapped to the head (a head "shall have at
least one", Section 2.5). Then:

- the device's `CXLDevice.DeviceClass` is `MH_MLD` if another head
  presents an MLD, and is left out otherwise; it is `MH_SLD` only when
  every head is known to present an SLD (and with a map not read whole,
  or more heads than the 8 cxl-fmd keeps, it is never `MH_SLD`);
- the head has no Endpoint of its own, nor are its pool LDs listed as the
  Endpoints of a switch port;
- the head is placed on no switch port, nor is any other head of the
  device by inference (see below): a binding there is `Absent` or
  `Unresolved` rather than taken for another head's;
- a Connection `POST` naming one of its pool LDs is `409`, nothing sent;
- `--check` and the validator do not hold the device to the 1-to-16 LDs
  and presentation rules for that head, or for any head when the map was
  not read whole: the gap is cxl-fmd's read, not the device. A head with
  no LD mapped on a map read whole is still reported.

The map and the heads are read once, when the device is discovered: a
head whose presentation is not known stays so until cxl-fmd is restarted.

**One device on several CCIs:** a device can answer on more than one CCI,
and the serial number of Identify is the "unique identifier for this
device" (Table 8-216). Of a memory device opened through the kernel
(`/dev/cxl/memN`), where Identify is "PMB = Prohibited on the primary and
secondary mailboxes" (Table 8-215) and is not sent, it is the one the
kernel shows in sysfs (`serial`), which is the same Device Serial Number,
so that the device reached by MCTP as well is one device, on its MCTP
endpoint: the kernel's is discovered after it. One whose serial cannot be
read there (sysfs not mounted) or is 0 is named after its endpoint, and
is a device of its own besides the one MCTP reaches. A Multi-Headed
device's "LD Pool CCI may be exposed as an MCTP-based CCI or can be
accessed via the Tunnel Management Command command through a head's
Mailbox CCI", and "The FMLD within each head of an
MH-MLD shall expose and manage only the LDs that are mapped to that head"
(Sections 2.5 and 2.5.1). cxl-fmd keeps a Multi-Headed device as one
device, with each CCI it was found on as a route of a role (cxl-fmd's
inferences, as no command says what a CCI is):

- an endpoint that answers Get Multi-Headed Info with no tunnel, and more
  than one head, is the LD Pool CCI; the device is read there, and the
  commands for its pool go there;
- another endpoint with the serial number that answers Get LD Info, or an
  MLD on a switch port whose Identify through the switch gives it, is the
  FM-owned LD of a head that presents an MLD; one that answers neither is
  a CCI of the device whose role is not known. Neither is sent commands
  for the pool. A head's FM-owned LD is taken to be of the device's only
  head that presents an MLD, has its link up and is placed nowhere else;
  with two or more such heads, it is of none, and so it is when what any
  head presents is not known, or the device has more heads than the 8
  cxl-fmd keeps (either could be another head that presents an MLD). On a switch port, that head
  is placed on the port, until the port is no longer a DSP or reports
  another kind of device, or none: the head is then on no port, and the
  route through the port is dropped.

A device found first on a head (as an SLD or MLD, directly attached or on
a switch port; switches are discovered first) is replaced by the
Multi-Headed device when its LD Pool CCI is found, with new IDs (see
"Changes for Clients"). An endpoint whose answer is a temporary error is
asked again later, as in discovery. A device found on two CCIs that is not
Multi-Headed stays as it was first found.

### SLD Memory Model

For Single Logical Devices (SLDs):
- **SLD Device** → Chassis with `ChassisType: "Component"`
- **Memory Domain** → Represents the device's total capacity
- **Memory Chunk** → Volatile and/or persistent partitions
- **Memory** → Single memory resource for the SLD

---

## Memory Binding (Connections)

A host gets memory on a switch when a vPPB of its VCS is bound to the
memory device's port, or to an LD of it. cxl-fmd serves each such binding
as a `Connection`, and binds and unbinds vPPBs when a client creates and
deletes Connections. DSP0288 maps neither (see "cxl-fmd mapping (not in
DSP0288)"); what follows is cxl-fmd's design, with the CXL text it rests
on quoted.

### What a Connection is

A switch-attached Connection is a vPPB binding, as last read with Get
Virtual CXL Switch Info (5200h): the FM "issues Get Virtual CXL Switch Info
for each enabled VCS to check for all bound vPPBs in the system and create
a list of binding targets" (CXL r4.0 Section 7.6.6.2). No Connection is
stored. The list is computed whenever it is served, from the switch's VCS
tables and from the binds and unbinds cxl-fmd has under way, so the
Connections and the bindings cannot disagree, except by being as old as
the last read (see "When the switch is read").

Nothing the switch reports says who made a binding: no field of Get
Virtual CXL Switch Info (Table 7-34) or of a Binding Change (Table 7-80)
records it. A binding made by cxl-fmd, by the switch's initial
configuration, by another Fabric Manager, or through another CCI of the
switch, is a Connection all the same, and a `DELETE` unbinds it.

A vPPB gives a Connection when all of these hold (cxl-fmd's choice):

- its VCS's VCS State is Enabled: the host is known only by the USP ID,
  "Valid only when the VCS is enabled" (Table 7-34);
- its VCS has a host: a Downstream ES VCS, one whose USP ID names a
  Fabric Port, has the host of the Host ES VCS that is bound to it, once
  the vPPB with that binding is resolved to it, and none before (see
  "Systems Model");
- it is not vPPB 0: "vPPBs within a VCS are ordered in the following
  sequence: the USP vPPB, then the DSP vPPBs" (Section 7.1.4);
- its Binding Status is 02h (Bound Physical Port) or 03h (Bound LD), or a
  bind cxl-fmd started names it;
- the bound port has a memory device (an SLD, an MLD, or a head of a
  Multi-Headed device), or no device, or one cxl-fmd never discovered.

A port with a PCIe, Type 1 or Type 2 device, or a downstream switch, gives
none, and neither does a vPPB with Binding Status 04h (Bound PID). Those
are seen only on the vPPB, in `BindingStatus`.

A direct-attached Connection has no vPPB: there is no VCS, and no bind,
on a link from a host's root port to a device. That the link is the
Connection is cxl-fmd's choice. It derives one, always `Enabled`, with
`Oem.Cxl.Origin` saying where it comes from, for:

- the only direct-attached host (the `local` host of a topology with no
  switch) with each SLD and MLD that is on no switch port; for an MLD, its
  `TargetEndpoints` are all of its LDs. What an MLD on a root port gives
  its host, the specification does not say. With more than one
  direct-attached host, nothing says whose link a device is on, and there
  is none. Such a Connection is `Inferred`, with `Health` `Warning`: that
  a device answers on a management interface such as MCTP says nothing of
  which root port, if any, its CXL.mem link is on, and no CXL command
  reports that. It is still `Enabled`, so that the host has its
  `MemoryDomain`. A device reached through the mailbox of the kernel
  cxl-fmd runs on (`-i`) is on that host's hierarchy, but cxl-fmd does
  not tell it apart, and marks it `Inferred` too (cxl-fmd's choice);
- each head of a Multi-Headed device that is on no switch port and whose
  host is known, with the pool LDs that the LD Map (Table 7-61) maps to
  that head. Only a mock topology says which host a head is attached to
  (`attached_host`): no command maps a head to a host. Such a Connection
  is `Configured`, `OK`: the topology names the host.

#### Connection IDs

The ID is cxl-fmd's choice, and is the same after a restart while the
binding is:

| Connection | ID |
|------------|----|
| A vPPB bound to a port (02h) | `{switch}_vcs{V}_vppb{P}_p{N}` |
| A vPPB bound to an LD (03h) | `{switch}_vcs{V}_vppb{P}_p{N}_ld{L}` |
| A direct-attached SLD or MLD | `{host}_direct_{device}` |
| A direct-attached head of a Multi-Headed device | `{host}_direct_{mhd}_h{H}` |

`V`, `P`, `N` and `L` are the VCS ID, vPPB ID, Physical Port ID and LD-ID
in decimal. The vPPB is in the ID, so that a `DELETE` of an ID whose vPPB
now holds something else finds nothing (404) instead of unbinding the later
binding, and so that one LD shown on two vPPBs, which the specification
does not forbid, gives two Connections. A rebind of the same target to
another vPPB is another ID; a `POST` of that target finds it.

#### Properties

```json
{
    "@odata.id": "/redfish/v1/Fabrics/CXL/Connections/cxl_switch_0_vcs0_vppb1_p2_ld0",
    "@odata.type": "#Connection.v1_4_0.Connection",
    "Id": "cxl_switch_0_vcs0_vppb1_p2_ld0",
    "Name": "CXL vPPB Binding",
    "ConnectionType": "Memory",
    "Status": {"State": "Enabled", "Health": "OK"},
    "Links": {
        "InitiatorEndpoints": [{"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/cxl_switch_0_host0"}],
        "TargetEndpoints": [{"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/cxl_mld_0_ld0"}]
    },
    "MemoryChunkInfo": [{
        "MemoryChunk": {"@odata.id": "/redfish/v1/Chassis/cxl_mld_0/MemoryDomains/cxl_mld_0_domain0/MemoryChunks/cxl_mld_0_ld0_chunk"},
        "AccessCapabilities": ["Read", "Write"],
        "AccessState": "Optimized"
    }],
    "Oem": {"Cxl": {"@odata.type": "#Cxl.v1_0_0.Connection", "Origin": "Discovered"}},
    "Actions": {
        "Oem": {
            "#Cxl.ForceUnbind": {
                "target": "/redfish/v1/Fabrics/CXL/Connections/cxl_switch_0_vcs0_vppb1_p2_ld0/Actions/Oem/Cxl.ForceUnbind"
            }
        }
    }
}
```

- `Name`: `CXL vPPB Binding`, or `CXL Direct-Attached Connection`
- `Links.InitiatorEndpoints`: the host's Endpoint
- `Links.TargetEndpoints`: what the binding reaches: the SLD, the LD of an
  MLD, the pool LD mapped to a head that presents an SLD, or the head
  Endpoint (`{mhd}_head{H}`) for an LD of a head that presents an MLD (see
  "Endpoints"). Left out while `Absent`
- `MemoryChunkInfo`: one entry per chunk of the target: every chunk of an
  SLD, each chunk on the LD of an LD. A binding exposes the whole of what
  it reaches, and Bind vPPB has no field for how a host may use it (Table
  7-35): `AccessCapabilities` is always `Read` and `Write`. `AccessState`
  is `Optimized` once it is bound (`Enabled`), and `Transitioning` while a
  bind or unbind of it is under way (`Starting`, `Updating`): cxl-fmd's
  choice of Connection_v1's values. Left out while `Absent`, and when the
  target is not known
- `Oem.Cxl.Origin`: of a switch-attached one, `Service` or `Discovered`
  (see "Forcing an Unbind"); of a direct-attached one, `Inferred` or
  `Configured` (see above). cxl-fmd's Oem
- `Actions.Oem["#Cxl.ForceUnbind"]` (switch-attached only): see "Forcing
  an Unbind"

`Status` uses the standard `State` values; what each means here is
cxl-fmd's choice:

| `State` | `Health` | When |
|---------|----------|------|
| `Starting` | `OK` | cxl-fmd's bind of it is under way |
| `Updating` | `OK` | cxl-fmd's unbind of it is under way |
| `Enabled` | `OK` | bound, and what it reaches is known; a direct-attached Connection that is `Configured` |
| `Enabled` | `Warning` | bound, and what it reaches is not known: an LD of a head that presents an MLD (see "Endpoints"), or an LD-ID the MLD does not have; a direct-attached Connection that is `Inferred` |
| `Absent` | `OK` | bound, and no device is on the port (see "When a Device Is Removed") |

A `PATCH` of a Connection is answered `405 Method Not Allowed`, `Allow:
GET, DELETE` (`Allow: GET` for a direct-attached one): everything in it
is what the switch says. Connection_v1
marks the resource updatable; not taking a `PATCH` is cxl-fmd's choice.

#### When the switch is read

A `GET` sends no command: a Connection is as old as the last read of the
switch's VCSs (cxl-fmd's choice). They are read:

- when the switch is discovered;
- every VCS of the switch, before each `POST` and `DELETE` of a
  Connection and each `#Cxl.ForceUnbind`, as another FM, or a request
  through another CCI, may have changed one;
- every VCS of each switch that can expose a memory chunk, before a chunk
  `DELETE`, and before a chunk `POST` that would send Set LD Allocations
  or Set Partition Info (see "Deleting Memory Chunks");
- after a Binding Change (Virtual CXL Switch Event Record, Event Type 00h)
  that no task of cxl-fmd follows, once per poll of the switch's logs, all
  of its VCSs. The record's own binding fields are not taken as they are
  (cxl-fmd's choice);
- after the switch's event log overflowed;
- on the `--rescan` timer, which stays the backstop: whether a switch
  records binds made by another FM or through another CCI in logs this FM
  reads, the specification does not say;
- in mock mode, when a background bind or unbind is over.

cxl-fmd keeps at most 8 VCSs of a switch, and at most 32 vPPBs of each
(cxl-fmd's limits; the specification allows more: Number of VCSs is a
1-byte field of Identify Switch Device, Table 7-18, the Active VCS
Bitmask has a bit for each of 256 VCS IDs, and Number of vPPBs is a
1-byte field of Get Virtual CXL Switch Info, Table 7-34). A VCS with more
than 32 vPPBs is read from vPPB 0 to 31 only, and an active VCS past the
eighth is not read: a binding past those is not seen, so such a read is
taken as incomplete, not as what the switch has, and a warning is
logged.

### Creating Connections (POST)

```http
POST /redfish/v1/Fabrics/CXL/Connections
Content-Type: application/json

{
    "ConnectionType": "Memory",
    "Links": {
        "InitiatorEndpoints": [
            {"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/{host_id}"}
        ],
        "TargetEndpoints": [
            {"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/{endpoint_id}"}
        ]
    },
    "MemoryChunkInfo": [{
        "MemoryChunk": {
            "@odata.id": "/redfish/v1/Chassis/{dev}/MemoryDomains/{dom}/MemoryChunks/{chunk}"
        },
        "AccessCapabilities": ["Read", "Write"]
    }]
}
```

**Request Body:**
| Property | Type | Required | Description |
|----------|------|:--------:|-------------|
| `ConnectionType` | string | No | Not read; the Connection is `"Memory"` |
| `Links.InitiatorEndpoints` | array | Yes | Exactly one: the host's Endpoint |
| `Links.TargetEndpoints` | array | Yes | Exactly one: an SLD's Endpoint, or an LD's (`{dev}_ld{N}`). Accepted for compatibility: `/redfish/v1/Fabrics/CXL/Endpoints/{id}` with the ID of an MLD or a Multi-Headed device, which have no Endpoint, with `MemoryChunkInfo` naming the LD |
| `Links.InitiatorEndpointGroups`, `Links.TargetEndpointGroups` | array | No | Not supported: a body with either is 400 |
| `MemoryChunkInfo` | array | With an MLD or Multi-Headed device's ID | Chunks of the target; with an SLD or LD Endpoint it can be left out (or `[]`). It does not choose what is bound: a binding gives the whole SLD or LD, so if given it names every chunk of it that is not staged (an entry given twice is one): some and not all is 400, with nothing bound, and so it is of a target the host has already. A direct-attached MLD or head has one Connection for all its LDs: a `POST` naming one LD of it is answered `200` with that Connection, the chunks of the other LDs listed too (nothing is bound by it) |
| `MemoryChunkInfo[].MemoryChunk` | object | Yes, in each entry | Reference to the MemoryChunk |
| `MemoryChunkInfo[].AccessCapabilities` | array | No | `["Read", "Write"]` only: anything else is 400 |
| `MemoryChunkInfo[].AccessState` | string | No | `"Optimized"` only: anything else is 400 (see below) |
| `VolumeInfo` | array | No | Not supported: a body with it, even `[]`, is 400 (see below) |

`AccessState` is ReadWrite in Connection_v1, one of `Optimized` ("The
resource is in an active and optimized state"), `NonOptimized`,
`Standby`, `Unavailable` and `Transitioning` ("The resource is
transitioning to a new state"). A Connection cxl-fmd makes is `Optimized`
once it is bound and `Enabled`, which is where a `POST` that succeeds
ends (`201`; `202`, then `Enabled`; `200` of an `Enabled` one; an `Absent`
one lists no chunk), and Bind vPPB has no field for any other (Table 7-35); `Transitioning` is what the service serves
while a bind runs, not something to ask for. So `Optimized` is taken and
any other value is `400` (cxl-fmd's choice, rather than ignoring it).

`VolumeInfo` has no `OData.Permissions` annotation in Connection_v1 (where
`ConnectionType`'s is `Read`), so it is not one of the "service-controlled
properties" a create "may ignore" (DSP0266 Section 7.9). Of each entry's
`Volume`, "The endpoints referenced by the `InitiatorEndpoints` or
`InitiatorEndpointGroups` properties shall be given access to this volume"
(Connection_v1). cxl-fmd serves no `Volume`, and a binding gives memory, so
a body with `VolumeInfo` is `400`, even an empty one (cxl-fmd's choice).
Both are checked before anything is read from the switch: a `POST` of a
target the host has already, or of a direct-attached pair, is `400` too,
not `200`.

Every `@odata.id` is the URI the service serves the resource at: an
Endpoint is `/redfish/v1/Fabrics/CXL/Endpoints/{id}`, and a chunk
`/redfish/v1/Chassis/{device}/MemoryDomains/{domain}/MemoryChunks/{chunk}`,
its own device and domain. Any other form (another path ending in the same
ID, a relative URI, a trailing `/`) is 400, and so is the URI of the same
chunk in a host's view, `/redfish/v1/Systems/{host}/MemoryDomains/{dom}/MemoryChunks/{chunk}`
(cxl-fmd's choice: the Chassis URI is the chunk's own). An Endpoint or
chunk URI of that form whose ID nothing has is 404. `InitiatorEndpoints` "shall not be present if
`InitiatorEndpointGroups` is present", and `TargetEndpoints` likewise
(Connection_v1); cxl-fmd serves no `EndpointGroup`, so a body with either
`EndpointGroups` property is 400 (cxl-fmd's choice, rather than ignoring
it).

Each chunk named must be the target's, and the chunks of an MLD or a
Multi-Headed device must all be on one LD (400 otherwise). The target is:

| Target | Bound |
|--------|-------|
| An SLD on a switch port | The port, LD ID FFFFh ("Must be FFFFh for other EP types", Table 7-35) |
| An LD of an MLD on a switch port, or the MLD's ID with chunks of that LD | The port and the LD's LD-ID |
| A pool LD of a Multi-Headed device, or the device's ID with chunks of that LD, when the LD is mapped to a head on a switch port that presents an SLD | That head's port, LD ID FFFFh: "A head with one LD mapped shall present itself as an SLD" (CXL r4.0 Section 2.5) |
| A head that presents an MLD, its Endpoint, or a pool LD mapped to it | Nothing: 400. "The MH-MLD maps the LD-IDs received at a head to the device-wide LD index in the MH-MLD's LD pool" (Section 2.5.1) by no rule the FM is told |
| A pool LD mapped to a head whose presentation is not known (see "MHD Memory Model") | Nothing: 409. Whether the head is bound whole or per LD-ID is not known |
| A device on no switch port | Nothing: see "Direct-attached" below |

A host on a switch reaches only the devices of that switch (400 for a
device elsewhere, or for a direct-attached host and a switch-attached
device), and those of a Downstream ES bound to it by PID (below).

**A device on a Downstream ES.** "The Bind vPPB command is used to bind a
direct attached device or LD to a switch's VCS" (CXL r4.0 Section
7.7.12.3), the VCS of a Downstream ES as any other. A device on a PBR
switch other than the host's is bound to a vPPB of the Downstream ES VCS
of that switch that is bound by PID to the host's VCS (the one a vDSP of
the host's VCS leads to, its `BoundVCS`: see "PID bindings"), with Bind
vPPB (5201h) sent along the switch's path, and is a Connection of that
host. Everything below is then of that VCS: it is "the
host's VCS". Before anything is sent, in this order:

| The device's switch | Answer |
|---------------------|--------|
| Is not a PBR switch | `400`, as for any device of another switch |
| Is not this FM's (another FM's, one with no primary FM, or one that refuses it) | `409` |
| Is not where its path leads (`Unreachable`) | `503`: try again once a re-scan has found it |
| Is not read whole as a PBR switch (`Incomplete`) | `409` |
| Has no Downstream ES VCS bound by PID to the host's VCS (none, or its binding not read, or unbound) | `400` |
| Has two or more | `409`: which one the device goes in is not said (cxl-fmd's choice) |
| cxl-fmd was started without `--pbr-manage`, or without the operation journal (`--state-dir`) | `400` |
| Has that VCS's PID binding being made or undone (`#Cxl.BindPID`, `#Cxl.UnbindPID`, or the unbind of a binding an ISL that went down was on) | `409`: the VCS may be hot-removed from the host's any moment; try again |
| Has that VCS bound by PID over an Inter-Switch Link that is down (its `PIDBindingISLDown` Condition) | `503`: try again once the ISL Down is resolved |

Bind vPPB is no command of the PBR command sets, but one to a switch
reached through the PBR fabric is a write to that fabric, which cxl-fmd
makes only with `--pbr-manage` and the operation journal (cxl-fmd's
choice, as for its other PBR writes); a host and a device on one switch
need neither. The
Downstream ES VCS is looked for again once the switch's VCSs are read
(step 1 below), and is `400` if it is no longer the host's, `409` or `503`
as above if a PID binding task or an ISL that went down holds it by then.
The task of a bind in the background follows it along the switch's path,
as for any switch. A `DELETE` (or `#Cxl.ForceUnbind`) of a Connection in a
Downstream ES VCS, Unbind vPPB (5202h) along the switch's path, is a write
to the PBR fabric as the bind is: before anything is sent, even the read of
the switch's VCSs, it is `400` without `--pbr-manage` and the operation
journal, `409` on a switch that is not this FM's or is not read whole, and
`503` on one that is not where its path leads, which holds for a
`DELETE` of any Connection on a PBR switch.

**What a POST of a switch-attached target does.** With `fabric_lock` held
for the whole request, as for every write, in one step:

1. Every VCS of the switch is read (5200h). If the host's VCS could not
   be read, the answer is `503`; if it is not read whole (more than 32
   vPPBs, of which cxl-fmd reads 32, or past the 8 VCSs it reads: see
   "When the switch is read"), `409`. Nothing is
   answered from what was read of it before, and nothing is sent.
2. If the host's VCS has a Connection to the target already, whoever made
   it, the answer is that Connection: `200 OK` with it and `Location`
   when it is `Enabled` or `Absent`; `202 Accepted` with the task of the
   bind when it is `Starting`; `409 Conflict` when it is `Updating`.
   Nothing is sent. That a second bind of a target is not sent is
   cxl-fmd's choice: the specification does not say whether it is an
   error, and lists the return codes of Bind vPPB without conditions.
3. If the target is bound, or being bound or unbound, for another vPPB,
   the answer is `409`. This covers the whole port while an LD of it is
   bound, and an LD while the port is bound whole. An SLD port "is bound
   to only one VCS" (Section 7.2.3.1); that an LD, too, is bound to one
   vPPB only is cxl-fmd's reading.
4. The lowest vPPB above 0 of the host's VCS that reads unbound (00h) and
   has no bind or unbind of cxl-fmd's under way is chosen; if there is
   none, `409`.
5. The bind is recorded as under way, and the VCSs are read again: if
   the host's VCS could not be read this time, or is wider than read,
   `503` or `409` as in step 1 and nothing is sent. Then Bind vPPB
   (5201h) is sent.

The other VCSs of the switch are taken as read in step 1 even if one of
them could not be: whether the target is bound for another vPPB there
(step 3) is judged on what was last read of it (cxl-fmd's choice).

So eight `POST`s of one target send one Bind vPPB, and `POST`s of two
targets never choose the same vPPB.

**Response:**

| Switch's answer | HTTP |
|-----------------|------|
| Success, and the VCSs, read after it, show the vPPB bound to the target | `201 Created`, the Connection, `Location` |
| Success, and the read after it does not show that (the host's VCS could not be read, or the vPPB holds anything else) | `202 Accepted`, a `Task`, `Interrupted`, `Location` the task monitor; the Connection is `Starting` until a read of the VCS settles it (see "Binds and unbinds in the background") |
| Background Command Started | `202 Accepted`, a `Task`, `Location` the task monitor; the Connection is `Starting` meanwhile (see "Binds and unbinds in the background") |
| Busy, or Retry Required twice ("An optional single retry may resolve the issue", Table 8-208), or the vPPB chosen was bound meanwhile | `503` |
| Invalid Input | `400` |
| Unsupported | `501` (Bind vPPB is "O", optional, in Table 7-31) |
| Internal Error, or another code | `500` |

The status codes are cxl-fmd's choice; the errors are listed in "HTTP
Status Codes".

**Direct-attached.** A direct-attached host and device have their
Connection already (see "What a Connection is"): a `POST` of the pair is
answered `200 OK` with it, and sends nothing. A pair that has none, such as
a host and a chunk of a pool LD not mapped to the host's head, is `400`.

### Binds and unbinds in the background

"All binding operations are executed as background commands" (CXL r4.0
Section 7.6.7.2.2). A switch answers Bind vPPB or Unbind vPPB with
Background Command Started and finishes later, one such command at a time.
cxl-fmd does not wait:

| Request | Answer | Then |
|---------|--------|------|
| `POST .../Connections` | `202 Accepted`, a `Task`, `Location:` the task monitor | The Connection is listed, `Starting`, and is in the task's `CreatedResources` while it runs; it is `Enabled` when the bind is over, and gone if the bind failed |
| `DELETE .../Connections/{id}` | `202 Accepted`, a `Task`, `Location:` the task monitor | The Connection stands, `Updating`, until the vPPB reads unbound; then a `GET` of it is `404` |
| `POST` of a target being bound for the host | `202 Accepted` and the same `Task` | |
| Another bind or unbind while the switch is busy | `503 Service Unavailable` | Try again |
| `GET /redfish/v1/TaskService/TaskMonitors/{id}` | `202` and the `Task` while it runs or is `Interrupted`; then `201` and the Connection for a bind, `204` for an unbind, or the error the request would have had (see below) | |

The task is at `/redfish/v1/TaskService/Tasks/{id}`, `{id}` being
`{boot}-{n}`: the boot id (see "Chunk IDs") and a counter that starts at
1 each time cxl-fmd starts, taken when the task is made, before the
command is sent (a request refused then leaves its number unused). With a
boot id drawn at random each time, a monitor or `Task` URI of an earlier
run is `404`, not another operation's task: "If the operation has been
completed and the service has already deleted the task, the service may
return the HTTP 410 Gone or 404 Not Found" (DSP0266 1.25.0 Section 12.2).
The one exception is a task whose operation was under way when cxl-fmd
stopped: with the operation journal, it is served again under its Id (see
"Operations under way across a restart"). The format is cxl-fmd's choice. Its `PercentComplete` is
the Percentage Complete of Background Operation Status (0002h), which the
event loop reads until the operation is over, or a Binding Change for the
vPPB ends it. A bind is `Completed` only when the vPPB, read again, is
bound to the port and LD asked for; an unbind only when it reads unbound.
Otherwise the task ends in `Exception`, with the return code of Background
Operation Status when the switch logged the operation as failed: "Failed
bind and unbind operations generate events to the Warning Event Log"
(Table 7-80). A switch that finishes a bind before it answers is answered
for with `201`, and no task.

Once the task is over, its monitor answers as the request that started it
would have, had the switch answered at once: "the task monitor shall
return: • The appropriate HTTP status code ... • The headers and response
body of the initial operation, as if it had completed synchronously. If
the initial operation fails, the response body shall contain an error
response" (DSP0266 1.25.0 Section 12.2). A task that ended with the
switch's return code is answered as a `POST` (a bind) or `DELETE` (an
unbind) the switch refused with that code at once: Invalid Input `400`,
Unsupported `501`, Busy or Retry Required `503`, any other `500`, with
the same error body. An unbind is answered as its `DELETE`, which the
task's `Payload` names, even when `#Cxl.ForceUnbind` sent it. A task that
failed with no return code (the switch logged the operation failed, or
the vPPB is not what was asked) is `500` with what was found. A task whose
switch is gone is `500` with a message that starts "Outcome unknown":
whether the switch bound or unbound the vPPB before it went is not known.
So is one whose vPPB, read with no word from the switch, shows what was
asked as it did before the command (see below). Which status each of these
gets is cxl-fmd's choice.

The outcome is judged only on a read of the vPPB made after the switch
said the operation was over (cxl-fmd's choice). A vPPB that still reads
01h, "Bind or unbind in progress" (Table 7-34), is still being bound or
unbound, and a VCS that cannot be read (Get Virtual CXL Switch Info, 5200h,
fails) says nothing either way: the task stays `Running` and the switch is
asked again. Success is never taken without a read that shows it; a failure
the switch reported is taken without one. After five such answers in a row
the task is lost (see below).

A Binding Change record is taken as the end of a task only if its vPPB
Binding Status, Port ID and LD ID fit it. Of a Binding Change, 33h "contains
the updated binding state of a vPPB following the binding change"
(Table 7-80), and 34h and 35h likewise, but nothing in a record says which
command it is of: one read while a bind is under way can be that of an
earlier unbind of the same vPPB. So the fields only turn a record away
(cxl-fmd's choice): an Informational one fits only if it shows what the
task asked for (unbound, for an unbind), a Warning one only if it does not,
and neither if it shows 01h. An Informational one that fits is turned
away too when the vPPB read the same before the command, or was not read
then (see below): it can be of an earlier bind or unbind. One turned away
has the VCSs read again, as a record no task follows does, and the task
goes on until Background Operation Status says it is over.

What the vPPB read before the command is recorded with the bind or unbind
when it is recorded as under way, before Bind vPPB or Unbind vPPB is sent:
its Binding Status, and its Bound Port ID and Bound LD ID when they are
valid (Table 7-34), from the read of the VCSs the request starts with
(step 1 of "What a POST of a switch-attached target does"; a `DELETE`
reads them too), or "not read" if that VCS could
not be read. The task carries it. A vPPB that already read what the command
asks for (bound to that port and LD, or unbound) reads the same afterwards
whether or not the switch carried the command out. So where the outcome
rests on the vPPB alone (a Binding Change record, or a lost task, below),
a vPPB that reads what was asked shows it done only if it read otherwise
before (cxl-fmd's reading). Background Operation Status that says the
operation is over with Success is the switch's word, and is taken with a
vPPB that agrees, whatever it read before. A forced unbind sent while an
unbind runs keeps the vPPB as read before the first: it is the same
unbind.

The task of a bind or unbind is made before Bind vPPB or Unbind vPPB is
sent. If it cannot be (no memory), nothing is sent, and the request is
`500`: nothing is left that the switch carries out with no task following
it.

A task is lost when its switch is gone, or does not answer Background
Operation Status five times in a row (or answers five times that the
operation is over with no read of the vPPB to show it). The switch's VCSs
are then read:

- The switch is gone: the task ends in `Exception`, what was under way is
  forgotten, and the Connection is what the vPPB is (none).
- The vPPB reads anything but 01h: the task ends on what it reads, as
  above, but with no return code; its message says it was read from the
  vPPB. If it reads what was asked, and read that before the command too,
  or was not read before it, the task ends in `Exception` instead: whether
  the switch carried the command out is not known, its monitor is `500`
  "Outcome unknown", and the Connection is what the vPPB is.
- The vPPB still reads 01h, or cannot be read: the task is `Interrupted`
  (Task_v1: "the task has been interrupted but is expected to restart and
  is therefore not complete"), with no `EndTime` or `TaskStatus` and a
  message saying why; its monitor still answers `202`. What was under way
  is kept: the Connection stays `Starting` or `Updating`, and a `DELETE`
  of it is `503`. The switch is no longer asked how it went (Return Code
  "Only valid when Percentage Complete = 100", Table 8-217, and the
  switch may run another command since). Each later read of that switch's
  VCSs (after a Binding Change record, on the `--rescan` timer, and before
  each `POST`, `DELETE` and `#Cxl.ForceUnbind`) ends the task on what the
  vPPB then reads, once it no longer reads 01h; a `DELETE` of the
  Connection is that read too. With `--rescan 0`, on a switch whose
  event logs are the host's, only a request makes that read. If the
  switch goes, the task ends in `Exception`.
- The switch is behind another, in a PBR fabric, and is no longer where
  it was found (a re-scan found so): the task is `Interrupted` in the same
  way, without the switch being asked how it went or its vPPB read, as
  what answers along its path may be another component. It ends on the
  first read of the switch's VCSs once it is found again.

A bind or unbind the switch answered with Success at once has a task too
when the read of the VCSs after it does not show it done: that VCS could
not be read, or the vPPB holds anything but what was asked (01h
included). The request is answered `202` with that task, `Interrupted` at
once with a message that says so, and it ends as a lost one does, on the
first read that sees the vPPB settled; the Connection is `Starting` or
`Updating` meanwhile. A retried `POST` is `503`, and sends nothing, while
the VCS cannot be read, and `202` with the same task while the vPPB reads
01h; the read that sees the vPPB settled ends the task, and the `POST` is
then answered from that read (`200` if the vPPB reads bound to the
target, a new bind if it reads unbound). The
binding is recorded as made by this run (`Oem.Cxl.Origin` `"Service"`)
only once a read shows it. "All binding operations are executed as
background commands" (CXL r4.0 Section 7.6.7.2.2), and Success is a
possible return code of Bind vPPB and of Unbind vPPB all the same; that
Success with no read to show it is a task, not `201` or `204`, is
cxl-fmd's choice.

A bind or unbind whose response cannot be read is followed the same way.
libcxlmi gives the same result for a request it did not send, one the
switch did not answer, and an answer it could not read, and Bind vPPB and
Unbind vPPB carry nothing that names the request (Tables 7-35 and 7-36):
the switch may have carried it out, and only a read of the vPPB tells. The
request is answered `202` with its task, `Interrupted` at once with a
message that starts "Outcome unknown", and what was under way is kept: the
Connection is `Starting` or `Updating`, a `DELETE` or `#Cxl.ForceUnbind`
of it is `503` and sends nothing while the vPPB reads 01h or its VCS
cannot be read, and a retried `POST` is answered as above. The first read
that sees the vPPB settled ends the task, as for a lost one: `Completed` if
it reads what was asked and did not before, `Exception` otherwise. Once it
has ended a request is taken as any other: a `DELETE` of a Connection whose
vPPB still reads bound sends Unbind vPPB again. If no task can be kept for
it (no memory), the request is `500` "Outcome unknown".

Which tasks become `Interrupted`, and that a read of the vPPB ends them,
are cxl-fmd's choices. The specification sets no time limit on a bind or
an unbind, and cxl-fmd does not abort one (see "Forcing an Unbind").

### Operations under way across a restart

With `--state-dir` (on hardware, by default `$STATE_DIRECTORY` or
`/var/lib/cxl-fmd`; with `--mock`, only when given), cxl-fmd keeps an
operation journal, `journal.jsonl` in that directory. None of Bind vPPB
(5201h), Unbind vPPB (5202h), Set LD Allocations (5402h), Set Partition
Info (4101h), Initiate Dynamic Capacity Add (5604h) or Release (5605h)
carries an identifier the device reports back (Tables 7-35, 7-36, 7-72,
7-73), and discovery reads what the devices have, not what was asked of
them nor under which `Task`; so the record is cxl-fmd's own. The journal,
its format and every rule below are cxl-fmd's choices; DSP0266 does not
require a task to outlive a restart.

- Before one of those commands is sent, a record of it is written and
  synced (`fdatasync`): the `Task` Id (or an Id of the same form for a
  chunk change, which has no task), the device by its Id and serial
  number, what is asked, the baseline it is judged against (the vPPB, the
  LD's allocation, the partition, the host's extents) and what it holds.
  If the record cannot be written and synced, nothing is sent: the request
  is `503`, and so is every later one that would send such a command,
  until cxl-fmd is restarted (a sync that failed once says nothing of what
  reached the disk).
- When the operation is over (the device refused it, its task ended, a
  read showed what it did), a second record says so. It is not synced: if
  it is lost, the next start looks again at an operation that is over, and
  ends it on what the device shows.
- At start-up, after discovery and before any request is taken, each
  operation with no second record is taken up again:
  - a bind or unbind is its `Task` again, under its Id, `Interrupted`, with
    `Oem.Cxl.OperatorDecision` `Required`; its Connection is `Starting` or
    `Updating`, and its vPPB held, as for a task whose switch stopped
    answering (above). The switch's VCSs are read at once, and the first
    read that shows the vPPB settled ends it, judged against the vPPB as
    recorded before the command;
  - a `DynamicCapacityAdd`, `DynamicCapacityRelease` or `MemoryExtent`
    `DELETE` is its `Task` again, under its Id, with its request, baseline
    and hold on the host and Tag, followed as one whose response could not
    be read (see [Tasks of an add or a release](DCD-FM-API.md#tasks-of-an-add-or-a-release)):
    served `Interrupted` with `Oem.Cxl.OperatorDecision` while it runs,
    it ends on what the host's lists show, or after 3 reads that show
    nothing of it. 5603h and 5608h cannot tell an add that was never sent
    from one the host has not answered;
  - the LD of a Set LD Allocations is read (5401h); while it cannot be,
    no chunk of its device changes, as after a response that was lost;
  - the SLD of a Set Partition Info is read (4100h); while it cannot be,
    no chunk that changes its partition is made or deleted. A chunk
    `POST`ed is made again, staged, under its Id, if the device has the
    Next Volatile Capacity it asked for; a chunk `DELETE`d is deleted if
    the device has the decrease;
  - a Claim Ownership (0701h, sent only with `--pbr-manage`: see item 15
    of "Known Gaps"; a record of kind `pbr_claim`, with the switch, its
    path, the FM PID and UUID claimed with and the PID assigned) holds
    nothing. Its record is on the disk before it is sent, and ends in the
    same run on what Identify PBR Component shows after it; a record left
    open is of a claim cxl-fmd stopped in, or after which the switch did
    not answer. Its switch is asked who its primary FM is
    (Identify PBR Component, 0700h), and the record ends on the answer:
    `done` if it is the FM UUID of the record, `lost` if it is another,
    `failed` if the switch has no primary FM. The claim is never sent
    again from its record. The record is kept for the next start if the
    switch is not found, does not answer, or is not asked (`--no-pbr`).
  - an Update PID (Claim Ownership, Operation 02h, sent only with
    `--pbr-manage`; a record of kind `pbr_update_pid`, with the switch,
    its path, the Operation, the PID assigned, and the PID it had)
    holds nothing. Its record is on the disk before it is sent, and ends
    in the same run on what Identify PBR Component shows after it:
    `done` if the switch has the PID assigned, `failed` if another,
    `unknown` if it could not be read. For a record left open the
    switch is asked which PID it has, and the record ends `done` or
    `failed`. It is never sent again from its record, and is kept for
    the next start if the switch is not found, does not answer, or is
    not asked (`--no-pbr`).
  - a Set DRT (5709h, sent only with `--pbr-manage`; a record of kind
    `pbr_drt`, with the switch, its path, the DRT, the first entry, the
    entries written and those they replace, each as `[Entry Type,
    Routing Target]` of Table 7-133) holds nothing either. Its record is
    on the disk before it is sent, and ends in the same run: `done`,
    `failed` (the switch answered with an error) or `unknown` (no
    response was read). For a record left open the entries are read (Get
    DRT, 5708h), and the record ends `done` if they are those it was to
    write and `failed` if not. A Set DRT is never sent again from its
    record: the routes are worked out again from the fabric as it is,
    and what is missing is written then. A Set DRT may write several
    entries next to one another, and its record has them all. The record is kept for the next
    start if the switch is not found, is not read as a PBR switch of
    cxl-fmd's, or does not answer.
  - a Set RGT (570Bh, sent only with `--pbr-manage`; a record of kind
    `pbr_rgt`, with the switch, its path, the RGT (`rgt`), the entry
    (`start`), the entry written and the one it replaces, each as its
    Egress Ports, the byte at 8h (`highest`: Highest Valid and Highest
    Primary Entry) and the byte at 9h (`routing`: Dynamic Routing Mode
    and Mix Setting) of Table 7-137) holds nothing, and ends as a Set
    DRT does. For a record left open the entry is read (Get RGT,
    570Ah), and the record ends `done` if it is the one it was to write
    and `failed` if not. It is never sent again from its record, and is
    kept for the next start as a Set DRT is.
  - a Configure PID Assignment (5704h, sent only with `--pbr-manage`; a
    record of kind `pbr_pids`, with the switch, its path, the Operation,
    which is 0, Assign PID, and the assignments, each as `[PID, Target
    ID, Instance ID]` of Table 7-124) holds nothing either. Its record is
    on the disk before it is sent, and ends in the same run on what Get
    PID Target List (5703h) shows after it: `done` if each target has
    the PID asked for, `failed` if one has not. If the list cannot be
    read then, it ends `done` if the switch returned Success and
    `unknown` otherwise. For a record left open the list is read, and
    the record ends `done` or `failed` the same way. No PID is assigned
    from a record: a target with no PID is assigned one as any is, with
    a record of its own. The record is kept for the next start if the
    switch is not found, is not read as a PBR switch of cxl-fmd's, or
    does not answer.
  - a Configure PID Binding (5706h, sent only with `--pbr-manage`; a
    record of kind `pid_bind` or `pid_unbind` for each of the two
    commands, and for the undo of the first, all under the task's Id,
    with the switch the command goes to, the step, the Operation, the
    vDSP and its switch, the Downstream ES VCS and its switch, both PIDs
    and the latency and bandwidth) holds nothing once cxl-fmd stops: the
    task is not made again. For a record left open the vDSP is read
    (5200h) and the Downstream ES VCS (5705h), and the record ends `done`
    if both show what the task was to make of them, `failed` if neither
    does, and `partial`, with a warning, if one does: half a binding,
    which a `#Cxl.BindPID` finishes or which a `#Cxl.BindPID` and an
    `#Cxl.UnbindPID` clear. No Configure PID Binding is sent from a
    record. The record is kept for the next start if a switch is not
    found, is not read as a PBR switch of cxl-fmd's, or cannot be read.
- A `DELETE` of the monitor of a task taken up again ends it while no read
  has (`204`; its monitor `GET` has `Allow: GET, DELETE`), and frees what
  it held: nothing is sent. A task whose switch or device is not found at
  the start keeps its hold until it is found, or until that `DELETE`; so
  does an LD or SLD record, until a later start finds its device. A device
  whose serial number is 0 is named after its endpoint, which need not be
  the same device after a restart: it is taken as not found. So is a
  memory device opened through the kernel when sysfs is not mounted,
  which is where its serial number is read.
- The journal is written again with only the records not ended at each
  start, and when it grows past 1 MiB. A last line a crash cut short is
  left out, with a warning; a journal of another version, or with a line
  before its last that cannot be read, stops cxl-fmd from starting (move
  it away to start without it). The state directory is locked
  (`journal.lock`), so that two cxl-fmd with different `--lock-file` cannot
  share it.
- Cost: each such command waits for one sync of the state directory's file
  system, while the request holds the fabric, so requests that change the
  fabric wait for it in turn; a full or read-only file system refuses
  every one of them (`503`).

In the mock, a topology is loaded again from its file at each start: only
the tasks and their holds carry over, not what the mock device did.

### Deleting Connections (DELETE)

```http
DELETE /redfish/v1/Fabrics/CXL/Connections/{conn_id}
```

On a PBR switch, before anything is sent, even the read of its VCSs: a
switch that is not where its path leads is `503`; and a Connection in a
Downstream ES VCS (see "A device on a Downstream ES") is `409` on a switch
that is not this FM's or is not read whole, and `400` without
`--pbr-manage` and the operation journal. `#Cxl.ForceUnbind` answers the
same. Every VCS of the switch is read first. Then:

| Case | Answer |
|------|--------|
| The Connection's VCS could not be read | `503`; nothing is sent, and the ID is not looked up in what was read of the VCS before |
| The ID is not a Connection now: unknown, or its vPPB holds something else, or nothing | `404`; nothing is sent |
| A bind or unbind of it is under way | `503` |
| A direct-attached Connection | `405`, `Allow: GET`: there is no vPPB to unbind (cxl-fmd's choice) |
| Otherwise | Unbind vPPB (5202h) with Unbind Option 1h, Simulate Managed Hot-Remove (Table 7-36), whoever made the binding, an `Absent` Connection included |

Unbind vPPB names only the VCS and the vPPB: its request payload is
"Virtual CXL Switch ID", "vPPB ID: Index of the vPPB within the VCS
specified in the VCS ID" and the Unbind Option (CXL r4.0 Table 7-36),
with no field for the port or LD the vPPB is to hold, and "This command
unbinds the physical port or LD from the virtual hierarchy vPPB" (Section
7.6.7.2.3), whatever it is then. So the VCSs are read once more just
before it is sent, and it is sent only if the vPPB still holds the port
and, for an LD, the LD the ID names:

| At that last read | Answer |
|-------------------|--------|
| The vPPB holds what the ID names | Unbind vPPB is sent |
| It holds another port or LD, or nothing (it was replaced or unbound since the request's read) | `404`; nothing is sent |
| It reads 01h (bind or unbind in progress), and no unbind of this Connection by cxl-fmd is under way | `503`; nothing is sent |
| Its VCS could not be read | `503`; nothing is sent |

What the switch does between that read and the command cannot be checked
(cxl-fmd's residual): another FM, or a request through another CCI of
the switch, can still replace the binding in that window, and the
command then unbinds the replacement. Only one writer per fabric closes
it (Known Gaps, item 15).

The switch's answer: Success, `204 No Content` when the VCSs, read after
it, show the vPPB unbound, else (the VCS could not be read, or the vPPB
does not read unbound) `202 Accepted` with a `Task`, `Interrupted`, and
the Connection `Updating` until a read of the VCS settles it; Background
Command Started, `202 Accepted` with a `Task`; Busy or Retry Required,
`503`; Invalid Input, `400`; Unsupported, `501`; another code, `500`; no
response that can be read, `202 Accepted` with a `Task`, `Interrupted`,
"Outcome unknown", until a read of the VCS settles it (see "Binds and
unbinds in the background").

Option 0h, "Wait for port Link Down before unbinding", is never sent: the
specification does not say how it applies to an LD, whose link "cannot be
impacted by binding and unbinding of an LD within an MLD component"
(Section 7.2.3.2).

The unbind task follows the switch for as long as it takes: "The timeout
value for the host handshakes to complete is implementation specific"
(Section 7.6.6.7), and cxl-fmd sets none. The switch, which runs one
background command at a time, answers every other bind and unbind Busy
(503) until the host has released the device; `#Cxl.ForceUnbind` is the
way out.

### Forcing an Unbind (Oem action)

```http
POST /redfish/v1/Fabrics/CXL/Connections/{conn_id}/Actions/Oem/Cxl.ForceUnbind
```

A switch-attached Connection offers it in `Actions.Oem["#Cxl.ForceUnbind"]`.
It sends `Unbind vPPB (0x5202h)` with Unbind Option 2h, Simulate Surprise
Hot-Remove (CXL r4.0 Table 7-36). "There is no requirement for the FM to
force the unbind operation, but it can do so using the 'Simulate Surprise
Hot-Remove' unbinding option in the Unbind vPPB command" (Section 7.6.6.7);
the specification gives the host's handshake no timeout, so when to force
is the client's decision. The action, its name and its target are
cxl-fmd's (Connection_v1's `Actions` has an `Oem` container); it has no
parameters, and a body, if any, is ignored.

- `204 No Content` once unbound, `202 Accepted` with a `Task` when the
  switch unbinds in the background (or its answer is a Success not read
  back, or cannot be read: the `Task` `Interrupted`), `404` for an ID whose vPPB no longer
  holds it, `501` if the switch answers Unsupported. The switch is read,
  and read again just before Unbind vPPB, as for a `DELETE`, with the
  same answers when the vPPB holds something else or its VCS cannot be
  read.
- While a `DELETE`'s managed unbind (option 1h) is under way, the action
  still sends option 2h. If the switch takes it, the answer is `202` with
  the task of that unbind, which ends when the vPPB is unbound; a switch
  still running the first command answers Busy, and the action `503`,
  leaving the managed unbind as it was. The same holds for an unbind
  whose task is `Interrupted`: if the switch takes option 2h, the task is
  followed again from there. A bind under way, or an unbind
  already forced, is `503`.
- A direct-attached Connection has no vPPB to unbind: no action is
  offered, and a `POST` to its action URI is `400`.

`Oem.Cxl.Origin` of a switch-attached Connection is `"Service"` when this
run of cxl-fmd made the binding and `"Discovered"` otherwise. It is
advisory, never decides what a `DELETE` does, and is lost on restart:
nothing the switch reports says who made a binding (Tables 7-34 and 7-80),
so after a restart every binding is `"Discovered"`. Both `Oem` properties
are cxl-fmd's, described by its Oem schema (see "Oem schema").

### Connection Lifecycle

The complete memory lifecycle is:

1. **Discovery** - Devices and hosts are discovered, topology built. Existing LD allocations are represented as MemoryChunks; remaining capacity is tracked for future provisioning. Each vPPB already bound is a Connection.
2. **Provisioning** - `POST /redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks` allocates memory from the remaining capacity, creating a new chunk. Not on an LD or SLD that is bound (409).
3. **Binding** - `POST /redfish/v1/Fabrics/CXL/Connections` binds the SLD or LD to a host (vPPB bind for switch-attached). The host gets a `MemoryDomain` once the Connection is `Enabled`.
4. **Unbinding** - `DELETE /redfish/v1/Fabrics/CXL/Connections/{id}` releases the binding (vPPB unbind), or `#Cxl.ForceUnbind` forces it.
5. **Deprovisioning** - `DELETE /redfish/v1/Chassis/{id}/MemoryDomains/{dom}/MemoryChunks/{chunk}` returns capacity to the available pool, once no switch-attached Connection exposes the chunk (409 until then).

### What cxl-fmd can see of memory a host is given

Memory reaches a workload in five steps. The split is the design review's
(F13); the names, and which of them cxl-fmd serves, are cxl-fmd's. The FM
serves the first two, and the third only for Dynamic Capacity. The rest
belong to the host and whatever coordinates it: cxl-fmd takes no input
from a host, and nothing it serves says that a host has mapped or is
using memory.

| Step | What it means | What cxl-fmd serves |
|------|---------------|---------------------|
| Fabric-associated | the switch has bound the port or LD to the host's VCS, or the device is on the host's link | a Connection: from Get Virtual CXL Switch Info (5200h), or derived for a direct-attached device (`Oem.Cxl.Origin` `Inferred` or `Configured`) |
| Device-allocated | the device has given the LD or host the capacity | chunks: LD allocations (Get LD Allocations, 5401h), an SLD's partition (Get Partition Info, 4100h; a chunk staged for a reset is `StandbyOffline`), Dynamic Capacity extents (Get Host DC Region Configuration and Get DC Region Extent Lists, 5601h and 5603h) |
| Host-accepted | the host has taken the capacity | for Dynamic Capacity only, per tag: an LD in `PendingLDs` "for which the tagged capacity has been added with no host response yet" (Pending Reference Bitmap, CXL r4.0 Table 7-78), in `Oem/Cxl/DynamicCapacityTags` (see [DCD-FM-API.md](DCD-FM-API.md)); "The Extent List does not contain extents that are still pending acceptance from the host via the Add Dynamic Capacity Response command" (Section 9.13.3). Not for a binding or an allocation: the FM has no CXL.io access to a bound port or LD (Section 7.2.3.1) |
| Host-mapped | the host has decoded the capacity into its address space and onlined it | nothing: host `MemoryDomains` are `HostState` `NotObserved` |
| Workload-ready | applications use it, and can let it go | nothing |

The host decides how much of an add it takes: it "responds back to the
device with the updated extent for the exact capacity it added ... This
allows the host to control exactly how much of the added capacity it
wishes to utilize, which may be less than the amount of capacity sent in
the add capacity event, or even 0" (Section 9.13.3). The OCP Composable
Memory Systems white paper (informative) keeps "the separation between
fabric-level coordination and host-level memory management" (Section
5.5). So a `MemoryDomain` under `/redfish/v1/Systems/{id}` is what the
fabric makes reachable for that host. A `DELETE` of a Connection, or of a
chunk, is not a sign that the host stopped using the memory: a host-side
coordinator has to say that before a client asks.

### Direct-Attached vs Switch-Attached

| Topology | vPPB Binding | Connections |
|----------|--------------|-------------|
| Direct-attached | None: there is no switch | Derived from the link, always `Enabled` (`Inferred` with `Warning`, or `Configured`); `POST` of the pair is `200`, `DELETE` is `405` |
| Switch-attached | Bind vPPB and Unbind vPPB | One per vPPB binding of a host's VCS to a memory device's port, whoever made it; `POST` binds, `DELETE` unbinds |

### Open questions, and the choice made for each

Where neither the CXL specification nor DMTF settles how a binding is to be
served, cxl-fmd chose. Each choice is its own, not a reading of either
standard:

| Question | What the standards say | cxl-fmd's choice |
|----------|------------------------|------------------|
| Is binding a port or LD that is already bound an error, and with which return code? | Bind vPPB lists its return codes with no conditions (CXL r4.0 Section 7.6.7.2.2) | cxl-fmd refuses it itself: a target bound in another VCS is 409; the same target in the host's VCS is answered with the Connection it has (200), and nothing is sent |
| May one LD be bound to two vPPBs? | Not said. "For a DSP above an MLD, there is a vPPB for each LD" (Table 7-93) is about routing | Refused on `POST` (409). The Connection ID has the vPPB in it, so a switch that shows one LD on two vPPBs gives two Connections, and nothing collides |
| Are Binding Change records made, and seen by this FM, for binds made by another FM, through another CCI, or at boot? | Not said | The switch's VCSs are read again after every Binding Change no task follows, the whole switch before each `POST`, `DELETE` and `#Cxl.ForceUnbind` of a Connection, and each switch that can expose a chunk before a chunk `DELETE` or a chunk `POST` that would send a command; `--rescan` stays the backstop |
| Who made a binding? | No field of Table 7-34 or Table 7-80 says | A `DELETE` unbinds whoever made it. `Oem.Cxl.Origin` is advisory and lost on restart. There is no option to protect bindings cxl-fmd did not make: with the record lost on restart, it would protect cxl-fmd's own bindings after one |
| May Set LD Allocations, or Set Partition Info, change an LD or SLD that is bound? | Not said | 409 for a chunk `DELETE`, and for a chunk `POST` that would send either command, while a switch-attached Connection that is not `Absent` exposes it, or a vPPB read just before binds it (see "Deleting Memory Chunks"). A `POST` of a `"PMEM"` chunk of an SLD, or of a `"Volatile"` one of an SLD with no partitionable capacity, sends nothing and is not refused. Direct-attached Connections, and Dynamic Capacity extents, are not gated |
| Which chunks does a binding expose? | A binding names a port and an LD-ID only (Table 7-35); what LD Allocation Ranges 1 and 2 (Table 7-49) mean to a host is not said | The chunks cxl-fmd records for the SLD, or for the LD |
| Which pool LD is LD-ID `n` of a head that presents an MLD? | "The MH-MLD maps the LD-IDs received at a head to the device-wide LD index in the MH-MLD's LD pool" (Section 2.5.1), by no rule given | `POST` to such a head is 400. A binding found there is a Connection to the head's Endpoint, `Enabled` with `Health` `Warning`, and no chunks |
| Which switch port, or host, is a head of a Multi-Headed device on? | No command maps a head's Port Number (Table 7-64) to either | Only a mock topology says. On hardware a Multi-Headed device has no Connections, and a `POST` to it is 400 |
| What does a switch that does not do Bind vPPB or Unbind vPPB answer? | Both are "O" in Table 7-31 | Unsupported is answered 501 |
| How long may a managed unbind take? | "The timeout value for the host handshakes to complete is implementation specific" (Section 7.6.6.7) | No automatic abort or escalation. A client can force the unbind with `#Cxl.ForceUnbind` (option 2h), also while a `DELETE`'s unbind is under way |
| How does Unbind Option 0h apply to an LD? | Not said | Option 0h is never sent |
| Do bindings survive a reset of the switch? | Not said | The VCSs are read again when the switch is rediscovered. The IDs are derived from the bindings, so they come back the same if the bindings do |
| Are MLDs supported on PBR switches, and what is a Bound PID? | The specification disagrees with itself: "MLDs are not supported by PBR switches" (Section 14.7.4.1), and "Edge DSPs support PCIe devices, SLDs, MLDs, GFDs, PCIe switches, and CXL HBR switches" (Section 7.7.6.1). A Bound PID is made by the Configure PID Binding command, not by Bind vPPB: "The Bind vPPB command is used to bind a direct attached device or LD to a switch's VCS" (Section 7.7.12.3) | A vPPB with Binding Status 04h is shown on the vPPB, `BoundPBRId` decoded from Bits[11:0], and gives no Connection |
| What identifies a host? | Only the USP ID of an enabled VCS, "Valid only when the VCS is enabled" (Table 7-34) | One `ComputerSystem` per enabled VCS. A host recabled to another port is another host |
| What does a direct-attached MLD give its host? | Not said | One Connection, whose targets are all of its LDs |
| Is one Connection per binding what DMTF means, and may a service make Connection members itself? | DSP0288 is silent. The OCP white paper, which is informative, says: "The user can also check the memory device and host binding information through the resources under Endpoints and Connection collection." (Section 4.2.2) | Yes to both: a Connection is a binding, and every binding found is one |
| Which EntityType is a CXL host, and a Type 3 target? | DMTF names none | `RootComplex` with `EntityLink` to its `ComputerSystem`, and `CXLDevice` with `EntityLink` to its `CXLLogicalDevice`, as Endpoint_v1 describes those values |
| Does a `PATCH` of a vPPB's `Links.Port` mean bind? | Not said | No: it is not served. A `PATCH` of a Connection is 405, though Connection_v1 marks it updatable |
| Which Connections give a host a `MemoryDomain`? | Left to the service | `Enabled` ones only |
| Which free vPPB is bound? | Not said | The lowest one above 0 that reads unbound and has nothing of cxl-fmd's under way |

### When a Device Is Removed

A device on a switch port is removed when the port, read again, reports no
device, or one of another kind. Deciding it from Connected Device Type is
cxl-fmd's; the specification does not say what a port reports after a
removal. A port whose link is down and that still reports its device keeps
it (a surprise Link Down). Its `Endpoint`, `PCIeDevice`,
`CXLLogicalDevice`s, `Memory`, `MemoryDomains` and `MemoryChunks` go, and
the event records kept for it with them.

The port is read again when a Physical Switch Event Record names it, after a
log overflowed, or on the `--rescan` timer. Which record the switch makes
depends on the removal (CXL r4.0): from an unbound port, "The switch
notifies the FM by generating Physical Switch Event Records" (Section
7.6.6.7); for a surprise removal, "The switch notifies the FM of a surprise
removal by generating Virtual CXL Switch Event Records for the change in
link status and Presence Detect" (Section 7.6.6.8), which cxl-fmd only
logs: of those records, only a Binding Change is acted on (see Known Gaps);
for an SLD or PCIe device on a bound port, "the FM can be notified but is not involved" (Section
7.6.6.7), and the removal may be seen only on the `--rescan` timer.

Its connections are the switch's to decide, and can change without a request:

| The device was | The switch | The connection |
|----------------|------------|------------|
| An MLD, removed by surprise | "The switch will automatically unbind any existing LD bindings" (Section 7.6.6.8) | Goes, once the vPPBs are read as unbound (after a Binding Change, if the switch records one, or on the `--rescan` timer). Nothing deletes it |
| An MLD, removed by a managed hot-removal | Nothing: "The FM unbinds each assigned LD with the Unbind vPPB command as it receives notifications from each host" (Section 7.6.6.7), and cxl-fmd does not (see Known Gaps) | Stands for as long as its vPPB is bound |
| An SLD on a bound port | The specification does not say what becomes of the binding: "the FM can be notified but is not involved" (Section 7.6.6.7). A vPPB bound to an SLD port "behaves the same as a PPB in a PCIe switch" (Section 7.2.3.1), so cxl-fmd assumes it stays bound to the port | Stands, with the same ID, `Status.State` `Absent`, no `TargetEndpoints` or `MemoryChunkInfo`, and no `MemoryDomain` of the host. `DELETE` unbinds the vPPB as usual. A device plugged back into the port is the host's again, and the connection has its device again |
| Being bound or unbound | finishes the operation | Its task decides, as for any other |

A device attached directly to an MCTP endpoint of its own, and a Multi-Headed
device, are not removed.

---

## Known Gaps

This section lists what cxl-fmd does not do. Each item is a gap in
cxl-fmd, not a statement of what CXL, DSP0288 or the DMTF schemas
require. Nothing elsewhere in these documents is meant to imply that
any of them is done.

In summary:

1. Dynamic capacity: no extent is shown pending. The Pending Reference
   Bitmap of 5608h is per tag, so an add a host has not answered shows
   only in `Oem/Cxl/DynamicCapacityTags` (`PendingLDs`) of the
   `PCIeDevice`, a property of cxl-fmd's Oem schema, not DMTF's. An add
   or a release is a `Task` that ends only on what is seen of the host:
   no time limit ends one, and only a `DELETE` of its monitor ends one
   whose response could not be read, or that was taken up again after a
   restart (it sends nothing; nothing cancels an add or a release the
   device has); while one runs its
   host and Tag take no other request; on a device with no tag list an
   add the host refuses ends only on an Add Capacity Response record of
   no capacity (see "Tasks of an add or a release" in DCD-FM-API.md). A
   Prescriptive add cannot be named through Redfish, as `POST` on
   `MemoryExtents` is not served. A host past LD 255 gets nothing from the
   tag list. The Host ID of a Multi-Headed DCD is taken to be the pool
   LD-ID, unverified, and Dynamic Capacity adds and releases are sent to
   such a device with it all the same (the maintainer's decision; see
   "Writes on a Multi-Headed DCD" in DCD-FM-API.md). The
   `DynamicCapacityAdd` action leaves `Prescriptive` out of its
   `Policy@Redfish.AllowableValues` for that reason, though the device may
   list it in `AddCapacityPoliciesSupported`. A `DELETE` of an extent with a tag in a Sharable region
   releases every extent of that host with the tag, and an all-zero Tag
   is taken for no tag (cxl-fmd's convention). See Comments 4 and 5, "DELETE
   of a MemoryExtent" and the Open Questions of
   [DCD-FM-API.md](DCD-FM-API.md#comments-for-table-3).
2. The managed hot-removal of an MLD (CXL r4.0 Section 7.6.6.7) is not
   carried out (see "Event logs and switch events" below).
3. A Connection is as old as the last read of its switch's VCSs: a `GET`
   sends no command. A binding made by another FM or through another CCI,
   of which the switch records no Binding Change this FM reads, is seen
   only before the next `POST` or `DELETE` of a Connection on that switch,
   or of a memory chunk of a device on it (see "Deleting Memory Chunks"),
   or on the `--rescan` timer (see "Binding").
4. On hardware, a Multi-Headed device has no Connections, and a `POST` to
   it is 400: no command maps a head's Port Number to a switch port or a
   host (a head that presents an MLD is placed on a switch port only when
   its FM-owned LD is found there, see "One device on several CCIs"). A
   head that presents an MLD cannot be bound per LD, and a binding found
   on one is `Enabled` with `Health` `Warning` and no chunks (see
   "Binding").
5. The security actions are not served on the pool LDs of a
   Multi-Headed device, nor on a device whose CEL could not be read (see
   "Security actions").
6. The event logs of a Multi-Headed device are not read (see "Event logs
   and switch events").
7. A device on a switch port is taken to be removed when Get Physical Port
   State reports a different Connected Device Type, or none. The port's
   Port Presence Pin State (PRSNT#, Bit[2] of Link State Flags, Table 7-21)
   and its Supported CXL Modes are not used to decide it (see "When a
   Device Is Removed").
8. A bind or unbind is followed for as long as the switch takes: there is
   no time limit and no automatic abort. `#Cxl.ForceUnbind` is the
   recourse for an unbind (see "Binding").
9. Get Health Info is read at
   discovery, on the `--rescan` timer and after a record in a device's
   Warning, Failure or Fatal Event Log, so a `Status` is as old as the
   last of these, and a bit that goes back to 0 is seen only on the
   timer. When a read fails, the device's views have no `Health` (see
   "Status from Get Health Info").
10. A chunk's `AddressRangeType` is the one it was made with, the same in
    every view (`Chassis`, `Systems`, the `POST` answer). A chunk found at
    discovery is `Volatile` if all of its device's or LD's memory is
    volatile in the active partition (Get Partition Info, Active Volatile
    and Active Persistent Capacity, CXL r4.0 Table 8-310; Identify Memory
    Device's Volatile Only and Persistent Only for a device with no
    Partition Alignment that did not answer it), `PMEM` if all is
    persistent, and `null` ("not known") if it has both or neither is
    known: one chunk of mixed memory is not split (cxl-fmd's rules).
    The chunks of a switch's pool domain are typed the same way.
11. Whether a host is using a device's mailboxes is not known. Set
    Partition Info, Scan Media and the security commands are not sent as
    MCTP messages unless the operator allows it with
    `--allow-mctp-restricted`, and then the operator is trusted (see
    "Commands restricted on MCTP").
12. cxl-fmd gives Get Event Records room for 20 records
    (`CXLMI_MAX_SUPPORTED_EVENT_RECORDS`), and libcxlmi fails a response
    that reports more. A component "shall limit the output payload size
    of commands with variably sized outputs such that the Message Payload
    does not exceed" its Response Message Limit
    (Section 8.2.10.1.3), at most 1024 bytes (Table 8-218), so a page from a
    component that keeps to it holds at most 7 records; cxl-fmd does not
    check that one does. A page read through the kernel's mailbox (ioctl)
    could hold more, but cxl-fmd reads no event log that way.
13. No TLS, no authentication, and no choice of listen address: deferred
    by the maintainer (2026-11-16, review F16), not overlooked. cxl-fmd
    serves plain HTTP on every interface (`0.0.0.0`, the `--port` only),
    reads no `Authorization` header (wrong Basic credentials are ignored,
    not refused), and identifies and authorizes no one: whatever it does
    for one client it does for anyone who can reach the port, every
    `POST`, `PATCH` and `DELETE` included (binds and unbinds,
    `#Cxl.ForceUnbind`, chunk changes, Dynamic Capacity, `ResetPPB`, and
    with `--allow-mctp-restricted` the security actions and Set Partition
    Info, which without it are `409` for every client but on an SLD on
    the kernel's mailbox, item 11). Its service root links an empty
    `Sessions` collection, and there is no `SessionService` or
    `AccountService` (see "Authentication"). A second cxl-fmd on this
    host is refused only when it has the same lock file, and one on
    another host is not refused at all (item 15). DSP0266
    1.25.0 requires what is missing: "Implementations shall support the
    Transport Layer Security (TLS) protocol v1.2 with RFC7525 recommendations or later" (Section
    13.1.1); services "Shall support both HTTP Basic authentication and
    Redfish session login authentication" (Section 13.3.1); "Services
    shall authenticate all write requests to Redfish resources", and
    "Redfish resources shall not be available as unauthenticated", but for
    the service root, the metadata and OData service documents, the
    OpenAPI document and `/redfish` (Section 13.3.2.1). Until then, run
    cxl-fmd only where nothing untrusted can reach its port, or behind a
    proxy that provides TLS and authentication (see `man cxl-fmd`,
    SECURITY).
14. A device that is not ready at discovery (see "Devices that are not
    ready" under "Changes for Clients") is not served at all, `404`,
    until it is discovered whole: there is no resource for it in a
    `Status.State` such as `Starting`. A device whose Get DCD Info is
    read late, on a `--rescan`, has its Dynamic Capacity event log read not
    when it is found but on the next `--event-poll` tick, or on an Event
    Notification from it (with `--event-poll 0`, only then).
15. One cxl-fmd per host, not per fabric. A cxl-fmd that drives devices
    (not `--mock`, unless `--lock-file` is given) holds an exclusive
    `flock(2)` on its lock file from before discovery until it exits:
    `--lock-file`, by default `cxl-fmd.lock` in the first directory of
    `$RUNTIME_DIRECTORY`, or else in `/run/cxl-fmd`, made if it is not
    there. A second one with the same lock file exits with status 1 and
    sends nothing; one that cannot make or open its lock file does too.
    That fences the processes of one host that share the file and
    nothing more: a cxl-fmd on another host, one on this host with
    another lock file (or in a container with a `/run` of its own),
    another Fabric Manager, and the software of a host on a device's
    other CCIs, are not seen, and each would act on what the other does
    (a `DELETE` unbinds whoever made the binding). CXL r4.0 gives an HBR
    switch or an MLD no means to keep a second FM out. Of a component
    with several CCIs it requires that it "process commands from those
    CCIs in a manner that avoids starvation so that commands submitted to
    one CCI do not prevent commands from other CCIs from being handled",
    and its Implementation Note reads "Coordination between management
    entities attempting concurrent commands over separate CCIs that have
    component-level impact (e.g., FW update, etc.) is beyond the scope of
    this specification" (Section 9.20.1). An FM registers as the owner
    only of a PBR component: "Management of a PBR device requires that a
    primary FM is registered. A PBR device shall accept only the
    following commands from an FM that is not registered as the primary
    FM" (Section 7.7.12.2), and "Registration of FMs and assignment of a
    PID apply to all CCIs on a PBR component" (Claim Ownership, opcode
    0701h, Section 8.2.10.8.2). Without `--pbr-manage` cxl-fmd does not
    send Claim Ownership.
    It asks each switch who its primary FM is (Identify PBR Component,
    opcode 0700h, not sent with `--no-pbr`), and reads a PBR switch only
    if the primary FM has its own UUID, the one kept in `fm-uuid` of the
    state directory. A PBR switch with no primary FM, or with another
    one, is kept as a `Switch` without ports or VCSs and is only
    observed: it is sent nothing but commands of that list, and each
    re-scan asks it again who its primary FM is. With `--pbr-manage`, a
    switch that has a PID and no primary FM is claimed, on an endpoint
    of its own or behind a `Self` switch (below), when it is found, and
    at a re-scan that finds it so:
    Operation "00h = Register Primary FM and assign PID" (Table 8-304)
    with the PID of `--fm-pid`, the UUID of `fm-uuid`, and as Assigned
    PID the PID the switch has, so that what routes to it still does.
    A switch with no PID is assigned the lowest PID of `--pbr-pids` that
    cxl-fmd has not seen in use ("Attempting to register or assign a PID
    of FFFh shall result in an Invalid Input failure return code"): not
    the PID of `--fm-pid` ("FMs connected to a PBR switch via an
    MCTP-based CCI also consume a PID", Section 7.7.6.5), of a switch or
    of the primary or secondary FM a switch names (0700h), one a vPPB is
    bound to, one a PID target of a `Self` switch has (5703h) or a port
    of one received from the far end of its link (5702h), or one a claim
    assigned to a switch that has not been read since. Nor a PID that a
    DPID Routing Table of a `Self` switch has a valid entry for: each
    such table is asked for the entry (Get DRT, 5708h) before the claim,
    and the claim waits if one cannot be read. An entry for a PID that
    nothing known has is the route to something cxl-fmd does not see,
    and is never written; the tables of the switch that is claimed
    cannot be read before the claim. Such a switch is
    claimed once every switch found by the same discovery or re-scan has
    said the PID it has, so that it is not given the PID of one found
    after it: one on an endpoint of its own once every endpoint has been
    discovered, one behind another switch once the switches behind those
    that are read have been looked for.
    PIDs in use behind a switch cxl-fmd does not read are not known to
    it.
    The claim is recorded in the operation journal first, and is not
    sent without one. Whatever it returns, the switch is asked again who
    its primary FM is, as a response that is lost can be of a
    registration that was made, and it is what that answer says: `Self`,
    and then read; `OtherFM` ("Operation 0 ... shall fail with Invalid
    Input if a device already has a primary FM registered"); or still
    `Unowned`, with the claim as its `LastError`, and claimed again at
    later re-scans (the next, then with 1, 3, 7 and 15 let pass, 8 times
    in all). A switch that does not answer that question is sent no
    other claim until a re-scan at which it does, and that answer is what
    came of the claim. A claim cannot be taken back: Table 8-304 has no operation
    for it. Not claimed, until its PID is another or cxl-fmd is
    restarted: a switch whose PID is that of `--fm-pid`, or is in use
    elsewhere in the fabric as well; and one with no PID when no PID of
    `--pbr-pids` is free. Nothing in a mock topology is claimed. A PBR
    switch whose PID is found in use elsewhere, at discovery or at a
    re-scan, is named in a warning of the log, whoever its primary FM
    is; it is not in `Oem.Cxl.PBR`. cxl-fmd changes the PID only when
    every other component that has it is its own (another `Self`
    switch, a PID target of one, or the FM, `--fm-pid`), with
    `--pbr-manage` and an operation journal: the switch on an endpoint,
    then one reached by that PID, then the one found first keeps it, and
    each other `Self` switch that has it is given a PID of `--pbr-pids`
    that nothing has with Claim Ownership, "02h = Update PID", "valid
    only when received from the primary FM" (Table 8-304), sent along
    its path and recorded first (a record of kind `pbr_update_pid`).
    Not the switch on an endpoint, nor one reached by that PID: the
    update would cut the path it is sent along. A PID shared with a
    component of another FM, or with one not known to be cxl-fmd's, is
    not changed. Its `Oem.Cxl.PBR` and
    its `Status` say whose it is (see "PBR switches").
    At each re-scan a `Self` switch is asked first who its primary FM
    is and which PID it has (Identify PBR Component), once the path to
    it is checked and before anything else is sent to it: nothing in
    the specification tells an FM that another FM has taken one of its
    switches, or that one was reset. One whose primary FM is another
    now is `OtherFM` and only observed from then on: nothing more is
    written to it or sent through it (no task step, route, PID
    assignment, PID binding or event log clear), a bind or unbind of
    one of its vPPBs fails, a bind or unbind task on it is
    `Interrupted`, a PID binding step on it is not followed, and the
    journal records of it are kept as they are. One with no primary FM
    now, as after a reset, is claimed again with `--pbr-manage`, with
    the PID it had if it has none and nothing else has that PID (the
    routes the fabric has for that PID lead to it), and then read as a
    switch found anew; the switches behind it are reached out the
    ports until each is routed by its PID again. Its ports are assigned
    PIDs anew, and the entries the DRTs have for the PIDs they had are
    left as they are. Without
    `--pbr-manage` it is `Unowned` and only observed. What a reset of a
    switch keeps is not said by the specification. A `Self` switch
    whose PID is another is routed by the PID it has now, as any PID is,
    and the entries the DRTs have for the PID it had, where they are
    still the routes to it, are made Invalid while nothing else has
    that PID.
    The PBR switches behind a `Self` switch are found: a port whose link
    is up and that received the Link Partner Info of a PBR switch
    (5702h) has it at the far end, and Identify is sent there through
    the switch, out that port (Fabric Crawl Out, 5701h, with at most two
    layers of tunnelling: "Components shall terminate the processing of
    a request that includes more than two layers of tunneling", Section
    7.7.13.2). What answers is a `Switch` only if the first 16 bytes of
    its Identify are the Link Partner ID the port received (Section
    7.7.11.5.1). It is then asked who its primary FM is, and is observed
    or read as any other. With `--pbr-manage` one that has no primary
    FM is claimed as above, the Claim Ownership sent along the path it
    answered on, through the switch and out that port ("The FM uses the
    Fabric Crawl Out command [...] using switch port number as the
    target to manage the devices on the far end of each switch port. The
    FM claims ownership and assigns a PID to each", Section 7.7.12.2
    step 3). One that keeps its PID is read, and the switches behind it
    looked for, in the same discovery or re-scan; those behind one that
    was assigned a PID, at the next re-scan. Nothing is sent through a
    switch that is not `Self`, so what is behind an `OtherFM` or
    `Unowned` switch is neither found nor claimed. One that
    is `Self` and has a PID is asked for by that PID as well, and is
    reached by it from then on if it answers, which it does only where
    the routing tables of the switches on the way lead there and back.
    Without `--pbr-manage` cxl-fmd writes no routing table, and a switch
    that is more than two layers away and has no such route is not
    found. With it, and with an operation journal, cxl-fmd writes the
    DPID Routing Table (DRT) entries such a switch needs, once it is
    read: the routes are worked out over the links both ends agree on,
    as a tree from the switch on the endpoint, and each entry is the
    physical port number toward the destination (Set DRT, 5709h, Table
    7-134, Entry Type 01b of Table 7-133), written to every DRT the
    switch lists (5707h). They are written far side first: on the new
    switch its entries for the PID of `--fm-pid` and for the PID of the
    switch on the endpoint, out the port it was found behind; then its
    own PID on each switch from the one in front of it back to the one
    on the endpoint, whose entry is the last, so that the PID leads
    nowhere before the way back is there. The switch is then asked
    Identify PBR Component and Identify by its PID, and is reached by
    it from then on if it answers as itself. Every entry is read first
    (Get DRT, 5708h). One that is already what cxl-fmd would write is
    left. One that is valid and different, for a PID that only cxl-fmd's
    own switch has, is kept if it goes out a Fabric Port whose link is
    up and both ends agree on, if the routes with it are still free of
    loops, and if the switch answers by it; otherwise it is written
    over, and the journal record has what it was. An entry for a PID
    that another component has as well is never written, whatever it
    holds: the switch is then not routed (`RouteConflict` in
    `Oem.Cxl.PBR/Conditions`). A Set DRT that fails leaves what was
    written before it, each entry being one the fabric is to have, and
    the switch reached out the port; `LastError` names the switch, the
    DRT and the entry, and the routing is tried again at later re-scans
    (the next, then with 1, 3, 7 and 15 let pass), when only what is
    missing is written. Each Set DRT is recorded in the operation
    journal before it is sent. With `--pbr-manage` and a journal the
    ports of the `Self` switches are assigned PIDs too (Configure PID
    Assignment, 5704h, Tables 7-123 and 7-124, Operation Assign PID):
    each target of `CXL/PIDTargetList` that is a Fabric Port, a Host
    Edge Port or a Downstream Edge Port, has the Instance ID 0 and has
    no PID gets the lowest PID of `--pbr-pids` that cxl-fmd has not
    seen in use, which is never the FM's, and that no DPID Routing
    Table of a `Self` switch has a valid entry for (Get DRT; none is
    assigned while a table cannot be read). Each gets a PID of its own,
    Fabric Ports too: they may share one (Section 7.7.13.4), but "PID
    has already been assigned to another target within the switch" is
    an Invalid Input of the command. The further PIDs of a Host Edge
    Port are not assigned. It is done by a discovery or re-scan that
    has no switch left to find, claim or route (and none that did not
    answer and is tried again later, until it has failed seven times
    and is asked every sixteenth re-scan only: the PID of a switch that
    is not found yet is not known to be in use), as many targets in one
    command as the switch's message limit has room for, each command
    recorded in the journal first, and the list is read again after it.
    A PID the switch refuses is not asked for again; the target is
    tried with another at the next re-scan, three times in all, and is
    then left with 4095 until cxl-fmd is restarted (when a command for
    several targets is refused, each is asked for alone from then on,
    as nothing says which was). A command that fails otherwise is sent
    again at later re-scans with the same backoff, eight times in all.
    The switch "does not update the corresponding DRT entries" for
    these PIDs (Section 7.7.13.5): cxl-fmd does. A discovery or re-scan
    that has no switch left to find, claim or route, once it has
    assigned those PIDs, brings the DRTs of every `Self` switch that is
    read and reached (on its endpoint, or by its PID) to the routes of
    the whole fabric: the PID of each such switch, of each of their
    Host Edge and Downstream Edge Ports (toward its switch, and there
    out the port itself), of each of their Fabric Ports, and the PID of
    `--fm-pid`. The PID of a Fabric Port is routed to the far end of
    its link, which sends it over that link: what is sent to it "is
    received by an FPort" (Section 7.7.6.4), so it has to come in by
    that port. A link that is not of the tree thus carries nothing but
    what is for the Fabric Port at its far end, and the switches on a
    port's own side of a link of the tree have no route to its PID; but
    for the links between two switches the tree takes one of. A switch
    whose CEL lists Get RGT and Set RGT (570Ah, 570Bh, which are
    Optional on a switch's MCTP CCI, Table 8-397), whose Identify PBR
    Switch counts an RGT and supports a dynamic routing mode of Table
    7-87, and whose Get Table Descriptors lists an RGT, sends what the
    tree has it send over one of those links out a Routing Group of all
    of them (up to 8), that one first: "DRT entries that contain an RGT
    index are required when multiple egress ports need to be specified
    for use with dynamic routing", and "Cases that require static
    routing must always use the first list entry" (Section 7.7.6.3).
    The links all lead to one switch, in the same direction, so the
    forwarding dependencies are those of the tree (the checker follows
    every port of a group, and counts the dependencies of each). The
    PID of a Fabric Port is never routed out a group. Each group has
    one entry, the same in every RGT the DRTs of the switch are
    associated with (Get DRT, Associated RGT Index): the first that the
    DRTs name for the PIDs of that group and for no other, kept as it is
    if it has the ports of the group in any order, and written
    otherwise; or else the first that no entry read names. The RGTs are
    read (Get RGT) from entry 0 as far as that takes: no command says
    how many entries an RGT has. An entry cxl-fmd writes has every port
    primary ("all suitable egress ports should be specified as
    primary"), and the first of Random, Congestion Avoidance and
    Advanced Congestion Avoidance the switch supports; its Set RGT is
    sent, and recorded, before the Set DRT that names it. A DRT entry
    that names an RGT entry is kept as another valid entry is if each
    of its ports leads to a switch of the fabric (and the routes with
    it are still free of loops), but not if those are some of the links
    of the group, or the entry is one cxl-fmd wrote. A switch that
    answers Get RGT or Set RGT Unsupported or Invalid Input, or one of
    whose DRTs is associated with an RGT it does not list, has its RGTs
    left alone and its routes each out one port, until it is read
    again; one whose CEL does not list both commands is sent neither,
    and routed as one with no RGT. The
    switches are taken far side first, the farthest from the switch on
    the endpoint before the nearer ones. Of each, the entries of those
    PIDs are read in every DRT (Get DRT, as many entries in one command
    as its message limit has room for) and dealt with by the rules
    above: one that is what cxl-fmd would write is left, so a re-scan
    of a fabric that is as it is to be reads and writes nothing; one
    that is not valid is written (entries next to one another in one
    Set DRT, each command recorded first); one that is valid and
    different is kept where every DRT of the switch has it out the same
    Fabric Port, the link of that port is up and agreed on by both
    ends, and the routes of the fabric with it are still free of loops,
    and written over otherwise; one for a PID that another component
    has as well is never written (`RouteConflict` on the switch whose
    table it is, whose other entries are written). An entry for a PID
    that has no route is not read, and left as it is. Whether a kept
    entry carries anything is not asked here: only the way to each
    switch from the endpoint is, when the switch is routed and at each
    re-scan. A switch whose tables cannot be read or written is tried
    again at later re-scans with the same backoff (`RouteUnverified`),
    and when it gives no answer at all no other switch is asked in that
    re-scan. An entry that was written is read by the next such
    re-scan, not by the one that wrote it: if it is not what was
    written then, the Set DRT was answered Success and did not hold,
    and the switch is `RouteUnverified` with the entry in `LastError`
    (5709h), written again with that backoff, until a re-scan reads the
    entry as written. These re-scans do not wait for a switch that
    does not answer, as the assignment of PIDs does. Each Get DRT and Set DRT counts toward the commands of a
    re-scan, and the next goes on with the switch after the last. An
    Inter-Switch Link that goes down (a Fabric Port both ends of which
    named each other, whose link either end now reads as not up: "Once
    the link goes down the switch reports the event to its primary FM",
    Section 7.7.11.4.1, which names no record; cxl-fmd takes it to be
    the Physical Switch Event Record of the port, Table 7-79, Event Type
    00h, Link State Change, which has the port read again at once, as
    the next re-scan would) is reported, and, without `--pbr-manage`,
    nothing is done about it:
    the two switches at its ends have `ISLDown` in
    `Oem.Cxl.PBR/Conditions`, each switch behind another is asked at
    once whether it is still where its path leads (as at a re-scan,
    below), and while it is down no route is written, neither for a
    switch found or found again nor to bring the DRTs to the routes of
    the fabric: a route written then would go round the link, which is
    part of resolving it, with unbinding what was bound over it. What
    the far end said before stays the link partner of the port while
    it is down. Nor is a PID binding made while it is down
    (`#Cxl.BindPID` is `503`): the routes cxl-fmd computes go round
    it, but the switches still route the PIDs over the link, and "The
    FM manages any required topology changes associated with an ISL
    Link Down event, including clearing the PID binding" (Section
    7.7.12.6.3), not making one; an unbind is not held. The link up
    again, the routes are written as before. With `--pbr-manage` and an
    operation journal it is resolved (Section 7.7.11.4.1, "The FM is
    responsible for resolving the ISL Down event for all involved VHs").
    An RGT entry of cxl-fmd's routes that has the link, and another port
    that is up, is written without it first ("clear any affected
    multi-path in a switch's RGT"), before anything else is written:
    what it routes still leads where it did. A binding whose route goes
    out such a group is not on the link. The PID bindings on it are
    listed first, from the routes as they
    were last written ("The FM requires an inventory of users of an ISL
    to correctly resolve an ISL Down event"); if they cannot be, nothing
    is written. Then the routes go round it: a switch cut off is found
    out a port of another and routed far side first, as a switch found
    again, and the reconcile of the whole fabric brings every DRT to the
    new routes, with the forwarding dependencies checked. An entry for a
    PID that has no route left (a Fabric Port at an end of the link, or
    a switch past a cut when no other link leads there) is made Invalid
    (Entry Type 00b, Table 7-133) where it still leads to the link, on
    the switches that are reached ("PBR switches drop unroutable
    transactions", Section 7.7.12.6.3); nothing is sent past the cut.
    Once a re-scan finds the DRTs as the routes and writes nothing, each
    binding on the link is unbound with Configure PID Binding: the vDSP
    first, then the Downstream ES VCS, along its new path ("Unbinding
    any affected VHs' vDSP; Unbinding any affected VHs' vUSP"), each
    step recorded in the journal first, a step that fails tried again
    with a backoff. A half whose switch is not reached is
    left, and unbound once it is reached again. The ISL Down is resolved
    once no half that is reached is left: `#Cxl.BindPID` is taken again.
    The list is kept in memory only: after a restart the bindings that
    were on a link that is still down are found again from the routes.
    Up again, the link is left out of the routes for 2 re-scans, twice
    as many each time it went down again since (up to 64; a link up for
    64 re-scans is counted as new), so that a link that flaps does not
    have the routes of the fabric written round it and back each time.
    Then, for one re-scan or more, each entry that the routes with it
    change is made Invalid on every switch that is reached, far side
    first, the entries a switch's answers take last, before any is
    written: the routes without the link and those with it are each
    free of a closed loop of forwarding dependencies, but a fabric with
    some of each may not be (Section 7.7.5.1); messages to those PIDs
    are dropped meanwhile, and `#Cxl.BindPID` is `503`. Then the
    switches are found again and routed as after a link goes down. A
    Routing Group to the switch at the far end of the link is not
    changed by that: it has the link again once the link is taken back.
    Not done: the DPC clear (Clear DPC Trigger, 5103h) the FM may need
    after an ISL Down, and GFD access vectors (GFDs are not managed). A
    switch assigned its PID by a discovery or re-scan
    is routed by the next. A discovery or
    re-scan sends about 64 commands to find and read new switches, and
    the next re-scan goes on where it stopped. At a re-scan nothing is
    sent to such a switch unless it is still where it was found: the
    port must have its link up and have received its Link Partner ID,
    the switches a command goes through must still be read as PBR
    switches, and one reached by its PID is first sent an Identify
    there, and is reached out the port again if another component
    answers. One that is not there any more is served as it was last
    read, with `Unreachable` in `Oem.Cxl.PBR/Conditions` and the Health
    `Critical`, and is sent nothing until a port receives its Link
    Partner ID again, or it answers by its PID again: its event logs
    are not read, and a `Task` on it is
    `Interrupted` (see "Where cxl-fmd puts CXL event records"). A switch found this way
    that is later on an endpoint of its own is reached there from then
    on.
    A switch that answers
    0700h Unsupported is not a PBR switch; neither is one that answers
    it with no PID in any field and then answers Identify Switch Device
    (5100h), which a PBR switch fails for an FM that is not its primary:
    that one 5100h, sent to tell the two apart when 0700h does not, is
    the only command outside the list that such a switch can be sent.
    A switch with a PID and no primary FM is taken as a PBR switch
    without it, as one initialized statically (Section 7.7.12.1.1): that
    only a PBR component reports a PID is cxl-fmd's reading. That nothing
    in CXL r4.0 fences a fabric of HBR
    switches and MLDs is cxl-fmd's reading of these sections, as are the
    lock file and its scope; keeping to one Fabric Manager per fabric is
    the deployment's job (see "Kubernetes MFM Deployment" in
    [Usecases.md](Usecases.md)). The reads cxl-fmd makes just before a
    bind, an unbind or a chunk write narrow what it misses, and fence
    nothing: a binding another FM makes between that read and the command
    is not seen.
16. The allocation of an LD of an MLD or Multi-Headed device that Set LD
    Allocations or Get LD Allocations gives is served as active at once
    (see "When an allocation takes effect" under "MLD Memory Model"),
    though 5402h may have effects after a reset on a given device. To
    check on hardware, before such a device is relied on: the Command
    Effect the device's CEL gives 5402h on its MLD or LD Pool CCI, and,
    if it names a reset, whether the allocation a 5402h response or the
    next 5401h read gives is usable by a host before that reset. Should
    one be found that needs a reset, the CEL is to be read on those CCIs
    and an allocation that waits for a reset served `StandbyOffline`, as
    a staged SLD chunk is; that needs a means to tell that the reset has
    come, which 5401h cannot give.
17. The operation journal (see "Operations under way across a restart")
    covers Bind vPPB, Unbind vPPB, Set LD Allocations, Set Partition Info,
    Initiate Dynamic Capacity Add and Release and Claim Ownership only. A
    task taken up
    again after a restart cannot tell, from 5603h and 5608h, a DC add that
    was never sent from one the host has not answered: it ends after 3
    reads that show nothing, or on an operator's `DELETE` of its monitor.
    A record of an LD or SLD whose device is not found at the start is
    kept until a later start finds it, and fences nothing meanwhile. What
    the device did between the last record and the restart is read, not
    replayed: the journal holds what was asked, and the device what was
    done.

### Event logs and switch events

These are known gaps in what cxl-fmd does, not properties of a schema:

- The event logs of a Multi-Headed device are not read, and the records of
  its Dynamic Capacity Event Log are not kept (see "Where cxl-fmd puts CXL
  event records").
- Of a Virtual CXL Switch Event Record (Table 7-80), only a Binding Change
  is acted on. It ends the task of a bind or unbind cxl-fmd started; one
  cxl-fmd did not ask for, such as the switch's own unbind after an MLD's
  surprise removal, has the switch's VCSs read again (all of them, not only
  the record's; the record's binding fields are not taken as they are).
  Whether a switch records binds made by another FM or through another CCI
  in logs this FM reads, the specification does not say: those are seen
  when the switch is next read, on the `--rescan` timer, or after a log
  overflowed.
- The managed hot-removal of an MLD (Section 7.6.6.7) is not carried out:
  cxl-fmd does not act on a host's Attention Indicator, unbind the LDs, or
  set the MLD port's Attention LED.

### Binding

These are known gaps in what cxl-fmd does:

- A bind or unbind is followed for as long as the switch takes: there is no
  time limit, and no automatic abort. "The timeout value for the host
  handshakes to complete is implementation specific" (Section 7.6.6.7). A
  host that does not release the device keeps the task running, and the
  switch, busy with that background command, refuses every other bind and
  unbind (503) until a client sends `#Cxl.ForceUnbind`.
- A `GET` sends no command. Connections, and the host's `MemoryDomains`,
  are as the switch's VCSs were last read: at discovery, before each
  `POST`, `DELETE` and `#Cxl.ForceUnbind` on that switch, after a Binding
  Change no task follows, after a log overflowed, and on the `--rescan`
  timer.
- A head of a Multi-Headed device that presents an MLD cannot be bound per
  LD, and a `POST` to it is 400: nothing maps a pool LD to the LD-ID the
  head uses for it (Section 2.5.1). A vPPB found bound to one of its LDs is
  a Connection to the head's Endpoint, `Enabled` with `Health` `Warning`,
  with no chunks and no `MemoryDomain`.
- On hardware, no command maps a head's Port Number (Table 7-64) to a
  switch port or a host, so cxl-fmd knows neither: a Multi-Headed device
  has no Connections, and a `POST` to it is 400. Only a mock topology can
  say where a head is (`parent_switch` and `parent_port`, or
  `attached_host`). The one exception is a head that presents an MLD on
  a switch port whose FM-owned LD, Identified through the switch, has the
  device's serial number, when it is the only head of the device that can
  be (see "One device on several CCIs"); such a head cannot be bound per
  LD anyway. A head that presents an SLD cannot be Identified through a
  switch (Section 7.6.7.3.1), so it is never placed.
- At most 8 VCSs of a switch, and 32 vPPBs of each, are read (see "When
  the switch is read"). A switch with more is read as incomplete; a
  binding past those limits is not a Connection.
- A bind is decided on the host's VCS as just read whole; whether the
  target is bound for a vPPB of another VCS is judged on what was last
  read of that VCS, even if it could not be read just then.
- `Oem.Cxl.Origin` is lost on restart: after one, every binding is
  `"Discovered"`.
- What a host has mapped of what is bound is not known: the FM has no
  CXL.io access to a bound port or LD (Section 7.2.3.1). A `MemoryDomain`
  of a host is what a binding makes reachable (`HostState`
  `NotObserved`).
- A direct-attached SLD or MLD is given to the only direct-attached host
  with no evidence of the link (`Inferred`, `Warning`). Proving it would
  take a host-side source, such as a host agent matching the device's
  serial number, or the operator's configuration; cxl-fmd has neither.

### DSP0288 mappings

These are known gaps against DSP0288 1.4.0 (see Tables 1 and 2):

- The security actions DSP0288 1.2.0 mapped to `Memory` are still served
  there, as deprecated aliases of the `CXLLogicalDevice` actions (see
  "Security actions").

### Memory device writes

These are known gaps in what cxl-fmd does:

- Set Partition Info, Scan Media, Set and Disable Passphrase, Freeze
  Security State and Passphrase Secure Erase are marked O with note 4 for
  MCTP in Table 8-308, which reads: "Systems capable of management from
  Mailbox registers and an MCTP-based CCI shall ensure that these commands
  are not issued as MCTP messages while a device's mailboxes are
  operational." cxl-fmd cannot tell whether they are: it refuses these
  operations (409) on every device but an SLD on the kernel's mailbox,
  unless started with `--allow-mctp-restricted`. With that option it sends
  them whenever a client asks; use it only when no host drives the devices
  (see "Commands restricted on MCTP").
- Nothing tells cxl-fmd that a device was reset. Which resets make a
  staged partition active is served (`ActivationResets`, from the CEL),
  but a staged chunk (see "Staged chunks") is looked at again only on a
  `--rescan` and when the SLD's event logs have a record, so with neither
  it stays `StandbyOffline` after the reset.

### Conditions

`Status.Conditions` are given only for what Get Health Info reports (see
"Status from Get Health Info"), as DSP0288 maps it. A `Health` of
`Warning` that comes from cxl-fmd's own state has none: a Connection that
is `Inferred` or whose target is not known, a DCD's `MemoryRegion` or
`MemoryExtent` whose host or tag list could not be read, an extent in no
region. Why is said in this document, not in the resource.

### Oem identifier

cxl-fmd's Oem properties are under `Oem.Cxl`, its Oem actions are
`#Cxl.<Action>`, and its registry is `CxlHealth`. "The identifier shall be
either an ICANN-recognized domain name (including the top-level domain
suffix), with all dot ( . ) separators replaced with underscores ( _ ), or
an IANA-assigned Enterprise Number prefixed with "EID_."" (DSP0266 1.25.0
Section 9.8.3). `Cxl` is neither: it is not a domain cxl-fmd's project
holds, nor an Enterprise Number. It is kept, as clients use it; moving to
a conforming identifier would rename every Oem property, the action and
the registry.

### Properties not served

Properties and links defined in DMTF schemas but not yet implemented:

#### MemoryChunks

| Property | Schema | Notes |
|----------|--------|-------|
| `MediaLocation` | MemoryChunks.v1_5_0+ | Not served on a device's chunks under `/redfish/v1/Chassis`. A host's chunks under `/redfish/v1/Systems/{host}/MemoryDomains` have `Remote`. |
| `RequestedOperationalState` | MemoryChunks.v1_5_0+ | Requested operational state for the chunk. |

#### CXLLogicalDevice

| Property | Schema | Notes |
|----------|--------|-------|
| `Links.PCIeFunctions` | CXLLogicalDevice.v1_0_0+ | Link to associated PCIe functions. Requires PCIeFunction resource implementation. |

---

## Changes for Clients

cxl-fmd has no release notes. These are the changes a client can see from
the work that made Connections the switch's bindings (the commits from
"discovery, mock: Bound LD ID is FFh unless Bound LD, and decode Bound
PID" on). None of them is shimmed: a client that used the old IDs or
types has to change.

### IDs and URIs

- **Connection IDs.** `conn0`, `conn1`, ... (numbered from 0 on each
  start of the daemon) are gone. A switch-attached Connection is
  `{switch}_vcs{V}_vppb{P}_p{N}`, with `_ld{L}` for an LD; a
  direct-attached one is `{host}_direct_{device}` or
  `{host}_direct_{mhd}_h{H}`. They are the same after a restart.
- **Implicit Connections.** The Connection each switch-attached device had
  under its own device ID, bound or not, with no `InitiatorEndpoints`, is
  gone: `GET /redfish/v1/Fabrics/CXL/Connections/{device_id}` is 404. A
  device with no binding has no Connection.
- **Host MemoryDomain IDs** follow the Connection IDs:
  `/redfish/v1/Systems/{host}/MemoryDomains/{connection_id}`.
- **The `/redfish/v1/Fabrics/CXL/MemoryChunks/{chunk}` URI** that a
  Connection's `MemoryChunkInfo` used when it could not find a chunk's
  domain is gone; every entry is the chunk's URI under `Chassis`.
- **Endpoints of MLDs and Multi-Headed devices.** `Endpoints/{mld}` and
  `Endpoints/{mhd}` are gone (404). Each LD of an MLD, and each pool LD of
  a Multi-Headed device, is `Endpoints/{dev}_ld{N}`. A head that presents
  an MLD is `Endpoints/{mhd}_head{H}`. An SLD's Endpoint keeps its ID.
- **Hosts on hardware.** Discovery makes a host (`ComputerSystem` and
  `Endpoint`) only for a VCS whose VCS State is Enabled; it made one for
  every VCS in the Active VCS Bitmask.

### EntityTypes and links

- A host Endpoint's `EntityType` is `RootComplex`, with `EntityLink` to
  `/redfish/v1/Systems/{host}`; it was `Processor`, with none.
- An SLD Endpoint's `EntityType` is `CXLDevice`, with `EntityLink` to its
  `CXLLogicalDevices/0`; it was `MemoryChunk`. An LD Endpoint is
  `CXLDevice` with `EntityLink` to its `CXLLogicalDevices/{N}`; a head
  Endpoint is `Memory`, with none.
- New links: `Links.Connections` on an Endpoint that is an end of a Connection; `Links.Endpoints` on a
  `VirtualPCI2PCIBridge` (what it is bound to) and on a `VirtualCXLSwitch`
  (its Zone's Endpoints); a `CXLLogicalDevice`'s `Links.Endpoints` is its
  own LD Endpoint, not the device's; a Port's `Links.AssociatedEndpoints`
  are the LD Endpoints at the other end of its link; a pool LD Endpoint's
  `Links.ConnectedPorts` is the port of its head.
- A Zone lists each LD Endpoint bound to its VCS, not the device: an MLD
  with LD 0 in VCS 0 and LD 1 in VCS 1 is `{mld}_ld0` in one Zone and
  `{mld}_ld1` in the other, where it was the MLD in both.
- A `VirtualPCI2PCIBridge` with `BindingStatus` `BoundPID` has the PID in
  `BoundPBRId` (it was 0 from discovery).

### Connections

- **What is listed.** Every vPPB of an enabled VCS (but vPPB 0) bound to a
  memory device's port, whoever made it: bindings made before cxl-fmd
  started, by another FM or through another CCI are Connections, with
  `InitiatorEndpoints`, and give the host a `MemoryDomain`. Direct-attached
  Connections exist from startup, with no `POST`.
- **Body.** `Name` is `CXL vPPB Binding` or `CXL Direct-Attached
  Connection` (was `CXL Memory Connection`, or `CXL SLD Connection` / `CXL
  MLD Connection` for an implicit one). `MemoryChunkInfo` has one entry per
  chunk of the target, not the one chunk the `POST` named, each with
  `AccessCapabilities` `["Read", "Write"]` and `AccessState` `Optimized`
  (`Transitioning` while it is `Starting` or `Updating`: see "Requests
  after the design review"). `Status` can be `Enabled` with `Health` `Warning` (target not known).
  `TargetEndpoints` is the LD Endpoint for an LD. New:
  `Oem.Cxl.Origin`, and `Actions.Oem["#Cxl.ForceUnbind"]`.
- **Tasks.** A bind's `Task` lists the Connection in
  `Links.CreatedResources` while it runs (only once `Completed`, before).
  A task that is lost no longer leaves its Connection `Starting` or
  `Updating` (since the design review, one whose vPPB still reads 01h is
  `Interrupted` and does: see "Requests after the design review").

### Requests and status codes

| Request | Was | Now |
|---------|-----|-----|
| `POST` of a target the host's VCS has bound already | `201` and a second Connection that did not unbind on `DELETE` | `200` and the existing Connection, `Location` its URI; nothing sent |
| `POST` of a target being bound for the host | another Bind vPPB sent, for another vPPB (a vPPB being bound reads 01h, which was not taken as holding the target), which a switch busy with the first answers Busy: `503` | `202` and the same `Task`; nothing sent |
| `POST` of a target being unbound for the host | `201` and a Connection that adopted the binding while the vPPB still read bound; once it read 01h, another Bind vPPB, answered as above | `409` |
| `POST` with more than one initiator or target | the first of each taken, the rest ignored | `400` |
| `POST` from a switch-attached host to a device on no switch, or from a direct-attached host to a device on a switch | `201` and a Connection, with nothing bound | `400` |
| `POST` of a direct-attached pair | `201` and a new Connection | `200` and the Connection it has |
| `POST` with `AccessCapabilities` other than `Read` and `Write` | taken, and served as asked | `400` |
| `POST` naming a chunk that is not the target's | taken | `400` |
| `POST` with chunks on two LDs of one device | taken (only the first entry was read) | `400` |
| `POST` naming some of the target's chunks and not all | `201` (`202`; `200` of a target the host has) and the whole target, every chunk of it listed | `400`, nothing bound |
| `POST` with an SLD or LD Endpoint and no `MemoryChunkInfo` | `400` | taken |
| `POST` or `DELETE` the switch answers Unsupported | `500` | `501` |
| `POST` or `DELETE` the switch answers Invalid Input | `500` | `400` |
| `DELETE` of a Connection whose binding cxl-fmd did not make, or adopted | `204` and nothing unbound | Unbind vPPB, option 1h: `204` or `202` |
| `DELETE` of a direct-attached Connection | `204` | `405`, `Allow: GET` |
| `DELETE` of a stale ID (the vPPB now holds something else) | (IDs were not tied to a vPPB) | `404`, nothing unbound |
| `DELETE` of a Connection whose task was lost | `503`, for good | taken (since the design review, `503` while the vPPB of an `Interrupted` task reads 01h) |
| `PATCH` of a Connection | `501` | `405`, `Allow: GET, DELETE` |
| `POST .../Actions/Oem/Cxl.ForceUnbind` | (not served) | Unbind vPPB, option 2h |
| Chunk `DELETE`, or a chunk `POST` that sends Set LD Allocations or Set Partition Info, on an LD or SLD a switch-attached Connection binds | sent | `409`, nothing sent |
| `GET` of an MLD's or Multi-Headed device's Endpoint | `200` | `404` |

The text of several error messages changed; for example, a `POST` from a
host to a pool LD not mapped to its head was "Cross-head access denied:
host cannot access this memory", and is "The host is not attached to that
device or head: it cannot reach this memory".

### Systems

- A host's `MemoryDomains` are those of its `Enabled` Connections, made by
  anyone. A domain's `MemorySizeMiB` is that of all of the target's
  chunks, and it has `Links.CXLLogicalDevices`. Its `MemoryChunks` has one
  member per chunk (it had one), each with `MediaLocation` `Remote` and
  `Links.Endpoints`.

### Mock topologies and `--check`

- A switch takes `bind_result` and `unbind_result`, and a topology an
  `external` list played by `SIGUSR2` (see
  [mock-topology.md](mock-topology.md)).
- A `bound_ld` vPPB with no `bound_ld_id` is LD 255, which `--check`
  refuses; it was LD 0. A `bound_ld_id` other than 255 on a vPPB that is
  not `bound_ld` is warned of and loaded as 255.
- `--check` refuses vPPB 0 of an enabled VCS bound to anything but that
  VCS's USP, and warns of bindings that give no Connection, or an
  unresolved one.

### Requests after the design review

Changes from the fixes of the external design review (branch
`review-fixes`):

| Request | Was | Now |
|---------|-----|-----|
| Chunk `POST` with a size in MiB past 2^44 - 1 (`MemoryChunkSizeMiB` or `InterleaveSets[].SizeMiB`) | `201`, and a chunk of the size wrapped to 64 bits of bytes, which Set LD Allocations or Set Partition Info was sent for | `400`, nothing sent |
| Chunk `POST` with `MemoryChunkSizeMiB` 0 or negative | `409` | `400` |
| Chunk `POST` with an `InterleaveSets[]` `SizeMiB` or `OffsetMiB` that is negative, not an integer, or past 2^44 - 1 | ignored (0) when not an integer; a negative one wrapped | `400` |
| Chunk `POST` with a `MemoryChunkSizeMiB` that is not an integer, next to an `InterleaveSets[0].SizeMiB` | the `SizeMiB` taken instead | `400` |
| Chunk `POST` with an `AddressRangeOffsetMiB` that is negative, not an integer, or puts any of the chunk past the domain's `MemorySizeMiB` | `201` (a negative or wrapped offset, or an offset past the end; one that was not an integer was ignored) | `400` |
| Chunk `POST` with no `AddressRangeOffsetMiB` | placed after the chunk that ends last, even past the end of the domain | placed at the lowest offset where it fits, within the domain, or `409` |
| Chunk `POST` with an `AddressRangeType` other than `PMEM` or `Volatile`, or not a string | `201`, as `PMEM` | `400` |
| Chunk `GET` of a device or LD with both volatile and persistent capacity, or of unknown capacities (Identify Memory Device not answered) | `AddressRangeType` `PMEM` | `null` |
| Chunk `GET` under `/redfish/v1/Systems/...` of a device with no Volatile Only or Persistent Only capacity, partitioned all volatile | `PMEM` (and `Volatile` under `Chassis`) | `Volatile` in both: every view serves the type the chunk was made with, from the active partition |
| Chunk `POST` with no `AddressRangeType` | `PMEM` in the answer, whatever the device (a volatile-only SLD's then read `Volatile` on a `GET`) | the type all of the device's or LD's memory is; on an SLD with both, or neither known, `400`; on such an LD, `null` |
| Chunk `POST` with an `AddressRangeType` the device or LD has no memory of and cannot be partitioned to (`PMEM` on a volatile-only SLD, `Volatile` on an LD all persistent) | `201` | `400`, nothing made or sent |
| Chunk `POST` on an MLD or MHD that names no LD, an LD the device does not have, or another device's (no `InterleaveSets`, `.../Memory/{dev}_ld9`, `/redfish/v1/Chassis/other/Memory/other_ld0`) | `201`, and nothing sent: no LD's allocation grew | `400`, nothing made or sent |
| Chunk `POST` naming its LD in another form than the URI of its `Memory` (the LD's component ID `{dev}_ld0`, `/not/a/redfish/uri/{dev}_ld1`) | `201`: the number after the first `_ld` taken, if the string had the Chassis ID in it | `400` |
| Chunk `POST` naming its LD by the URI of its `Memory`, on a device whose ID is longer than the mock's (`cxl_{serial}` on hardware) | `201`, and nothing sent: the URI was cut to 63 characters, which lost the `_ld{N}` | Set LD Allocations for that LD |
| Chunk `POST` with more than one `InterleaveSets` entry, or one with an `OffsetMiB` other than 0, a `RegionId`, a `MemoryLevel` other than 1, or a `SizeMiB` other than `MemoryChunkSizeMiB` | `201`: the first entry's LD grew by `MemoryChunkSizeMiB`, the rest of the request was echoed and not sent | `400` |
| Chunk `POST` with `Links.CXLLogicalDevices` naming the LD | ignored | taken, as `InterleaveSets[0].Memory` is |
| Chunk `POST` on an MLD or MHD whose new LD size is not a multiple of `MemoryChunkIncrementMiB` | `400` from hardware after Get LD Allocations, `201` in a mock | `400`, nothing sent, in a mock too; on a hardware MHD, whose Memory Granularity discovery does not record, still `400` after Get LD Allocations, before Set LD Allocations |
| Chunk `POST` on an SLD with an `InterleaveSets[0].Memory` other than the SLD's own `Memory` URI, or a `Links.CXLLogicalDevices` other than its `CXLLogicalDevices/0` | ignored (`InterleaveSets` echoed in the `201`) | `400` |
| Chunk `POST` with an `InterleaveSets` that is not an array, an entry that is not an object, a `Memory` that is not a link object (a string), or a `Links.CXLLogicalDevices` that is not an array of links | ignored | `400` |
| Chunk `POST` response on an MLD or MHD | `InterleaveSets` as the request gave it, `Links.CXLLogicalDevices` from the number after the first `_ld` of its `Memory` | one `InterleaveSets` entry, the LD's `Memory` URI with `MemoryLevel` 1, `OffsetMiB` 0 and the chunk's `SizeMiB`, and the LD's link; none for an SLD |
| Chunk `DELETE` of an MLD chunk made with `InterleaveSets[0].SizeMiB` | the LD shrunk by that `SizeMiB` (not the size the `POST` added) | shrunk by the chunk's `MemoryChunkSizeMiB` |
| Chunk `DELETE` on hardware of an MLD's chunk that names no LD | `204`, nothing sent, and its size counted free in the domain | `501`, the chunk kept |
| Chunk `DELETE` on hardware of a Multi-Headed device's chunk | `204`, nothing sent, and its size counted free in the domain (so a later `POST` grew the LD past the device) | Set LD Allocations for the pool LD, less the chunk: `204`; `500` if it fails, with the chunk kept |
| Chunk `DELETE` or `POST` on a pool LD whose head has a Connection (a direct-attached host, or a vPPB binding, `Unresolved` too), in a mock too | `204` / `201` | `409`, nothing sent |
| Chunk `DELETE` of an MLD's or MHD's chunk that Set LD Allocations answers Success for, with the LD shrunk by less than the chunk | `204`, the whole chunk counted free | `500`; the chunk stays, as large as what the LD did not give back, and the domain gets back what it did |
| Chunk `DELETE` of a chunk larger than its LD's allocation | Set LD Allocations for an allocation of 0 | `409`, nothing sent |
| Chunk `POST` or `DELETE` of an MLD or MHD in a mock | the LD's `MemorySizeMiB` unchanged | grown or shrunk by the chunk, as on a device |
| `GET` of the `MemoryDomain` of an MLD, or of a Multi-Headed device whose LD Pool CCI answers Get LD Info | `MemorySizeMiB` the sum of the LDs' allocations, with nothing left, so a chunk `POST` was `409` until a chunk was deleted | the device's Memory Size (Get LD Info); a `POST` of up to what the LDs have not been allocated is made. In a mock, an MLD's is `identify_memory_device.total_capacity_mb` (every shipped one is the sum of its LDs) and a Multi-Headed device's the new `pool_capacity_mb` |
| `GET` of the `MemoryDomains` of an MLD or Multi-Headed device none of whose LDs has memory allocated | no domain (an empty collection; `404` for the domain and a chunk `POST`) | its domain, with no chunks |
| `GET` of the chunk of an LD with no memory allocated (`{dev}_ld{N}_chunk`) | `200`, `MemoryChunkSizeMiB` 0 | `404`: there is no such chunk |
| `GET` of an MLD's or Multi-Headed device's `MemoryDomain`, chunks, or `CXLLogicalDevice` after another FM changed an LD allocation | what discovery found, until a restart | what Get LD Allocations says, from the next `--rescan` (a chunk's LD before its `POST` or `DELETE`): chunks are made, shrunk or removed so that each LD's add up to its allocation |
| Chunk `POST` on hardware on an LD whose allocation another FM changed | Set LD Allocations for the size discovery found plus the chunk, which took from the LD what the other FM gave it | Get LD Allocations first: the LD's allocation now plus the chunk; `500`, nothing set, if it cannot be read |
| Chunk `DELETE` on hardware of a chunk whose LD another FM took the memory of | Set LD Allocations for the size discovery found less the chunk | Get LD Allocations first: `404` if the chunk went with the memory, nothing set; `500` if it cannot be read |
| Chunk `POST` or `DELETE` on hardware of an MLD or MHD whose Set LD Allocations answers Internal Error (or another code that is not Invalid Input, Unsupported, Retry Required, Invalid Payload Length or Unsupported Mailbox or CCI), a response that cannot be read, or a Success for another LD | `500`, the new chunk removed (`POST`) or kept (`DELETE`) with nothing read | Get LD Allocations reads the LD back: `201` or `204` if it has what was asked, `500` with the chunk as it was if it has what it had, `500` with its chunks made what it has otherwise. If that read fails too: `500` "Outcome unknown", the chunk kept, and no chunk of the device changed until the LD is read again |
| Chunk `POST` on a bound LD, or Volatile chunk `POST` on a bound SLD, when the domain has no room | `409` "Insufficient capacity" | `409` "A binding exposes the logical device": the binding is checked first, before anything is sent |
| Chunk `POST` on hardware on a pool LD of a Multi-Headed device | Get and Set LD Allocations sent to the endpoint that answered Get Multi-Headed Info with no tunnel, through a tunnel to the LD Pool CCI (Target Type 1) | sent to that endpoint with no tunnel; `501`, with nothing sent, if no LD Pool CCI is known |
| `GET` of a chunk made with `POST` on an MLD | `Links.CXLLogicalDevices` LD 0, and LD 0's `Status`, whatever its LD | its LD's |
| `GET` of a `CXLLogicalDevice` of an MLD or MHD | no `Links.MemoryChunks` | `Links.MemoryChunks`, its chunks |
| Chunk `POST` after a `DELETE` of a chunk of the domain | the ID of a chunk the domain still had, so that two chunks had one URI, a collection listed it twice, and a Connection's `MemoryChunkInfo` too | an ID that no chunk of the domain has had since cxl-fmd started, or discovered the device |
| Chunk `POST` on a domain with chunks found at discovery (the `{device}_ld{N}_chunk` of an MLD or MHD) | `{domain}_chunk{N}`, N the number of chunks in the domain | `{domain}_chunk0` for the first, then 1, 2, ... (now `{domain}_chunk{boot}-0`, ...: see "Requests after the follow-up review") |
| Connection `POST` with a link that is not the URI the service serves the resource at, but ends in the ID of one (`/bogus/sld_0`, `/redfish/v1/Chassis/sld_1` as a target, a chunk of one device under another's Chassis, a relative URI) | `201`: the last segment was taken as the ID, whatever came before it | `400`, nothing bound |
| Connection `POST` naming a chunk by its URI in a host's view, `/redfish/v1/Systems/{host}/MemoryDomains/{dom}/MemoryChunks/{chunk}` | taken, by its last segment | `400`: a chunk is named by its Chassis URI |
| Connection `POST` with `InitiatorEndpointGroups` or `TargetEndpointGroups` | ignored: `201` from the Endpoints alone | `400`, nothing bound |
| Connection `POST` with `VolumeInfo` (`[]` too) | ignored: `201`, or `200` for a target the host has | `400`, nothing bound |
| Connection `POST` with a `MemoryChunkInfo[].AccessState` other than `Optimized` (`NonOptimized`, `Standby`, `Unavailable`, `Transitioning`, or not a string) | ignored: `201`, or `200`, and the Connection served `Optimized` | `400`, nothing bound |
| `DynamicCapacityAdd` or `DynamicCapacityRelease` with a `Length` past 2^44 - 1 MiB, or `PATCH` of a `MemoryRegion`'s `BlockSizeMiB` past it | `200` with the value wrapped (an add of 2^44 + 256 MiB added 256 MiB), or `400` with another message when it wrapped to 0 | `400`, nothing sent |
| `GET` of a DCD's `MemoryRegion` or `MemoryExtent` when the host's LD is in the Pending Reference Bitmap of a tag (5608h), and of an extent a mock topology file declares `pending` | `Pending` `true` in the region's `MemoryExtents[]` and `Status.State` `Starting` for every extent of that host and tag, accepted ones too | `Pending` `false` and `Enabled` for every extent 5603h lists; the add is in the tag's `PendingLDs` of `Oem/Cxl/DynamicCapacityTags` only |
| `GET` of a `CXLLogicalDevice` of a DCD | `MemorySizeMiB` the static capacity only (Total Capacity, or the LD allocation) | the static capacity plus every extent the LD's host holds, so it changes with an add or a release; a non-DCD device is unchanged |
| `GET` of a device's `Chassis` whose Health Status bits OR to 3 or more, or whose Media Status is not 00h (the Chassis of an MLD or Multi-Headed device with LDs at 01h and 02h, an SLD at 08h or 04h, Media Status 04h to 09h) | `Critical` and `UnavailableOffline` (`Warning` for Media Status 01h), whatever its `PCIeDevice` and `Memory` said | as its other views: see "Status from Get Health Info". Every one of them now has `Health` `Warning` for Media Status 02h and 04h to 09h (was `OK` but on the Chassis), `Critical` for 03h, `OK` for 01h; and a `HealthRollup` on the Chassis |
| `GET` of a switch's `Chassis` | `Status.Health` the OR of its devices' Health Status compared as a number (`mock/switch-attached.json`: `Critical`, `UnavailableOffline`, with no device worse than `Warning`) | `State` `Enabled`, no `Health`, and `HealthRollup` of its devices as each maps (`Warning` there) |
| `GET` of any view of a device or LD whose Get Health Info failed at discovery | `Health` `OK`, `State` `Enabled`, from the zeroed response | no `Health` (or `HealthRollup`); `State` `Enabled` |
| `GET` of any view of a device on hardware whose Health Status or Media Status changed after discovery | `Status` as discovery read it, until a restart | as Get Health Info reads after the next `--rescan`, or after a drain of the device's logs that found a Warning, Failure or Fatal record (or an overflow); a read that fails then leaves `Health` out. See "Status from Get Health Info" |
| A request with a query parameter that starts with `$` (`GET /redfish/v1/Chassis?$filter=...`, `$top`, `$skip`, `$select`, `$expand`; a `POST` too) | `200` with the parameter ignored (the whole collection), or the request carried out | `501`, with an `@Message.ExtendedInfo` `QueryParameterUnsupported` entry for each `$` parameter; other parameters are still ignored |
| The same, when cxl-fmd runs out of memory while it answers | the request carried out as if it had no `$` parameter (no memory to list them), or a `501` whose `@Message.ExtendedInfo` lacked entries, or whose body was `{}` | `501`, with the whole extended error, or else one with a single `GeneralError` message (and if even that cannot be made, a fixed body whose message is `InternalError`) |
| `PUT`, or a `POST`, `PATCH` or `DELETE` a resource does not take (`PUT /redfish/v1/Chassis`, `PATCH` or `DELETE` of a Chassis, `POST /redfish/v1/Chassis`) | `501` | `405` with an `Allow` header of the methods the resource takes; `404` for a URI that is not a resource |
| `HEAD` or `OPTIONS` (or another method cxl-fmd does not serve) | `405` with no `Allow` header | `405` with `Allow`; `404` for a URI that is not a resource |
| `PATCH` of a direct-attached Connection | `405`, `Allow: GET, DELETE` | `405`, `Allow: GET` |
| `GET` of a Connection while the switch binds or unbinds it (`Status.State` `Starting` or `Updating`) | `MemoryChunkInfo[].AccessState` `Optimized` | `Transitioning`; `Optimized` once it is `Enabled` |
| Chunk `DELETE` and `POST` on hardware of a `"Volatile"` chunk of an SLD with no partitionable capacity (Partition Alignment 0, such as one that is all Volatile Only) | `400`: Set Partition Info was taken to be needed, and is not sent to such a device (nor to any SLD behind a switch), so the chunk found at discovery could not be deleted and no `"Volatile"` chunk made | `204` / `201`, nothing sent: the chunk divides the Volatile Only capacity, as in a mock |
| `"Volatile"` chunk `POST` on a bound SLD with no partitionable capacity (`sld_0` of `mock/fm-boots-first.json` once bound) | `409` "A Connection binds the logical device" | `201`, nothing sent, as for a `"PMEM"` chunk; one of an SLD with partitionable capacity is still `409` |
| `"Volatile"` chunk `POST` on hardware on a directly attached SLD with partitionable capacity (Set Partition Info sent, not Immediate) | `201` and an `Enabled` chunk, in the direct-attached Connection's `MemoryChunkInfo` and the host's `MemoryDomains`, though its partition is active only from the device's next reset | `201` with `Status.State` `StandbyOffline`; in no Connection or host view, and a Connection `POST` naming it `409`, until Get Partition Info, read on a `--rescan` (or after a record in the SLD's event logs, see the next row), shows the change active (then `Enabled`) or gone (then the chunk is removed). See "Staged chunks" |
| The `201` and `GET` of such a staged chunk; what has it looked at again | no `Oem`; nothing said of the reset it waits for; looked at only on a `--rescan` | `Oem.Cxl.PendingPartition` (`#Cxl.v1_0_0.MemoryChunk`): `NextVolatileCapacityBytes`, and `ActivationResets` (`ColdReset`, `ConventionalReset`, `CXLReset`), the resets the Command Effect of Set Partition Info in the device's CEL names, absent when it is not known; Get Partition Info is read again also when the SLD's event logs have a record or overflowed, not only on a `--rescan` (review F15 claim 4) |
| `GET` of a direct-attached Connection of an SLD or MLD (given to the only direct-attached host, `local` on hardware) | `Status` `Enabled`, `OK`, no `Oem` | `Enabled`, `Warning`, with `Oem.Cxl.Origin` `Inferred`; still the host's `MemoryDomain` |
| `GET` of a direct-attached Connection of a head of a Multi-Headed device (mock topologies only) | no `Oem` | `Oem.Cxl.Origin` `Configured`; `Status` unchanged |
| `GET` of a host's `MemoryDomain` (`/redfish/v1/Systems/{id}/MemoryDomains/{dom}`) | no `Oem` | `Oem.Cxl.HostState` `NotObserved`: what the host has mapped is not known |
| `GET` of a DCD's `PCIeDevice`, `MemoryRegion`s and `MemoryExtent`s after a Dynamic Capacity List Tags (5608h) read failed | `TagsKnown` `false` with `"Tags": []`, and every extent `Pending` `false`, `OK` | `TagsKnown` `false` and no `Tags`; the device's `MemoryRegion`s and its `MemoryExtent`s with a tag `Status.Health` `Warning`. A device that answers Unsupported has no `Tags` and no `Warning` |
| `GET` of a DCD's `MemoryExtent`s after a Dynamic Capacity Event Record of their host was read and cleared and the read of the host that followed failed (or after an overflow, or a tag list read that failed) | `Status.Health` `Warning`, as it was, until another record or command made cxl-fmd read the host again: later empty logs read nothing else | the same until the next `--event-poll` tick (default 10 s), which reads every such host, and the tag list, again until a read completes; then what the device lists, `OK`. Devices whose DC event log is the host's are read too. With `--event-poll 0`, as before |
| `GET` of a DCD's `MemoryRegion` while, or after, a read of its host's regions (5601h) fails on a page after the first | `404` for the regions past the first page (they were removed when page 1 was read), the host's extents still linking to them, and `Status.Health` `OK` on the rest | the regions, and the `CXLLogicalDevice`'s extent and tag counters, as the last complete read had them; `Status.Health` `Warning` until the host is read again |
| `GET` of a DCD's `MemoryRegion` whose host's last read failed, or is owed after an event record named it | `Status.Health` `OK` (unless the tag list could not be read) | `Warning`, as the host's `MemoryExtent`s |
| `GET` of a DCD's `CXLLogicalDevice`, `MemoryRegion`, `MemoryExtent` and `PCIeDevice` | nothing said of when the host's regions (5601h), its extents (5603h) or the tag list (5608h) were last read | the time (UTC) the last read of each that completed ended: `Oem.Cxl.DynamicCapacityRegionsLastRefreshed` and `DynamicCapacityExtentsLastRefreshed` of the `CXLLogicalDevice` (a new `#Cxl.v1_0_0.CXLLogicalDevice`), `Oem.Cxl.LastRefreshed` of the `MemoryRegion` and the `MemoryExtent`, `Oem.Cxl.DynamicCapacityTags.LastRefreshed`; each absent until a read completes. A read that fails leaves the time of the one before (review F07 claim 6; see DCD-FM-API.md, Comment 6) |
| `GET` of a `MemoryExtent` whose region is gone from its host's 5601h, when the 5603h after it fails | `Links/MemoryRegions` to the region that is gone (`404`) | no `Links/MemoryRegions`, `Status.Health` `Warning` |
| `DynamicCapacityAdd`, `DynamicCapacityRelease`, `CXLReferenceDCMemory`, a `MemoryExtent` `DELETE` or a `MemoryRegion` `PATCH` on hardware that the device answered Success for, when the read after it (5601h, 5603h or 5608h) fails, is answered Retry Required, or finds the extent list changing each time it is read | `500` "Initiate Dynamic Capacity Add failed" (and the like); a client that sent it again got a second add or release | `CXLReferenceDCMemory` and a `PATCH`: `200` with `{"error": {"code": "Base.1.24.Success", "message": "The device accepted the request, but its state could not be read back after it: ... Do not send the request again"}}`; an add, a release and a `DELETE`: `202` with a `Running` `Task` whose message says the host could not be read back after it. The host's resources `Warning` until the next `--event-poll` tick reads it |
| The same requests when libcxlmi cannot carry the command or read its response (a 5604h answered Success with a payload) | `500` with the request's "failed" message, logged as "was not carried out" | `500` "Outcome unknown: the device may or may not have carried out the request ...: check its state before sending this again"; the host (the tag list for `CXLReferenceDCMemory`) is read again on the next tick |
| A bind or unbind task whose Background Operation Status (0002h) says Success while the switch's VCSs cannot be read (5200h fails) | `Exception`, "... the vPPB is not bound to what was asked" (or "is still bound"), and the Connection of a bind gone, though the switch bound it | `Running`; it ends when the vPPB is read, or is lost after five such answers |
| A bind or unbind task whose 0002h says it is over while the vPPB still reads 01h | `Exception`, its Connection gone (the vPPB at 01h gave none) and the switch not asked again | `Running`, the Connection `Starting` or `Updating`, and the switch asked again (after five such answers, see the next rows) |
| A Binding Change record (Table 7-80) of a vPPB a task follows whose 33h-35h are not what the task asked for (an earlier unbind's record read during a bind), or that shows 01h | taken for the end of the task: `Exception` while the vPPB read 01h, and the real end never read | turned away: the VCSs are read again, and the task goes on |
| A lost or `Interrupted` bind or unbind task whose vPPB, read at last, shows what was asked, when it showed that before the command too, or its VCS could not be read before it | `Completed`, "The vPPB is bound" (or "unbound"), "read from the vPPB" | `Exception`, "... whether it carried out the bind is not known"; its monitor `500` "Outcome unknown"; the Connection is what the vPPB is |
| An Informational Binding Change record that shows what the task asked for, when its vPPB showed that before the command too, or was not read before it | taken for the end of the task: `Completed` | turned away: the VCSs are read again, and the task goes on until Background Operation Status says it is over |
| A bind or unbind task whose switch does not answer Background Operation Status five times, or answers five times that it is over with the vPPB at 01h or not read, while the vPPB reads 01h or cannot be read | `Exception`, "The switch does not answer Background Operation Status"; its Connection gone (none for a vPPB at 01h) and a `DELETE` of it no longer `503`; the task never corrected | `TaskState` `Interrupted`, no `EndTime` or `TaskStatus`, its monitor `202`; the Connection `Starting` or `Updating`, a `DELETE` `503`; the next read of the switch's VCSs (a Binding Change record, `--rescan`, a request) that sees the vPPB settled ends the task `Completed` or `Exception` on what it reads |
| The same when the vPPB, read then, has settled | `Exception` whatever it read | `Completed` if it reads what was asked (bound to the port and LD, or unbound), else `Exception`; the message says it was read from the vPPB |
| `#Cxl.ForceUnbind` of a Connection whose managed unbind was lost with the vPPB at 01h | `404`: the task had ended and the vPPB at 01h gave no Connection | option 2h sent; if the switch takes it, `202` with that task, `Running` again |
| `POST` or `DELETE` of a Connection when the task cannot be allocated | Bind vPPB or Unbind vPPB sent, then `500`, the switch carrying the operation out with no task | `500`, nothing sent |
| `GET` of a device on hardware whose Get Multi-Headed Info (5500h) or Get LD Info (5400h) failed at discovery with a code other than Unsupported or Unsupported Mailbox or CCI (Retry Required, Busy, Internal Error, Invalid Input), or because the command did not reach the device or its response did not come back (a timeout, a route that is down) | an SLD for good (its endpoint was not asked again), of capacity 0 if Identify Memory Device was not answered either | `404` until it is discovered whole: see "Devices that are not ready" below |
| The same for an MLD whose Get LD Allocations (5401h) failed that way or gave a reserved Memory Granularity, or whose second Get LD Info did, directly attached or on a switch port (and a switch-port MLD whose tunnelled Identify did) | an MLD for good, with LDs of 0 MiB and no `MemoryDomain` (or with no LDs) | likewise `404`, then the MLD whole |
| The same for an SLD whose Identify Memory Device (4000h) failed that way | an SLD of capacity 0 for good | likewise |
| `GET` of the `PCIeDevice` (`CXLDevice.DynamicCapacity`), `MemoryRegion`s and `MemoryExtent`s of a DCD on hardware whose Get DCD Info (5600h) failed at discovery other than with Unsupported (Retry Required, Internal Error) | no Dynamic Capacity, for good | none until a `--rescan` reads Get DCD Info (with the backoff and cap of "Devices that are not ready"); then the DCD as at discovery, its DC event notification asked for |
| `PATCH` of a `Memory`; `POST` of its `ScanMedia`, `SetPassphrase`, `SetMasterPassphrase`, `DisablePassphrase`, `DisableMasterPassphrase`, `FreezeSecurityState` or `SecureEraseUnit`; a `"Volatile"` chunk `POST` on an SLD with partitionable capacity, and the `DELETE` of such a chunk: on hardware on any device but an SLD on the kernel's mailbox (`--ioctl`), and on any device of a mock | carried out: the command sent as an MCTP message (tunnelled for an LD of an MLD) whenever a client asked | `409` with nothing sent or changed, unless cxl-fmd is started with the new `--allow-mctp-restricted` (CXL r4.0 Table 8-308 note 4; see "Commands restricted on MCTP") |
| `GET` of such a device's `Memory` | `Actions` with `ScanMedia` and the six security actions | no `Actions`, unless `--allow-mctp-restricted` |
| `POST` of an action of a `Memory` that is not there | `200` in a mock, `400` on hardware | `404` |
| `GET` of a `CXLLogicalDevice` of an SLD or MLD | no security actions | `Actions` with `#CXLLogicalDevice.SetPassphrase`, `DisablePassphrase`, `Unlock`, `FreezeSecurityState` and `PassphraseSecureErase`, each whose command the LD's CEL lists, when it may be sent (see "Security actions"); a DCD's DC actions beside them |
| `POST` of those actions | `404` | carried out, `200`; `400` for a missing or wrong parameter, a `PassphraseType` other than `User` or `Master` (`Master` on `Unlock`), or a passphrase of more than 32 bytes; `501` if the CEL does not list the command; `409` without `--allow-mctp-restricted` but on an SLD on the kernel's mailbox |
| `POST` of a security action of a pool LD of a Multi-Headed device (`.../CXLLogicalDevices/{ld}/Actions/CXLLogicalDevice.Unlock` and the others) | `404` | `501`: cxl-fmd sends no Memory Device command to a pool LD, and its `CXLLogicalDevice` has none of these actions |
| `GET` of a `Memory`: its security actions | all six, on every device | as the `CXLLogicalDevice`'s: only those whose command the CEL lists. A device whose CEL could not be read, and a mock device whose `cel_commands` does not list them (the defaults), have none. The six are deprecated aliases |
| `POST` of a `Memory` security action whose command the CEL does not list | sent (`200`, or `400` if the device refused it) | `501`, nothing sent |
| `POST` of a `Memory` security action with a passphrase of more than 32 bytes | the first 32 bytes sent | `400`, nothing sent |
| `POST` of a `Memory` or `CXLLogicalDevice` security action the device answers with an error | `400` "Action failed" | Invalid Input, Incorrect Passphrase or Invalid Payload Length `400`; Invalid Security State `409`; Unsupported `501`; Retry Required or Busy `503`; any other `500`; the message names the return code |
| A mock topology's `cel_commands` | `get_security_state` to `passphrase_secure_erase` were not known | known (see [mock-topology.md](mock-topology.md)); an MLD's LDs have the MLD's `cel_commands`; `cxl_mld_0` of `mock/mld-device.json` lists all six |
| On hardware, a Dynamic Capacity action, a `MemoryRegion` `PATCH` or a `MemoryExtent` `DELETE` of a Multi-Headed device | the DCD Management command sent to the device's endpoint with no tunnel, whatever cxl-fmd knew of the route to its LD Pool CCI | sent on the route to the LD Pool CCI, the one Set LD Allocations goes on; `501`, with nothing sent, if no such route is known |
| On hardware, a Multi-Headed device whose head presents an MLD, found on that head's FM-owned LD first (on a switch port, or on an endpoint of its own) and on its LD Pool CCI | an MLD (`DeviceClass` and the IDs of an MLD, on the switch port when it was found there), its LD Pool CCI never asked | a Multi-Headed device: its heads and pool LDs, at the root, the head on the switch port when it can be told which it is; the MLD's `Chassis`, `PCIeDevice`, LDs and chunks are gone |
| On hardware, the same, found on its LD Pool CCI first | the Multi-Headed device, the other CCI dropped | the same, and a head placed on the switch port as above; that head's binding found by a vPPB is a Connection to its Endpoint, `Health` `Warning` |
| Any error response (`4xx`, `5xx`) | `{"error": {"code": "Base.1.0.GeneralError", "message": ...}}`, with no `@Message.ExtendedInfo` | `code` `Base.1.24.GeneralError`, the same `message`, and `@Message.ExtendedInfo` with a message of the DMTF Base registry 1.24.0 (`InvalidURI`, `PropertyMissing`, `MalformedJSON`, `ResourceInUse`, ...; see "Error Response Format") |
| A request with a query parameter that starts with `$` | `code` `Base.1.15.0.QueryParameterUnsupported`, and `MessageId` `Base.1.15.0.QueryParameterUnsupported` in `@Message.ExtendedInfo` | `code` `Base.1.24.GeneralError`, `MessageId` `Base.1.24.QueryParameterUnsupported`: a MessageId has one minor version, "<MessageRegistryPrefix>.<MajorVersion>.<MinorVersion>.<MessageKey>" (DSP0266 Section 9.5.11.2) |
| A Dynamic Capacity request the device accepted whose state could not be read back (`200`) | `code` `Base.1.0.Success` | `code` `Base.1.24.Success`, and `Base.1.24.Success` in `@Message.ExtendedInfo` |
| `Messages[].MessageId` of a `Task` | `Base.1.0.Success`, `Base.1.0.GeneralError` | `Base.1.24.Success`, `Base.1.24.GeneralError` |
| The task monitor of a bind or unbind the switch ended with Invalid Input (`bind_result` or `unbind_result` `invalid_input` in a mock) | `500`, `message` the task's ("Bind vPPB failed: cmd input was invalid") | `400`, the body a `POST` or `DELETE` the switch refused at once gets ("The switch refused the bind as Invalid Input"); the task's `Messages` keep the return code |
| The same, ended with Unsupported, or Busy or Retry Required | `500` | `501`, or `503`, as at once |
| The same, ended with another return code (Internal Error) | `500`, `message` the task's | `500`, `message` "Failed to create connection" or "Failed to delete connection", as at once |
| The task monitor of a task whose switch is gone | `500`, "The switch is gone" | `500`, "Outcome unknown: The switch is gone, and whether it bound (unbound) the vPPB before it went is not known" |
| A `POST`, `PATCH` or `DELETE` with `If-Match` or `If-None-Match` (a `PATCH` of a `MemoryRegion` with a stale `If-Match`) | the header ignored, the request carried out (Set DC Region Configuration sent) | `412`, nothing done; a `404` or `405` stays so (but for an action a resource that is there does not have, which is `412`); a `GET` is unchanged (now evaluated: see "Requests after the follow-up review") |
| `GET` of a `Chassis`, `PCIeDevice`, `CXLLogicalDevice`, `Memory`, `MemoryDomain` or `MemoryChunk` of a device whose Get Health Info has a Health Status bit set, or a Media Status other than 00h or 01h | no `Status.Conditions` | `Status.Conditions`, one per bit and per Media Status, with MessageIds `CxlHealth.1.0.<Key>` (see "Status from Get Health Info"); a switch's `Chassis` those of its devices |
| `GET` of the `Memory` of a device or LD whose Additional Status has Bit[4] or Bit[5] set | no `Status.Conditions`; the value was read and not used | `CorrectedVolatileErrorCount`, `CorrectedPersistentErrorCount` Conditions; `Health` unchanged |
| `GET /redfish/v1`, `/redfish/v1/odata`, `/redfish/v1/$metadata` | no `Registries` | `Registries`, `/redfish/v1/Registries`, with cxl-fmd's `CxlHealth` registry at `/redfish/v1/Registries/CxlHealth.1.0.0.json` |
| A mock topology's `health_info.additional_status` | ignored, though mock-topology.md listed it | read, for an SLD and for an LD in its own `health_info` |
| `GET` of any resource with `Oem.Cxl` (a host's `MemoryDomain`, a `Connection`, a DCD's `PCIeDevice`) | `Oem.Cxl` with no `@odata.type`, and no schema for it | `@odata.type` `#Cxl.v1_0_0.MemoryDomain`, `#Cxl.v1_0_0.Connection` or `#Cxl.v1_0_0.PCIeDevice`, the types of cxl-fmd's Oem schema (see "Oem schema") |
| `GET /redfish/v1/$metadata`; `GET /redfish/v1/Schemas/Cxl_v1.xml` | no reference to an Oem schema; `404` | a reference to `/redfish/v1/Schemas/Cxl_v1.xml`, which is served |
| `GET` of a DCD's `PCIeDevice`, `MemoryRegion` or `MemoryExtent` | sizes and offsets only in whole MiB, rounded down: a 64 KiB block size `BlockSizeMiB` 0 and not in `MemoryBlockSizesSupported`, two 64 KiB extents both `ExtentOffsetMiB` 1024, `ExtentSizeMiB` 0 | the same, and each in bytes in `Oem.Cxl` (`TotalDynamicCapacityBytes`, `BlockSizeBytes`, `RegionBaseOffsetBytes`, `RegionSizeBytes`, `ExtentOffsetBytes`, `ExtentSizeBytes`; see DCD-FM-API.md, Comment 3) |
| `GET` of a DCD's `CXLLogicalDevice` | `#CXLLogicalDevice.DynamicCapacityAdd` with no `Policy@Redfish.AllowableValues`, so nothing said that a `Prescriptive` add, which `AddCapacityPoliciesSupported` may list, is always `400` | `Policy@Redfish.AllowableValues`: `Free` and `Contiguous` when the device supports them, and `EnableSharedAccess`; never `Prescriptive`, which is still `400`. `AddCapacityPoliciesSupported` still lists what the device supports (review DCD-A5) |
| `DynamicCapacityAdd`, `DynamicCapacityRelease`, a `MemoryExtent` `DELETE` the device accepted | `200` (`204` for the `DELETE`) once the device had initiated it, with nothing to say whether the host took it | `202 Accepted`, a `Task` and its monitor in `Location`. The task records the request (`Payload`, `Oem/Cxl/DynamicCapacity`) and the host's extents before it, and is `Completed` once the host's 5603h shows the capacity accepted (`TaskStatus` `Warning` for less than asked) or released, `Exception` once the host is seen to accept none of an add or the device is gone, and `Running` otherwise. The monitor then answers `200` with a Success message (`204` for the `DELETE`), `409` for an add the host refused, `500` "Outcome unknown" for a device that is gone (review F06.6c, F13.C4, DCD-A1a, DCD-A1c) |
| A Dynamic Capacity add, release or `MemoryExtent` `DELETE` for a host and Tag a `Task` follows, or an add of a Tag whose `PendingLDs` has the host | sent | `409` `ResourceInUse`, nothing sent |
| On hardware, a Dynamic Capacity add, release or `MemoryExtent` `DELETE` whose host's last read failed or is owed | sent, on what was last read | the host read first; `503`, nothing sent, if it cannot be; `404`, nothing sent, for a Prescriptive release or `DELETE` of an extent that read no longer lists |
| `GET /redfish/v1/TaskService/Tasks` | binds and unbinds only | with the Dynamic Capacity tasks; one that is `Running` on hardware has its host read on every `--event-poll` tick |
| Any request | no `Cache-Control` header | `Cache-Control: no-store` on every response (see "Headers") |
| `GET` answered `200` | no `Allow` header | `Allow`, the methods the resource takes, as its `405` lists them (see "Headers") |
| `GET` of a resource answered `200` | no `Link` header | `Link: <http://redfish.dmtf.org/schemas/v1/{type}.json>; rel=describedby`, the JSON Schema of its `@odata.type` (see "Headers") |
| A request with an `OData-Version` other than `4.0` (`4.1`) | served as if it had none | `412`, `HeaderInvalid`, nothing done (see "Headers") |
| `POST` to the `Members` of a `MemoryChunks` collection of a Chassis or of the Connections | `404` | as a `POST` to the collection (see "HTTP Method Mapping") |

Mock topologies, discovery and start-up:

- The lock file (review F13.C6b). A cxl-fmd that drives devices takes an
  exclusive `flock(2)` on `--lock-file PATH`, by default `cxl-fmd.lock`
  in `$RUNTIME_DIRECTORY` (its first directory) or else in
  `/run/cxl-fmd`, before discovery, and holds it until it exits; a second
  one with the same lock file exits with status 1 ("another cxl-fmd (PID
  N) holds the lock file PATH"). Started as a user that cannot make
  `/run/cxl-fmd`, with no `$RUNTIME_DIRECTORY`, cxl-fmd now exits with
  status 1 ("cannot create /run/cxl-fmd for the lock file"), where it
  started before: give it `--lock-file`. With `--mock` no lock is taken
  unless `--lock-file` is given. It fences one host only (Known Gaps,
  item 15).
- A DCD's `host_response` (`after_ticks`, `add`, `release`) makes the
  mock's hosts answer an add or a release late, in part, not at all, or
  never, so that a Dynamic Capacity `Task` can be seen `Running`,
  `Completed` with `TaskStatus` `Warning`, and in `Exception`; without it
  they answer at once, as before. `part` of an add on a device with a
  Sharable region, and a value that is none of these, are refused by
  `--check` (see mock-topology.md).

- Two components with one ID, and two LDs of an MLD with one LD-ID, are
  refused while the file is loaded ("two components with ID ...", "two
  LDs with LD-ID ..."), as they were by the validation after it. On
  hardware, a component discovered with an ID another one has is not
  added, and an error is logged.
- Devices that are not ready. What kind of device is on an endpoint, and
  what LDs it has of what size, is decided only on what it says: a
  command it answers, or one it does not support (Unsupported, "The
  command is not supported", or Unsupported Mailbox or CCI, CXL r4.0
  Table 8-208). A device that fails one of these commands otherwise
  (Retry Required is "a temporary error"), or that the command does not
  reach or whose response does not come back (a timeout, a route that is
  down), is not added, and is discovered again: on
  the next `--rescan` (for a device on a switch port, the next read of
  the switch's ports), then with 1, 3, 7, 15, 15, ... of them let pass
  between tries, and after 8 failed tries not again until cxl-fmd is
  restarted (for a switch port, until it reports another kind of device,
  or none); each step is logged. With `--rescan 0` a directly attached
  device that is not ready at start-up is not asked again. The
  specification says only "An optional single retry may resolve the
  issue": the backoff, the cap, taking every other code as one of the
  moment, and taking as absence only a transport that will never carry
  the command (a kernel mailbox that answers -EPERM, -ENOTTY, -EOPNOTSUPP
  or -ENOSYS) are cxl-fmd's choices. A response libcxlmi cannot read
  (-EPROTO: cut short, or not a response to the command) is one of the moment as
  well. One that lists more entries than were asked for (-EOVERFLOW) is the
  device's own answer, and asked again is answered the same: it does not
  keep the device from being added: an MLD whose Get LD Allocations (5401h)
  does is added with its LDs of unknown size, and a Multi-Headed device
  whose Get Multi-Headed Info (5500h) lists more of the LD Map than was
  asked for is still one, with its heads and pool LDs (libcxlmi keeps
  Number of Heads and Number of LDs), the LD Map not known: no pool LD is
  placed on a head, and what each head presents is not known. A warning
  names the device and the command. The commands that decide this are Get Multi-Headed Info
  (5500h), Get LD Info (5400h), Get LD Allocations (5401h), Identify
  Memory Device (4000h) of an SLD, and the tunnelled Identify of an MLD
  on a switch port; the others (Get Head Info, QoS, Get Partition Info,
  Get Health Info, the CEL, per-LD commands) do not keep a device from
  being added. A memory device opened through the kernel is not sent
  Identify, nor Get Response Message Limit: what they would say is read
  from sysfs when it is opened, which is not asked again, and what is
  not there (a payload_max, PCI IDs) is taken as nothing (2^8 bytes, 0),
  not as a device that is not ready. A node there whose PCI function is
  of class 0C0B00h (a switch's mailbox CCI) is sent Identify, as is one
  not named `memN` when there is no sysfs; any other that is not a Type
  3 memory device (no serial file, and not of class 050210h) is not
  discovered. Get DCD Info (5600h) is read the same way, but the device
  is added without it: whether it is a DCD is asked again on the same
  terms, on the `--rescan` timer only (with `--rescan 0`, not at all).
  An endpoint whose probe failed when libcxlmi opened it (its Identify
  was answered Retry Required or Internal Error, or not at all) has
  FM-API off, and libcxlmi fails each FM-API command on it with
  EOPNOTSUPP, which would make an MLD or a Multi-Headed device an SLD
  and leave a switch with no ports. Such an endpoint is probed again
  (`cxlmi_endpoint_probe()`, which sends Identify) before anything else
  is sent to it, and is not discovered until a probe has answered: a
  probe that fails is tried again on the same terms, and counts as one
  of the endpoint's failed tries, with those of its discovery after it.
  cxl-fmd leaves libcxlmi's probing on (it does not call
  `cxlmi_set_probe_enabled()`), so only an MCTP endpoint is opened with
  FM-API off: one whose probe failed, or found a component without it.
  Only a probe that answers, and leaves FM-API off (a GFD, a reserved
  Component Type), has the endpoint discovered without it.


### Requests after the follow-up review

Changes from the fixes of the follow-up design review (branch
`followup-fixes`):

| Request | Was | Now |
|---------|-----|-----|
| `DELETE` or `#Cxl.ForceUnbind` of a Connection whose vPPB, read again just before Unbind vPPB, holds another port or LD (replaced since the request's own read) | Unbind vPPB sent: the replacement unbound, `204` or `202` | `404`, nothing sent |
| `DELETE` or `#Cxl.ForceUnbind` of a Connection whose VCS could not be read, at the request's read or the one just before Unbind vPPB | the ID looked up in the VCS as last read, and Unbind vPPB sent | `503`, nothing sent |
| `DELETE` of a Connection whose vPPB reads 01h just before Unbind vPPB, with no unbind of that Connection by cxl-fmd under way | Unbind vPPB sent | `503`, nothing sent |
| Connection `POST` whose host's VCS could not be read (at the request's read, or the one just before Bind vPPB) | answered from the VCS as last read: `200` with a Connection the switch may no longer have, or Bind vPPB sent for a vPPB chosen from it | `503`, nothing sent |
| Connection `POST` whose host's VCS has more than 32 vPPBs, or is past the 8 VCSs read | Bind vPPB sent, a binding past vPPB 31 not seen | `409`, nothing sent |
| Connection `POST` the switch answers Success, and the read of the VCS after it fails or does not show the vPPB bound | `500` "Failed to create connection" (the binding recorded as cxl-fmd's all the same); a retry sent Bind vPPB again | `202` with a `Task`, `Interrupted` until a read settles it; the Connection `Starting`; a retry is `503` with nothing sent while the VCS cannot be read, and is answered from the read that settles the task once it can |
| `DELETE` or `#Cxl.ForceUnbind` the switch answers Success, and the read after it fails or does not show the vPPB unbound | `204`, and the Connection still served | `202` with a `Task`, `Interrupted` until a read settles it; the Connection `Updating` |
| Connection `POST`, `DELETE` or `#Cxl.ForceUnbind` whose Bind vPPB or Unbind vPPB response cannot be read (libcxlmi's result below 0) | `500` "Failed to create connection" or "Failed to delete connection", with the Resolution "... the device failed the command."; nothing kept, so a retry sent the command again | `202` with a `Task`, `Interrupted`, its message "Outcome unknown: ..."; the Connection `Starting` or `Updating`; a `DELETE` is `503` with nothing sent while the vPPB reads 01h or its VCS cannot be read; the first read that sees the vPPB settled ends the task |
| A bind or unbind `500` for a failure of cxl-fmd's own (no memory) | Resolution "... the device failed the command." | "Read the resource to see its state before the request is resubmitted: the service could not carry the request out." The Resolution that says the device failed is kept for a return code of the switch's |
| `GET` of the `PCIeDevice` of a Multi-Headed device with more LDs mapped to a head than the first 64 entries of its LD Map showed (pool LDs past 63) | `DeviceClass` from the first 64 entries: `MH_SLD` for a head with 2 or more LDs only one of which was among them | read from the whole map (paged): `MH_MLD` |
| `GET` of the `PCIeDevice` of a Multi-Headed device whose LD Map could not be read whole, whose heads' Port Numbers could not be read, or with a head mapped to no LD | `DeviceClass` `MH_SLD` (a head of unknown count taken to present an SLD) | `MH_MLD` if a head is known to present an MLD; otherwise left out |
| Endpoints of a switch port with a head whose presentation is not known (see "MHD Memory Model") | the pool LDs the partial map gave the head | none |
| Connection `POST` to a pool LD of a head whose presentation is not known | `400` (on no switch port) or a bind of the head's port whole | `409`, nothing sent |
| Chunk `DELETE`, or chunk `POST` that would send Set LD Allocations or Set Partition Info, of a device on a switch | no command to the switch: checked against the Connections as last read | the VCSs of each switch that can expose the chunk read first (one or more 5200h); `409` when a vPPB read binds the device's port (or its port and the chunk's LD), is Busy, or is bound to a PBR ID, whether or not its VCS has a host; nothing sent |
| The same, with a VCS of such a switch that cannot be read | Set LD Allocations or Set Partition Info sent | `503`, nothing sent |
| The `409` of a chunk `POST` or `DELETE` refused for a binding | "A Connection binds the logical device" / "A Connection exposes the memory chunk: delete the Connection first" | "A binding exposes the logical device" / "A binding exposes the memory chunk", naming a Connection or a vPPB read bound or Busy, which may have no Connection |
| The same, on a switch of more than 8 active VCSs or a VCS of more than 32 vPPBs | Set LD Allocations or Set Partition Info sent, a binding past them not seen | `409`, nothing sent |
| The same, for a pool LD of a Multi-Headed device a head of which has a presentation not known, or that is reached through a switch port with no head placed and a vPPB binds that port | sent (a binding to an unplaced head was an `Absent` Connection, holding nothing) | `409`, nothing sent |
| Discovery of a Multi-Headed device whose LD Map was not read whole, and that is found again through a head's FM-owned LD on a switch port | the only head counted as presenting an MLD placed on that port (possibly the wrong head), its bindings taken for that head's | no head placed: the bindings there are `Absent` or `Unresolved` |
| `--check` of such a device on hardware | `head N has 0 LDs mapped` and presentation errors for the heads cxl-fmd could not count | not reported; a head mapped to no LD on a map read whole still is |
| `DELETE` of a `MemoryExtent` with a tag in a Sharable region, on hardware, whose host is read again for the task's baseline and now has more of the tag | 5605h of the `Length` (or, Prescriptive, the extents) of the tag as last read before: less than the whole tag; the task `Completed` once that much was gone, with the rest of the tag still held | 5605h of the whole tag as that read shows it; the task runs until all of it is gone |
| The same, when that read no longer lists the extent the URI names, or lists it with another Tag, length or region | 5605h of the old Tag sent (another extent of the tag released, or Invalid Input) | `404`, nothing sent |
| `DynamicCapacityRelease`, `TagBased`, with a `Length` larger than what the host had of the Tag when the task began | the task `Running` for good once all of the host's capacity of the Tag was gone | `Completed` once what the host had of the Tag is gone |
| On hardware, `DynamicCapacityAdd` of a non-zero Tag when the tag list (5608h) cannot be read, at the last read and at the one for the task's baseline | 5604h sent, as if the host had no add of the Tag outstanding | `503`, nothing sent |
| The task of an add of a non-zero Tag, on a tick whose 5608h fails | `Completed` (`OK`, or `Warning` if less than asked) on capacity of the Tag in the host's 5603h, whether or not the host still had an add of it pending | `Running` (monitor `202`), "The tag list could not be read", until a read of the list completes |
| Chunk `DELETE` of a staged `"Volatile"` SLD chunk, with another chunk staged after it | the later chunk kept waiting for the Next Volatile Capacity it was staged with, more than the device would have: removed at the reset that made the revised plan active | the later chunk waits for that less the deleted chunk; active at that reset |
| Chunk `DELETE` of an active `"Volatile"` SLD chunk (Set Partition Info staged, active until the reset) | `204`, the chunk removed at once, its range free | `204`; the chunk kept until a read shows no change pending, `StandbyOffline`, in no Connection, with `Oem.Cxl.PendingPartition` (`Removal` `true`); every staged chunk waits for that much less; a `DELETE` of it again `204` with nothing sent |
| `Oem.Cxl.PendingPartition` of a staged chunk | `NextVolatileCapacityBytes`, `ActivationResets` | also `Removal` (`false`, or `true` for a removing chunk) |
| Connection `POST` naming a staged chunk, `409` | "The memory chunk is staged: its partition is active from the device's next reset" | "The memory chunk is staged: the partition change it waits for, its addition or its removal, takes effect at the device's next reset" (also for a removing chunk) |
| Chunk `POST` of a `"Volatile"` SLD chunk whose Set Partition Info answer is lost, or Internal Error | `500` "Failed to create memory chunk", the chunk removed though the device may have staged it | Get Partition Info read back: `201` with the chunk staged if it shows the total asked for, `500` with the chunk removed if not; if that read fails too, `500` "Outcome unknown", the chunk kept staged |
| Chunk `DELETE` of a `"Volatile"` SLD chunk with that outcome | `500` "Failed to delete memory chunk", the chunk kept as it was (and forgotten by the device if it had staged the decrease) | read back: `204` if it shows the total asked for, `500` with the chunk as it was if not; if that read fails too, `500` "Outcome unknown", the chunk kept as it was until a read shows whether the device has the decrease |
| Chunk `POST` or `DELETE` that would send Set Partition Info to an SLD whose partition is not known after such an outcome | Set Partition Info sent from the partition as cached | Get Partition Info read first; `500` with nothing else sent while it cannot be read |
| `PATCH` of an SLD's `Memory` whose Set Partition Info answer is lost | `500` "CCI command failed" | read back: `200`, or `500` "CCI command failed" if it shows another partition; if that read fails too, `500` "Outcome unknown", and the SLD read again on the next `--rescan` |
| `--rescan` of an MLD or Multi-Headed device whose Get LD Allocations fails after its first page | the LDs read take what the device says, those not read keep what they had, and the next chunk `POST` or `DELETE` trusts them | the LDs not read are fenced: the next chunk `POST` or `DELETE` of the device reads each of them first (one more 5401h each), and is `500` with nothing else sent while one cannot be read |
| `--rescan` (or an SLD event log record) of a directly attached SLD with no staged chunk whose partition has a change pending (after a chunk `DELETE` or a `PATCH` of `Memory`) | Get Partition Info not read: after the reset, `Memory` served `VolatileSizeLimitMiB` and `CXL.Staged*SizeMiB` as before it, for good | Get Partition Info read again until no change is pending: `Memory` serves what the device has |

| Task `Id`, and the URIs of a `Task` and its monitor | `1`, `2`, ..., from 1 again at each start: after a restart `TaskMonitors/1` named another operation's task | `{boot}-{n}`, e.g. `3f09a1c2-1`, {boot} drawn at random at each start: an Id of an earlier run is `404` |
| `Id` of a chunk made with `POST` | `{domain}_chunk{N}`, from 0 again at each start: after a restart a URI a client kept could name another allocation | `{domain}_chunk{boot}-{N}`, e.g. `cxl_mld_0_domain0_chunk3f09a1c2-0`: a URI of an earlier run is `404`. Chunks read back from a device keep their IDs (`{device}_ld{N}_chunk`, `{device}_chunk0`) |
| `DynamicCapacityAdd`, `DynamicCapacityRelease` or a `MemoryExtent` `DELETE`, on hardware, whose 5604h or 5605h response cannot be read | `500` "Outcome unknown", no task; a retry of the same request was admitted and sent the command again | `202` with a `Task`, `Running`, its message "Outcome unknown: ..."; a request of the same host and Tag (for a release, any release of the host) `409` with nothing sent while it runs; it ends on what the host shows, or in `Exception` "Outcome unknown: nothing observed" (monitor `500`) after 3 complete reads of the host that show nothing of it |
| `DELETE` of a task monitor | `405` | `204` for the task of a DC request whose response could not be read, while it runs: the task is deleted (nothing is sent) and its host and Tag freed; its monitor `GET` has `Allow: GET, DELETE`. `405` for any other |
| On hardware, a zero-length Add Capacity Response record that was read, and could not be cleared, before an add was sent | taken as the add's answer when read again: the add `Exception`, "The host accepted none of the capacity added" | passed over for that add |
| A zero-length Add Capacity Response record of no Tag while a task follows a command of the host whose response could not be read, or more than one add | the only add ended in `Exception` | the adds it may answer stay `Running`, the message saying an ambiguous Add Capacity Response was read |
| `DynamicCapacityAdd` of no Tag (all zeros) while another add is followed on the host | sent | `409`, nothing sent |
| On hardware with more than 64 Dynamic Capacity devices: the `--event-poll` tick's read of DC hosts that are stale, owed a read or followed by a task, and the drain of the DC event logs | at most 64 devices a tick, the same ones each time: the others' hosts served as last read for good, their event logs not drained, and a task on one of their hosts not read on the tick | every device, each tick (more commands a tick on a large fabric) |
| Starting cxl-fmd on hardware | no state kept | the operation journal in `$STATE_DIRECTORY` or `/var/lib/cxl-fmd` (`--state-dir DIR` names another; with `--mock`, none unless given; none with `--check`), made if it is not there; start-up fails (exit 1) if it cannot be made or locked, if another cxl-fmd uses it, or if its journal is of another version or has a line before its last that cannot be read (see "Operations under way across a restart") |
| A Connection `POST`, `DELETE` or `#Cxl.ForceUnbind`, a chunk `POST` or `DELETE` that changes an LD's allocation or an SLD's partition, a `PATCH` of `Memory`, `DynamicCapacityAdd`, `DynamicCapacityRelease` or a `MemoryExtent` `DELETE`, when the journal's record of its command cannot be written and synced | the command sent | `503`, nothing sent; and so every such request until cxl-fmd is restarted |
| The URI of a `Task` (and its monitor) of a bind, unbind or DC request under way when cxl-fmd stopped, after the restart | `404`: the task, its hold on the vPPB or on the host and Tag, and its baseline lost; a retry sent the command again | with the journal, the same `Task` under its Id, `TaskState` `Interrupted` and `Oem.Cxl.OperatorDecision` `Required` until a read of the switch or host shows how it went (monitor `202`), its Connection `Starting` or `Updating` and its hold kept; a `DELETE` of its monitor ends it (`204`) (review F06.6a, declined then, reversed by the maintainer's decision 13 of the follow-up review) |
| Chunk `POST` or `DELETE` (or `PATCH` of `Memory`) whose Set Partition Info or Set LD Allocations was under way when cxl-fmd stopped | the device read at discovery, the chunk `POST`ed lost though the device has it staged | with the journal, the SLD's partition or the LD's allocation read again at the start, nothing changed until it is; a staged chunk made again under its Id |
| `Task` Ids | numbered as tasks were listed | numbered as tasks are made, before the command is sent: a request refused before or by the device leaves its number unused |
| A `POST`, `PATCH` or `DELETE` of a resource or collection that is there with `If-Match: *`, or with an `If-None-Match` list of entity tags (`If-None-Match: "x"`) | `412`, nothing done | carried out, as without the header (RFC 9110 Sections 13.1.1 and 13.1.2; see "Conditional Requests") |
| The same with `If-None-Match: *`, an `If-Match` list of entity tags, or `If-Match: *` on an action | `412` | `412`, the message naming the condition that is false; with `If-None-Match: *`, an action carried out |
| `If-Match` or `If-None-Match` sent on several field lines | the first line only looked at (`412` whatever it was) | the lines taken as one comma-separated value: `*` and `"x"` is `412` |

---

## References

- [DMTF DSP0288 - CXL to Redfish Mapping Specification](https://www.dmtf.org/dsp/DSP0288)
- [DMTF DSP0266 - Redfish Specification](https://www.dmtf.org/dsp/DSP0266)
- [DMTF DSP8010 - Redfish Schema Bundle](https://www.dmtf.org/dsp/DSP8010)
- [CXL Specification](https://www.computeexpresslink.org/download-the-specification/)

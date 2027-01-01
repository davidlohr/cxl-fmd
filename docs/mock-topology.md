# CXL Mock Topology Language

This document describes the JSON-based topology language used by cxl-fmd's mock mode to define simulated CXL fabrics for testing and development.

> A topology file is read strictly and checked against the CXL specification
> before it is served; one that is not a valid fabric is refused. See
> [mock/README.md](../mock/README.md) for the topologies that ship and the
> rules, and `cxl-fmd --mock FILE --check` to check a file.

## Overview

The mock topology language allows you to declaratively define CXL device configurations that mirror real hardware behavior. When cxl-fmd runs with `--mock <file.json>`, it bypasses hardware discovery and instead creates a virtual topology from the JSON specification.

Each mock device is configured with the same data fields that would be returned by CXL CCI (Component Command Interface) commands, ensuring that Redfish API responses accurately reflect real-world scenarios.

## Usage

```bash
cxl-fmd --mock topology.json [-p PORT] [-v]
```

## Available Mock Topologies

The project includes pre-built mock topologies for testing:

### Standard Topologies (`mock/`)

| File | Description |
|------|-------------|
| `single-sld.json` | Single 16GB direct-attached SLD |
| `multi-device.json` | Multiple direct-attached devices |
| `mld-device.json` | Multi-Logical Device configurations |
| `mhd-device.json` | Multi-Headed Device configurations |
| `switch-attached.json` | Switch-attached topology with VCS |
| `multi-host-vcs.json` | Multi-host fabric with VCS partitioning |
| `degraded-device.json` | Devices with various health states |
| `dcd-device.json` | Dynamic Capacity Devices (SLD DCD and two-host MLD DCD with a shared region) |
| `pbr-unmanaged.json` | A PBR switch with no primary Fabric Manager |
| `pbr-foreign.json` | A PBR switch of this Fabric Manager's, and behind it one of another's |
| `pbr-fabric.json` | Three PBR switches of this Fabric Manager's in a line, with the PIDs of their ports, the links between them and a Downstream ES VCS bound to the host |

### Unit Test Topologies (`mock/unit/`)

Minimal topologies covering 7 of the 8 CXL device type combinations (there is no MH-MLD on a switch):

| File | Description |
|------|-------------|
| `unit-direct-sld.json` | Direct-attached SLD |
| `unit-direct-mld.json` | Direct-attached MLD (2 LDs) |
| `unit-direct-mhsld.json` | Direct-attached MH-SLD (2 heads) |
| `unit-direct-mhmld.json` | Direct-attached MH-MLD (2 heads, 2 LDs each) |
| `unit-switch-sld.json` | Switch-attached SLD |
| `unit-switch-mld.json` | Switch-attached MLD |
| `unit-switch-mhsld.json` | MH-SLD with each head on a port of a switch (2 VCS) |

## File Structure

A topology file is a JSON object with the following top-level structure:

```json
{
    "version": 1,
    "id": "topology_identifier",
    "description": "Human-readable description",
    "fm": { ... },
    "hosts": [ ... ],
    "devices": [ ... ],
    "switches": [ ... ]
}
```

### Top-Level Fields

| Field | Type | Required | Description |
|-------|------|----------|-------------|
| `version` | integer | No | Schema version (default: 1) |
| `id` | string | No | Unique identifier for this topology |
| `description` | string | No | Human-readable description |
| `fm` | object | No | The Fabric Manager a PBR fabric is described to: see *PBR Switches* |
| `hosts` | array | No | Array of host objects (for MHD topologies) |
| `devices` | array | Yes | Array of CXL device objects (SLD, MLD, or MHD) |
| `switches` | array | No | Array of CXL switch objects |
| `pbr_faults` | array | No | Return codes PBR switches answer Configure PID Binding with: see *Configure PID Binding* |
| `faults` | array | No | What a component does with a command in place of carrying it out: see *Faults* |

## Device Configuration

Each device in the `devices` array represents a CXL endpoint (typically a Type 3 memory device).

### Basic Identification

```json
{
    "id": "cxl_mem0",
    "vendor_id": "0x8086",
    "device_id": "0x0d93",
    "serial_number": "0x0123456789abcdef",
    "component_type": 3,
    "ld_count": 1
}
```

| Field | Type | Required | Description |
|-------|------|----------|-------------|
| `id` | string | **Yes** | Unique device identifier (used in Redfish URIs) |
| `vendor_id` | string/int | No | PCI Vendor ID (hex string or integer) |
| `device_id` | string/int | No | PCI Device ID (hex string or integer) |
| `serial_number` | string/int | No | 64-bit device serial number |
| `component_type` | integer | No | CXL component type (default: 3 for Type 3) |
| `ld_count` | integer | No | Number of logical devices (1 for SLD, >1 for MLD) |
| `max_ld_count` | integer | No | Maximum supported LDs (MLD only, default: ld_count) |
| `memory_granularity` | integer | No | Memory allocation granularity (256MB units, default: 1) |
| `qos_telemetry_capability` | integer | No | QoS telemetry capability bitmask |

#### Component Types

| Value | Type | Description |
|-------|------|-------------|
| 0 | Switch | CXL Switch |
| 3 | Type 3 | CXL Type 3 Memory Device |

### Memory Device Identification (CCI 0x4000)

The `identify_memory_device` object contains fields returned by the CXL Identify Memory Device command.

```json
{
    "identify_memory_device": {
        "fw_revision": "1.2.3",
        "total_capacity_mb": 16384,
        "volatile_capacity_mb": 0,
        "persistent_capacity_mb": 16384,
        "partition_align_mb": 256,
        "lsa_size": 65536,
        "poison_list_max": 256,
        "inject_poison_limit": 0,
        "dc_region_count": 0
    }
}
```

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `fw_revision` | string | "0.0.0" | Firmware revision string (max 16 chars) |
| `total_capacity_mb` | integer | 0 | Total device capacity in MiB. For an MLD it is also the Memory Size of Get LD Info (5400h), which the MemoryDomain is; LD allocations are part of it. Without it, or at 0, the domain is the sum of the LD allocations |
| `volatile_capacity_mb` | integer | 0 | Volatile memory capacity in MiB |
| `persistent_capacity_mb` | integer | 0 | Persistent memory capacity in MiB |
| `partition_align_mb` | integer | 256 | Partition alignment in MiB |
| `lsa_size` | integer | 0 | Label Storage Area size in bytes |
| `poison_list_max` | integer | 256 | Maximum poison list entries |
| `inject_poison_limit` | integer | 0 | Poison injection limit |
| `dc_region_count` | integer | 0 | Dynamic Capacity region count |

### Partition Information (CCI 0x4100)

The `partition_info` object contains current partition configuration.

```json
{
    "partition_info": {
        "active_volatile_mb": 8192,
        "active_persistent_mb": 8192,
        "next_volatile_mb": 8192,
        "next_persistent_mb": 8192
    }
}
```

| Field | Type | Description |
|-------|------|-------------|
| `active_volatile_mb` | integer | Currently active volatile capacity (MiB) |
| `active_persistent_mb` | integer | Currently active persistent capacity (MiB) |
| `next_volatile_mb` | integer | Volatile capacity after next reset (MiB) |
| `next_persistent_mb` | integer | Persistent capacity after next reset (MiB) |

If omitted, partition info defaults to the values from `identify_memory_device`.

### Health Information (CCI 0x4200)

The `health_info` object defines device health state, which is mapped to Redfish Status.

```json
{
    "health_info": {
        "health_status": 0,
        "media_status": 0,
        "additional_status": 0,
        "life_used": 5,
        "temperature": 42,
        "dirty_shutdown_count": 0,
        "correctable_volatile_errors": 0,
        "correctable_persistent_errors": 0
    }
}
```

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `health_status` | integer | 0 | Health status bitmask (see below) |
| `media_status` | integer | 0 | Media status code (see below) |
| `additional_status` | integer | 0 | Additional Status (Table 8-315): Bit[4], Corrected Volatile Error Count, and Bit[5], Corrected Persistent Error Count, give the `Memory` a `Status.Conditions` entry each (see Redfish-API.md, "Status from Get Health Info"). Read for an SLD, and for an LD in its own `health_info` (not from its device's) |
| `life_used` | integer | 0 | Percentage of life used (0-100) |
| `temperature` | integer | 25 | Device Temperature in degrees Celsius, a 2's complement value (Table 8-315): -32768 to 32767, negative below 0 C, 32767 (7FFFh) for not implemented; any other value is refused. Kept, and not served by the Redfish API |
| `dirty_shutdown_count` | integer | 0 | Count of dirty shutdowns |
| `correctable_volatile_errors` | integer | 0 | Correctable volatile memory errors |
| `correctable_persistent_errors` | integer | 0 | Correctable persistent memory errors |

#### Health Status Bitmask

The `health_status` field is a bitmask:

| Bit | Value | Meaning | Redfish Health |
|-----|-------|---------|----------------|
| 0 | 1 | Maintenance Needed | Warning |
| 1 | 2 | Performance Degraded | Warning |
| 2 | 4 | Hardware Replacement Needed | Critical |

Multiple bits can be set. The most severe condition determines the Redfish Health value.

**Examples:**
- `health_status: 0` → Health: OK
- `health_status: 1` → Health: Warning (Maintenance Needed)
- `health_status: 3` → Health: Warning (Maintenance + Performance)
- `health_status: 4` → Health: Critical (HW Replacement)
- `health_status: 7` → Health: Critical (All flags set)

#### Media Status Codes

The `media_status` field indicates media condition:

| Value | Meaning | Redfish State |
|-------|---------|---------------|
| 0 | Normal | Enabled |
| 1 | Not Ready | Starting |
| 2 | Write Persistency Lost | Degraded |
| 3 | All Data Lost | UnavailableOffline |
| 4 | Write Persistency Loss in the Event of Power Loss | Degraded |
| 5 | Write Persistency Loss in Event of Shutdown | Degraded |
| 6 | Write Persistency Loss Imminent | Degraded |
| 7 | All Data Loss in the Event of Power Loss | Degraded |
| 8 | All Data Loss in the Event of Shutdown | Degraded |
| 9 | All Data Loss Imminent | Degraded |
| 10 and up | Reserved | Degraded (cxl-fmd's choice) |

### QoS Control (FM-API 0x5403)

For MLDs, the `qos_control` object defines QoS telemetry and congestion control settings. These map to the Redfish `Port.CXL.Congestion` properties.

```json
{
    "qos_control": {
        "enabled": true,
        "temp_throughput_reduction_enabled": false,
        "egress_moderate_pct": 50,
        "egress_severe_pct": 75,
        "backpressure_sample_interval": 0,
        "reqcmp_basis": 0,
        "completion_collection_interval": 0
    }
}
```

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `enabled` | boolean | false | Egress port congestion telemetry enabled |
| `temp_throughput_reduction_enabled` | boolean | false | Temporary throughput reduction enabled |
| `egress_moderate_pct` | integer | 10 | Moderate congestion threshold (%) |
| `egress_severe_pct` | integer | 25 | Severe congestion threshold (%) |
| `backpressure_sample_interval` | integer | 0 | Backpressure sample interval |
| `reqcmp_basis` | integer | 0 | ReqCmpBasis value |
| `completion_collection_interval` | integer | 0 | Completion collection interval |

### QoS Status (FM-API 0x5405)

For MLDs, the `qos_status` object provides runtime QoS metrics. The backpressure average percentage maps to the Redfish `PortMetrics.CXL.BackpressureAveragePercentage` property.

```json
{
    "qos_status": {
        "backpressure_avg_pct": 25
    }
}
```

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `backpressure_avg_pct` | integer | - | Average backpressure percentage (0-100) |

If `qos_status` is present, the `BackpressureAveragePercentage` will be included in the `PortMetrics` resource for the switch port connected to the MLD.

### Command Effects Log (CEL)

The `cel_commands` array specifies which CCI (Component Command Interface) commands the device supports. This is derived from the Command Effects Log in real hardware.

```json
{
    "cel_commands": [
        "identify",
        "get_supported_logs",
        "get_log",
        "memdev_identify",
        "get_partition_info",
        "get_health_info",
        "get_alert_config",
        "get_poison_list"
    ]
}
```

If `cel_commands` is not specified, defaults are applied based on device type:

**Type 3 Memory Device defaults:**
- `identify` (0x0001)
- `get_supported_logs` (0x0400)
- `get_log` (0x0401)
- `memdev_identify` (0x4000)
- `get_partition_info` (0x4100)
- `get_health_info` (0x4200)

#### Available Commands

| Command Name | Opcode | Description |
|--------------|--------|-------------|
| `identify` | 0x0001 | Identify device |
| `bg_op_status` | 0x0002 | Background Operation Status |
| `get_supported_logs` | 0x0400 | Get Supported Logs |
| `get_log` | 0x0401 | Get Log |
| `memdev_identify` | 0x4000 | Identify Memory Device |
| `memdev_capacity` | 0x4001 | Get Memory Device Capacity |
| `get_partition_info` | 0x4100 | Get Partition Info |
| `set_partition_info` | 0x4101 | Set Partition Info |
| `get_health_info` | 0x4200 | Get Health Info |
| `get_alert_config` | 0x4201 | Get Alert Configuration |
| `set_alert_config` | 0x4202 | Set Alert Configuration |
| `get_shutdown_state` | 0x4203 | Get Shutdown State |
| `set_shutdown_state` | 0x4204 | Set Shutdown State |
| `get_poison_list` | 0x4300 | Get Poison List |
| `inject_poison` | 0x4301 | Inject Poison |
| `clear_poison` | 0x4302 | Clear Poison |
| `get_security_state` | 0x4500 | Get Security State |
| `set_passphrase` | 0x4501 | Set Passphrase |
| `disable_passphrase` | 0x4502 | Disable Passphrase |
| `unlock` | 0x4503 | Unlock |
| `freeze_security_state` | 0x4504 | Freeze Security State |
| `passphrase_secure_erase` | 0x4505 | Passphrase Secure Erase |

The security actions of a `CXLLogicalDevice` (`SetPassphrase`,
`DisablePassphrase`, `Unlock`, `FreezeSecurityState`,
`PassphraseSecureErase`) and their deprecated aliases on `Memory` are
served only for a device whose `cel_commands` lists their command, and
only when cxl-fmd runs with `--allow-mctp-restricted` (a mock's devices
are taken as on MCTP). The defaults list none of them. The LDs of an MLD
have the MLD's `cel_commands`.

### Logical Devices Configuration (MLD Support)

For Multi-Logical Devices (MLDs), use the `logical_devices` array to define per-LD configuration. If omitted, the device is treated as an SLD with a single LD using the entire device capacity.

#### MLD Logical Device Architecture

MLDs have the following architecture:

- **LD-0 through LD-15 (Host-bindable)**: All logical devices (LD-0 through LD-15) are host-bindable. They can be assigned to hosts for memory access via vPPB binding.

- **FMLD (FM-owned LD at LD-ID FFFFh)**: The Fabric Manager-owned LD is a separate virtual LD accessible only via LD-ID FFFFh in the CXL LD-ID TLP Prefix. It is used for device administration and is not represented in the logical_devices array.

The FM accesses the FMLD implicitly via MLD Component commands (opcodes 5400h-5409h). The FMLD is never bound to hosts.

```json
{
    "id": "cxl_mld_0",
    "ld_count": 4,

    "identify_memory_device": {
        "total_capacity_mb": 131072,
        "persistent_capacity_mb": 131072
    },

    "logical_devices": [
        {
            "ld_id": 0,
            "memory_size_mb": 32768,
            "qos_allocated_bw": 100,
            "qos_limit_bw": 100
        },
        {
            "ld_id": 1,
            "memory_size_mb": 32768,
            "qos_allocated_bw": 75,
            "qos_limit_bw": 100,
            "health_info": {
                "health_status": 1,
                "media_status": 0
            }
        }
    ]
}
```

#### Logical Device Fields

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `ld_id` | integer | array index | Logical Device identifier (0 to ld_count-1) |
| `memory_size_mb` | integer | auto | Memory allocated to this LD (MiB) |
| `volatile_capacity_mb`, `persistent_capacity_mb` | integer | 0, `memory_size_mb` | The LD's Volatile Only and Persistent Only capacity, as Identify Memory Device through the LD would give it: all persistent if neither is given. Its chunks' `AddressRangeType` follows (`PMEM`, `Volatile`, or `null` for both) |
| `partition_align_mb` | integer | 0 | The LD's Partition Alignment, as Identify Memory Device through the LD would give it. With one, what is neither Volatile Only nor Persistent Only capacity is partitionable, and with neither capacity given all of the LD is: a `PATCH` of its `Memory` can stage a partition |
| `qos_allocated_bw` | integer | 100 | Allocated bandwidth percentage (0-100) |
| `qos_limit_bw` | integer | 100 | Bandwidth limit percentage (0-100) |
| `health_info` | object | inherited | Per-LD health override (optional) |

#### Per-LD Health Override

Each LD can optionally have its own health status, allowing simulation of scenarios where individual LDs within an MLD have different health states:

```json
{
    "ld_id": 2,
    "memory_size_mb": 16384,
    "health_info": {
        "health_status": 2,
        "media_status": 0
    }
}
```

If `health_info` is not specified for an LD, it inherits the device-level health status.

#### Automatic LD Configuration

If `logical_devices` array is not provided but `ld_count > 1`, LDs are automatically created with:
- Equal memory distribution: `total_capacity / ld_count`
- All of it persistent, as an LD in `logical_devices` with no
  `volatile_capacity_mb` or `persistent_capacity_mb` (their chunks are `PMEM`)
- Default QoS: 100% allocated and limit
- Inherited health status from device level

### Dynamic Capacity (FM-API 0x5600-0x5608)

A `dcd` object on any Type 3 device (SLD, MLD or MHD) makes it a Dynamic
Capacity Device. It mirrors the FM-API DCD Management responses; see
[DCD-FM-API.md](DCD-FM-API.md) for the Redfish mapping.

Each host has its own DPA space: "The DCD controls which DPA range it
assigns to each region for each host. The DPA ranges exposed by the device
to each host are independent of one another" (CXL r4.0 Section 9.13.3). An
extent is one host's, and capacity several hosts share is one extent of
each, with the same Tag. The mock places capacity by its offset into a
region, which is the same on every host that has it: an extent of host *h*
is at *h*'s Region Base plus that offset. That model is the mock's, not the
specification's, which does not say where shared capacity is in each
host's DPA space. `mock/dcd-shared-perhost.json` uses all of what follows.

```json
{
    "dcd": {
        "num_hosts": 1,
        "add_policies": ["Free", "Contiguous", "Prescriptive"],
        "release_policies": ["TagBased", "Prescriptive"],
        "max_extents": 64,
        "max_tags": 16,
        "regions": [
            {
                "region_id": 0,
                "base_mb": 16384,
                "region_len_mb": 32768,
                "block_size_mb": 256,
                "supported_block_sizes_mb": [256, 512, 1024],
                "sanitize_on_release": true,
                "sanitize_configurable": true,
                "shareable": false
            }
        ],
        "extents": [
            {
                "start_mb": 16384,
                "len_mb": 4096,
                "tag": "6f1a2c3e-0000-4000-8000-000000000001",
                "host_id": 0
            }
        ]
    }
}
```

#### DCD Fields (Get DCD Info 0x5600)

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `num_hosts` | integer | 1 (SLD), `ld_count` (MLD), the size of the LD pool (MHD) | Number of hosts the device serves |
| `add_policies` | array | Free, Contiguous, Prescriptive | Supported add policies. A device cannot list `EnableSharedAccess`: Bit[3] of Supported Add Capacity Selection Policies "Must be 0" (Table 7-65). Enable Shared Access is served whatever this says, as it is sent to a device whatever its mask says |
| `release_policies` | array | TagBased, Prescriptive | Supported release policies |
| `max_extents` | integer | 256 | Extents supported per host (`TotalSupportedExtents`) |
| `max_tags` | integer | 64 | Tags supported per host (`TotalSupportedTags`) |
| `total_capacity_mb` | integer | sum of region lengths | `TotalDynamicCapacityMiB` |
| `regions` | array | [] | DC region configurations |
| `extents` | array | [] | Capacity already allocated, see Extent Fields |
| `tags` | array | [] | Entries of the 5608h tag list besides those the extents give, see Tag Fields |
| `host_response` | object | none: the hosts answer at once | How the device's hosts answer an add or a release, see Host Response Fields |

#### Region Fields (Get Host DC Region Configuration 0x5601)

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `region_id` | integer | array index | Region number (0-7) |
| `base_mb` | integer | 0 | Region Base of every host in `hosts` that `host_base_mb` does not name; 256 MB aligned |
| `host_base_mb` | object | {} | A host's own Region Base, keyed by Host ID as a string: `{"1": 16384}`. A key that is not a host of the region is a load error, and each base is 256 MB aligned (Table 8-347). That only the base differs per host, while the length, decode length and block size are the region's, is the mock's choice |
| `region_len_mb` | integer | - | Region length, required. 0 is a region "unavailable for Dynamic Capacity" (Table 8-347): it counts among the supported regions, is skipped otherwise, may have `block_size_mb` 0, and can hold no extent |
| `decode_len_mb` | integer | `region_len_mb` | HDM decode length |
| `block_size_mb` | integer | 256 | Current block size |
| `supported_block_sizes_mb` | array | [`block_size_mb`] | Block sizes accepted by PATCH |
| `sanitize_on_release` | boolean | false | Current Sanitize on Release setting |
| `sanitize_configurable` | boolean | true | Whether PATCH may change `SanitizeOnRelease` |
| `shareable` | boolean | false | Region can be shared between hosts |
| `nonvolatile` | boolean | false | Non-volatile region |
| `hw_coherency` | boolean | false | Hardware-managed coherency |
| `interconnect_dcm` | boolean | true | Attributes1 Bit[5], "Interconnect specific Dynamic Capacity Management" (Table 7-68), `InterconnectSpecificDCManagement`. A DCD "shall set the Dynamic Capacity DSMAS Flag" of each region (Section 9.13.3); that this bit is that flag is the mock's reading, not confirmed against the CDAT specification |
| `read_only` | boolean | false | Read-only region |
| `hosts` | array | all hosts | Hosts that see this region. Host IDs are the LD-ID (MLD) or the pool LD index (MHD; cxl-fmd's interpretation, see [DCD-FM-API.md](DCD-FM-API.md)) |

Each host listed gets its own view of the region under its
`CXLLogicalDevice`, which is how FM-API 0x5601 reports them.

A mock's state is never read from a device: the times served as when the
regions, the extents and the tag list were last read (`LastRefreshed` and
the like, DCD-FM-API.md Comment 6) are when the mock last set them, at
load and at each change it makes.

#### Extent Fields (Get DC Region Extent Lists 0x5603, List Tags 0x5608)

An entry of `extents` is capacity, and one extent of each host it names.
The hosts are named in one of two ways:

- `hosts` or `host_id`: `start_mb` is a DPA in the space `base_mb` gives,
  and each host named gets an extent at the same offset into its own view
  of the region. With no `host_base_mb`, that is the same DPA on every
  host, as files written before `host_base_mb` expect.
- `per_host`: a list of the hosts, each with its own `start_mb` in its own
  DPA space. It cannot be given with `hosts` or `host_id`.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `start_mb` | integer | - | With `hosts`/`host_id`: start (DPA in `base_mb`'s space); must fall inside a region |
| `len_mb` | integer | - | Extent length |
| `tag` | string | all zeros | 16-byte tag as a UUID string; all zeros is no tag (cxl-fmd's convention) |
| `shared_seq` | integer | 0 | Shared Extent Sequence |
| `host_id` / `hosts` | integer / array | 0 | Host(s) the capacity is allocated to. `"hosts": []` is capacity no host holds, and needs `fm_referenced` |
| `per_host` | array | - | `[{"host_id": 1, "start_mb": 16384}]`: each host's extent, `start_mb` (required) in that host's DPA space and inside one of its regions. `len_mb`, `shared_seq` and `pending` may be given to differ from the entry's |
| `pending` | boolean | false | The host(s) have not answered the add: the host's bit is set in the tag's Pending Reference Bitmap, not in its Reference Bitmap, and the mock's Prescriptive release refuses the extent without `ForcedRemoval`. Redfish shows no extent pending: the extent is `Pending` `false` and `Enabled`, and the add is in the tag's `PendingLDs` ([DCD-FM-API.md](DCD-FM-API.md) Comment 5). An extent with no tag has no row of that list; the mock takes this flag as it is |
| `fm_referenced` | boolean | false | The FM holds a reference on the tag (5606h). It is the tag's, not the extent's |

Capacity of `"hosts": []` with `fm_referenced` is what an FM reference keeps
after every host released it (Section 7.6.7.6.7). It is in no host's
Extent List, so it is no `MemoryExtent`; it is a row of the tag list with
no LD in its Reference Bitmap. It counts against its region, keeps 5602h
from it, and Enable Shared Access gives it to a host again. Without
`fm_referenced` it is a load error.

Two hosts' capacity, or a host's and what an FM reference keeps, at the
same offset into a region is a load error, unless it has the same non-zero
Tag and the region is Sharable: that is shared capacity, "all Tag values
shall be identical for all hosts sharing the same extent" (Table 8-230).
A host given two extents at one DPA is a load error too.

#### Tag Fields (Dynamic Capacity List Tags 0x5608)

The mock builds the 5608h list a device would send: a row for each tag of
an extent or of capacity an FM reference keeps, with an extent's host in
the Pending Reference Bitmap if the extent is pending and in the Reference
Bitmap otherwise, and FM Holds Reference from `fm_referenced`. The
Validity Bitmap says both bitmaps are valid. `tags` adds to it:

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `tag` | string | - | 16-byte tag as a UUID string, not all zeros |
| `fm_referenced` | boolean | false | The FM holds a reference on the tag |
| `pending_hosts` | array | [] | Host IDs set in the tag's Pending Reference Bitmap with no extent: an add the host has not answered, which the device's 5603h does not list. Whether a device lists such an add, the specification does not say; this is the mock's means to show one that does not |

#### Host Response Fields

The device's hosts take capacity, or give it back, when the add or release
is carried out, unless `host_response` says otherwise. It is the mock's
means to show what a `Task` of an add or a release does while a host has
not answered, and when it answers in part or not at all (see "Tasks of an
add or a release" in [DCD-FM-API.md](DCD-FM-API.md#tasks-of-an-add-or-a-release)):

```json
"host_response": { "after_ticks": 20, "add": "part", "release": "never" }
```

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `after_ticks` | integer | 0 | Turns of cxl-fmd's event loop (100 ms each while a task runs) before a host answers, from 0 to 100000 |
| `add` | string | `all` | What a host accepts of an add: `all`; `part`, the first half of the capacity in whole blocks (at least one); `none`; or `never`, no answer. `part` is refused on a device with a Sharable region: a host "shall accept all or none of the sharable capacity" (CXL r4.0 Section 8.2.10.9.9.3) |
| `release` | string | `all` | What a host gives back of a release that is not forced: `all`; `part`, the first extent of it and nothing more; or `never` |

Until a host answers an add, the capacity is taken in its region, counts
against its `AvailableExtents` and `AvailableTags` (Section 9.13.3.3 counts
"the Pending, Added, and FM-referenced states"), and its LD is in the
tag's Pending Reference Bitmap; it is no extent of the host's list, as an
add the host has not answered is not in it (Section 9.13.3). What the
host does not accept is given back. An answer of `none` is also what an
Add Capacity Response record of no capacity would say (an untagged add
has no bitmap to show it). Until a host answers a release, its extents
stay listed; a release with `ForcedRemoval` `true` does not wait: "Device
does not wait for a Release Dynamic Capacity command from the host. Host
immediately loses access to released capacity" (Table 7-73). The
answers are the mock's choices, made to exercise cxl-fmd; a host's own
choices are not modelled.

#### What the mock does

Mock add and release operate on this state:

- Without `host_response`, the mock host accepts added capacity
  immediately, so new extents are never pending.
- Free and Contiguous take capacity at an offset into the region that no
  host, and no FM reference, has. In a Sharable region the new extents'
  Shared Extent Sequences go on from the host's extents with the tag;
  elsewhere they are 0.
- Enable Shared Access gives the host extents of its own, copied from the
  holder with the lowest Host ID (or from what an FM reference keeps), at
  the same offset into the host's view of the region. It is `400` when
  the region is not Sharable, when the tag is held through a region that
  is not Sharable, when the host already has the tag (Section 7.6.7.6.5),
  and when the region number is not the one the holders have the tag in
  (the mock's device-imposed restriction).
- A release takes capacity from the host the request names only. A
  Prescriptive list with a pending extent and no `ForcedRemoval`, and a
  release of only part of a host's capacity of a sharable tag (a
  Prescriptive list that leaves some out, or a Tag-based `Length` short
  of it), are `400` (Section 7.6.7.6.6; that the short `Length` is the
  "portion" there is the mock's reading). A Tag-based release in a region
  that is not Sharable is taken from the tail.
- When the last host's extents of a tag go and the FM holds a reference
  on it, the capacity stays, as capacity no host holds. Removing the
  reference (5607h) frees it.
- AvailableExtents counts each host's extents (and capacity an FM
  reference keeps in a region the host sees), AvailableTags each host's
  distinct tags (the mock's choice).

### Switch Attachment

For switch-attached topologies, specify the parent switch:

```json
{
    "id": "cxl_dev0",
    "parent_switch": "switch_0",
    "parent_port": 1,
    ...
}
```

| Field | Type | Description |
|-------|------|-------------|
| `parent_switch` | string | ID of the parent switch |
| `parent_port` | integer | Downstream port number on the switch |

## Host Configuration

Hosts represent computing systems that can access CXL memory. For direct-attached devices, hosts connect directly to device heads. For switch-attached topologies, hosts connect via VCS upstream ports. A switch-attached host names its switch, VCS and upstream port, which must be a VCS of that switch:

```json
{
    "hosts": [
        {
            "id": "host0",
            "name": "Compute Node 0",
            "direct_attached": true
        },
        {
            "id": "host1",
            "name": "Compute Node 1",
            "direct_attached": false,
            "switch": "switch_0",
            "vcs_id": 1,
            "usp_port_id": 1
        }
    ],
    "switches": [
        {
            "id": "switch_0",
            "ports": [
                { "port_number": 0, "type": "upstream", "link_status": "up" },
                { "port_number": 1, "type": "upstream", "link_status": "up" }
            ],
            "vcs": [
                { "vcs_id": 0, "upstream_port_id": 0 },
                { "vcs_id": 1, "upstream_port_id": 1 }
            ]
        }
    ]
}
```

### Host Fields

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `id` | string | **Required** | Unique host identifier |
| `name` | string | id | Human-readable host name |
| `direct_attached` | boolean | true | True for direct-attached, false for switch-attached |
| `switch` | string | **Required** for a switch-attached host | ID of the switch whose VCS the host is on |
| `vcs_id` | integer | 0 | VCS ID for switch-attached hosts |
| `usp_port_id` | integer | 0 | Upstream port ID for switch-attached hosts |

### Automatic Host Creation

- **Direct-attached**: If no hosts are defined and devices exist, a default "local" host is created representing the system running cxl-fmd.
- **Switch-attached**: A host, `{switch_id}_host{vcs_id}`, is created for each enabled VCS in the switch configuration, whether or not one is listed in `hosts`; a switch-attached host listed there is another host on that VCS, as `host1` is in the example above. A Downstream ES VCS of a PBR switch, an enabled VCS whose `upstream_port_id` is a Fabric Port (`"type": "fabric"`), is the exception: no host is created for it, and one listed on it is refused (see *PBR Switches*).

## Switch Configuration

Switches define the fabric topology for switch-attached devices.

```json
{
    "switches": [
        {
            "id": "switch_0",
            "vendor_id": "0x8086",
            "device_id": "0x0e00",
            "serial_number": "0x5357495443483030",
            "max_vcs": 4,

            "ports": [
                {
                    "port_number": 0,
                    "type": "upstream",
                    "link_status": "up",
                    "max_link_width": 16,
                    "negotiated_link_width": 16
                },
                {
                    "port_number": 1,
                    "type": "downstream",
                    "link_status": "up",
                    "conn_dev_type": "sld",
                    "max_link_width": 16,
                    "negotiated_link_width": 16
                }
            ],

            "vcs": [
                {
                    "vcs_id": 0,
                    "state": 1,
                    "upstream_port_id": 0,
                    "vppbs": [
                        { "vppb_id": 0, "binding_status": "bound_physical_port", "bound_port_id": 0 },
                        { "vppb_id": 1, "binding_status": "bound_physical_port", "bound_port_id": 1 }
                    ]
                }
            ]
        }
    ],

    "devices": [
        {
            "id": "dev0",
            "parent_switch": "switch_0",
            "parent_port": 1,
            "identify_memory_device": {
                "total_capacity_mb": 16384,
                "persistent_capacity_mb": 16384
            }
        }
    ]
}
```

### Switch Fields

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `id` | string | **Required** | Unique switch identifier |
| `vendor_id` | string/int | 0 | PCI Vendor ID |
| `device_id` | string/int | 0 | PCI Device ID |
| `serial_number` | string/int | 0 | Switch serial number |
| `upstream_port` | integer | 0 | Upstream port number |
| `max_vcs` | integer | 8 | Maximum VCS supported |
| `bind_time_ms` | integer | 0 | How long the switch takes over a bind or unbind, which it then does in the background, one at a time, as a switch does. 0: done at once |
| `bind_result` | string | "success" | What the switch answers Bind vPPB (5201h) with: see *Bind and Unbind Outcomes* |
| `unbind_result` | string | "success" | What the switch answers Unbind vPPB (5202h) with: see *Bind and Unbind Outcomes* |
| `ports` | array | [] | Port configuration array |
| `vcs` | array | [] | VCS configuration array |
| `pbr` | object | - | What the switch is in a PBR fabric: see *PBR Switches*. A switch without it is not a PBR switch |

### Port Configuration

Each port in the `ports` array defines a physical switch port.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `port_number` | integer | array index | Physical port number |
| `type` | string | "downstream" | Port type: "upstream", "downstream" or "fabric". Any other value is an error. "fabric" is a Fabric Port of a PBR switch, Current Port Configuration State 5h (Table 7-21) |
| `link_status` | string | "down" | Link status: "up", "down" or "training" |
| `conn_dev_type` | string | "none" | Connected device type (see below) |
| `max_link_width` | integer | 16 | Maximum link width (lanes) |
| `negotiated_link_width` | integer | 0 | Negotiated link width |
| `supported_ld_count` | integer | 16 | Supported LD Count of Get Physical Port State, "Number of additional LDs supported by this port" (Table 7-21). cxl-fmd reads it as LDs past the one every port has, so LD-IDs 0 to this value; the text can also be read as the total. Redfish publishes it as `MaxLogicalDeviceCount` unchanged |
| `conn_dev_cxl_ver` | integer | 2 for a Type 1, Type 2, SLD or MLD device on a port whose link is up, 0 otherwise | Connected Device Mode (Table 7-21): 0 "Connection is not CXL or is disconnected", 2 CXL 68B Flit and VH mode. The default is the mock's choice. DSPs only |
| `port_cxl_ver_bitmask` | integer | 0x06 | Supported CXL Modes bitmask (68B Flit and VH, 256B Flit). USPs and DSPs |
| `supported_link_speeds` | integer | 0x1F | Supported Link Speeds Vector (2.5 to 32 GT/s). USPs and DSPs |
| `pids` | array | [] | The PIDs assigned to the port, each 0x000 to 0xFFE, of a port of a PBR switch whose `owner` is `self` only: see *PIDs of Ports* |

#### Connected Device Types

| Value | Description |
|-------|-------------|
| `"none"` | No device connected |
| `"pcie"` | PCIe device |
| `"type1"` | CXL Type 1 device |
| `"type2"` | CXL Type 2 device or HBR switch |
| `"sld"` | CXL Type 3 Single Logical Device |
| `"mld"` | CXL Type 3 Multi-Logical Device |
| `"pbr"` | PBR component |

Any other value is an error. The field is for downstream and fabric ports:
Connected Device Type "is reserved for all values of Current Port
Configuration State except 3h (DSP) or 5h (Fabric Port)" (Table 7-21).

A fabric port is named as a downstream port is, `{switch}_dsp{N}`, as
discovery names every port that is not a USP. It is published with
`PortType` `InterswitchPort` and `CurrentPortConfigurationState`
`FabricLink`, and is not counted among the DSPs of the switch. Its
`link_status` default is "down", and its `conn_dev_cxl_ver` default is 0:
Connected Device Mode is reserved unless the port is a DSP. A port with a memory device in `devices` has
`"sld"` or `"mld"`, the type of that device. Its link is not checked: a
device can be on a port whose link is down, as after a surprise Link Down,
when "the presence pin ... will remain asserted" (CXL r4.0 Section 7.6.6.8).

### VCS Configuration

Virtual CXL Switches partition switch resources for multi-host configurations.

**Mock Topology VCS Conventions:**
- **Single VCS**: One upstream port, one or more downstream ports
- **Multiple VCS**: Each VCS has its own upstream port
- **vPPB Ordering**: vPPB #0 represents upstream binding, followed by downstream bindings

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `vcs_id` | integer | array index | VCS identifier |
| `state` | integer | 1 | VCS State (0=disabled, 1=enabled). The USP ID of a VCS is "Valid only when the VCS is enabled" (Table 7-34): a VCS that is not enabled gets no host, and its `upstream_port_id` is not checked |
| `upstream_port_id` | integer | 0 | Upstream port for this VCS |
| `hdm_decoders` | integer | 8 | Number of HDM decoders |
| `pid_binding` | object | - | Of a Downstream ES VCS of a PBR switch only: its PID binding (see *PID Binding of a Downstream ES VCS*) |
| `vppbs` | array | [] | Virtual PPB bindings |

### vPPB Configuration

Virtual PCI-to-PCI Bridges (vPPBs) bind physical ports/LDs to a VCS.

**vPPB Ordering (mock topology convention):**
- vPPB #0 represents the upstream port binding
- vPPB #1+ represent downstream port/LD bindings

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `vppb_id` | integer | array index | vPPB identifier (0 = USP, 1+ = DSP) |
| `binding_status` | string | "unbound" | Binding status (see below) |
| `bound_port_id` | integer | - | Physical port number being bound |
| `bound_ld_id` | integer | 255 | LD-ID for `bound_ld`. Bound LD ID is "Valid only when vPPB[Start vPPB] Binding Status is 03h; otherwise, the value is FFh" (Table 7-34): any other value on a vPPB that is not `bound_ld` is warned of and loaded as 255 |
| `bound_pbr_id` | string/int | - | Bound PID of a `bound_pbr` vPPB, 0x000 to 0xFFE (Table 7-34), where it is required: the PID the vPPB is bound to: that of a Fabric Port of another switch, or for vPPB 0, the USP vPPB, bound to a PID only as the vUSP of a Downstream ES VCS, that of a Host Edge Port of another switch (see *PBR Switches*) |

#### Binding Status Values

| Value | Description |
|-------|-------------|
| `"unbound"` | vPPB not bound (available for dynamic binding) |
| `"bound_physical_port"` | vPPB bound to entire port (SLD, PCIe, or USP) |
| `"bound_ld"` | vPPB bound to specific LD within MLD |
| `"bound_pbr"` | vPPB bound to a PID, Binding Status 04h (Table 7-34): a vDSP of a PBR switch |
| `"busy"` | vPPB binding/unbinding operation in progress |

Any other value is an error.

## PBR Switches

A PBR switch names the Fabric Manager registered as its primary by a PID and
a UUID (Identify PBR Component, 0700h, CXL r4.0 Table 8-303), and tells
another FM nothing but that: "A PBR device shall accept only the following
commands from an FM that is not registered as the primary FM: Identify, Get
Supported Logs, Get Log, Identify PBR Component, Claim Ownership" (Section
7.7.12.2). A topology file is the result of a discovery, so it says whose
each PBR switch is, and gives ports and VCSs only to those of its own FM.

```json
{
    "fm": {
        "uuid": "6c1f0a4e-93d2-4b7a-8e15-2f6d0c9b7a31",
        "pid": "0x001",
        "switch": "pbr_sw0"
    },
    "switches": [
        {
            "id": "pbr_sw0",
            "serial_number": "0x5042525357303030",
            "pbr": {
                "owner": "self", "pid": "0x010",
                "drts": 2, "rgts": 1, "gae_support_map": "0x1",
                "routing_modes": ["random", "congestion_avoidance"]
            },
            "ports": [
                {"port_number": 0, "type": "upstream", "link_status": "up"},
                {"port_number": 4, "type": "fabric", "link_status": "up",
                 "conn_dev_type": "pbr"}
            ],
            "vcs": [ ... ]
        },
        {
            "id": "pbr_sw1",
            "serial_number": "0x5042525357303031",
            "pbr": {
                "owner": "other", "pid": "0x011",
                "primary_fm": {"pid": "0x002",
                               "uuid": "d2a8c5f0-1b3e-4c6d-9f47-5e8a0b1c2d3e"},
                "reached_through": {"switch": "pbr_sw0", "port": 4}
            }
        }
    ]
}
```

### The `fm` Object

The Fabric Manager the fabric is described to: cxl-fmd itself. There is one;
a second `fm` key, as any key given twice in one object, is an error.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `uuid` | string | **Required** | The UUID the FM is registered with, as RFC 4122 writes one (36 characters), and not the nil UUID |
| `pid` | string/int | **Required** | The PID the FM is registered with, 0x000 to 0xFFE. "PID FFFh is reserved" (Section 7.7.6.5) |
| `switch` | string | - | The `id` of the PBR switch the FM is on. Needed when a switch is `reached_through` another: every such switch is reached from this one |

These are the identity of the daemon while it serves the topology: `uuid`
is used whatever the `fm-uuid` file of a `--state-dir` holds (the file is
left as it is, and a warning says it is not used), and `pid` is the FM PID
unless `--fm-pid` gives one. With `--fm-pid` of another value, each switch of
the FM's own is marked as registered with another PID than the option's
(`Oem.Cxl.PBR.FMPIDMismatch`), as it is on hardware.

### The `pbr` Object of a Switch

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `owner` | string | "none" | Whose the switch is: `"self"` (its primary FM is the `fm` of the file, which has to be there), `"other"` (its primary FM is `primary_fm`) or `"none"` (no primary FM is registered). Any other value is an error |
| `pid` | string/int | - | The PID of the switch, 0x000 to 0xFFE; not given: none is assigned (FFFh, Table 8-303) |
| `primary_fm` | object | - | `{"pid": ..., "uuid": ...}` of the FM registered as primary, for `"owner": "other"` only, where it is required. Its UUID is not the `fm`'s: a switch is this FM's by that UUID |
| `drts` | integer | 1 | Number of DRTs (Identify PBR Switch, 5700h, Table 7-114). "This value shall be greater than 0" |
| `rgts` | integer | 0 | Number of RGTs (Table 7-114) |
| `gae_support_map` | string/int | 0 | GAE Support Map (Table 7-114): bit *n* is VCS *n* |
| `routing_modes` | array | [] | The dynamic routing modes supported (Table 7-114, byte Bh): `"random"`, `"congestion_avoidance"`, `"advanced_congestion_avoidance"`, `"vendor_specific_1"`, `"vendor_specific_2"` |
| `reached_through` | object | - | `{"switch": ID, "port": N}`: the switch this one is behind, and the Fabric Port of that switch it is on. Not given: the switch is on an endpoint of its own |

`drts`, `rgts`, `gae_support_map` and `routing_modes` are what 5700h answers
the primary FM, so they are given only with `"owner": "self"`; with another
owner they are an error, and so are `physical_ports` and `max_vcs` of the
switch.

What is loaded is what discovery would have left (`fmd_pbr_probe()`):

| `owner` | Served as | `Oem.Cxl.PBR.State` | Ports and VCSs |
|---------|-----------|---------------------|----------------|
| `"self"` | `Self`, `Enabled` | `Owned`, or `Identified` without a `pid` (which the checker refuses) | As the file gives them, like any switch |
| `"other"` | `OtherFM`, `UnavailableOffline` | `Identified` | None |
| `"none"` | `Unowned`, `StandbyOffline` | `Identified` | None |

Nothing is claimed in a mock: with `--pbr-manage` too, which needs no
`--fm-pid` here, a switch stays whose the file says it is. `reached_through`
is checked and kept; nothing is served from it yet.

### PIDs of Ports

A port of a switch whose `owner` is `self` gives the PIDs assigned to it in
`pids`, as numbers or strings:

```json
"ports": [
    {"port_number": 0, "type": "upstream", "link_status": "up",
     "pids": ["0x100", "0x101"]},
    {"port_number": 4, "type": "fabric", "link_status": "up",
     "conn_dev_type": "pbr", "pids": ["0x020"]},
    {"port_number": 8, "type": "downstream", "pids": ["0x030"]},
    {"port_number": 9, "type": "downstream"}
]
```

From them the switch is loaded with what Get PID Target List (5703h, Table
7-122) would have answered its primary FM, served as `CXL.PIDTargetList` of
the Switch and in `Oem.Cxl.PBR.PIDs` of each Port. Every port of the switch
is a PID target, in the order of the port numbers, whether it has `pids` or
not:

| Port `type` | Target Type | VCS ID |
|-------------|-------------|--------|
| `"fabric"` | Fabric Port | - |
| `"upstream"` | Host Edge Port | The `vcs_id` of the first VCS whose `upstream_port_id` is the port; 0 if it is that of none |
| `"downstream"` | Downstream Edge Port | - |

The Target ID and the Physical Port ID are the port number (for the Target
ID that is the mock's choice: the specification leaves it to the switch). A
port has one entry for each of its PIDs, with Instance IDs from 0 (at most
256: the Instance ID is one byte), and a port with no `pids` has one entry
whose PID is FFFh, "FFFh if unassigned". The PID of the switch itself is
`pid` of its `pbr`, and is no target.

### Links

`links`, at the top level, are the Inter-Switch Links of the fabric. Each
joins a Fabric Port of one PBR switch to a Fabric Port of another:

```json
"links": [
    {"a": {"switch": "pbr_sw0", "port": 4},
     "b": {"switch": "pbr_sw1", "port": 4}},
    {"a": {"switch": "pbr_sw1", "port": 7},
     "b": {"switch": "pbr_sw9", "port": 2, "pid": "0x031"}}
]
```

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `a`, `b` | object | **Required** | The two ends |
| `switch` | string | **Required** | The `id` of a PBR switch of the file, which has a `serial_number` |
| `port` | integer | **Required** | The port number. Of a switch whose `owner` is `self`, a port of it whose `type` is `"fabric"`. Of another switch, which has no ports in the file, any number |
| `pid` | string/int | - | Of an end on a switch whose `owner` is not `self` only: the PID that port sends as its own. Not given: FFFh, "un-initialized" |

`links` is the only thing that gives a port a link partner. Each end that is
a port of a switch of this FM's is loaded with what Get PBR Link Partner
Info (5702h, Table 7-119) would have answered for it, which is what the
other end sends in its Link Partner Info VDM (Section 7.7.11.5.1):

| 5702h field | Value |
|-------------|-------|
| Far End Port ID | `port` of the other end |
| PID | The first of the `pids` of the other end's port (the `pid` of an end on a switch that is not read); FFFh if it has none |
| Device Type | 0, PBR switch |
| Link Partner ID | The first 16 bytes of the Identify of the other end's switch: its `vendor_id`, `device_id`, two subsystem IDs of 0 and its `serial_number`, each little-endian |
| Standard FC VC List, UIO FC VC List | 0: the file says nothing of them |
| Primary FM UUID | The UUID of the primary FM of the other end's switch (`fm` for `"owner": "self"`, its `primary_fm` for `"other"`); all 0s for `"none"` |
| Secondary FM UUID | All 0s |

It is served as `LinkPartnerReceived` of the Port, and the far port in its
`Links` while the `link_status` of the port is `"up"`. A link partner is what
a port received last, so it is loaded whatever the `link_status` of the two
ports is. `reached_through` and `links` are not checked against each other.

### What the Checker Refuses

- A switch whose owner is not `self` with ports, VCSs or devices on it
  (Section 7.7.12.2: 5100h, 5101h and 5200h fail for an FM that is not the
  primary).
- A switch with a primary FM and no PID: "The device's PID is also assigned
  as part of this operation", and "Attempting to register or assign a PID of
  FFFh shall result in an Invalid Input failure return code" (Claim
  Ownership, Section 8.2.10.8.2).
- A switch whose PID is the PID of its primary FM: "FMs connected to a PBR
  switch via an MCTP-based CCI also consume a PID" (Section 7.7.6.5).
- `"drts": 0` (Table 7-114).
- `reached_through` that names a switch the file does not have, a switch
  that is not this FM's (it is told nothing of that switch's ports, and
  sends nothing through it), or a port that is not a Fabric Port of it; a
  switch that is reached through itself; and one that is not reached from
  the `fm`'s `switch`. These are cxl-fmd's reading of Section 7.7.12.2 and
  its own model.

- `pids` of a port of a switch that is not this FM's or is no PBR switch
  (5703h fails for another FM), `pids` that is not an array or has more than
  256 entries, and a PID that is not 0x000 to 0xFFE, in `pids`, in a link
  end or as a `bound_pbr_id`.
- A PID with two users (Sections 7.7.6.5 and 7.7.13.4, as cxl-fmd reads
  them): two switches; a switch and an FM, also of another switch; two FMs
  with different UUIDs; a port and a switch or an FM; two ports, unless they
  are Fabric Ports of the same switch ("A fabric port may be assigned one
  PID that can be shared among multiple fabric ports"); and the same PID
  twice in the `pids` of one port. The FM the fabric is described to (the
  `pid` of `fm`, or `--fm-pid`) is one of these FMs whether a switch names
  it or not: "FMs connected to a PBR switch via an MCTP-based CCI also
  consume a PID".
- A vPPB with a `pid` or `pids`: "vDSPs and vUSPs are never assigned PIDs"
  (Section 7.7.6.4).
- A `bound_pbr` vPPB of a PBR switch with no `bound_pbr_id`, or with one
  that is the PID of something else than a Fabric Port of another switch
  ("assigning the PID of the desired Downstream ES FPort", Section
  7.7.12.3). vPPB 0 of a Downstream ES VCS, an enabled VCS whose
  `upstream_port_id` is a Fabric Port, is its vUSP: Get VCS Info may
  report the VCS's binding ("assigning the PID of the Host edge port to a
  Downstream ES VCS", Section 7.7.12.3) as its Bound PID, and that is the
  PID of a Host Edge Port of another switch. vPPB 0 of any other enabled
  VCS on a port of the switch, its USP vPPB ("the USP vPPB, then the DSP
  vPPBs", Section 7.1.4), is neither a vDSP of a Host ES nor the vUSP of a
  Downstream ES VCS, and is refused as `bound_pbr` whatever its PID. vPPB 0
  of a VCS that is not enabled is its USP vPPB too, never a vDSP, but
  whether the VCS is a Downstream ES VCS is not known: its USP ID is "Valid
  only when the VCS is enabled" (Table 7-34), and its Binding Status is
  read whatever its state. So it is checked as a vUSP is: refused unless
  its PID is that of a Host Edge Port of another switch. So is vPPB 0 of
  an enabled VCS whose `upstream_port_id` names no port of the switch
  (refused for itself), as on a discovered switch whose ports were not
  read, or one that was read Disabled, in a bind or an unbind (Table
  7-21). A PID that nothing in the
  file has is refused too, unless the file has a PBR switch that is not
  this FM's, whose ports are not known.
- A link whose end names a switch that is not a PBR switch of the file, a
  switch with no `serial_number` (its Link Partner ID would name no
  switch), a port a switch of this FM's does not have, or one that is not
  a Fabric Port; a link whose two ends are ports of one switch ("PBR FPort
  may be connected only to a PBR FPort of a different PBR switch", Section
  7.7.5); a port that is an end of two links; a `pid` in an end on a switch
  of this FM's; and a link between two switches that are not this FM's,
  which no port it reads would have told it of.
- A host of `hosts` on a Downstream ES VCS, an enabled VCS whose
  `upstream_port_id` is a Fabric Port: "the remote switch presents a VCS
  that is connected to one of the Host ES vPPBs" (Section 7.7.6.1), and the
  host is on the Host ES. No host is created for such a VCS: a vPPB bound
  in it is a Connection of the host of the Host ES VCS it is bound to (its
  `pid_binding`), and no Connection while there is none.
- A `pid_binding` that is not an object, or on a VCS that is not a
  Downstream ES VCS (Get PID Binding is sent for no other, Table 7-125); a
  `pid` in it that is not 0x000 to 0xFFE, an `entry` past 16 bits; and a
  `pid` that is the PID of something else than a Host Edge Port of another
  switch ("assigning the PID of the Host edge port to a Downstream ES
  VCS", Section 7.7.12.3), or that nothing in the file has, unless the
  file has a PBR switch that is not this FM's. A vUSP bound to the same
  PID is that binding too, and not refused a second time; one bound to
  another PID is warned of (below).

Accepted with a warning:

- A Downstream Edge Port with more than one PID. "A Downstream Edge Port
  may be assigned one PID that must be unique" (Section 7.7.13.4), and "A
  DSP usually has one PID but may be assigned multiple PIDs when needed for
  CacheID or BI-ID translation" (Section 7.7.6.5).
- An MLD on a port of a PBR switch: "MLDs are not supported by PBR switches"
  (Section 14.7.4.1).
- The vUSP of a Downstream ES VCS `bound_pbr` to another PID than the
  `pid` of the VCS's `pid_binding`. The Bound PID of the vUSP is "PID of
  the bound vPPB, as defined in Section 7.7.12.3" (Table 7-34), the binding
  Get PID Binding reads: one binding, read twice, that does not agree, as
  a switch may report when a binding is made between the two reads. So is
  a vUSP `bound_pbr` while the `pid_binding` has no `pid` ("FFFh if
  unbound", Table 7-126). Each PID is still checked as above.

Not in the language yet: routing tables.

### PID Binding of a Downstream ES VCS

A Downstream ES VCS, an enabled VCS whose `upstream_port_id` is a Fabric
Port, is bound to a host with two commands (Section 7.7.12.3): "a binding
command is sent to the Downstream ES, assigning the PID of the Host edge
port to a Downstream ES VCS", and one to the Host ES "assigning the PID of
the desired Downstream ES FPort and associating the binding with a
specified vDSP". The second is a vPPB of the Host ES whose
`binding_status` is `"bound_pbr"`, with that PID as its `bound_pbr_id`. The
first is the `pid_binding` of the VCS, what Get PID Binding (5705h, Table
7-126) would have answered for it:

```json
"vcs": [
    {"vcs_id": 0, "state": 1, "upstream_port_id": 4,
     "pid_binding": {"pid": "0x100",
                     "latency": {"base": "0x3e8", "entry": 5},
                     "bandwidth": {"base": "0x3e8", "entry": 16}},
     "vppbs": [ ... ]}
]
```

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `pid` | string/int | - | The PID of the Host Edge Port the VCS is bound to, 0x000 to 0xFFE. Not given: unbound, "FFFh if unbound" |
| `latency` | object | - | `base`, the Latency Entry Base Unit (64 bits), and `entry`, the Latency Entry (16 bits), "as defined in ACPI HMAT System Locality Latency and Bandwidth Information Structure". Each 0 if not given |
| `bandwidth` | object | - | `base`, the BW Entry Base Unit (64 bits), and `entry`, the BW Entry (16 bits), as `latency` |

A VCS with no `pid_binding` is one whose binding was not read. With both
halves, the vPPB leads to the VCS as on hardware (see "Systems Model"
in [Redfish-API.md](Redfish-API.md)): its Fabric Port has the
`bound_pbr_id` and its `pid` is a PID of the USP of the vPPB's VCS. The
VCS then has the host of that VCS, and a vPPB bound in it is a Connection
of that host.

### Configure PID Binding

With `--pbr-manage` and `--state-dir`, `#Cxl.BindPID` and `#Cxl.UnbindPID`
of a vDSP of a Host ES VCS (see "PID bindings" in
[Redfish-API.md](Redfish-API.md)) send Configure PID Binding (5706h) to two
PBR switches of the topology. The mock switch carries each out on what it
holds: a Bind of a Downstream ES VCS sets its `pid_binding` (the PID, the
latency and the bandwidth sent), one of a vDSP makes it `"bound_pbr"` with
the PID sent as its `bound_pbr_id`; an Unbind makes the VCS unbound
(FFFh) or the vPPB `"unbound"`. With `bind_time_ms` it is done in the
background, as a bind is, and Busy while another runs. It answers Invalid
Input, and does nothing, as the PBR simulator of the discovery tests does
(the mock's choice: Table 7-127 does not say which requests are Invalid
Input), for an operation other than Bind and Unbind, a VCS the switch has
not or that is not enabled, and:

- of a Downstream ES VCS, a Bind when it is bound already or to the PID
  FFFh, an Unbind of a PID it is not bound to;
- of another VCS, vPPB 0 or a vPPB it has not, a Bind of a vPPB that is
  not unbound or to the PID FFFh, an Unbind of a vPPB that is not bound to
  that PID (one bound to a port or an LD included).

`pbr_faults` has a switch answer one of them with a return code instead:

```json
"pbr_faults": [
    {"switch": "pbr_sw0", "action": "bind_pid", "rc": "internal_error"},
    {"switch": "pbr_sw2", "action": "unbind_pid", "rc": "busy", "nth": 2}
]
```

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `switch` | string | - | A PBR switch of the topology whose primary FM is the `fm` |
| `action` | string | - | `bind_pid`, a Bind (Operation 000b, Table 7-127), or `unbind_pid`, an Unbind (001b) |
| `rc` | string | - | A value of `bind_result` (see *Bind and Unbind Outcomes*): `busy` and `unsupported` at once, the others at once too, or at the end of the background operation with `bind_time_ms`; nothing is done |
| `nth` | integer | 1 | Which of the switch's Binds, or Unbinds, it is, counted from 1 |

A switch has 8 at most. An unknown switch or action, a switch that is not
the `fm`'s, a missing or unknown `rc` and an `nth` below 1 are errors.

## Multi-Headed Devices and Switches

A head is a CXL port of a Multi-Headed device, so the device is never on one
switch port (`parent_switch`/`parent_port` on an `"MHD"` device is an error).
Each head is on a host, or on a switch port of its own:

| Head field | Type | Description |
|------------|------|-------------|
| `attached_host` | string | The host a head is connected to directly |
| `parent_switch`, `parent_port` | string, integer | The switch port a head is on; both or neither |

The port a head is on has the `conn_dev_type` the head presents. Only a head that presents an SLD can be on a switch port; see
[mock/README.md](../mock/README.md) for why. `unit/unit-switch-mhsld.json` is
the example.

## Unplugging Devices

A topology can list devices to pull out of their switch ports, in order. Each
time the daemon is sent `SIGUSR1`, the next one is pulled out:

```json
"unplug": ["sld_0", "mld_0"]
```

```bash
kill -USR1 $(pidof cxl-fmd)
```

The mock switch does this: the port links down and reports no device. For
an MLD, CXL r4.0 Section 7.6.6.8 says of a surprise removal "The switch will
automatically unbind any existing LD bindings", and the mock does. For an SLD
on a bound port, Sections 7.6.6.7 and 7.6.6.8 say only that the FM is not
involved ("the FM can be notified but is not involved"), and neither says
what becomes of the binding. A vPPB bound to an SLD port "behaves the same as
a PPB in a PCIe switch" (Section 7.2.3.1), so cxl-fmd assumes that the vPPB
stays bound, and the mock keeps it bound. cxl-fmd then removes the device as
it does when a switch reports it: see *When a Device Is Removed* in
[Redfish-API.md](Redfish-API.md).

Each entry is an SLD or an MLD on a switch port, named once: only a switch
reports a device that is pulled out. A signal with nothing left to pull out
is logged and changes nothing. Outside mock mode, `SIGUSR1` is not handled.

## Faults

`faults` names commands and what goes wrong with each. A mock carries out
what cxl-fmd asks of it and says so; a fault has one component answer one
command otherwise, and cxl-fmd makes of it what it makes of the same from
hardware.

```json
"faults": [
    { "device": "switch_0", "command": "5201h", "result": "busy" },
    { "device": "cxl_dcd0", "command": "5604h", "nth": 2, "count": 3,
      "result": "response_lost" },
    { "device": "switch_0", "command": "5200h", "result": "short_response",
      "delay_ms": 250 },
    { "device": "cxl_dcd0", "command": "5603h", "delay_ms": 1000 }
]
```

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `device` | string | - | The `id` of a switch or a device of the file |
| `command` | string | - | An opcode as CXL writes it, four hexadecimal digits and a lower-case `h`, of the table below |
| `nth` | integer | 1 | Which of that command to that component, from 1, the first it would be sent |
| `count` | integer | 1 | How many in a row, from the `nth` on; 0 is every one from then on |
| `result` | string | - | A return code by name, `no_response`, `response_lost` or `short_response`. It may be left out of an entry that has `delay_ms` |
| `delay_ms` | integer | 0 | How long the component takes to answer, in milliseconds, from 0 to 10000 |

`result` is one of:

- A return code of CXL r4.0 Table 8-208: `background_command_started`,
  `invalid_input`, `unsupported`, `internal_error`, `retry_required`,
  `busy`, `media_disabled`, `invalid_physical_address`,
  `permanent_media_failure`, `aborted`, `invalid_security_state`,
  `incorrect_passphrase`, `unsupported_mailbox_or_cci`,
  `invalid_payload_length`, `interrupted`, `resources_exhausted`,
  `invalid_extent_list`. The component answers with it, and does nothing.
  Nothing holds a return code to those the specification gives the
  command.
- `no_response`: the component does nothing, and no response comes, as
  libcxlmi reports a command that timed out (`-ETIMEDOUT`).
- `response_lost`: the component carries the command out, and no response
  comes. cxl-fmd sees what it sees for `no_response`; what it reads
  afterwards differs.
- `short_response`: the component answers Success with less than the
  command's output payload, which libcxlmi reports as a response that is
  malformed (`-EPROTO`). A command that changes what the component holds
  has been carried out, as Success says; a read has read nothing. To
  cxl-fmd a response it cannot use is a response that did not come: it
  does with `short_response` what it does with `response_lost`, or with
  `no_response` for a read. Where it logs the errno of the command that
  failed, that is the difference (-71 and not -110): it does for `0002h`,
  `5402h`, `5602h`, `5603h` and `5608h`, and for `4100h` read before a
  chunk. A read of a switch's VCSs (`5200h`) that fails, and the read back
  after Set Partition Info, are logged with no errno, and there only the
  mock's own line, which names the fault that was due, tells the two apart.

With `delay_ms` the component takes that long before it answers with the
`result`. With no `result` it then carries the command out and says so, as
it does with no fault: the entry only makes the command late. cxl-fmd waits
for the answer as it waits for a component's, with the request that sent
the command held, and the requests behind it waiting. libcxlmi's timeout
is not emulated: a command that is late is answered, however late.

The commands are these:

| Command | | Component | `response_lost` | `short_response` |
|---------|-|-----------|-----------------|------------------|
| `0002h` | Background Operation Status | A switch | No | Yes |
| `5102h` | Physical Port Control | A switch | No | No |
| `5200h` | Get Virtual CXL Switch Info | A switch that is not only observed | No | Yes |
| `5201h`, `5202h` | Bind vPPB, Unbind vPPB | A switch | Yes | No |
| `5706h` | Configure PID Binding | A PBR switch of this FM's | Yes | No |
| `5402h` | Set LD Allocations | An MLD or a Multi-Headed device | Yes | Yes |
| `5602h` | Set DC Region Configuration | A device with `dcd` | Yes | Yes |
| `5603h` | Get DC Region Extent Lists | A device with `dcd` | No | Yes |
| `5604h`, `5605h` | Initiate Dynamic Capacity Add, Release | A device with `dcd` | Yes | No |
| `5606h`, `5607h` | Dynamic Capacity Add Reference, Remove Reference | A device with `dcd` | Yes | No |
| `5608h` | Dynamic Capacity List Tags | A device with `dcd` | No | Yes |
| `4100h` | Get Partition Info | An SLD or an MLD | No | Yes |
| `4101h` | Set Partition Info | An SLD or an MLD | Yes | No |
| `4304h` | Scan Media | An SLD or an MLD | No | No |
| `4501h` to `4505h` | Set Passphrase, Disable Passphrase, Unlock, Freeze Security State, Passphrase Secure Erase | An SLD or an MLD | No | No |

`response_lost` is refused for a command that changes nothing the mock
holds, a read among them, as it would be `no_response`. `short_response`
is refused for a command whose output payload is empty in CXL r4.0: there
is nothing for its response to be short of. Set DC Region Configuration
has one, "Set DC Region Configuration Request and Response Payload" (Table
7-69). Any other command, a component the file does not have, or a command
for a component that does not take it, is an error. So is `5200h` for a PBR
switch that is only observed (`"owner": "other"` or `"none"`): its VCSs are
not asked for, and whose a mock switch is does not change while cxl-fmd
runs, so the fault would never be due. A fault for a command
of an LD (`4100h`, `4101h`, `4304h`, `4501h` to `4505h`) is its MLD's, and
is for the command to any of its LDs.

A command is counted when cxl-fmd would send it: one refused before that
(a request that is not valid, a device that is bound, a region with
capacity allocated) is not. A switch
that has started a command in the background (`bind_time_ms`) and is not
asked how it went, because the response was lost or Background Operation
Status is not answered, ends it when its time is up all the same: cxl-fmd
sees that the next time it reads the switch, which a bind or an unbind on
it does, and a PID binding step sent to it, and a GET does not. Bind vPPB,
Unbind vPPB and Configure PID Binding are sent again once when the answer
is Retry Required ("An optional single retry may resolve the issue", Table
8-208), and the second is counted too: `retry_required` with `count` 1 is
a command that succeeds on the retry. With several entries for a command
of a component, the first of the file that is due is the one.

### Reads

What a mock reads is what it holds: there is one copy of a mock switch's
vPPBs, of a mock device's extents, tags and partition, and it is both what
the component has and what cxl-fmd has read of it. A read therefore
fetches nothing, and a fault on a read cannot leave cxl-fmd with old
values. What it does is what matters to cxl-fmd: the read fails, and what
cxl-fmd has is marked as it marks what it could not read from hardware,
and is treated so, until a read of it is answered. A read is counted each
time cxl-fmd would make it of the component, where the mock has a point
that stands for the read:

| Command | The reads that are counted | A read that fails |
|---------|----------------------------|-------------------|
| `5200h` | Each read of the switch's VCSs, as a whole (`fmd_vcs_refresh()`): the mock has no command for one VCS, and no pages. A request refused before the switch is read (one that is not valid, a Connection that is no vPPB's) makes none. A `POST` of a Connection makes one by the request and one more before Bind vPPB is sent: two for one that gets as far as the bind, and one for one answered from the first read (the vPPB is bound already, `200`; nothing can be bound as the switch reads). A `DELETE` of a Connection, and its `#Cxl.ForceUnbind`, make two in the same way, the second before Unbind vPPB, and one when answered from the first (`404`, `412`, an unbind that is under way). One more follows a Bind vPPB or an Unbind vPPB that a fault answers `background_command_started`. A request that must know whether a device is bound (a chunk `POST` or `DELETE`, a `PATCH` of a `Memory`, a security action, `ScanMedia`) makes one of each switch that could bind it, and a `ResetPPB` one of its switch, unless the port has an MLD on it. A task of a bind or an unbind makes one each time the switch says its operation is over (Background Operation Status, or the Binding Change of an `external` entry that is taken as its end), and one more when it gives up, before it goes `Interrupted`: after 5 in a row of Background Operation Status not answered, or of an operation that is over with the vPPB not read or still busy | Every VCS of the switch is kept as it was and is not taken for what the switch has now: nothing is bound or unbound in it (`503`), and a task waits for a read that is answered |
| `5603h` | One for each host that is read: the hosts a Set DC Region Configuration, an add or a release was sent for, after the device has answered it Success; a host that is to be read again (a command to it was not answered, or its last read failed), on each turn of the daemon's loop, a second apart, or a tenth of a second while a task is running; and the host of an add or a release, before it is sent, if the host is to be read again or the tag list could not be read | The host is stale: its regions and extents are served with `Health` `Warning`, its Dynamic Capacity tasks are left as they are, an add or a release for it is not sent (`503`), and it is read again on each turn of the loop |
| `5608h` | One after the hosts of each read above; one after an Add or Remove Reference the device answered Success; and one on each turn of the loop while the list could not be read | The list is not known (`TagsKnown` false, the regions of the device's hosts and the extents that have a tag `Warning`), an add of a tag is not sent (`503`), and the task of one waits. `unsupported` is a device with no tag list, which is not a failure: nothing is marked, and the list is read with the next read of a host |
| `4100h` | The read back after a Set Partition Info whose outcome is not known (no response, or a return code that does not say the partition is unchanged); and, of an SLD whose partition is not known, the read before a Volatile chunk is created or deleted | After Set Partition Info, the partition is not known (`500`). Before a chunk, the chunk is refused (`500`). An SLD keeps what it had, with what the component did kept aside for the read that is answered; an LD's partition is not read again, as on hardware |

These reads are not counted, and cannot be given a fault: the mock has no
point that stands for them.

- The reads of discovery, of a re-scan (`--rescan`) and of the
  `--event-poll` timer: a mock is built from its file, and is not scanned
  or polled. Identify Switch Device (`5100h`), Get Physical Port State
  (`5101h`), Get DCD Info (`5600h`), Get Health Info (`4200h`) and the
  event logs are read only there.
- The read of the VCSs after a Bind vPPB or an Unbind vPPB the mock
  switch itself answered, with Success or by starting it in the background
  (`bind_time_ms`): the mock's vPPB is as the command left it, and the read
  is not made. (After `background_command_started` from a fault it is, and
  is counted: see the table.)
- The reads of the switches of a PID binding, as its steps are checked,
  and the reads of a switch when the binds, unbinds and PID bindings of the
  journal are taken up at the start: a mock is what its file says, and is
  not read for them.
- Any read of a PBR switch that is only observed: cxl-fmd does not ask one
  for its VCSs.
- Get Host DC Region Configuration (`5601h`), which cxl-fmd sends before
  each `5603h`.
- The read of a host that a Dynamic Capacity task follows and that is not
  to be read again: the mock's task is judged on what the mock holds.
- One page of a list that is read in several. The mock has no pages: a
  read of the extents of a host, of the tag list or of the vPPBs of a VCS
  is one command to it, whatever their number, so a fault is for the whole
  read, and a list that fails or changes part of the way through cannot be
  described.

`bind_result`, `unbind_result` and `bind_time_ms` of a switch,
`pbr_faults`, and `host_response` of a `dcd` stay as they are: they say
how the mock carries a command out, and `faults` what it does in place of
that. A fault that is due comes first.

## Bind and Unbind Outcomes

`bind_result` and `unbind_result` of a switch are the return codes (CXL r4.0
Table 8-208) the mock switch gives Bind vPPB and Unbind vPPB. Any other value
is an error.

| Value | What the switch does |
|-------|----------------------|
| `success` | Binds or unbinds: at once, or in the background with `bind_time_ms` |
| `invalid_input`, `internal_error` | Background Command Started, even with no `bind_time_ms`. When it is over, the vPPB is as it was, a Virtual CXL Switch Event Record (Binding Change) goes to its Warning log ("Failed bind and unbind operations generate events to the Warning Event Log", Table 7-80), and Background Operation Status (0002h) has the return code |
| `busy` | Busy, at once, as a switch that runs another background command does; the vPPB does not change |
| `unsupported` | Unsupported, at once; the vPPB does not change |

A successful bind or unbind keeps no record: that is a limit of the mock.

## Binds and Unbinds Made Elsewhere

A topology can list binds and unbinds made outside cxl-fmd, as by another
Fabric Manager or through another CCI. Each time the daemon is sent
`SIGUSR2`, the next one is made:

```json
"external": [
    { "switch": "switch_0", "vcs": 1, "vppb": 2, "action": "bind", "port": 3 },
    { "switch": "switch_0", "vcs": 1, "vppb": 3, "action": "bind", "port": 4,
      "ld": 1, "emit_event": false },
    { "switch": "switch_0", "vcs": 1, "vppb": 2, "action": "unbind" }
]
```

```bash
kill -USR2 $(pidof cxl-fmd)
```

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `switch` | string | **Required** | A switch of the topology |
| `vcs`, `vppb` | integer | 0 | The VCS ID and vPPB ID. vPPB 0 is the upstream port's, and is refused |
| `action` | string | **Required** | `bind` or `unbind` |
| `port` | integer | **Required** for `bind` | The physical port bound |
| `ld` | integer | - | The LD-ID, for a port with an MLD only, as Bind vPPB's LD ID is (Table 7-35) |
| `emit_event` | boolean | true | Keep a Binding Change in the switch's Informational log ("Successful bind and unbind operations generate events to the Informational Event Log", Table 7-80), and act on it as on one read from a switch. `false` changes the vPPB and nothing else: whether a switch records a bind made elsewhere in a log this FM reads, the specification does not say |
| `on_read` | boolean | false | The entry waits for no signal: it is made, with no record, when it is the next of the list and cxl-fmd next reads the switch's VCSs: for a request (a Connection `POST`, `DELETE` or `#Cxl.ForceUnbind`, a chunk `POST` or `DELETE`, a `PATCH` of a `Memory`, a security action or a `ScanMedia` that reads the switch, or a `ResetPPB` of a port with no MLD), or for a task that follows a bind or unbind. It stands for a change the switch has made that cxl-fmd has not read, which a mock, whose table is what cxl-fmd reads, cannot otherwise show. A signal while it is next is logged and changes nothing |

The vPPB is changed whatever it is now; nothing checks that the port or LD is
not bound elsewhere, so an entry can make a table a switch would not. One
for a vPPB the mock switch is binding or unbinding is logged and not made. A
signal with nothing left is logged and changes nothing. Outside mock mode,
`SIGUSR2` is not handled.

## Event Records

A switch, an SLD or an MLD can have records in its event logs, as Get Event
Records (0100h) would have returned them. They are served as the records
read from hardware are: see *Where cxl-fmd puts CXL event records* in
[Redfish-API.md](Redfish-API.md).

```json
"event_records": [
    { "log": "warning", "kind": "physical_switch",
      "timestamp_ns": 1763000000000000000, "data": "0400" },
    { "log": "failure", "kind": "general_media", "ld_id": 2 }
],
"event_log_overflow": {
    "failure": { "count": 3, "first_ns": 1763000003000000000,
                 "last_ns": 1763000004000000000 }
}
```

| Field | Description |
|-------|-------------|
| `log` | `informational`, `warning`, `failure`, `fatal`, or `dynamic_capacity` for a DCD's Dynamic Capacity Event Log |
| `kind` | `general_media`, `dram`, `memory_module`, `memory_sparing`, `physical_switch`, `virtual_switch`, `mld_port` or `dynamic_capacity`; or give `uuid`, the Event Record Identifier |
| `data` | The bytes of the record from offset 30h, in hex, up to 80 bytes |
| `timestamp_ns` | Nanoseconds since 1970; 0 or absent is no timestamp |
| `ld_id` | For an MLD: the record is about this LD (LD-ID Valid Flag). Without it, a record is about every LD |

A `dynamic_capacity` record is of kind `dynamic_capacity`, and one of the two
the FM is given (Table 8-229): its
`data` starts with the Dynamic Capacity Event Type, `04` (Add Capacity
Response) or `05` (Capacity Released), then the Validity Flags, then the Host
ID, two bytes little-endian, which must be the LD-ID of one of its LDs:
`"04000100"` is an Add Capacity Response from host 1. It is kept in that LD's
log. `ld_id` is not given: the Host ID names the LD.

cxl-fmd mocks do not yet accept a `dynamic_capacity` record on a Multi-Headed
DCD. The specification defines the record "for an LD-FAM DCD" (Section
8.2.10.2.1.6) and does not exclude one, but which LD-ID its Host ID carries on
a Multi-Headed device is unsettled (see [DCD-FM-API.md](DCD-FM-API.md)).

The identify block of an SLD can give `info_event_log_size`,
`warning_event_log_size`, `failure_event_log_size` and `fatal_event_log_size`.

## Complete Examples

### Single Direct-Attached SLD

A minimal configuration for a single 16GB persistent memory device:

```json
{
    "version": 1,
    "id": "single_sld",
    "description": "Single 16GB CXL SLD",

    "devices": [
        {
            "id": "cxl_mem0",
            "vendor_id": "0x8086",
            "device_id": "0x0d93",
            "serial_number": "0x0123456789abcdef",
            "component_type": 3,

            "identify_memory_device": {
                "fw_revision": "1.0.0",
                "total_capacity_mb": 16384,
                "persistent_capacity_mb": 16384
            },

            "health_info": {
                "health_status": 0,
                "media_status": 0,
                "life_used": 5,
                "temperature": 40
            }
        }
    ]
}
```

### Multi-Vendor Configuration

Testing interoperability with devices from different vendors:

```json
{
    "version": 1,
    "id": "multi_vendor",
    "description": "Mixed vendor CXL devices",

    "devices": [
        {
            "id": "samsung_cxl_0",
            "vendor_id": "0x144d",
            "device_id": "0xa80a",
            "serial_number": "0x53414d53554e4730",

            "identify_memory_device": {
                "fw_revision": "2.1.0",
                "total_capacity_mb": 32768,
                "persistent_capacity_mb": 32768
            }
        },
        {
            "id": "micron_cxl_0",
            "vendor_id": "0x1344",
            "device_id": "0xc301",
            "serial_number": "0x4d4943524f4e3030",

            "identify_memory_device": {
                "fw_revision": "3.0.1",
                "total_capacity_mb": 65536,
                "volatile_capacity_mb": 8192,
                "persistent_capacity_mb": 57344
            }
        }
    ]
}
```

### Degraded Device Scenarios

Testing health status to Redfish mapping:

```json
{
    "version": 1,
    "id": "health_test",
    "description": "Devices with various health states",

    "devices": [
        {
            "id": "healthy_device",
            "identify_memory_device": {
                "total_capacity_mb": 16384,
                "persistent_capacity_mb": 16384
            },
            "health_info": {
                "health_status": 0,
                "media_status": 0
            }
        },
        {
            "id": "maintenance_needed",
            "identify_memory_device": {
                "total_capacity_mb": 16384,
                "persistent_capacity_mb": 16384
            },
            "health_info": {
                "health_status": 1,
                "media_status": 0,
                "life_used": 80
            }
        },
        {
            "id": "critical_device",
            "identify_memory_device": {
                "total_capacity_mb": 16384,
                "persistent_capacity_mb": 16384
            },
            "health_info": {
                "health_status": 4,
                "media_status": 3,
                "life_used": 100,
                "dirty_shutdown_count": 50
            }
        }
    ]
}
```

### Switch-Attached Topology (Multi-VCS)

A CXL switch with multiple VCSs for multi-host access.

```json
{
    "version": 1,
    "id": "switched_fabric",
    "description": "CXL switch with VCS partitioning for two hosts",

    "switches": [
        {
            "id": "switch_0",
            "vendor_id": "0x8086",
            "device_id": "0x0e00",
            "max_vcs": 4,

            "ports": [
                { "port_number": 0, "type": "upstream", "link_status": "up", "_comment": "USP for VCS0/Host A" },
                { "port_number": 1, "type": "upstream", "link_status": "up", "_comment": "USP for VCS1/Host B" },
                { "port_number": 2, "type": "downstream", "link_status": "up", "conn_dev_type": "sld" },
                { "port_number": 3, "type": "downstream", "link_status": "up", "conn_dev_type": "sld" },
                { "port_number": 4, "type": "downstream", "link_status": "up", "conn_dev_type": "mld" }
            ],

            "vcs": [
                {
                    "_comment": "VCS0 for Host A - vPPB #0 is always USP",
                    "vcs_id": 0,
                    "state": 1,
                    "upstream_port_id": 0,
                    "vppbs": [
                        { "vppb_id": 0, "binding_status": "bound_physical_port", "bound_port_id": 0, "_comment": "USP" },
                        { "vppb_id": 1, "binding_status": "bound_physical_port", "bound_port_id": 2 },
                        { "vppb_id": 2, "binding_status": "bound_ld", "bound_port_id": 4, "bound_ld_id": 0 },
                        { "vppb_id": 3, "binding_status": "bound_ld", "bound_port_id": 4, "bound_ld_id": 1 }
                    ]
                },
                {
                    "_comment": "VCS1 for Host B - separate USP (port 1)",
                    "vcs_id": 1,
                    "state": 1,
                    "upstream_port_id": 1,
                    "vppbs": [
                        { "vppb_id": 0, "binding_status": "bound_physical_port", "bound_port_id": 1, "_comment": "USP" },
                        { "vppb_id": 1, "binding_status": "bound_physical_port", "bound_port_id": 3 },
                        { "vppb_id": 2, "binding_status": "bound_ld", "bound_port_id": 4, "bound_ld_id": 2 },
                        { "vppb_id": 3, "binding_status": "bound_ld", "bound_port_id": 4, "bound_ld_id": 3 }
                    ]
                }
            ]
        }
    ],

    "devices": [
        {
            "id": "dev_port2",
            "parent_switch": "switch_0",
            "parent_port": 2,
            "identify_memory_device": {
                "total_capacity_mb": 32768,
                "persistent_capacity_mb": 32768
            }
        },
        {
            "id": "dev_port3",
            "parent_switch": "switch_0",
            "parent_port": 3,
            "identify_memory_device": {
                "total_capacity_mb": 32768,
                "persistent_capacity_mb": 32768
            }
        },
        {
            "id": "mld_port4",
            "parent_switch": "switch_0",
            "parent_port": 4,
            "ld_count": 4,
            "identify_memory_device": {
                "total_capacity_mb": 131072,
                "persistent_capacity_mb": 131072
            }
        }
    ]
}
```

This example demonstrates:
- **Multiple USPs**: Port 0 for VCS0 (Host A), Port 1 for VCS1 (Host B)
- **vPPB Ordering**: vPPB #0 is always the USP in each VCS
- **VCS 0**: SLD on port 2 + MLD LD0/LD1 on port 4
- **VCS 1**: SLD on port 3 + MLD LD2/LD3 on port 4 (sharing physical port)
- **MLD Sharing**: Both hosts access same physical MLD via different LDs

### Multi-Headed Device (MHD)

A Multi-Headed Device (MHD) has multiple CXL upstream ports (heads), allowing multiple hosts to share the device's memory. Each head can present as SLD (single LD) or MLD (multiple LDs).

```json
{
    "version": 1,
    "id": "mhd_topology",
    "description": "Multi-Headed Device examples",

    "hosts": [
        { "id": "host0", "name": "Compute Node 0", "direct_attached": true },
        { "id": "host1", "name": "Compute Node 1", "direct_attached": true }
    ],

    "devices": [
        {
            "_comment": "MH-SLD: Each head presents as single-LD device",
            "id": "cxl_mhsld_0",
            "type": "MHD",
            "vendor_id": "0x8086",
            "device_id": "0x0d95",

            "num_heads": 2,

            "heads": [
                {
                    "head_id": 0,
                    "presentation": "SLD",
                    "lds": [0],
                    "max_link_width": 16,
                    "attached_host": "host0"
                },
                {
                    "head_id": 1,
                    "presentation": "SLD",
                    "lds": [1],
                    "attached_host": "host1"
                }
            ],

            "ld_pool": [
                { "pool_index": 0, "memory_size_mb": 16384, "qos_allocated_bw": 100 },
                { "pool_index": 1, "memory_size_mb": 16384, "qos_allocated_bw": 100 }
            ]
        },

        {
            "_comment": "MH-MLD: Each head presents as MLD with multiple LDs",
            "id": "cxl_mhmld_0",
            "type": "MHD",
            "vendor_id": "0x8086",
            "device_id": "0x0d96",

            "num_heads": 2,

            "heads": [
                {
                    "head_id": 0,
                    "presentation": "MLD",
                    "lds": [0, 1, 2, 3],
                    "attached_host": "host0",
                    "_comment": "Host 0 sees 4 LDs (LD-IDs 0-3)"
                },
                {
                    "head_id": 1,
                    "presentation": "MLD",
                    "lds": [4, 5],
                    "attached_host": "host1",
                    "_comment": "Host 1 sees 2 LDs (LD-IDs 0-1, mapped from pool 4-5)"
                }
            ],

            "ld_pool": [
                { "pool_index": 0, "memory_size_mb": 8192, "qos_allocated_bw": 100 },
                { "pool_index": 1, "memory_size_mb": 8192, "qos_allocated_bw": 75 },
                { "pool_index": 2, "memory_size_mb": 4096, "qos_allocated_bw": 50 },
                { "pool_index": 3, "memory_size_mb": 4096, "qos_allocated_bw": 50 },
                { "pool_index": 4, "memory_size_mb": 16384, "qos_allocated_bw": 100 },
                { "pool_index": 5, "memory_size_mb": 8192, "qos_allocated_bw": 75 }
            ]
        }
    ]
}
```

#### MHD Device Fields

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `type` | string | - | Must be `"MHD"` for multi-headed devices |
| `vendor_id` | string/int | 0 | PCI Vendor ID (hex string or integer) |
| `device_id` | string/int | 0 | PCI Device ID (hex string or integer) |
| `serial_number` | string/int | 0 | 64-bit device serial number |
| `num_heads` | integer | 2 | Number of active heads |
| `heads` | array | [] | Head configuration array |
| `ld_pool` | array | [] | LD pool configuration |
| `memory_granularity` | integer | 1 | Memory granularity (256MB units) |
| `pool_capacity_mb` | integer | sum of `ld_pool` sizes | The Memory Size the LD Pool CCI answers Get LD Info (5400h) with, which the MemoryDomain is. Without it the domain is the sum of the pool LD allocations, as for a device that does not answer 5400h there |
| `qos_telemetry_capability` | integer | 0 | QoS telemetry capability bitmask |
| `qos_control` | object | - | QoS control settings (see QoS Control section) |
| `qos_status` | object | - | QoS status metrics (see QoS Status section) |
| `cel_commands` | array | defaults | Supported CCI commands (see CEL section) |
| `health_info` | object | healthy | Device-level health (default for pool LDs) |

#### Head Fields

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `head_id` | integer | array index | Head identifier (0 to num_heads-1) |
| `presentation` | string | "SLD" | How head appears to host: "SLD" or "MLD" |
| `lds` | array | [] | Pool indices of LDs mapped to this head |
| `max_link_width` | integer | 16 | Maximum link width (lanes) |
| `negotiated_link_width` | integer | 16 | Negotiated link width |
| `attached_host` | string | - | Host ID connected to this head directly (see the note) |

**Note:** A head that is on no switch port has a direct-attached Connection
only when `attached_host` names its host: that host with the pool LDs
mapped to the head (`lds`). A head with neither `attached_host` nor
`parent_switch`/`parent_port` has no Connection, which `--check` warns of,
and a `POST` of a Connection to its LDs is 400. Which host or switch port a
head is on is something only a mock topology can say: no CXL command maps a
head's Port Number to either.

#### LD Pool Fields

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `pool_index` | integer | array index | Pool index (0 to total_lds-1) |
| `memory_size_mb` | integer | 0 | Total memory size in MiB |
| `volatile_capacity_mb` | integer | 0 | Volatile memory capacity in MiB |
| `persistent_capacity_mb` | integer | memory_size_mb | Persistent memory capacity in MiB |
| `qos_allocated_bw` | integer | 100 | Allocated bandwidth percentage (0-100) |
| `qos_limit_bw` | integer | 100 | Bandwidth limit percentage (0-100) |
| `health_info` | object | inherited | Per-LD health override (optional) |

**Note:** If neither `volatile_capacity_mb` nor `persistent_capacity_mb` is specified, all memory defaults to persistent.

#### MHD Presentation Types

- **MH-SLD (Multi-Head SLD)**: Each head presents a single LD to its attached host. There is a 1:1 mapping between heads and LDs.

- **MH-MLD (Multi-Head MLD)**: Each head presents as an MLD with multiple LDs. Each LD in the pool can be mapped to at most one head. The `visible_ld_id` (what the host sees) is derived from the order in the head's `lds` array.

- **Mixed**: A device can have some heads presenting as SLD and others as MLD.

#### Switch-Attached MHD

A head is a CXL port of the device (CXL r4.0 Section 2.5), so a Multi-Headed device behind a switch has each head on a port of its own: each head gives its `parent_switch` and `parent_port`, and the device gives neither. A head that presents an SLD is on a port whose `conn_dev_type` is `"sld"` and is bound as a whole, with `bound_physical_port`. `unit/unit-switch-mhsld.json` is the shipped example.

```json
{
    "switches": [{
        "id": "switch_0",
        "ports": [
            { "port_number": 0, "type": "upstream", "link_status": "up" },
            { "port_number": 1, "type": "upstream", "link_status": "up" },
            { "port_number": 2, "type": "downstream", "link_status": "up", "conn_dev_type": "sld" },
            { "port_number": 3, "type": "downstream", "link_status": "up", "conn_dev_type": "sld" }
        ],
        "vcs": [
            {
                "vcs_id": 0,
                "upstream_port_id": 0,
                "vppbs": [
                    { "vppb_id": 0, "binding_status": "bound_physical_port", "bound_port_id": 0 },
                    { "vppb_id": 1, "binding_status": "bound_physical_port", "bound_port_id": 2 }
                ]
            },
            {
                "vcs_id": 1,
                "upstream_port_id": 1,
                "vppbs": [
                    { "vppb_id": 0, "binding_status": "bound_physical_port", "bound_port_id": 1 },
                    { "vppb_id": 1, "binding_status": "bound_physical_port", "bound_port_id": 3 }
                ]
            }
        ]
    }],
    "devices": [{
        "id": "mhd_0",
        "type": "MHD",
        "num_heads": 2,
        "heads": [
            { "head_id": 0, "presentation": "SLD", "lds": [0],
              "parent_switch": "switch_0", "parent_port": 2 },
            { "head_id": 1, "presentation": "SLD", "lds": [1],
              "parent_switch": "switch_0", "parent_port": 3 }
        ],
        "ld_pool": [
            { "pool_index": 0, "memory_size_mb": 8192 },
            { "pool_index": 1, "memory_size_mb": 8192 }
        ]
    }]
}
```

Key points for switch-attached MHD:
- Each VCS represents a host connection via its upstream port
- A head that presents an SLD is bound to a vPPB as a whole port: here head 0 (pool LD 0) to VCS 0 and head 1 (pool LD 1) to VCS 1
- A head that presents an MLD would be bound by LD, and the LD-IDs at a head are "relative to that head" (Section 2.5.1), not pool LD indices. Such a head on a switch port is refused when the file is loaded; see [mock/README.md](../mock/README.md)

### Multi-Logical Device (MLD)

A device exposing multiple logical devices with per-LD memory allocation, QoS settings, and health status:

```json
{
    "version": 1,
    "id": "mld_config",
    "description": "Multi-Logical Device with 4 LDs",

    "devices": [
        {
            "id": "cxl_mld_0",
            "vendor_id": "0x8086",
            "device_id": "0x0d94",

            "identify_memory_device": {
                "fw_revision": "2.0.0",
                "total_capacity_mb": 131072,
                "persistent_capacity_mb": 131072
            },

            "health_info": {
                "health_status": 0,
                "media_status": 0
            },

            "logical_devices": [
                {
                    "ld_id": 0,
                    "memory_size_mb": 65536,
                    "qos_allocated_bw": 100,
                    "qos_limit_bw": 100
                },
                {
                    "ld_id": 1,
                    "memory_size_mb": 32768,
                    "qos_allocated_bw": 75,
                    "qos_limit_bw": 100
                },
                {
                    "ld_id": 2,
                    "memory_size_mb": 16384,
                    "qos_allocated_bw": 50,
                    "qos_limit_bw": 75,
                    "health_info": {
                        "health_status": 1,
                        "media_status": 0
                    }
                },
                {
                    "ld_id": 3,
                    "memory_size_mb": 16384,
                    "qos_allocated_bw": 25,
                    "qos_limit_bw": 50,
                    "health_info": {
                        "health_status": 0,
                        "media_status": 2
                    }
                }
            ]
        }
    ]
}
```

This example demonstrates:
- **Host-bindable LDs**: All LDs (LD-0 through LD-3) can be bound to hosts via vPPB
- **Asymmetric memory allocation**: LDs have different sizes (64GB, 32GB, 16GB, 16GB)
- **QoS tiering**: Different bandwidth allocations per LD
- **Per-LD health**: LD2 has Warning health, LD3 has Degraded state

## Redfish Mapping Reference

### CXL Health Status → Redfish Health

| CCI health_status | Redfish Health |
|-------------------|----------------|
| 0 (no flags) | OK |
| Bit 0 or 1 set | Warning |
| Bit 2 set | Critical |

### CXL Media Status → Redfish State

| CCI media_status | Redfish State |
|------------------|---------------|
| 0 (Normal) | Enabled |
| 1 (Not Ready) | Starting |
| 2 (Write Persistency Lost) | Degraded |
| 3 (All Data Lost) | UnavailableOffline |
| 4 (Write Persistency Loss in the Event of Power Loss) | Degraded |
| 5 to 9 (write persistency or all data may be lost) | Degraded |
| Reserved (0Ah and up) | Degraded (cxl-fmd's choice) |

### Device Type → Semantics Supported

| Condition | CXL Semantics |
|-----------|---------------|
| Type 3 Device | CXLio (always) |
| total_capacity > 0 | CXLmem |

## Validation

A topology is read strictly and checked against CXL r4.0, and refused if it
is not valid: see [mock/README.md](../mock/README.md) and *Mock Topologies*
in [testing.md](testing.md), and `cxl-fmd --mock FILE --check`. For example,
capacities are multiples of 256 MB and "Total Capacity shall be greater than
or equal to the sum of Volatile Only Capacity and Persistent Only Capacity"
(Table 8-309); what is left over is partitionable capacity. Checks that are
cxl-fmd's own, not the specification's, are labelled `cxl-fmd consistency` or
`cxl-fmd limit` when they fail.

## Future Extensions

The following features are planned for future releases:

- **Dynamic Capacity events**: Simulated host acceptance of pending extents
- **Event Injection**: Simulate device events and errors
- **Port-Based Routing (PBR)**: Full PBR fabric topologies. Whose each PBR switch is can be described (*PBR Switches*); so can port PIDs, links between Fabric Ports and the PID binding of a Downstream ES VCS, and faults of Configure PID Binding; routing tables cannot yet

## References

- CXL Specification
- DMTF Redfish CXLLogicalDevice Schema
- DMTF Redfish VirtualCXLSwitch Schema
- DMTF Redfish Resource.State and Resource.Health Enums

# CXL Fabric Manager Daemon (cxl-fmd)

cxl-fmd provides a DMTF Redfish API for managing CXL memory fabrics. It exposes CXL switches, Type 3 memory devices (SLDs, MLDs, and Multi-Headed Devices), Virtual CXL Switch (VCS) configurations, and host-to-device connections as standard Redfish resources. This allows orchestration systems and management tools to discover, monitor, and configure CXL infrastructure using the same interfaces they use for other datacenter resources.

The daemon discovers CXL topology by issuing CCI commands over MCTP or kernel ioctl interfaces. A mock mode enables development and testing against simulated topologies without requiring CXL hardware.

## Building

### Prerequisites

- Meson >= 0.60.0
- Ninja
- GCC or Clang with C17 support
- libmicrohttpd
- jansson (JSON library)
- libcxlmi

### Build Instructions

```bash
# Configure
meson setup build

# Build
meson compile -C build

# Install (optional)
sudo meson install -C build
```

Installing also installs the manual page, `cxl-fmd(8)`. To read it from the
source tree: `man -l man/cxl-fmd.8`.

### Build Options

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `tests` | feature | auto | Enable test suite |
| `validator` | feature | auto | Run the DMTF validators over the mock topologies (see [docs/testing.md](docs/testing.md)) |
| `config_file` | string | (empty) | The configuration file read when `--config` names none; empty is `cxl-fmd.conf` in `sysconfdir` (`/etc/cxl-fmd.conf` for a prefix of `/usr`) |

```bash
# Enable tests explicitly
meson setup build -Dtests=enabled
```

## Usage

### Basic Usage

```bash
# Start with default settings (MCTP discovery, port 8080)
./build/cxl-fmd

# Specify port
./build/cxl-fmd --port 8081

# Enable verbose logging
./build/cxl-fmd -v      # INFO level
./build/cxl-fmd -vv     # DEBUG level

# Use ioctl interface instead of MCTP
./build/cxl-fmd --ioctl
```

### Mock Mode

For development and testing without CXL hardware:

```bash
./build/cxl-fmd --mock mock/single-sld.json
```

See [docs/mock-topology.md](docs/mock-topology.md) for available topologies and the mock JSON schema.

### Configuration File

cxl-fmd reads its settings from a JSON file, then from the command line,
which overrides them. The file is the one `--config FILE` (`-C`) names
(the last, if it is given more than once), or else `cxl-fmd.conf` in the
system configuration directory of the build (`/etc/cxl-fmd.conf` for a
prefix of `/usr`; `cxl-fmd --help` prints it). A default file that is not
there is no configuration; with `--mock`, it is not read at all unless
`--config` is given. The file is read once, at start, and never written:
what is kept across restarts is in the state directory.

Each member of the object is a setting named as its long option, without
the dashes, and checked as that option is:

```json
{
    "port": 8080,
    "state-dir": "/var/lib/cxl-fmd",
    "pbr-manage": true,
    "fm-pid": "0x010"
}
```

- A number is a JSON integer, or a string as on the command line (so a PID
  can be written in hexadecimal); a flag is `true` or `false`, and `false`
  is the flag not given. `lock-file` and `state-dir` must be absolute.
- `mock`, `check`, `config`, `help` and `version` are command-line options
  only. Any other key that is not a setting, a value of the wrong type or
  out of range, a key given twice and a file that is not JSON are refused,
  with the file and the key in the message.
- A flag set in the file cannot be cleared from the command line; `-m` or
  `-i` on the command line replace the file's transports. The checks
  across options (`--pbr-manage` without `--fm-pid`, for one) are made on
  the two together.
- The file is refused unless it is a regular file (a link to one is
  followed), owned by root or by the user cxl-fmd runs as, and writable
  by neither its group nor others: it can turn on `--pbr-manage`, and names
  the lock file, which cxl-fmd truncates.
- `cxl-fmd -C FILE -M mock/single-sld.json -c` checks a file without
  touching any device.

[docs/cxl-fmd.conf.example](docs/cxl-fmd.conf.example) names every setting,
with its default or a safe value; it is installed as
`share/doc/cxl-fmd/cxl-fmd.conf.example`, never into `/etc`. See
`cxl-fmd(8)`, CONFIGURATION FILE.

### Command Line Options

| Option | Short | Description |
|--------|-------|-------------|
| `--port PORT` | `-p` | HTTP port (default: 8080) |
| `--mock FILE` | `-M` | Use mock topology from JSON file |
| `--check` | `-c` | Check that the topology is a valid CXL fabric, report, and exit |
| `--config FILE` | `-C` | Read the settings of FILE in place of the default configuration file (see [Configuration File](#configuration-file)); a FILE that is not there is an error; given more than once, the last is read |
| `--mctp` | `-m` | Enable MCTP device scanning |
| `--ioctl` | `-i` | Enable ioctl device scanning |
| `--event-poll SECS` | `-e` | Read the event logs every SECS seconds, 0 to 86400 (default: 10, 0 disables) |
| `--rescan SECS` | `-r` | Look for new devices every SECS seconds, 0 to 86400 (default: 30, 0 disables) |
| `--threads N` | `-N` | Serve requests on N threads, 1 to 256 (default: 8). Requests that only read run together; a change runs alone |
| `--allow-mctp-restricted` | | Send Set Partition Info, Scan Media and the security commands as MCTP messages, tunnelled ones too. Without it they are refused (409): CXL r4.0 Table 8-308 note 4. Only when no host drives the devices (see [docs/Redfish-API.md](docs/Redfish-API.md#commands-restricted-on-mctp)) |
| `--lock-file PATH` | | Exit if another cxl-fmd holds PATH, else hold it while running (default: `cxl-fmd.lock` in `$RUNTIME_DIRECTORY`, or in `/run/cxl-fmd`; none with `--mock` unless given). This fences one host only (see [docs/Redfish-API.md](docs/Redfish-API.md#known-gaps), item 15) |
| `--state-dir DIR` | | Keep the operation journal in DIR, so that a bind, unbind, memory chunk change or Dynamic Capacity add or release under way when cxl-fmd stops is taken up again when it starts (default: `$STATE_DIRECTORY`, or `/var/lib/cxl-fmd`; none with `--mock` unless given). Each such command waits for one sync of the journal; if it cannot be written, the request is `503` and nothing is sent (see [docs/Redfish-API.md](docs/Redfish-API.md#operations-under-way-across-a-restart)) |
| `--pbr-manage` | | Manage PBR switches: register as their primary Fabric Manager, which cannot be undone (CXL r4.0 Table 8-304 has no operation that gives a registration up), and write to them. Without it a PBR fabric is only read. Needs `--fm-pid`, except with `--mock`; ignored with `--check`. The UUID cxl-fmd registers with is drawn once and kept in `fm-uuid` in the state directory; it is read at every start, and a file that does not hold a UUID stops the start. A PBR switch that has no primary Fabric Manager is claimed, on an endpoint of its own or behind a switch cxl-fmd reads, through that switch (Claim Ownership, with the PID it has, or the lowest free PID of `--pbr-pids` if it has none); one whose PID is in use elsewhere is not, and one with another primary Fabric Manager is only observed (see [docs/Redfish-API.md](docs/Redfish-API.md#known-gaps), item 15). With an operation journal too, the routes, port PIDs and PID bindings of its own PBR switches are written (Set DRT, Configure PID Assignment, and Configure PID Binding for `#Cxl.BindPID` and `#Cxl.UnbindPID`) |
| `--fm-pid PID` | | The PID of this Fabric Manager, 0x000 to 0xffe (decimal, or hexadecimal after `0x`); 0xfff is reserved |
| `--pbr-pids FIRST-LAST` | | Assign PIDs of FIRST to LAST only (default: 0x001-0xffe); a range given cannot hold the FM PID. A switch with no PID is assigned the lowest one not seen in use, and that no DPID Routing Table cxl-fmd reads has a valid entry for, when it is claimed, and so is each port of its own PBR switches that has none (Configure PID Assignment), once no switch is left to find, claim or route |
| `--no-pbr` | | Send no PBR command at all, not even to see whether a switch is a PBR switch |
| `--pbr-isl-latency-ns N` | | The latency of an Inter-Switch Link, 1 to 1000000 ns: a PID binding whose latency is not given (`#Cxl.BindPID`) is given the number of ISLs of its path times N. Without it the latency has to be given |
| `--verbose` | `-v` | Log debug messages too |
| `--help` | `-h` | Show help message |
| `--version` | `-V` | Show version |

## Redfish API

cxl-fmd implements (currently a subset of) the DMTF Redfish API focused on CXL memory device management.
See [docs/Redfish-API.md](docs/Redfish-API.md) for the complete API reference.

### Service Root

```
GET /redfish/v1/
```

Returns the Redfish service root with links to available resource collections.

### Supported Resources

| Resource | URI Pattern | Description |
|----------|-------------|-------------|
| Service Root | `/redfish/v1` | API entry point |
| OData Service Document | `/redfish/v1/odata` | OData resource listing |
| Metadata | `/redfish/v1/$metadata` | EDMX schema references |
| **Chassis** | | |
| Chassis Collection | `/redfish/v1/Chassis` | CXL devices as chassis |
| Chassis | `/redfish/v1/Chassis/{id}` | Individual device |
| PCIeDevices | `/redfish/v1/Chassis/{id}/PCIeDevices` | PCIe device collection |
| PCIeDevice | `/redfish/v1/Chassis/{id}/PCIeDevices/{dev}` | PCIe device details |
| CXLLogicalDevices | `.../PCIeDevices/{dev}/CXLLogicalDevices` | Logical device collection |
| CXLLogicalDevice | `.../CXLLogicalDevices/{ld}` | Logical device with memory info and DCD actions |
| MemoryRegions | `.../CXLLogicalDevices/{ld}/MemoryRegions` | Dynamic capacity regions seen by the LD's host (PATCH) |
| MemoryRegion | `.../MemoryRegions/{region}` | DC region configuration and extent links |
| MemoryExtents | `.../PCIeDevices/{dev}/MemoryExtents` | Dynamic capacity extents of every host of the device (DELETE releases from that extent's host; for an extent of a sharable tag, all of that host's extents with the tag) |
| MemoryExtent | `.../MemoryExtents/{ext}` | Extent offset, size, tag, FM reference |
| MemoryDomains | `/redfish/v1/Chassis/{id}/MemoryDomains` | Memory domain collection |
| MemoryDomain | `.../MemoryDomains/{dom}` | Memory domain details |
| MemoryChunks | `.../MemoryDomains/{dom}/MemoryChunks` | Memory chunk collection (POST/DELETE) |
| MemoryChunk | `.../MemoryChunks/{chunk}` | Individual memory chunk |
| **Fabrics** | | |
| Fabric Collection | `/redfish/v1/Fabrics` | CXL fabric collection |
| Fabric | `/redfish/v1/Fabrics/CXL` | CXL fabric resource |
| Switch Collection | `/redfish/v1/Fabrics/CXL/Switches` | CXL switches |
| Switch | `.../Switches/{sw}` | Individual switch with CXL properties |
| Port Collection | `.../Switches/{sw}/Ports` | Switch ports (USP/DSP) |
| Port | `.../Ports/{port}` | Port details with link status |
| PortMetrics | `.../Ports/{port}/Metrics` | Port metrics with QoS status |
| VCS Collection | `.../Switches/{sw}/VCSs` | Virtual CXL Switches |
| VCS | `.../VCSs/{vcs}` | VCS with state and vPPB link |
| vPPB Collection | `.../VCSs/{vcs}/VPPBs` | Virtual PPBs in VCS |
| vPPB | `.../VPPBs/{vppb}` | vPPB binding status and target |
| Endpoint Collection | `/redfish/v1/Fabrics/CXL/Endpoints` | CXL endpoints (hosts and devices) |
| Endpoint | `.../Endpoints/{ep}` | Endpoint with connected entity |
| Connection Collection | `/redfish/v1/Fabrics/CXL/Connections` | One per vPPB binding of a host's VCS to a memory device, whoever made it, and per direct-attached link; POST binds a vPPB |
| Connection | `.../Connections/{conn}` | Connection with initiator/target endpoints; DELETE unbinds, `Actions/Oem/Cxl.ForceUnbind` forces the unbind |
| Zone Collection | `/redfish/v1/Fabrics/CXL/Zones` | CXL zones (per VCS) |
| Zone | `.../Zones/{zone}` | Zone with endpoint membership |
| **Systems** | | |
| Systems Collection | `/redfish/v1/Systems` | Host systems |
| System | `/redfish/v1/Systems/{host}` | Host system with MemoryDomains link |
| System MemoryDomains | `.../Systems/{host}/MemoryDomains` | Host-visible memory domains |
| **Other** | | |
| Managers | `/redfish/v1/Managers` | Empty collection (TODO) |
| Sessions | `/redfish/v1/SessionService/Sessions` | Empty session collection |

### Example Requests

```bash
# Get service root
curl http://localhost:8080/redfish/v1/

# List all chassis (CXL devices)
curl http://localhost:8080/redfish/v1/Chassis

# Get specific device
curl http://localhost:8080/redfish/v1/Chassis/cxl_mem0

# Get CXL logical device with memory size
curl http://localhost:8080/redfish/v1/Chassis/cxl_mem0/PCIeDevices/cxl_mem0/CXLLogicalDevices/0

# Get memory domain
curl http://localhost:8080/redfish/v1/Chassis/cxl_mem0/MemoryDomains/cxl_mem0_domain0

# List CXL switches (requires switch topology)
curl http://localhost:8080/redfish/v1/Fabrics/CXL/Switches

# Get switch with VCS info
curl http://localhost:8080/redfish/v1/Fabrics/CXL/Switches/cxl_switch_0

# List switch ports
curl http://localhost:8080/redfish/v1/Fabrics/CXL/Switches/cxl_switch_0/Ports

# Get Virtual CXL Switches
curl http://localhost:8080/redfish/v1/Fabrics/CXL/Switches/cxl_switch_0/VCSs

# Get vPPB bindings for a VCS
curl http://localhost:8080/redfish/v1/Fabrics/CXL/Switches/cxl_switch_0/VCSs/0/VPPBs
```

### More Example Requests

These are multi-step workflows, each run against the mock topology it names.
Every ID is read from the service, not typed in. Task IDs and the IDs of new
memory chunks have a random part that changes each time cxl-fmd starts, so
yours will differ from the ones shown. cxl-fmd sends no `ETag`, so the only
`If-Match` that can hold is `*` ("only if it is still there"). Any entity tag
is `412` ([Conditional Requests](docs/Redfish-API.md#conditional-requests)).
Query options that start with `$` (`$expand`, `$select`, `$top`, `$skip`,
`$filter`) are `501`. Collections always come back whole, so filter and page
with jq.

#### Bind an LD to a host, then unbind it

Find an unbound vPPB and an LD that no Connection targets, then POST a
Connection from the host to the LD
([Creating Connections](docs/Redfish-API.md#creating-connections-post)).

```bash
./build/cxl-fmd --mock mock/switch-attached.json
B=http://localhost:8080

# vPPBs of VCS 0 and their binding status: 7 and 8 are Unbound
for v in $(curl -s $B/redfish/v1/Fabrics/CXL/Switches/cxl_switch_0/VCSs/0/VPPBs | jq -r '.Members[]."@odata.id"'); do
  curl -s $B$v | jq -c '{VPPBId, BindingStatus}'; done

# LD Endpoints that no Connection targets: cxl_switch0_mld_ld2, cxl_switch0_mld_ld3
TARGETED=$(curl -s $B/redfish/v1/Fabrics/CXL/Connections | jq -r '.Members[]."@odata.id"' |
  while read c; do curl -s $B$c; done | jq -s '[.[].Links.TargetEndpoints[]?."@odata.id"]')
curl -s $B/redfish/v1/Fabrics/CXL/Endpoints | jq -r --argjson t "$TARGETED" \
  '.Members[]."@odata.id" | select(test("_ld[0-9]+$")) | select(. as $e | $t | index($e) | not)'

cat > bind.json <<'EOF'
{"Links": {"InitiatorEndpoints": [{"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/cxl_switch_0_host0"}],
           "TargetEndpoints":    [{"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/cxl_switch0_mld_ld2"}]}}
EOF
curl -s -i -X POST -H 'Content-Type: application/json' -d @bind.json $B/redfish/v1/Fabrics/CXL/Connections
```

```
HTTP/1.1 201 Created
Location: /redfish/v1/Fabrics/CXL/Connections/cxl_switch_0_vcs0_vppb7_p4_ld2

{"Id": "cxl_switch_0_vcs0_vppb7_p4_ld2", "ConnectionType": "Memory",
 "MemoryChunkInfo": [{"MemoryChunk": {"@odata.id": ".../cxl_switch0_mld_ld2_chunk"},
                      "AccessCapabilities": ["Read", "Write"], "AccessState": "Optimized"}],
 "Oem": {"Cxl": {..., "Origin": "Service"}},
 "Actions": {"Oem": {"#Cxl.ForceUnbind": {"target": ".../Actions/Oem/Cxl.ForceUnbind"}}}, ...}
```

cxl-fmd took the lowest unbound vPPB (7), which now reads `BoundLD`. The host
has a new MemoryDomain,
`/redfish/v1/Systems/cxl_switch_0_host0/MemoryDomains/cxl_switch_0_vcs0_vppb7_p4_ld2`.
Sending the same POST again returns `200` with the same `Location`, so a retry
is safe.

```bash
# Managed unbind (Unbind vPPB, Simulate Managed Hot-Remove): 204, then GET is 404
C=$(curl -s $B/redfish/v1/Fabrics/CXL/Connections | jq -r '.Members[]."@odata.id" | select(endswith("_ld2"))')
curl -s -i -X DELETE $B$C

# Forced unbind (Simulate Surprise Hot-Remove) of a binding found at start-up
# (Oem.Cxl.Origin "Discovered"), through the action the Connection advertises: 204
C=/redfish/v1/Fabrics/CXL/Connections/cxl_switch_0_vcs0_vppb5_p4_ld1
A=$(curl -s $B$C | jq -r '.Actions.Oem."#Cxl.ForceUnbind".target')
curl -s -i -X POST $B$A
```

A Connection cannot be PATCHed (`405`, `Allow: GET, DELETE`).

On `mock/multi-host-vcs.json`, asking for an LD that another host holds is
`409` `ResourceInUse` ("The device or logical device is bound, or being bound,
to another vPPB"). The error does not say which host holds it. To move the LD:

1. Find its Connection by running
   `jq 'select(.Links.TargetEndpoints[]."@odata.id" | endswith("/mld0_ld0"))'`
   over the Connections. It finds `cxl_switch_0_vcs0_vppb3_p5_ld0`.
2. DELETE that Connection (`204`).
3. POST again for the new host. This returns `201`, with
   `Location: .../Connections/cxl_switch_0_vcs1_vppb4_p5_ld0`.

#### Bind in the background: 202, a Task and its monitor

A switch that binds in the background answers `202` with a Task. The
`Location` header is the task monitor, not the Connection
([Binds and unbinds in the background](docs/Redfish-API.md#binds-and-unbinds-in-the-background)).

```bash
./build/cxl-fmd --mock mock/background-bind.json
B=http://localhost:8080

curl -s -i -X POST -H 'Content-Type: application/json' $B/redfish/v1/Fabrics/CXL/Connections -d '
{"Links": {"InitiatorEndpoints": [{"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/switch_0_host1"}],
           "TargetEndpoints":    [{"@odata.id": "/redfish/v1/Fabrics/CXL/Endpoints/mld_0_ld1"}]},
 "MemoryChunkInfo": [{"MemoryChunk": {"@odata.id": "/redfish/v1/Chassis/mld_0/MemoryDomains/mld_0_domain0/MemoryChunks/mld_0_ld1_chunk"},
                      "AccessCapabilities": ["Read", "Write"], "AccessState": "Optimized"}]}' > post.out; cat post.out
M=$(grep -i '^Location:' post.out | awk '{print $2}' | tr -d '\r')

# Poll the monitor until it is no longer 202
while :; do s=$(curl -s -o mon.json -w '%{http_code}' $B$M)
  echo "$s $(jq -c '{TaskState,PercentComplete}' mon.json)"; [ "$s" != 202 ] && break; sleep 0.4; done
curl -s $B${M/TaskMonitors/Tasks} | jq '{TaskState, TaskStatus, Messages, Links}'
```

```
HTTP/1.1 202 Accepted
Location: /redfish/v1/TaskService/TaskMonitors/e7267f83-1

{"@odata.id": "/redfish/v1/TaskService/Tasks/e7267f83-1", "Id": "e7267f83-1",
 "Name": "Bind vPPB", "TaskState": "Running", "PercentComplete": 0, ...,
 "Links": {"CreatedResources": [{"@odata.id": "/redfish/v1/Fabrics/CXL/Connections/switch_0_vcs1_vppb1_p4_ld1"}]}}

202 {"TaskState":"Running","PercentComplete":0}
...
202 {"TaskState":"Running","PercentComplete":50}
201 {"TaskState":null,"PercentComplete":null}

{"TaskState": "Completed", "TaskStatus": "OK",
 "Messages": [{"MessageId": "Base.1.24.Success", "Message": "The vPPB is bound"}],
 "Links": {"CreatedResources": [{"@odata.id": "/redfish/v1/Fabrics/CXL/Connections/switch_0_vcs1_vppb1_p4_ld1"}]}}
```

While the bind runs:

- The Connection reads `Starting`, with `AccessState` `Transitioning`.
- The vPPB reads `Busy`.
- The same POST returns `202` with the same Task.

When the bind is done, the monitor answers as the POST would have: `201`,
with the Connection as the body and `Location` set to the Connection. The
`null`s in the last poll line show that this body is no longer a Task. The
Task stays `Completed` under `/redfish/v1/TaskService/Tasks`.

A DELETE works the same way: `202`, an "Unbind vPPB" Task, then `204` from
the monitor. The switch runs one background command at a time. A second
bind, DELETE or ForceUnbind sent in the meantime is `503`, so resubmit it
later. For a second bind, the message is "The switch cannot bind now; try
again".

#### Reclaim and re-provision MLD capacity with memory chunks

Every mock domain starts fully allocated. A domain has no free-capacity
property: free capacity is `MemorySizeMiB` minus the sum of its chunks' sizes
([Creating Memory Chunks](docs/Redfish-API.md#creating-memory-chunks-post)).

```bash
./build/cxl-fmd --mock mock/mld-device.json
B=http://localhost:8080
freecap() { size=$(curl -s $B$1 | jq .MemorySizeMiB)
  used=$(curl -s $B$1/MemoryChunks | jq -r '.Members[]."@odata.id"' |
         while read c; do curl -s $B$c | jq .MemoryChunkSizeMiB; done | jq -s add)
  echo "MemorySizeMiB=$size allocated=$used free=$((size - used))"; }

D=$(curl -s $B/redfish/v1/Chassis/cxl_mld_0/MemoryDomains | jq -r '.Members[0]."@odata.id"')
LD=/redfish/v1/Chassis/cxl_mld_0/PCIeDevices/cxl_mld_0/CXLLogicalDevices/3
freecap $D                                # MemorySizeMiB=131072 allocated=131072 free=0

# Reclaim LD 3 (Set LD Allocations to 0): 204, LD 3 MemorySizeMiB 0, free=32768
curl -s -i -X DELETE $B$(curl -s $B$LD | jq -r '.Links.MemoryChunks[0]."@odata.id"')

# Give it 8 GiB back, naming the LD by its CXLLogicalDevice
curl -s -i -X POST -H 'Content-Type: application/json' $B$D/MemoryChunks \
  -d "$(jq -nc --arg ld $LD '{MemoryChunkSizeMiB: 8192, Links: {CXLLogicalDevices: [{"@odata.id": $ld}]}}')"
```

```
HTTP/1.1 201 Created
Location: /redfish/v1/Chassis/cxl_mld_0/MemoryDomains/cxl_mld_0_domain0/MemoryChunks/cxl_mld_0_domain0_chunkc1d046a2-0

{"Id": "cxl_mld_0_domain0_chunkc1d046a2-0", "MemoryChunkSizeMiB": 8192, "AddressRangeType": "PMEM",
 "InterleaveSets": [{"Memory": {"@odata.id": "/redfish/v1/Chassis/cxl_mld_0/Memory/cxl_mld_0_ld3"}, ..., "SizeMiB": 8192}],
 "Links": {"CXLLogicalDevices": [{"@odata.id": ".../CXLLogicalDevices/3"}]}, ...}
```

You can also name the LD by its Memory:
`{"InterleaveSets": [{"Memory": {"@odata.id": ".../Memory/cxl_mld_0_ld3"}, "SizeMiB": 4096}]}`.
This is also `201`, and it brings LD 3 to 12288 MiB.

Two sizes are refused:

- A size that would make the LD's total not a multiple of the domain's
  `MemoryChunkIncrementMiB` (1024 MiB here, so 1536 for example) is `400`
  `PropertyValueError`.
- A size larger than the free capacity is `409` `ResourceExhaustion`. This
  includes a size larger than the whole domain.

On a Multi-Headed device ([MHD Memory Model](docs/Redfish-API.md#mhd-memory-model)),
a DELETE of a chunk that a Connection holds is `409` `ResourceInUse`, and
nothing is sent. For example, `cxl_mhmld_0_ld4_chunk` on `mock/mhd-device.json`
is refused this way.

#### Reconfigure a Dynamic Capacity region, then add capacity to it

Set DC Region Configuration is processed only while the region holds no
capacity, so release its extents first
([Set DC Region Configuration](docs/DCD-FM-API.md#set-dc-region-configuration-5602h)).

```bash
./build/cxl-fmd --mock mock/dcd-device.json
B=http://localhost:8080
D=/redfish/v1/Chassis/cxl_dcd0/PCIeDevices/cxl_dcd0; R=$D/CXLLogicalDevices/0/MemoryRegions/0
curl -s $B$D | jq -c '.CXLDevice.DynamicCapacity.MemoryBlockSizesSupported'
# [{"RegionNumber":0,"BlockSizeMiB":[256,512,1024]},{"RegionNumber":1,"BlockSizeMiB":[256]}]

curl -s -i -X PATCH -H 'Content-Type: application/json' -d '{"BlockSizeMiB": 1024, "SanitizeOnRelease": false}' $B$R
# 409 Conflict, ResourceInUse: "Region has extents allocated; release them before reconfiguring"

# Release the region's extent (Initiate Dynamic Capacity Release), only if it still exists
E=$(curl -s $B$R | jq -r '.MemoryExtents[0].ExtentLink."@odata.id"')
M=$(curl -s -i -X DELETE -H 'If-Match: *' $B$E | grep -i '^Location:' | awk '{print $2}' | tr -d '\r')
until c=$(curl -s -o mon.json -w '%{http_code}' $B$M); [ $c != 202 ]; do sleep 1; done; echo $c   # 204
curl -s $B${M/TaskMonitors/Tasks} | jq -c '{Name, TaskState, TaskStatus, Messages: [.Messages[].Message]}'
# {"Name":"Dynamic Capacity Release","TaskState":"Completed","TaskStatus":"OK",
#  "Messages":["The host released the capacity: 4096 MiB, in 1 extent(s)"]}

curl -s -i -X PATCH -H 'Content-Type: application/json' -d '{"BlockSizeMiB": 1024, "SanitizeOnRelease": false}' $B$R
# 200 OK with the body {}: GET the region to see the change
curl -s $B$R | jq -c '{BlockSizeMiB, SanitizeOnRelease, ExtentsCount}'
# {"BlockSizeMiB":1024,"SanitizeOnRelease":false,"ExtentsCount":0}

# Add 2 GiB (a multiple of the new block size), taking the action target from the LD
ADD=$(curl -s $B$D/CXLLogicalDevices/0 | jq -r '.Actions."#CXLLogicalDevice.DynamicCapacityAdd".target')
M=$(curl -s -i -X POST -H 'Content-Type: application/json' $B$ADD \
      -d '{"Policy":"Contiguous","RegionNumber":0,"Length":2048,"Tag":"6f1a2c3e-0000-4000-8000-0000000000b1"}' |
    grep -i '^Location:' | awk '{print $2}' | tr -d '\r')
until c=$(curl -s -o mon.json -w '%{http_code}' $B$M); [ $c != 202 ]; do sleep 1; done; echo $c   # 200
for e in $(curl -s $B${M/TaskMonitors/Tasks} | jq -r '.Links.CreatedResources[]."@odata.id"'); do
  curl -s $B$e | jq -c '{Id, ExtentOffsetMiB, ExtentSizeMiB, Tag}'; done
# {"Id":"ext_0_400000000","ExtentOffsetMiB":16384,"ExtentSizeMiB":2048,"Tag":"6f1a2c3e-0000-4000-8000-0000000000b1"}
```

A block size or sanitize setting that the region does not support is `400`.
Examples are `BlockSizeMiB` 2048 on region 0, or `SanitizeOnRelease` `true`
on region 1. When an add is done, the monitor answers `200`. Its body is
`{"error": {"code": "Base.1.24.Success", "message": "The host accepted the capacity added: 2048 MiB, in 1 extent(s)", ...}}`.
This is a success message, but it comes in the error envelope. If the host
accepts less than was asked, the Task is still `Completed`, with `TaskStatus`
`Warning`. Extent IDs come from the LD and the DPA, so the new extent reuses
the ID of the released one
([Tasks of an add or a release](docs/DCD-FM-API.md#tasks-of-an-add-or-a-release)).

#### Share tagged capacity with several hosts

Add the capacity once to the first host. Then give the same Tag to the other
hosts with `EnableSharedAccess`, without a `Length`. Each host gets its own
extent in its own DPA space. Region 2 of this mock starts at 32768 MiB on
every host, so all three extents have the same offset.

```bash
./build/cxl-fmd --mock mock/dcd-shared-perhost.json
B=http://localhost:8080
D=/redfish/v1/Chassis/cxl_perhost_mld0/PCIeDevices/cxl_perhost_mld0
TAG=6f1a2c3e-0000-4000-8000-0000000000e1
add() { curl -s -i -X POST -H 'Content-Type: application/json' \
          $B$D/CXLLogicalDevices/$1/Actions/CXLLogicalDevice.DynamicCapacityAdd -d "$2" | head -1; }
add 0 "{\"Policy\":\"Free\",\"RegionNumber\":2,\"Length\":1024,\"Tag\":\"$TAG\"}"           # 202
add 1 "{\"Policy\":\"EnableSharedAccess\",\"RegionNumber\":2,\"Tag\":\"$TAG\"}"             # 202
add 2 "{\"Policy\":\"EnableSharedAccess\",\"RegionNumber\":2,\"Tag\":\"$TAG\"}"             # 202
# (once each Task's monitor has stopped answering 202)
curl -s $B$D | jq -c --arg t $TAG '.Oem.Cxl.DynamicCapacityTags.Tags[] | select(.Tag==$t) | {AcceptedLDs, PendingLDs}'
# {"AcceptedLDs":[0,1,2],"PendingLDs":[]}
for l in 0 1 2; do curl -s $B$D/CXLLogicalDevices/$l/MemoryRegions/2 | jq -r '.MemoryExtents[].ExtentLink."@odata.id"' |
  while read e; do curl -s $B$e | jq -c '{Id, ExtentOffsetMiB, ExtentSizeMiB}'; done; done
# {"Id":"ext_0_800000000","ExtentOffsetMiB":32768,"ExtentSizeMiB":1024}
# {"Id":"ext_1_800000000","ExtentOffsetMiB":32768,"ExtentSizeMiB":1024}
# {"Id":"ext_2_800000000","ExtentOffsetMiB":32768,"ExtentSizeMiB":1024}
```

A DELETE of one of these extents is a Tag-based release from that host only.
For example, deleting `ext_1_800000000` starts a "Dynamic Capacity Release"
Task with `Policy` `TagBased` and `HostId` 1, and its monitor then answers
`204`. Hosts 0 and 2 keep their extents, and the Tag's `AcceptedLDs` becomes
`[0,2]`.

`EnableSharedAccess` is refused in three cases:

- It names a region other than the one the holders have: `400`.
- It goes to a host that already has the Tag: `400`.
- It goes to a host whose LD is still in the Tag's `PendingLDs`: `409`
  `ResourceInUse`, and nothing is sent. Tag `...c2` with LD 1 is an example
  in this mock.

#### Set a master passphrase and erase an LD

Security commands are restricted on MCTP. Without `--allow-mctp-restricted`,
an LD advertises no `Actions`, and every such request is `409`
([Commands restricted on MCTP](docs/Redfish-API.md#commands-restricted-on-mctp),
[Security actions](docs/Redfish-API.md#security-actions)).

```bash
./build/cxl-fmd --mock mock/mld-device.json --allow-mctp-restricted
B=http://localhost:8080
LD=$(curl -s $B/redfish/v1/Chassis/cxl_mld_0/PCIeDevices/cxl_mld_0/CXLLogicalDevices | jq -r '.Members[]."@odata.id" | select(endswith("/2"))')
curl -s $B$LD | jq -r '.Actions | keys[]'
# #CXLLogicalDevice.DisablePassphrase ... .FreezeSecurityState .PassphraseSecureErase .SetPassphrase .Unlock

T=$(curl -s $B$LD | jq -r '.Actions."#CXLLogicalDevice.SetPassphrase".target')
curl -s -i -X POST -H 'Content-Type: application/json' $B$T \
  -d '{"PassphraseType":"Master","Passphrase":"","NewPassphrase":"fabric-admin-master"}'       # 200, {}
T=$(curl -s $B$LD | jq -r '.Actions."#CXLLogicalDevice.PassphraseSecureErase".target')
curl -s -i -X POST -H 'Content-Type: application/json' $B$T \
  -d '{"PassphraseType":"Master","Passphrase":"fabric-admin-master"}'                          # 200, {}
```

With `--allow-mctp-restricted`, parameters are checked before anything is
sent. These are `400`:

- A `PassphraseType` other than `User` or `Master`.
- `Master` on `Unlock`.
- A passphrase over 32 bytes.

Without the option, even these requests are `409`. An LD whose Command
Effects Log does not list the command is `501` `ActionNotSupported`, for
example the LD of `mock/single-sld.json`. The mock does not model security
state, so the LD's Memory resource
(`/redfish/v1/Chassis/cxl_mld_0/Memory/cxl_mld_0_ld2`) does not change: its
`SecurityStates` stays `{"UserPassphraseAttemptCountReached":false,"MasterPassphraseAttemptCountReached":false}`.

#### Triage: event records and health across the fabric

A switch's records are in a LogService of its Chassis. A memory device's
records are in the `Log` of each of its CXLLogicalDevices
([Where cxl-fmd puts CXL event records](docs/Redfish-API.md#where-cxl-fmd-puts-cxl-event-records)).

```bash
./build/cxl-fmd --mock mock/event-logs.json
B=http://localhost:8080
LOG=$(curl -s $B/redfish/v1/Chassis/cxl_switch_0 | jq -r '.LogServices."@odata.id"' |
      xargs -I{} curl -s $B{} | jq -r '.Members[0]."@odata.id"')
curl -s $B$LOG/Entries | jq -r '.Members[] | select(.Severity != "OK") |
  [.Id, .Severity, .Message, (.Links.OriginOfCondition."@odata.id" // "-")] | @tsv'
# 2  Warning   vPPB 4 of VCS 1: binding change                    /redfish/v1/Fabrics/CXL/Switches/cxl_switch_0/VCSs/1/VPPBs/4
# 3  Warning   MLD port 5: correctable error message received     /redfish/v1/Fabrics/CXL/Switches/cxl_switch_0/Ports/cxl_switch_0_dsp5
# 4  Critical  Event record 12345678-9abc-def0-1234-56789abcdef0  -
```

A record about a whole MLD is copied to every LD's log. In this mock, each LD
of `mld0` has a copy of a "Memory Module Event Record". A
`LogService.ClearLog` of LD 2's `DeviceLog` (`204`) leaves the copies in the
other LDs' logs. The action's target is in the log's `Actions`.

Health comes from Get Health Info, not from event records
([Status from Get Health Info](docs/Redfish-API.md#status-from-get-health-info)).
For example, `dev0` has a record with `CXLEntryType` `Fatal`, and its Chassis
still reads `Health` `OK`.

To list every unhealthy device and why, stop the first daemon, because it
holds the port. Then run:

```bash
./build/cxl-fmd --mock mock/degraded-device.json
B=http://localhost:8080
curl -s $B/redfish/v1/Chassis | jq -r '.Members[]."@odata.id"' | while read c; do curl -s $B$c; done |
  jq -r 'select(.Status.Health != "OK" or .Status.State != "Enabled") |
    [.Id, .Status.State, .Status.Health, ([.Status.Conditions[]?.MessageId | ltrimstr("CxlHealth.1.0.")] | join(","))] | @tsv'
# cxl_media_not_ready         Starting            OK
# cxl_write_persistency_lost  Degraded            Warning   WritePersistencyLost
# cxl_hw_replacement_needed   Enabled             Critical  HardwareReplacementNeeded
# cxl_performance_degraded    Enabled             Warning   PerformanceDegraded
# cxl_maintenance_needed      Enabled             Warning   MaintenanceNeeded
# cxl_all_data_lost           UnavailableOffline  Critical  MaintenanceNeeded,HardwareReplacementNeeded,AllDataLost
```

The MessageIds are in cxl-fmd's own registry, `/redfish/v1/Registries/CxlHealth`.

### Response Headers

All JSON responses include:
- `Content-Type: application/json; charset=utf-8`
- `OData-Version: 4.0`

XML metadata responses include:
- `Content-Type: application/xml; charset=utf-8`
- `OData-Version: 4.0`

### CXL to Redfish Mapping

The Health Status and Media Status fields are those of Get Health Info (CXL
r4.0 Table 8-315). Which Redfish value each is given is cxl-fmd's mapping,
the same in every view of a device; a Media Status other than 00h and 01h
raises Health too (03h `Critical`, any other `Warning`), and a device whose
Get Health Info failed has no Health. It is read again on the `--rescan`
timer and after a record in the device's Warning, Failure or Fatal Event
Log. See "Status from Get Health Info" in docs/Redfish-API.md.

#### Health Status

| CXL CCI health_status | Redfish Health |
|-----------------------|----------------|
| 0 (no flags) | OK |
| Bit 0 (Maintenance Needed), 1 (Performance Degraded) or 3 (Memory Capacity Degraded) set | Warning |
| Bit 2 set (Hardware Replacement Needed) | Critical |

#### Media Status

| CXL CCI media_status | Redfish State |
|----------------------|---------------|
| 0 (Normal) | Enabled |
| 1 (Not Ready) | Starting |
| 2 (Write Persistency Lost) | Degraded |
| 3 (All Data Lost) | UnavailableOffline |
| 4 (Write Persistency Loss in the Event of Power Loss) | Degraded |
| 5 to 9 (write persistency or all data may be lost) | Degraded |
| Reserved (0Ah and up) | Degraded (cxl-fmd's choice) |

## Mock Topology

The mock system allows testing without CXL hardware by defining device configurations in JSON files. Mock devices respond with the same data fields as real CXL CCI commands.

See [docs/mock-topology.md](docs/mock-topology.md) for the complete mock topology language reference.

### Quick Example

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
            "identify_memory_device": {
                "fw_revision": "1.0.0",
                "total_capacity_mb": 16384,
                "persistent_capacity_mb": 16384
            },
            "health_info": {
                "health_status": 0,
                "media_status": 0
            }
        }
    ]
}
```

### MLD Configuration

Multi-Logical Devices support per-LD memory allocation and health status:

```json
{
    "id": "cxl_mld_0",
    "ld_count": 4,
    "identify_memory_device": {
        "total_capacity_mb": 131072,
        "persistent_capacity_mb": 131072
    },
    "logical_devices": [
        { "ld_id": 0, "memory_size_mb": 32768, "qos_allocated_bw": 100 },
        { "ld_id": 1, "memory_size_mb": 32768, "qos_allocated_bw": 75 },
        { "ld_id": 2, "memory_size_mb": 32768, "qos_allocated_bw": 50 },
        { "ld_id": 3, "memory_size_mb": 32768, "qos_allocated_bw": 25 }
    ]
}
```

## Testing

See [docs/testing.md](docs/testing.md) for comprehensive testing documentation including QEMU-based hardware emulation tests. `scripts/qemu/qemu-mctp-test.sh --pbr` runs cxl-fmd against a QEMU PBR switch (`cxl-pbr-switch`, not in QEMU upstream): only observed, then claimed with `--pbr-manage`.

### Quick Start

```bash
# Run all tests (builds if needed)
meson test -C build

# Run with verbose output
meson test -C build -v

# Run specific test suite
meson test -C build --suite redfish    # Quick endpoint tests
meson test -C build --suite api        # Full API tests
meson test -C build --suite security   # Fuzzing and adversarial tests
meson test -C build --suite unit       # discovery-tests and its PBR fabric simulator, the mock topologies, the man page, the docs, and 7 attachment/device combinations
meson test -C build --suite validator  # DMTF schema and protocol validation
```

### Standalone Validator

The [DMTF Redfish Service Validator](https://github.com/DMTF/Redfish-Service-Validator) is an official conformance tool that checks Redfish implementations against DMTF schemas. It crawls all resources exposed by the service and validates that JSON payloads conform to schema definitions, required properties are present, and navigation links resolve correctly.

```bash
# Run validator manually with verbose daemon output
python scripts/run_redfish_validator.py --verbose

# Test specific topology
python scripts/run_redfish_validator.py --mock-topology mock/mld-device.json

# Save validator logs
python scripts/run_redfish_validator.py --output-dir ./logs
```

The [DMTF Redfish-Protocol-Validator](https://github.com/DMTF/Redfish-Protocol-Validator) checks the protocol of DSP0266: methods, request and response headers, status codes and the security requirements. `meson test -C build --suite validator` runs it over every mock topology (`tests/test_protocol_validator.py`); what it reports that cxl-fmd does not meet, because authentication, sessions and TLS are deferred, is listed in [docs/testing.md](docs/testing.md).

## Dynamic Capacity

Type 3 devices that implement the FM-API DCD Management command set (CXL r4.0 Section 7.6.7.6) are exposed through the Redfish model DSP8010 2026.1 introduced. DSP0288 does not cover these commands yet; the mapping cxl-fmd implements is specified in [docs/DCD-FM-API.md](docs/DCD-FM-API.md).

```bash
./build/cxl-fmd --mock mock/dcd-device.json

# Device capabilities (Get DCD Info)
curl -s http://localhost:8080/redfish/v1/Chassis/cxl_dcd0/PCIeDevices/cxl_dcd0 | jq .CXLDevice.DynamicCapacity

# Regions a host sees, and the extents on the device
curl -s http://localhost:8080/redfish/v1/Chassis/cxl_dcd0/PCIeDevices/cxl_dcd0/CXLLogicalDevices/0/MemoryRegions/0
curl -s http://localhost:8080/redfish/v1/Chassis/cxl_dcd0/PCIeDevices/cxl_dcd0/MemoryExtents

# Add 1 GiB to region 0 (Initiate Dynamic Capacity Add): 202 and a Task,
# which is Completed once the host is seen to have the capacity; GET the
# Location the answer gives (its task monitor) to learn what the host took
curl -s -i -X POST http://localhost:8080/redfish/v1/Chassis/cxl_dcd0/PCIeDevices/cxl_dcd0/CXLLogicalDevices/0/Actions/CXLLogicalDevice.DynamicCapacityAdd \
  -H 'Content-Type: application/json' \
  -d '{"Policy": "Free", "RegionNumber": 0, "Length": 1024, "Tag": "6f1a2c3e-0000-4000-8000-0000000000aa"}'

# Release it again (Initiate Dynamic Capacity Release): a Task too
curl -s -i -X POST http://localhost:8080/redfish/v1/Chassis/cxl_dcd0/PCIeDevices/cxl_dcd0/CXLLogicalDevices/0/Actions/CXLLogicalDevice.DynamicCapacityRelease \
  -H 'Content-Type: application/json' \
  -d '{"Policy": "TagBased", "Tag": "6f1a2c3e-0000-4000-8000-0000000000aa", "Length": 1024, "ForcedRemoval": false, "SanitizeOnRelease": true}'
```

## Limitations

The following CXL features are not yet supported:
- **Port-Based Routing (PBR)**: PBR fabric management and Global Fabric-Attached Memory Devices. A PBR switch is told from one that is not, and only observed unless its primary Fabric Manager has cxl-fmd's UUID: found so, or, with `--pbr-manage`, claimed when it has no primary Fabric Manager, and assigned a PID if it has none. Of its own PBR switch it reads the link partner of each PBR link, the PID targets, the routing table descriptors and the PID binding of each Downstream ES VCS (Get PID Binding), and serves the first two: `LinkPartnerReceived`, `LinkPartnerTransmit` and the connected switch port of a `Port`, and `CXL/PIDTargetList` of a `Switch`. A Downstream ES VCS, one whose USP ID is a Fabric Port, makes no host: it has the host of the Host ES VCS whose vPPB is bound to it by PID, once that vPPB is resolved to it from the two halves of the binding, and its bound vPPBs are then Connections of that host; a binding that two VCSs may be the far end of is left unresolved. A mock topology gives the binding of a Downstream ES VCS with `"pid_binding"`. The PBR switches behind it are found by the Link Partner ID a port received, asked who they are through it (Fabric Crawl Out, no more than two layers of tunnelling), and read if they are its own as well, by their PID where the routing tables of the fabric carry it; with `--pbr-manage` one of them that has no primary Fabric Manager is claimed through the switch it is behind, and nothing is sent through a switch that is not its own. With `--pbr-manage` and an operation journal, the routes of a switch behind another are written (Set DRT), far side first, so that it is reached by its PID: an entry that is valid already is kept where it works, one for a PID another component has too is never written, and each Set DRT is recorded in the journal first. With them too, each Fabric Port, Host Edge Port and Downstream Edge Port of its own PBR switches that has no PID is assigned one (Configure PID Assignment, recorded in the journal first, and the targets read again after it). A discovery or re-scan with nothing else to do then brings the routing tables of its own switches that are reached to the routes of the whole fabric, far side first: the PIDs of the switches, of their edge ports and Fabric Ports, and its own; what is there already is read and left, so a fabric that is as it is to be is not written, and an entry for a PID another component has too is never written. The event logs of a switch behind another are read and cleared along its path on the `--event-poll` timer (it sends cxl-fmd no notification), and a bind or unbind on it is followed along the path; neither is done for a switch that is no longer where it was found. With `--pbr-manage` and an operation journal, a vDSP of a Host ES VCS is bound to a Downstream ES VCS of another of its switches, and unbound, with the actions `#Cxl.BindPID` and `#Cxl.UnbindPID`: Configure PID Binding (5706h), one command to each switch, each recorded in the journal first; the latency and bandwidth of the path are given, or computed (`--pbr-isl-latency-ns`). With `--pbr-manage` and an operation journal, a Connection of a host and a device on another of its PBR switches binds the device (Bind vPPB, along that switch's path) into the Downstream ES VCS of that switch that is bound by PID to the host's VCS; none is made on a switch that is not its own, not reached or not read whole, nor while that binding is being made or undone or is over an Inter-Switch Link that is down. Deleting one unbinds it (Unbind vPPB) only with `--pbr-manage` and an operation journal, on a switch of its own, reached and read whole. An Inter-Switch Link that goes down is reported: its two switches are served with `ISLDown`, a switch no longer reached is served as `Unreachable` and sent nothing, and a vPPB and a Downstream ES VCS whose PID binding is on it have the Health Warning and the Condition `PIDBindingISLDown`. Without `--pbr-manage` that is all, and no PID binding is made while it is down. With `--pbr-manage` and an operation journal it is resolved: the bindings on it are listed, the routes are written round it far side first, an entry for a PID that has no route left (a fabric cut in two) is made Invalid on the switches still reached and nothing is sent past the cut, then each binding on it is unbound with Configure PID Binding, the vDSP first, then the Downstream ES VCS, each recorded in the journal first. Up again, the link is left out of the routes for a few re-scans, more each time it went down again, then each entry the routes with it change is made Invalid before the reconcile writes them, so that no closed loop of forwarding dependencies is ever written. Each re-scan asks its own switches first who their primary Fabric Manager is and which PID they have (Identify PBR Component): one another Fabric Manager has taken is only observed from then on, and nothing more is written to it or sent through it; one that has none, as after a reset, is claimed again with `--pbr-manage`, with the PID it had if that is free; one whose PID is another is routed by it. A PID that two of its own switches have is made the one's alone with Claim Ownership, Update PID, recorded in the journal first.
- **Removal of devices**: a switch records a change of a port's link or slot status in a Physical Switch Event Record (CXL r4.0 Table 7-79). cxl-fmd reads a switch's event logs every `--event-poll` seconds (default 10) and when the switch sends an MCTP Event Notification, which libcxlmi receives, or cxl-fmd with wildcard sockets of its own before Linux 6.17; the ports that Physical Switch Event Records name are read again, and the records cleared. The whole fabric is looked at again every `--rescan` seconds (default 30), which is also what finds new endpoints. New ports, devices that have appeared on a port, new VCSs and new endpoints are added. A device on a switch port is removed when the port reports no device, or one of another kind, in its place, with its LDs, memory domains and chunks: that rule is cxl-fmd's, as the specification does not say what a port reports after a removal. A connection to it goes once its vPPB is read as unbound, as for the LDs of an MLD removed by surprise: "The switch will automatically unbind any existing LD bindings" (Section 7.6.6.8). One whose vPPB stays bound stands as `Absent` until it is deleted; that the vPPB of an SLD's port stays bound is cxl-fmd's assumption, as of such a removal Section 7.6.6.7 says only that "the FM can be notified but is not involved" (see [docs/Redfish-API.md](docs/Redfish-API.md#when-a-device-is-removed)). The managed hot-removal of an MLD, in which "The FM unbinds each assigned LD with the Unbind vPPB command as it receives notifications from each host" (Section 7.6.6.7), is not carried out, and removal is not decided from the port's presence detect (see Known Gaps there). A port whose link is down and that still reports its device keeps it. A directly attached device, and a Multi-Headed device, are not removed: they stay until cxl-fmd is restarted. On hardware, which host or switch port each head of a Multi-Headed device is plugged into is not discovered
- **Dynamic Capacity events**: the FM-side DC event log is drained every `--event-poll` seconds (default 10) and early on MCTP Event Notification (received by libcxlmi, or by cxl-fmd with wildcard sockets of its own before Linux 6.17), so a host's extents and the tag list can lag the host's response by up to one interval on devices or transports without notifications. A host whose read failed, after a record that named it was cleared or after a command, is read again on every tick until a read completes, and so is a tag list that could not be read, on devices whose DC event log is the host's too (cxl-fmd's choice); with `--event-poll 0` they are not read again until a record or a command reads them. No extent is shown pending: the Pending Reference Bitmap (5608h) is per tag, and an add a host has not answered shows only in the `PCIeDevice`'s `Oem/Cxl/DynamicCapacityTags` (`PendingLDs`). An add or a release is a Redfish `Task` that ends on what the host's extents and the tag list show: while one runs, its host is read on every tick, and with `--event-poll 0` it moves only when something else reads that host. Each host's extents are its own, at its own DPAs, and capacity hosts share is one extent of each with the same Tag; see Comments 2, 4 and 5 of [docs/DCD-FM-API.md](docs/DCD-FM-API.md)

## References

- [CXL Specification 4.0](https://www.computeexpresslink.org/spec-landing) (section and table numbers in this repository are r4.0's)
- [DMTF Redfish Specification](https://www.dmtf.org/standards/redfish)
- [DMTF Redfish CXL Schemas](https://redfish.dmtf.org/schemas/)
- [DMTF DSP0288 CXL to Redfish Mapping](https://www.dmtf.org/dsp/DSP0288)
- [libcxlmi Documentation](https://github.com/computexpresslink/libcxlmi)

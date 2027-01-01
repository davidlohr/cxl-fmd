/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * CXL Fabric Manager Daemon
 *
 * Core data structures and function declarations for managing
 * CXL devices via Redfish APIs.
 */

#ifndef CXL_FMD_H
#define CXL_FMD_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <pthread.h>
#include <time.h>
#include <limits.h>
#include <sys/types.h>

#include <libcxlmi.h>
#include <microhttpd.h>
#include <jansson.h>

#include "generated/enums/resource.h"
#include "generated/enums/cxl_logical_device.h"
#include "generated/enums/pcie_device.h"

/*
 * Branch hints. A mock topology (--mock) is for development and tests: the
 * branches that only it takes are the unlikely ones.
 */
#define likely(x)	__builtin_expect(!!(x), 1)
#define unlikely(x)	__builtin_expect(!!(x), 0)

/* The number of elements of array @a */
#define ARRAY_SIZE(a)	(sizeof(a) / sizeof((a)[0]))

/* Milliseconds of CLOCK_MONOTONIC */
static inline int64_t fmd_mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/*
 * Forward declarations
 */
struct fmd_ctx;
struct fmd_mock_fabric;
struct fmd_component;
struct fmd_fabric;
struct fmd_switch;
struct fmd_port;
struct fmd_vcs;
struct fmd_vppb;
struct fmd_sld;
struct fmd_mld;
struct fmd_ld;
struct fmd_mem_domain;
struct fmd_mem_chunk;
struct fmd_host;
struct fmd_mhd;
struct fmd_head;
struct fmd_dcd_info;
struct fmd_dc_region;
struct fmd_dc_extent;

/*
 * Logging
 */
enum fmd_log_level {
	FMD_LOG_ERROR = 0,
	FMD_LOG_WARN,
	FMD_LOG_INFO,
	FMD_LOG_DEBUG,
};

void fmd_log(struct fmd_ctx *ctx, enum fmd_log_level level,
	     const char *fmt, ...) __attribute__((format(printf, 3, 4)));

#define fmd_err(ctx, ...)   fmd_log(ctx, FMD_LOG_ERROR, __VA_ARGS__)
#define fmd_warn(ctx, ...)  fmd_log(ctx, FMD_LOG_WARN, __VA_ARGS__)
#define fmd_info(ctx, ...)  fmd_log(ctx, FMD_LOG_INFO, __VA_ARGS__)
#define fmd_dbg(ctx, ...)   fmd_log(ctx, FMD_LOG_DEBUG, __VA_ARGS__)

/*
 * String length limits
 */
#define FMD_MAX_ID_LEN 64   /* Max length for component IDs */
/*
 * The boot id: 8 hex characters drawn at random when cxl-fmd starts
 * (struct fmd_topology), in each Task's Id ("{boot}-{n}") and each POSTed
 * chunk's ("{domain}_chunk{boot}-{n}"), so that an Id of an earlier run
 * names nothing in this one (cxl-fmd's choice)
 */
#define FMD_BOOT_ID_LEN 9
#define FMD_TASK_ID_LEN 24

/*
 * CXL Component Types (matches identify.component_type)
 */
#define CXL_COMPONENT_SWITCH         0x00
#define CXL_COMPONENT_TYPE3          0x03
#define CXL_COMPONENT_GFD            0x04

/*
 * CXL capacity unit conversion (CCI uses 256MB granularity)
 */
#define CXL_CAPACITY_UNIT  (256ULL * 1024 * 1024)

/*
 * Message Payload limits, CXL r4.0 Section 8.2.10.1. A component takes
 * requests of up to its Maximum Supported Message Size (Identify, Table
 * 8-216) and limits its responses to its Response Message Limit (Table
 * 8-218). Both are 2^n bytes, from 256 to 1024. A command with a list in
 * either direction is asked a part at a time so that neither is exceeded.
 *
 * A tunnelled command is carried in the payload of another, after a tunnel
 * header and its own 12-byte CCI message header (Figure 7-19). The tunnel
 * header of a Tunnel Management Command (5300h) is 4 bytes (Table 7-39),
 * and that of a Fabric Crawl Out (5701h) is 6 (Table 7-115).
 */
#define FMD_CCI_MSG_MIN          256
#define FMD_CCI_MSG_HDR          12
#define FMD_CCI_TUNNEL_HDR       4	/* 5300h */
#define FMD_CCI_CRAWL_OUT_HDR    6	/* 5701h */

/*
 * A PBR ID (PID) is 12 bits. "PID FFFh is reserved and is used to indicate
 * that a transaction should be processed locally" (CXL r4.0 Section
 * 7.7.6.5), and it is what a PID field holds when no PID is assigned
 * (Tables 7-122 and 8-303).
 */
#define FMD_PID_MASK   0x0FFF
#define FMD_PID_NONE   0x0FFF
/* the PIDs cxl-fmd assigns when --pbr-pids does not say (its choice) */
#define FMD_PBR_PID_FIRST 0x001
#define FMD_PBR_PID_LAST  0xFFE

/*
 * The PIDs that are in use, one bit for each of the 4096: see
 * fmd_pbr_pid_map() for where they are taken from. Nothing of it is kept:
 * the components hold their PIDs, and the map is made of what they say
 * each time one is to be assigned.
 */
struct fmd_pid_map {
	uint64_t used[(FMD_PID_MASK + 1) / 64];
};

static inline void fmd_pid_use(struct fmd_pid_map *map, uint16_t pid)
{
	pid &= FMD_PID_MASK;
	map->used[pid / 64] |= 1ULL << (pid % 64);
}

static inline bool fmd_pid_used(const struct fmd_pid_map *map, uint16_t pid)
{
	pid &= FMD_PID_MASK;
	return map->used[pid / 64] & (1ULL << (pid % 64));
}

/*
 * The lowest PID of @first to @last that @map does not have, which then
 * has it: the same PIDs for the same fabric, whenever it is asked.
 * FMD_PID_NONE if there is none; never FFFh otherwise, whatever @last is
 * ("Attempting to register or assign a PID of FFFh shall result in an
 * Invalid Input failure return code", CXL r4.0 Section 8.2.10.8.2).
 */
uint16_t fmd_pid_alloc(struct fmd_pid_map *map, uint16_t first, uint16_t last);

/*
 * How many layers of tunnelling a request may have. Each hop of a path is
 * one layer. "Components shall terminate the processing of a request that
 * includes more than two layers of tunneling" (Fabric Crawl Out, Section
 * 7.7.13.2), and a Multi-Headed device does so past three (Tunnel
 * Management Command, Section 7.6.7.3.1).
 */
#define FMD_PBR_MAX_LAYERS 2
#define FMD_MHD_MAX_LAYERS 3

/*
 * How much one pass of fmd_pbr_sync() sends to find the switches behind
 * those it reads, counted in commands: each may wait for the endpoint's
 * timeout, and the pass holds the fabric lock. Its own are counted as they
 * are sent: an Identify along a path (FMD_PBR_COST_IDENTIFY), and the
 * Identify PBR Component of a switch that is found (FMD_PBR_COST_PROBE).
 * Reading a switch that is this FM's is counted as FMD_PBR_COST_READ
 * whatever it takes: its CEL, 5700h, 5100h, and at least one each of 5101h,
 * 5702h, 5703h and 5707h, of which one that fails ends the reading. A step
 * is begun while something of the budget is left, and then finished. The
 * numbers are cxl-fmd's choice: the specification gives none.
 */
#define FMD_PBR_PASS_BUDGET   64
#define FMD_PBR_COST_IDENTIFY 1
#define FMD_PBR_COST_PROBE    1
#define FMD_PBR_COST_READ     8

/*
 * libcxlmi copies as many list entries into a response as the device says
 * it returned, which need not be as many as were asked for. Every response
 * whose entry count is a single byte gets room for the most that byte can
 * hold, and no more entries are read from it than were requested.
 */
#define FMD_CCI_LIST_MAX   UINT8_MAX
#define FMD_CCI_LIST_CLAMP(count, asked) \
	do { if ((count) > (asked)) (count) = (asked); } while (0)
#define CXL_TO_BYTES(x)    ((x) * CXL_CAPACITY_UNIT)
#define FMD_MIB            (1024ULL * 1024)

/*
 * Maximum Logical Devices per MLD
 */
#define FMD_MAX_LD_COUNT 16

/*
 * Multi-Headed Device (MHD) limits. These are cxl-fmd's own: CXL r4.0 sets
 * none on the number of heads or on the size of the LD pool, which "may
 * support more than 16 LDs" (Section 2.5.1). Of a device with more, only
 * these many are kept.
 */
#define FMD_MAX_HEADS    8      /* Max heads per MHD */
#define FMD_MAX_LD_POOL  64     /* Max LDs in MHD pool (can exceed 16) */

/*
 * Dynamic Capacity Device (DCD) limits (CXL r4.0 Section 7.6.7.6)
 */
#define FMD_MAX_DC_REGIONS 8      /* DC regions per host */
#define FMD_DC_TAG_LEN     16     /* Extent tag is a 16-byte UUID */
#define FMD_DC_LD_BITMAP_BYTES 32  /* LD 0..255 in the 5608h bitmaps (Table 7-78) */
#define FMD_DC_MAX_HOST_ID 255    /* highest Host ID those bitmaps can name */
#define FMD_DC_REGION_NONE 0xFF   /* extent lies in no region of its host */

/*
 * Hash table size for component lookup
 */
#define FMD_HASH_BUCKETS 256

/*
 * Component Type System
 * Hierarchical tree model for CXL topology:
 *
 *   fmd_fabric (Root)
 *   ├── fmd_switch
 *   │   └── fmd_port (DSP) → fmd_sld or fmd_mld; or a head of an fmd_mhd
 *   │       (port->head, not a child)
 *   ├── fmd_sld/fmd_mld (direct-attached)
 *   │   └── fmd_mem_domain
 *   │       └── fmd_mem_chunk
 *   └── fmd_mhd (multi-headed device)
 *       ├── fmd_head (0..N heads/ports)
 *       ├── fmd_ld (0..M pool LDs)
 *       └── fmd_mem_domain
 *
 * MLD/MHD children:
 *   fmd_mld or fmd_mhd
 *   ├── fmd_ld (0..N logical devices)
 *   ├── fmd_head (MHD only: CXL ports to hosts)
 *   └── fmd_mem_domain
 *
 * fmd_ld serves both MLD and MHD:
 * - Child of fmd_mld: traditional MLD LD (ld_id is what host sees)
 * - Child of fmd_mhd: LD pool entry (ld_id is pool index; visible_ld_id is
 *   the head-local LD-ID a host sees, FMD_LD_NONE when not known)
 */

/*
 * Component type enumeration
 */
enum fmd_component_type {
	FMD_COMPONENT_ROOT = 0,      /* Fabric root */
	FMD_COMPONENT_SWITCH,        /* CXL Switch */
	FMD_COMPONENT_PORT,          /* Switch DSP (downstream port) */
	FMD_COMPONENT_SLD,           /* Type 3 Single Logical Device */
	FMD_COMPONENT_MLD,           /* Type 3 Multi-Logical Device */
	FMD_COMPONENT_LD,            /* Logical Device (child of MLD) */
	FMD_COMPONENT_MHD,           /* Multi-Headed Device */
	FMD_COMPONENT_HEAD,          /* Head on MHD (CXL port) */
	FMD_COMPONENT_DOMAIN,        /* Memory Domain */
	FMD_COMPONENT_CHUNK,         /* Memory Chunk */
	FMD_COMPONENT_HOST,          /* Host system (initiator) */
	FMD_COMPONENT_DC_REGION,     /* DC region (per host, child of SLD/LD) */
	FMD_COMPONENT_DC_EXTENT,     /* DC extent (device-wide, child of memdev) */
};

/*
 * Base component structure - all topology nodes embed this
 */
struct fmd_component {
	char id[FMD_MAX_ID_LEN];             /* Unique identifier */
	enum fmd_component_type type;        /* Component type discriminator */

	/* Tree navigation */
	struct fmd_component *parent;        /* Parent node (NULL for root) */
	struct fmd_component *first_child;   /* Head of children list */
	struct fmd_component *next_sibling;  /* Next child of same parent */

	/* Direct pointer to fabric root (set by fmd_topology_add) */
	struct fmd_fabric *fabric;

	/*
	 * libcxlmi endpoint that commands for this component are sent on
	 * (NULL for mock, and for components with no CCI such as hosts).
	 * Set on the component discovered from an endpoint before it is
	 * added to the topology; everything added beneath it inherits it.
	 */
	struct cxlmi_endpoint *ep;

	/*
	 * Largest Message Payload, in bytes, of a request to this component
	 * or of a response from it; 0 if not known. See fmd_cci_msg_limit().
	 * Inherited like ep, less the tunnel overhead where a component is
	 * reached through one more Tunnel Management Command than its parent.
	 */
	uint16_t msg_limit;

	/*
	 * The event records read from this component, or for an LD from its
	 * MLD, kept for the Redfish log service (src/event_log.c). NULL
	 * until there is one.
	 */
	struct fmd_log *log;

	/*
	 * Not asked for MCTP Event Notifications because a wildcard listener
	 * it needs could not be opened, for a reason that may pass: asked
	 * again by the next re-scan (fmd_events_reask())
	 */
	bool notify_unheard;

	/* Hash table linkage for O(1) lookup, hash by string ID */
	uint32_t hash;
	struct fmd_component *hash_next; /* handle collisions */
};

/*
 * Container-of macro for type casting
 */
#define fmd_container_of(ptr, type, member) \
	((type *)((char *)(ptr) - offsetof(type, member)))

/* Type casting macros */
#define fmd_to_switch(c)   fmd_container_of(c, struct fmd_switch, base)
#define fmd_to_port(c)     fmd_container_of(c, struct fmd_port, base)
#define fmd_to_sld(c)      fmd_container_of(c, struct fmd_sld, base)
#define fmd_to_mld(c)      fmd_container_of(c, struct fmd_mld, base)
#define fmd_to_ld(c)       fmd_container_of(c, struct fmd_ld, base)
#define fmd_to_domain(c)   fmd_container_of(c, struct fmd_mem_domain, base)
#define fmd_to_chunk(c)    fmd_container_of(c, struct fmd_mem_chunk, base)
#define fmd_to_host(c)     fmd_container_of(c, struct fmd_host, base)
#define fmd_to_mhd(c)      fmd_container_of(c, struct fmd_mhd, base)
#define fmd_to_head(c)     fmd_container_of(c, struct fmd_head, base)
#define fmd_to_dc_region(c) fmd_container_of(c, struct fmd_dc_region, base)
#define fmd_to_dc_extent(c) fmd_container_of(c, struct fmd_dc_extent, base)

/*
 * Field @field of MLD or MHD @c, which both have one of that name: the
 * MLD's if @c is an MLD, else the MHD's. @c is evaluated once, and the
 * field can be assigned to.
 */
#define fmd_ld_pool_field(c, field) \
	(*({ __typeof__(c) _fmd_pool_c = (c); \
	     _fmd_pool_c->type == FMD_COMPONENT_MLD ? \
		&fmd_to_mld(_fmd_pool_c)->field : \
		&fmd_to_mhd(_fmd_pool_c)->field; }))

/* Tree iteration macros */
#define fmd_for_each_child(parent, child) \
	for ((child) = (parent)->first_child; (child); (child) = (child)->next_sibling)

#define fmd_for_each_child_type(parent, child, ctype) \
	for ((child) = (parent)->first_child; (child); (child) = (child)->next_sibling) \
		if ((child)->type == (ctype))

/* The first child of @parent of type @ctype, or NULL */
static inline struct fmd_component *
fmd_first_child_type(struct fmd_component *parent, enum fmd_component_type ctype)
{
	struct fmd_component *child;

	fmd_for_each_child_type(parent, child, ctype)
		return child;
	return NULL;
}

/*
 * Iterate all components of a specific type in the topology hash table.
 * Usage:
 *   struct fmd_component *comp;
 *   fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
 *       struct fmd_switch *sw = fmd_to_switch(comp);
 *       // ...
 *   }
 *
 * Note: Caller must hold topology read lock.
 */
#define fmd_for_each_type(topo, comp, ctype) \
	for (int _bucket = 0; _bucket < FMD_HASH_BUCKETS; _bucket++) \
		for ((comp) = (topo)->components.buckets[_bucket]; \
		     (comp); (comp) = (comp)->hash_next) \
			if ((comp)->type == (ctype))

/* Check if component is a memory device (SLD, MLD, or MHD) */
static inline bool fmd_is_memdev(struct fmd_component *c)
{
	return c && (c->type == FMD_COMPONENT_SLD ||
		     c->type == FMD_COMPONENT_MLD ||
		     c->type == FMD_COMPONENT_MHD);
}

/*
 * An SLD on a switch port, as the switch reports it. It has the switch's
 * endpoint, inherited from the port, and cannot be reached through it:
 * "Valid targets for the tunneled commands include switch MLD Ports, valid
 * LDs within an MLD, and the LD Pool CCI in a Multi-Headed device"
 * (Section 7.6.7.3.1), and "It is prohibited for switches to support any
 * commands from the Memory Device Command Set" (Table 8-308, note 1).
 * Nothing is sent for it.
 */
static inline bool fmd_sld_behind_switch(const struct fmd_component *c)
{
	return c && c->type == FMD_COMPONENT_SLD && c->parent &&
	       c->parent->type == FMD_COMPONENT_PORT;
}


/*
 * Fabric root - top-level container for the CXL topology
 *
 * One fabric holds everything discovered, from any number of libcxlmi
 * endpoints. The endpoint to reach a component is on the component
 * itself (base.ep), not here.
 */
struct fmd_fabric {
	struct fmd_component base;

	/* Statistics */
	int switch_count;
	int device_count;
	int port_count;
	int ld_count;
	int domain_count;
	int chunk_count;
	int host_count;
};


/*
 * Link status
 */
enum fmd_link_status {
	FMD_LINK_DOWN = 0,
	FMD_LINK_UP,
	FMD_LINK_TRAINING,
};

/*
 * Port state (from FMAPI Get Physical Port State)
 */
enum fmd_port_state {
	FMD_PORT_DISABLED = 0,
	FMD_PORT_BIND_IN_PROGRESS,
	FMD_PORT_UNBIND_IN_PROGRESS,
	FMD_PORT_DSP,
	FMD_PORT_USP,
	FMD_PORT_FABRIC,		/* 5h, Fabric Port of a PBR switch */
	FMD_PORT_RESERVED,		/* any other encoding */
};

/*
 * Connected device type (from FMAPI Get Physical Port State)
 */
enum fmd_conn_dev_type {
	FMD_CONN_NONE   = 0x0,
	FMD_CONN_PCIE   = 0x1,       /* PCIe device (not CXL) */
	FMD_CONN_TYPE1  = 0x2,       /* CXL.cache */
	FMD_CONN_TYPE2  = 0x3,       /* CXL.cache + CXL.mem */
	FMD_CONN_SLD    = 0x4,       /* Type 3 SLD */
	FMD_CONN_MLD    = 0x5,       /* Type 3 MLD */
	FMD_CONN_PBR    = 0x6,       /* PBR component */
};

/*
 * VCS Configuration Limits (CXL spec)
 */
#define FMD_MAX_VCS      8       /* Max VCS per switch */
#define FMD_MAX_VPPB     32      /* Max vPPBs per VCS */

/*
 * vPPB Binding Status (matches DMTF VirtualPCI2PCIBridge.vPPBStatusTypes)
 */
enum fmd_vppb_binding_status {
	FMD_VPPB_UNBOUND = 0,        /* vPPB is not bound */
	FMD_VPPB_BUSY,               /* Binding/unbinding in progress */
	FMD_VPPB_BOUND_PHYSICAL_PORT,/* Bound to a physical port (SLD) */
	FMD_VPPB_BOUND_LD,           /* Bound to a logical device (MLD LD) */
	FMD_VPPB_BOUND_PBR,          /* Bound to a PBR ID (fabric) */
};

/*
 * Bound LD ID of a vPPB whose Binding Status is not 03h: "Valid only when
 * vPPB[Start vPPB] Binding Status is 03h; otherwise, the value is FFh"
 * (CXL r4.0 Table 7-34).
 */
#define FMD_VPPB_NO_LD   0xFF

/*
 * Whether a vPPB of Binding Status @status has a Bound Port ID: it is
 * "Valid only when Binding Status is 02h or 03h" (CXL r4.0 Table 7-34).
 */
static inline bool fmd_vppb_port_bound(enum fmd_vppb_binding_status status)
{
	return status == FMD_VPPB_BOUND_PHYSICAL_PORT || status == FMD_VPPB_BOUND_LD;
}

/*
 * vPPB Unbind Options (CXL r4.0 Section 7.6.7.2.3)
 */
enum fmd_unbind_option {
	FMD_UNBIND_WAIT_FOR_CLEAN = 0,   /* Wait for host to perform clean removal */
	FMD_UNBIND_MANAGED_HOT_REMOVE,   /* Managed Hot-Remove */
	FMD_UNBIND_SURPRISE_HOT_REMOVE,  /* Surprise Hot-Remove */
};

/*
 * Virtual PCI-to-PCI Bridge (vPPB) - Configuration State
 *
 * A vPPB is a binding point within a VCS. It references physical
 * components (ports, LDs) but is not part of the component tree.
 * Discovered via FM-API Get VCS Binding Info (5201h).
 */
struct fmd_vppb {
	uint8_t vppb_id;
	enum fmd_vppb_binding_status binding_status;

	/* Binding target (interpretation depends on binding_status) */
	uint8_t bound_port_id;       /* Physical port number */
	uint8_t bound_ld_id;         /* LD ID within MLD if BoundLD, else FMD_VPPB_NO_LD */
	uint16_t bound_pbr_id;       /* PBR ID (if BoundPID) */

	/* Resolved references to physical components */
	struct fmd_port *port;       /* Resolved port pointer */
	struct fmd_ld *ld;           /* Resolved LD pointer (MLD only) */

	/*
	 * Mock only: a bind or unbind that the mock switch is carrying out
	 * in the background, and what the vPPB becomes when it is done.
	 */
	int64_t mock_done_ms;        /* CLOCK_MONOTONIC; 0 = nothing under way */
	enum fmd_vppb_binding_status mock_next_status;
	uint8_t mock_next_port_id;
	uint8_t mock_next_ld_id;
};

/* @vppb is unbound: it holds no port or LD. Its PBR ID is left as it is. */
static inline void fmd_vppb_set_unbound(struct fmd_vppb *vppb)
{
	vppb->binding_status = FMD_VPPB_UNBOUND;
	vppb->bound_port_id = 0;
	vppb->bound_ld_id = FMD_VPPB_NO_LD;
	vppb->port = NULL;
	vppb->ld = NULL;
}

/*
 * What a Downstream ES VCS is bound to, as Get PID Binding (5705h) gives
 * it: CXL r4.0 Table 7-126. pid is the "PID of the remote binding target.
 * FFFh if unbound" (FMD_PID_NONE), which for a Downstream ES VCS is "the
 * PID of the Host edge port" a Configure PID Binding assigned to it
 * (Section 7.7.12.3). The other four are the Latency Entry Base Unit, the
 * Latency Entry, the BW Entry Base Unit and the BW Entry "for path between
 * host and target device, as defined in ACPI HMAT System Locality Latency
 * and Bandwidth Information Structure", each "Valid only when the binding
 * target is a Downstream ES VCS". Nothing of it says anything unless read
 * is set: see fmd_pbr_switch_read().
 */
struct fmd_pid_binding {
	bool read;
	uint16_t pid;
	uint64_t lat_base;
	uint16_t lat;
	uint64_t bw_base;
	uint16_t bw;
};

/*
 * Virtual CXL Switch (VCS) - Configuration State
 *
 * A VCS is a logical partition of the physical switch presented to
 * a single host. Discovered via FM-API Get Virtual CXL Switch Info (5200h).
 * This is configuration state, not a component tree node.
 */
#define VCS_ENABLED 0x01	/* VCS State 01h, Table 7-34 */

struct fmd_vcs {
	uint8_t vcs_id;              /* VCS identifier (0-based) */
	uint8_t state;               /* VCS state from FM-API: VCS_ENABLED */
	uint8_t hdm_decoders;        /* Number of HDM decoders */
	uint8_t upstream_port_id;    /* USP this VCS is bound to */
	bool stale;                  /* the last fmd_vcs_refresh() could not
					read it: this is what was known before */
	bool truncated;              /* it has more than FMD_MAX_VPPB vPPBs:
					only the first FMD_MAX_VPPB were read */
	/* of a Downstream ES VCS (fmd_vcs_ds_es()) alone */
	struct fmd_pid_binding pid_binding;

	/* vPPB bindings for this VCS */
	uint8_t num_vppbs;
	struct fmd_vppb vppbs[FMD_MAX_VPPB];
};

/*
 * A path from an endpoint to a CCI, as cxl-fmd keeps it: up to
 * CXLMI_TUNNEL_MAX_HOPS hops, first hop first, each a libcxlmi hop type
 * (enum cxlmi_tunnel_hop_type) and the target it names, ended by the
 * first hop of type 0, after which every hop is 0. A path of no hops is
 * the endpoint's own CCI. cxl-fmd never keeps or reads a libcxlmi tunnel:
 * fmd_path_tunnel() makes one from a path, to send a command through it.
 */
struct fmd_hop {
	uint8_t type;
	uint16_t id;
};

struct fmd_path {
	struct fmd_hop hop[CXLMI_TUNNEL_MAX_HOPS];
};

/* A path from its hops, e.g. FMD_PATH({ CXLMI_TUNNEL_HOP_PORT, 3 }) */
#define FMD_PATH(...) ((struct fmd_path){ { __VA_ARGS__ } })

/*
 * A discovery step that failed for the moment, tried again with backoff
 * and up to a cap. The specification says only "An optional single retry
 * may resolve the issue" (Retry Required, Table 8-208): the cadence and
 * the cap are cxl-fmd's. After the first failure the step is tried the
 * next time it can be (a --rescan, or a read of a switch's ports), then
 * with 1, 3, 7 and 15 such times let pass between tries, and after
 * FMD_RETRY_MAX failures not again until cxl-fmd is restarted (or, for a
 * switch port, until the port reports another kind of device, or none).
 */
#define FMD_RETRY_MAX	8

struct fmd_retry {
	uint8_t failures;	/* in a row */
	uint8_t skip;		/* times left to let pass before the next try */
};

/* Whether to try now: not while backing off, and not once given up */
bool fmd_retry_due(struct fmd_retry *r);
/* A try failed for the moment; returns true when it was the last one */
bool fmd_retry_failed(struct fmd_retry *r);
static inline void fmd_retry_reset(struct fmd_retry *r)
{
	r->failures = 0;
	r->skip = 0;
}

/*
 * What cxl-fmd is to a switch of a PBR fabric, from Identify PBR Component
 * (0700h, CXL r4.0 Table 8-303): see fmd_pbr_probe(). "Management of a PBR
 * device requires that a primary FM is registered" (Section 7.7.12.2).
 */
enum fmd_pbr_owner {
	FMD_PBR_NOT,		/* not a PBR switch */
	FMD_PBR_UNOWNED,	/* no primary FM is registered */
	FMD_PBR_SELF,		/* the primary FM has this FM's UUID */
	FMD_PBR_OTHER,		/* the primary FM is another */
};

/*
 * How far cxl-fmd is with a PBR switch, in the order of "PBR Fabric
 * Discovery" (Section 7.7.12.2). The steps and their names are cxl-fmd's.
 */
enum fmd_pbr_state {
	FMD_PBR_STATE_NONE,		/* not a PBR switch */
	FMD_PBR_STATE_SEEN,		/* known as a link partner only */
	FMD_PBR_STATE_IDENTIFIED,	/* 0001h and 0700h read: owner known */
	FMD_PBR_STATE_OWNED,		/* this FM is its primary; it has a PID */
	FMD_PBR_STATE_ROUTED,		/* reached by its PID */
	FMD_PBR_STATE_READ,		/* what it says of itself is read */
	FMD_PBR_STATE_CONFIGURED,
};

/*
 * A target of a PBR switch that a PID may be assigned to, as Get PID
 * Target List (5703h) gives it: CXL r4.0 Table 7-122. vcs_id is "Valid only
 * when Target Type is 1 (Host Edge Port)"; pid is FMD_PID_NONE, "FFFh if
 * unassigned".
 */
enum fmd_pid_target_type {
	FMD_PID_TARGET_FABRIC = 0,	/* Fabric Port */
	FMD_PID_TARGET_HOST_EDGE = 1,	/* Host Edge Port (USP/GAE) */
	FMD_PID_TARGET_DS_EDGE = 2,	/* Downstream Edge Port */
};

struct fmd_pid_target {
	uint16_t target_id;	/* for Configure PID Assignment (5704h) */
	uint8_t type;		/* enum fmd_pid_target_type; others reserved */
	uint8_t instance;	/* Instance ID, of a target with several PIDs */
	uint8_t vcs_id;
	uint8_t port;		/* Physical Port ID */
	uint16_t pid;
};

/*
 * How many PIDs cxl-fmd asks a switch to assign to one target, each of
 * which the switch refused (fmd_pbr_assign_pids()), before the target is
 * left with none. The number is cxl-fmd's.
 */
#define FMD_PBR_PID_TRIES 3

/*
 * What cxl-fmd keeps of a target it asked a PID for and that did not get
 * it, by the Target ID and the Instance ID: see fmd_pbr_assign_pids(). A
 * Configure PID Assignment asked for pid_asked, and the list has not been
 * read since (asked): the target may have it. And the PIDs the switch
 * refused to assign to it, tries of them. All are in use, to
 * fmd_pbr_pid_map().
 */
struct fmd_pid_try {
	uint16_t target_id;
	uint8_t instance;
	bool asked;
	uint16_t pid_asked;
	uint8_t tries;
	uint16_t refused[FMD_PBR_PID_TRIES];
};

/*
 * "Egress Port[0]" to "Egress Port[7]" of an entry of a Routing Group
 * Table (CXL r4.0 Table 7-137): the most ports a Routing Group has
 */
#define FMD_RGT_PORTS 8

/*
 * An entry of the DPID Routing Tables of a switch that is not what cxl-fmd
 * would write, and is kept: the PID, and the port every DRT of the switch
 * has it out. See fmd_pbr_sync().
 */
struct fmd_drt_kept {
	uint16_t pid;
	uint8_t port;
	/*
	 * an RGT index: the ngroup ports of the Routing Group Table entry
	 * it names, port first (0: a physical port, Table 7-133)
	 */
	uint8_t ngroup;
	uint8_t group[FMD_RGT_PORTS];
};

/*
 * An entry of a DPID Routing Table that the last pass to bring the tables
 * of a switch to the routes wrote: the table, the PID and the port. The
 * next pass reads it, and one that is not as it was written did not hold.
 * See fmd_pbr_sync().
 */
struct fmd_drt_wrote {
	uint16_t pid;
	uint8_t drt;
	uint8_t port;		/* or the RGT entry, if rgt */
	bool rgt;
};

/*
 * An entry of a Routing Group Table of a switch that cxl-fmd has the DRT
 * entries of a Routing Group name (fmd_pbr_sync()): the RGT, the entry,
 * and the n valid ports it has, as last read or written. One of those
 * whose ISL goes down is taken out of it before any route is written
 * round the link.
 */
struct fmd_rgt_had {
	uint8_t rgt;		/* RGT Index */
	uint8_t index;		/* the entry */
	uint8_t n;
	uint8_t port[FMD_RGT_PORTS];
	uint8_t highest;	/* 8h: Highest Valid and Primary Entry */
	uint8_t routing;	/* 9h: Dynamic Routing Mode, Mix Setting */
	bool wrote;		/* cxl-fmd wrote it: never kept as another's */
};

/*
 * A DPID Routing Table or a Routing Group Table of a PBR switch, as Get
 * Table Descriptors (5707h) gives it: Table 7-130. active_ports is the
 * Active Port Mask, the ports that "actively use" the table: "Bit position
 * corresponds to physical port number", see fmd_table_port_active().
 */
enum fmd_table_type {
	FMD_TABLE_DRT = 0,
	FMD_TABLE_RGT = 1,
};

struct fmd_table_desc {
	uint8_t type;		/* enum fmd_table_type; others reserved */
	uint16_t index;		/* Table Index */
	uint8_t active_ports[32];
};

static inline bool fmd_table_port_active(const struct fmd_table_desc *t,
					 uint8_t port)
{
	return t->active_ports[port / 8] & (1u << (port % 8));
}

/* The last command a PBR switch failed that keeps cxl-fmd from managing it */
struct fmd_pbr_error {
	uint16_t opcode;	/* 0 if none */
	int rc;			/* as libcxlmi returned it */
	char msg[80];
};

/*
 * Why a switch this FM is the primary FM of is not routed as cxl-fmd would
 * have it, though cxl-fmd writes routes (--pbr-manage): one behind another
 * that is not reached by its PID, by what the last try to route it ended
 * on; one that is reached, by what the last pass that read its DRTs found
 * of them. See fmd_pbr_sync(). The names are cxl-fmd's.
 */
enum fmd_route_cond {
	FMD_ROUTE_COND_NONE,
	/*
	 * An entry it needs is for a PID that is not this FM's alone, and
	 * is not what cxl-fmd would write: left as it is
	 */
	FMD_ROUTE_COND_CONFLICT,
	/*
	 * An entry could not be read or written, or the switch did not
	 * answer by its PID once they all were: tried again later. Or the
	 * tables it lists are not ones a Set DRT can name.
	 */
	FMD_ROUTE_COND_UNVERIFIED,
	/* fmd_route_check() refuses the routes: none is written */
	FMD_ROUTE_COND_CYCLE,
};

/*
 * CXL Switch
 *
 * Children: fmd_port nodes (both USPs and DSPs in component tree)
 * Reached through an endpoint (base.ep): its own, or along path, another
 * switch's.
 *
 * VCS configuration is stored separately from the component tree.
 * Physical topology: switch → ports → devices
 * Logical config: switch.vcs[] → vppbs[] → references to ports/LDs
 *
 * USP identification: Ports with state == FMD_PORT_USP are upstream ports.
 * Each VCS references its USP via upstream_port_id.
 */
/* the "pbr_faults" a mock switch holds (src/mock.c) */
#define FMD_MOCK_PID_FAULTS 8

struct fmd_switch {
	struct fmd_component base;

	/* CCI Identify (0001h) response */
	struct cxlmi_cmd_identify_rsp identify;

	/* FM-API Identify Switch Device (5100h) response */
	struct cxlmi_cmd_fmapi_identify_sw_device_rsp sw_identify;
	/*
	 * 5100h has answered, at this discovery or one before: sw_identify
	 * is what the switch said. Until then its Active VCS Bitmask names
	 * no VCS, and fmd_vcs_refresh() has nothing it can call read.
	 */
	bool sw_identified;

	/*
	 * From base.ep to the switch's CCI: no hops for a switch on an
	 * endpoint of its own. Every command to the switch is sent along it
	 * (fmd_switch_tunnel()).
	 */
	struct fmd_path path;

	/* What the switch is in a PBR fabric (src/pbr.c); zeros if it is none */
	struct fmd_pbr_switch {
		enum fmd_pbr_owner owner;
		enum fmd_pbr_state state;
		/* Identify PBR Component (0700h) as last read, Table 8-303 */
		struct cxlmi_cmd_identify_pbr_component_rsp id;
		/*
		 * The primary FM has this FM's UUID and a PID that is not
		 * --fm-pid: no operation of Claim Ownership changes the PID
		 * of a registered FM (Table 8-304), so it is only marked
		 */
		bool fm_pid_mismatch;
		/* Identify PBR Switch (5700h), Table 7-114, if ident_valid */
		struct cxlmi_cmd_fmapi_identify_pbr_switch_rsp ident;
		bool ident_valid;
		/*
		 * Its primary FM is this one and it answered 5700h, which is
		 * "MPSW = Mandatory for PBR Switches" (Table 8-397),
		 * Unsupported: last_error says which of two causes. Or it
		 * answered so one of the other MPSW commands it is read with
		 * (5702h, 5703h, 5705h, 5707h: fmd_pbr_switch_read()), which
		 * last_error then names. No other
		 * command of the PBR Switch command set (57xxh) is sent to
		 * it, and no switch is reached through it. One that is not
		 * refused is otherwise set up, read and written as a switch
		 * that is not a PBR switch: its event policy (0105h), its
		 * logs, and the binding of its vPPBs (5201h, 5202h).
		 */
		bool incomplete;
		/*
		 * incomplete, and it answered 5100h Unsupported as well, as
		 * to an FM that is not its primary: nothing more is sent
		 */
		bool refused;
		/*
		 * The commands of the PBR Component and PBR Switch command
		 * sets in the CEL it gives its primary FM, if cel_valid: see
		 * fmd_pbr_cel_has()
		 */
		uint16_t cel_pbr[4];
		bool cel_valid;
		/*
		 * 5100h was answered while the switch was told from one that
		 * is not PBR, into sw_identify: its discovery uses that
		 * answer once, and does not send 5100h again
		 */
		bool sw_identify_read;
		/*
		 * The switch it was found behind and the port of that
		 * switch whose link partner it is; "" for a switch on an
		 * endpoint of its own. From fmd_pbr_sync(), or what a mock
		 * topology gives ("reached_through").
		 */
		char parent[FMD_MAX_ID_LEN];
		uint8_t parent_port;
		/*
		 * A switch behind another is not where its path leads: see
		 * fmd_pbr_path_check(). It is in the topology as it was
		 * read last, nothing is sent to it, and no switch is looked
		 * for through it, until it is found again (fmd_pbr_sync()).
		 */
		bool unreachable;
		/*
		 * A switch behind another that is this FM's and has a PID
		 * did not answer along the path of its PID alone: when that
		 * is tried again, every 16th pass at the least
		 * (fmd_pbr_sync())
		 */
		struct fmd_retry reach_retry;
		/*
		 * What the last try to route it, or to bring its DRTs to
		 * the routes of the fabric, ended on (enum fmd_route_cond):
		 * last_error then names the command, the switch and the entry
		 * of its DPID Routing Table
		 */
		uint8_t route_cond;
		struct fmd_pbr_error last_error;
		/*
		 * A claim (fmd_pbr_claim()) left it with no primary FM: when
		 * it is claimed again
		 */
		struct fmd_retry claim_retry;
		/*
		 * fmd_pbr_claim() sent nothing, and said why: it is not
		 * called again while the switch has the PID it had. That
		 * holds for a PID in use elsewhere, and for none free, as
		 * well: what else has changed since is not looked at.
		 */
		bool no_claim;
		/*
		 * A claim was sent, and Identify PBR Component then did
		 * not say whose the switch is: the Id of its record, ""
		 * if there is none, and what Claim Ownership returned. The
		 * switch is sent no other claim until it has said, and
		 * the record ends on that answer.
		 */
		char claim_id[FMD_TASK_ID_LEN];
		int claim_rc;
		/*
		 * The PID that claim assigned, which the switch may have
		 * now: it is in use (fmd_pbr_pid_map()) while claim_id is
		 * set, and while claim_made is: a claim was sent, and
		 * nothing the switch has said since is kept here, as when
		 * the claim was read back and the switch could not be read
		 * after it.
		 */
		uint16_t claim_pid;
		bool claim_made;
		/*
		 * It said that it has no PID and no primary FM, and is to
		 * be claimed: by fmd_pbr_assign(), once every switch that
		 * is found in this pass has said the PID it has. Not 0
		 * then, and higher for a switch that said so later.
		 */
		unsigned int assign_due;
		/*
		 * Its PID is in use elsewhere in the fabric as well: see
		 * fmd_pbr_pid_conflicts()
		 */
		bool pid_conflict;
		/*
		 * It was this FM's, and a re-scan read it with no primary FM
		 * (fmd_pbr_recheck()): the PID it had then, which a claim
		 * gives it again if nothing else has it (reclaim set)
		 */
		uint16_t reclaim_pid;
		bool reclaim;
		/*
		 * It, or a switch it was found behind, was read with no
		 * primary FM where it was this FM's (fmd_pbr_recheck()), and
		 * it has not answered by its PID since: what the DRTs on the
		 * way have for it is not known, and it is not asked by its
		 * PID before cxl-fmd has routed it (fmd_pbr_path_check())
		 */
		bool reset;
		/*
		 * The PID it had before it was given another while this
		 * FM's (fmd_pbr_recheck(), fmd_pbr_pid_update()): the
		 * entries the DRTs have for it, where they are still the
		 * routes to this switch, are made Invalid while nothing
		 * else has it (fmd_pbr_sync()), until a pass finds nothing
		 * left to write
		 */
		uint16_t pid_was;
		bool pid_moved;
		/*
		 * fmd_pbr_pid_update(): an Update PID that did not give it
		 * the PID asked for, and when it is tried again
		 */
		struct fmd_retry update_retry;
		/*
		 * fmd_pbr_assign_pids(): a Configure PID Assignment failed
		 * for the moment, and when the next is sent; one of several
		 * targets was refused, and each is asked for on its own until
		 * all have a PID; and it was said that no PID is free.
		 */
		struct fmd_retry pids_retry;
		bool pids_single;
		bool pids_none_said;
		/* the targets that did not get a PID asked for: allocated */
		struct fmd_pid_try *pid_tries;
		int npid_tries;
		/*
		 * fmd_pbr_sync(), of the DRTs of a switch that is reached:
		 * its entries could not be read or written, and when that is
		 * tried again; and the entries it has that are kept though
		 * cxl-fmd would write another (allocated), which are of the
		 * routes of the fabric until its DRTs are read again; and
		 * the entries the last such pass wrote (allocated), which the
		 * next one is to find as they were written
		 */
		struct fmd_retry drt_retry;
		struct fmd_drt_kept *drt_kept;
		int ndrt_kept;
		struct fmd_drt_wrote *drt_wrote;
		int ndrt_wrote;
		/*
		 * Its Routing Group Tables (fmd_pbr_sync()): the entries the
		 * Routing Groups of its routes have (allocated); and whether
		 * they are not used, as one of them could not be read or
		 * written as the switch said it could (rgt_off): its routes
		 * are then each out one port, until it is read again
		 */
		struct fmd_rgt_had *rgt_had;
		int nrgt_had;
		bool rgt_off;
		/*
		 * What fmd_pbr_switch_read() read last, of a switch whose
		 * primary FM is this one; none of it otherwise. (Of such a
		 * switch of a mock topology, the targets are made of its
		 * ports and their "pids", and it has no tables.) The targets
		 * of Get PID Target List (5703h), if targets_valid:
		 * total_targets is its Total Number of Targets, and ntargets,
		 * how many of them were read, is less if the switch stopped
		 * short. The tables of Get Table Descriptors (5707h), if
		 * tables_valid. Both are allocated, and the switch's.
		 */
		struct fmd_pid_target *targets;
		int ntargets;
		uint16_t total_targets;
		bool targets_valid;
		struct fmd_table_desc *tables;
		int ntables;
		bool tables_valid;
	} pbr;

	/* Port counts */
	uint8_t num_usps;
	uint8_t num_dsps;

	/* VCS configuration (from FM-API 5200h/5201h) */
	uint8_t num_vcs;
	uint8_t max_vcs;
	struct fmd_vcs vcs[FMD_MAX_VCS];
	/*
	 * Of the last fmd_vcs_refresh(): an active VCS could not be read,
	 * or the read could not be made at all (vcs_unread; vcs_incomplete
	 * is then of the read before), or one was passed over because more
	 * than FMD_MAX_VCS are active (vcs_incomplete).
	 */
	bool vcs_unread;
	bool vcs_incomplete;

	/*
	 * Mock only: how long the mock switch takes over a bind or unbind,
	 * which it then does in the background as a switch does. 0: at once.
	 */
	unsigned int mock_bind_time_ms;

	/*
	 * Mock only: the return code the mock switch gives Bind vPPB and
	 * Unbind vPPB (CXLMI_RET_*: Success, Invalid Input, Internal Error,
	 * Busy or Unsupported), and the opcode and return code of the last
	 * one it ran in the background, which Background Operation Status
	 * reports.
	 */
	uint16_t mock_bind_result;
	uint16_t mock_unbind_result;
	uint16_t mock_bg_opcode;
	uint16_t mock_bg_rc;
	uint16_t mock_record_handle;

	/*
	 * Mock only: an emulated Configure PID Binding (5706h) the mock
	 * switch carries out in the background, done when mock_pid_done_ms
	 * is reached (0: none), and the faults of the topology's
	 * "pbr_faults" for this switch: the nth Bind (op 0) or Unbind (op 1)
	 * it is asked for is answered rc. mock_pid_ops counts each.
	 */
	int64_t mock_pid_done_ms;
	struct cxlmi_cmd_fmapi_configure_pid_binding_req mock_pid_req;
	struct {
		uint8_t op;
		unsigned int nth;
		uint16_t rc;
	} mock_pid_fault[FMD_MOCK_PID_FAULTS];
	int mock_npid_faults;
	unsigned int mock_pid_ops[2];
};

/*
 * What the return code of a command that tells whether a device has a
 * feature says (fmd_probe_result()). Only Unsupported, "The command is not
 * supported", and Unsupported Mailbox or CCI, "The command is not supported
 * on the mailbox or CCI it was issued on" (CXL r4.0 Table 8-208), say that
 * it has not. Retry Required is "a temporary error", and Busy is a
 * background operation that is still running: they say nothing of what the
 * device is. That every other return code is taken as one that does not
 * either is cxl-fmd's choice, as is how a failure to reach the device is
 * read: as one of the moment, unless the transport will never carry the
 * command (see fmd_probe_result()).
 */
enum fmd_probe {
	FMD_PROBE_OK,		/* Success */
	FMD_PROBE_ABSENT,	/* the device does not have it */
	FMD_PROBE_TRANSIENT,	/* not known for now: asked again later */
};

/*
 * @rc, the return of a libcxlmi command (0, a CCI return code, or a
 * negative errno), read as fmd_probe says.
 */
enum fmd_probe fmd_probe_result(int rc);

/*
 * Whether @rc, of the libcxlmi command @opcode, @name, sent to @id, is a
 * response that lists more @what than were asked for: -EOVERFLOW. Such a
 * response is the device's answer, and asking again gets the same: the
 * caller goes on without the list, which is not known, and a warning says
 * so.
 */
bool fmd_list_overrun(struct fmd_ctx *ctx, const char *id, uint16_t opcode,
		      const char *name, const char *what, int rc);

/*
 * Switch Port (DSP - Downstream Switch Port)
 *
 * Children: fmd_sld, fmd_mld
 */
/*
 * What the port of a PBR switch received in the latest Link Partner Info
 * VDM, as Get PBR Link Partner Info (5702h) gives it: CXL r4.0 Table 7-119.
 * It is what the far end of a PBR link said of itself (Section 7.7.11.5.1):
 * the number of its port, that port's PID (FMD_PID_NONE: "un-initialized"),
 * what it is, and its Link Partner ID, "the first 16 bytes of the Identify
 * Output Payload" (Table 8-216) of the hardware, of which bytes 8 to 15 are
 * the Device Serial Number. The FM UUIDs are as they came: one that "has
 * not been initialized ... shall read all 0s".
 */
#define FMD_LINK_PARTNER_SWITCH	0	/* Device Type: PBR switch */
#define FMD_LINK_PARTNER_GFD	1	/* Device Type: GFD */

struct fmd_link_partner {
	bool valid;		/* read; the rest is zeros otherwise */
	uint8_t far_port;	/* Far End Port ID */
	uint16_t pid;		/* Bits[11:0] */
	uint8_t dev_type;	/* Bits[15:12]: FMD_LINK_PARTNER_*, others reserved */
	uint8_t id[16];		/* Link Partner ID */
	uint8_t std_vc;		/* Standard FC VC List */
	uint8_t uio_vc;		/* UIO FC VC List */
	uint8_t primary_fm_uuid[16];
	uint8_t secondary_fm_uuid[16];
};

struct fmd_port {
	struct fmd_component base;

	uint8_t port_number;
	enum fmd_port_state state;
	enum fmd_link_status link_status;
	enum fmd_conn_dev_type conn_dev_type;

	/* CXL mode information (from Get Physical Port State) */
	uint8_t conn_dev_mode;            /* Connected Device Mode */
	uint8_t supported_cxl_modes;      /* Supported CXL Modes */

	/* Link properties */
	uint8_t max_link_width;
	uint8_t negotiated_link_width;
	uint8_t supported_link_speeds;    /* Supported Link Speeds Vector */
	/*
	 * Max Link Speed and Current Link Speed, encoded as in the PCIe Link
	 * Capabilities and Link Status registers: 1 = 2.5 GT/s up to
	 * 6 = 64 GT/s, 0 = not known.
	 */
	uint8_t max_link_speed;
	uint8_t current_link_speed;

	/* MLD binding support */
	uint8_t supported_ld_count;

	/* The head of a Multi-Headed device on this port, if that is what is */
	struct fmd_head *head;

	/*
	 * The device on the port could not be discovered for the moment:
	 * when it is asked again (fmd_retry).
	 */
	struct fmd_retry dev_retry;

	/*
	 * The far end of the PBR link the port is one end of
	 * (fmd_port_pbr_link()), if lp.valid: see fmd_port_peer(). Read
	 * with the port's state, of a switch whose primary FM is this one;
	 * in a mock topology, what the other end of a link of its "links"
	 * sends.
	 */
	struct fmd_link_partner lp;

	/*
	 * The switch lp names is not in the topology, and fmd_pbr_sync()
	 * did not find it through this port: it did not answer, another
	 * answered, or it could not say whose it is. When it is looked for
	 * again (every 16th pass at the least), and whether it was said
	 * that no path of few enough layers leads to it (lp_far). Both are
	 * of the link partner: forgotten when the port has received another.
	 */
	struct fmd_retry lp_retry;
	bool lp_far;

	/*
	 * Of a Fabric Port that is one end of an ISL (fmd_port_isl()), under
	 * --pbr-manage (fmd_pbr_sync()): its going down was taken in (down:
	 * the PID bindings on it were listed, and the routes go round it);
	 * how many times in a row it went down (flaps); and, once it is up
	 * again, how many more re-scans it is left out of the routes for
	 * (damp), and for how many it has stayed up since (stable).
	 * fmd_route_compute() takes a port with damp as down. At the end of
	 * damp, it is being taken back (taking): every entry its routes
	 * change is made Invalid before any is written (fmd_pbr_sync()).
	 */
	struct fmd_isl_state {
		bool down;
		bool taking;
		uint8_t flaps;
		uint16_t damp;
		uint16_t stable;
	} isl;
};

/*
 * An ISL that came up again is left out of the routes for
 * FMD_ISL_DAMP_FIRST re-scans, twice as many each time it went down again
 * since, up to FMD_ISL_DAMP_MAX; it is taken as not flapping once it has
 * stayed in for FMD_ISL_DAMP_MAX re-scans (cxl-fmd's choice).
 */
#define FMD_ISL_DAMP_FIRST 2
#define FMD_ISL_DAMP_MAX   64

/*
 * Whether @port is one end of a PBR link, by what Get Physical Port State
 * says of it: a Fabric Port (Current Port Configuration State 5h), or a
 * DSP whose Connected Device Type is 06h, "PBR component" (Table 7-21).
 * Those are the ports Get PBR Link Partner Info is sent for.
 */
static inline bool fmd_port_pbr_link(const struct fmd_port *port)
{
	return port->state == FMD_PORT_FABRIC ||
	       (port->state == FMD_PORT_DSP &&
		port->conn_dev_type == FMD_CONN_PBR);
}

/*
 * The Command Effect of one opcode in a component's CEL (CXL r4.0 Table
 * 8-254), if the CEL was read and lists it (@known)
 */
struct fmd_cel_effect {
	bool known;
	uint16_t effect;
};

/* Command Effect bits (Table 8-254) of a change that waits for a reset */
#define FMD_CEL_CONFIG_AFTER_COLD_RESET		(1u << 0)
#define FMD_CEL_RESETS_VALID			(1u << 9)	/* CEL[11:10] Valid */
#define FMD_CEL_CONFIG_AFTER_CONV_RESET		(1u << 10)
#define FMD_CEL_CONFIG_AFTER_CXL_RESET		(1u << 11)

/*
 * Type 3 Single Logical Device
 *
 * Simple memory device with a single logical device.
 * Children: fmd_mem_domain
 */
struct fmd_sld {
	struct fmd_component base;

	/* CCI Identify (0001h) response */
	struct cxlmi_cmd_identify_rsp identify;

	/* Memdev Identify (4000h) response */
	struct cxlmi_cmd_memdev_identify_rsp memdev;

	/* Get Partition Info (4100h) response */
	struct cxlmi_cmd_memdev_get_partition_info_rsp partition;
	/*
	 * @partition may not be what the device has: read 4100h again
	 * (fmd_sld_partition_refresh()) before it is trusted, and before any
	 * chunk that changes it is created or deleted. @unknown_delete is the
	 * chunk whose DELETE had that outcome, "" for none, and
	 * @unknown_next the Next Volatile Capacity it asked for (units of
	 * 256 MB): the read that finds it the device's carries the DELETE
	 * out (fmd_sld_chunk_deleted()).
	 */
	bool partition_unknown;
	/*
	 * Mock: the partition the device has while @partition is not known,
	 * when a fault of the file had it carry a Set Partition Info out
	 * with no answer cxl-fmd could read (src/discovery.c)
	 */
	bool mock_partition_held;
	struct cxlmi_cmd_memdev_get_partition_info_rsp mock_partition;
	char unknown_delete[FMD_MAX_ID_LEN];
	uint64_t unknown_next;
	/*
	 * A chunk POST, made before a restart, whose Set Partition Info
	 * outcome is in the journal (src/journal.c) and not known:
	 * @unknown_post its Id, at @unknown_post_offset for
	 * @unknown_post_size bytes, staged for @unknown_next. The read that
	 * finds Next Volatile Capacity @unknown_next makes it again, staged.
	 */
	char unknown_post[FMD_MAX_ID_LEN];
	uint64_t unknown_post_offset;
	uint64_t unknown_post_size;
	/*
	 * The journal record of the Set Partition Info whose outcome is not
	 * known ("" for none): ended once the partition is read
	 */
	char journal_id[FMD_TASK_ID_LEN];

	/* Get Health Info (4200h) response, if health_valid */
	struct cxlmi_cmd_memdev_get_health_info_rsp health;
	bool health_valid;		/* 4200h was answered Success */

	/* Supported CCI commands bitmask */
	uint64_t supported_cmds;
	/* Set Partition Info (4101h) in the CEL: which reset a staged chunk waits for */
	struct fmd_cel_effect set_partition_effect;

	/* Memory sizes (derived from memdev response) */
	uint64_t memory_size;
	uint64_t volatile_size;
	uint64_t persistent_size;

	/* Dynamic capacity capabilities (NULL if not a DCD) */
	struct fmd_dcd_info *dcd;
	/* Get DCD Info failed for the moment: asked again (fmd_dcd_retry_pending()) */
	bool dcd_pending;
	struct fmd_retry dcd_retry;
};


/*
 * Type 3 Multi-Logical Device
 *
 * Complex memory device with multiple logical devices, VCS, and QoS.
 * Children: fmd_ld nodes, fmd_mem_domain
 *
 * MLDs require tunneling when behind a switch (for MLD component commands).
 * Reached through base.ep: its own endpoint, or the switch's if it is
 * behind one.
 */
struct fmd_mld {
	struct fmd_component base;

	/* CCI Identify (0001h) response */
	struct cxlmi_cmd_identify_rsp identify;

	/* Switch port number if behind switch (-1 = direct-attached) */
	int16_t switch_port;

	/* Supported CCI commands bitmask */
	uint64_t supported_cmds;

	/* Get LD Info (5400h) response data */
	uint8_t ld_count;
	uint8_t max_ld_count;
	uint8_t memory_granularity;          /* 256MB units */
	uint8_t qos_telemetry_capability;    /* Bit 0: Egress Port Backpressure */
	/*
	 * Get LD Info failed at discovery, and not for the moment: the MLD
	 * is added with its LDs not known, and ld_count, max_ld_count and
	 * memory_granularity are 0 for that, not for an MLD of none
	 */
	bool ld_info_unread;

	/*
	 * Get LD Info (5400h) Memory Size, "Total device memory capacity"
	 * (CXL r4.0 Table 7-46), in bytes (cxl-fmd's reading: the table
	 * gives no unit). Not valid if not read, or 0: the domain is then
	 * as large as the LDs' allocations (fmd_create_mld_memory_resources()).
	 */
	uint64_t pool_capacity;
	bool pool_capacity_valid;

	/* QoS Control (5403h) response data */
	struct {
		bool enabled;                           /* Egress Port Congestion Enable */
		bool temp_throughput_reduction_enabled; /* Temporary Throughput Reduction */
		uint8_t egress_moderate_pct;
		uint8_t egress_severe_pct;
		uint8_t backpressure_sample_interval;
		uint16_t reqcmp_basis;                   /* ReqCmpBasis */
		uint16_t completion_collection_interval;
	} qos_control;
	/*
	 * Get QoS Control failed for the moment at discovery: qos_control
	 * is not what the device said, and is read again
	 * (fmd_mld_qos_refresh())
	 */
	bool qos_control_unread;

	/* QoS Status (5405h) response data */
	struct {
		bool backpressure_avg_valid;
		uint8_t backpressure_avg_pct;
	} qos_status;

	/* Dynamic capacity capabilities (NULL if not a DCD) */
	struct fmd_dcd_info *dcd;
	/* Get DCD Info failed for the moment: asked again (fmd_dcd_retry_pending()) */
	bool dcd_pending;
	struct fmd_retry dcd_retry;
};


/*
 * Logical Device - child of MLD or MHD
 *
 * Represents one logical partition within an MLD or MHD.
 * All LDs (LD-0 through LD-15) are host-bindable.
 *
 * For MLD (parent is fmd_mld):
 * - ld_id is the LD identifier (0 to ld_count-1)
 * - binding_point_id tracks vPPB binding for switch-attached MLDs
 * - visible_ld_id equals ld_id (no translation needed)
 *
 * For MHD (parent is fmd_mhd):
 * - ld_id is the pool index (device-wide, 0 to total_lds-1)
 * - binding_point_id is the head ID this LD is mapped to
 * - visible_ld_id is the head-local LD-ID (what host sees, 0-15), or
 *   FMD_LD_NONE: "The MH-MLD maps the LD-IDs received at a head to the
 *   device-wide LD index in the MH-MLD's LD pool" (CXL r4.0 Section
 *   2.5.1), and no command reports that map, so discovery never knows it.
 *   Only a mock topology gives one.
 *
 * Note: The FM-owned LD (FMLD) at LD-ID FFFFh is separate from these
 * host-bindable LDs and is accessed implicitly via MLD component commands.
 * See CXL r4.0 Section 7.6.7.4.
 *
 * LDs always require MLD tunneling. If parent MLD is behind a switch,
 * combined switch+MLD tunneling is needed.
 * Reached through the parent MLD's or MHD's endpoint (base.ep), with tunnel
 * info derived from the parent.
 */
struct fmd_ld {
	struct fmd_component base;

	uint8_t ld_id;                       /* MLD: LD-ID (0-15), MHD: pool index */

	/* Host binding/mapping state */
	uint8_t binding_point_id;            /* vPPB ID (VCS) or head ID (MHD), 0xFF = unbound */
	uint16_t visible_ld_id;              /* LD-ID as host sees it, or FMD_LD_NONE */

	/* From Get LD Allocations (5401h) */
	uint64_t memory_size;
	uint64_t alloc_range2;               /* Range 2 Allocation Multiplier */
	bool alloc_unknown;                  /* see fmd_ld_alloc_set(), fmd_ld_alloc_refresh() */
	char journal_id[FMD_TASK_ID_LEN];    /* the journal record of the Set LD
						Allocations that made it so; ended
						when it is read (src/journal.c) */

	/* From Get QoS Allocated BW (5406h) */
	uint8_t qos_allocated_bw;            /* Fraction of 256 */

	/* From Get QoS BW Limit (5408h) */
	uint8_t qos_limit_bw;                /* Fraction of 256 */

	/*
	 * The command failed for the moment at discovery: the fraction is
	 * not what the device said, and is read again (fmd_mld_qos_refresh())
	 */
	bool qos_allocated_bw_unread;
	bool qos_limit_bw_unread;

	/* Supported CCI commands bitmask (from CEL) */
	uint64_t supported_cmds;

	/* From tunneled Identify (0001h) */
	struct cxlmi_cmd_identify_rsp identify;

	/* From tunneled Memdev Identify (4000h) */
	struct cxlmi_cmd_memdev_identify_rsp memdev;

	/* From tunneled Get Partition Info (4100h) */
	struct cxlmi_cmd_memdev_get_partition_info_rsp partition;

	/* From tunneled Get Health Info (4200h), if health_valid */
	struct cxlmi_cmd_memdev_get_health_info_rsp health;
	bool health_valid;		/* 4200h was answered Success */

	/* From Get Host DC Region Configuration (5601h) trailer, DCD only */
	uint32_t dc_extents_supported;
	uint32_t dc_extents_available;
	uint32_t dc_tags_supported;
	uint32_t dc_tags_available;

	/* The host's last Get DC Region Extent Lists (5603h) read, DCD only */
	uint32_t dc_ext_gen;                 /* Extent List Generation Number */
	uint8_t  dc_sync;                    /* enum fmd_dc_sync */
	int      dc_sync_err;                /* why it is FMD_DC_SYNC_STALE */
	/* when the host's last 5601h, and 5603h, read completed; 0: never */
	time_t   dc_regions_read;
	time_t   dc_extents_read;
};


/*
 * Head Type - How the head presents to its host
 */
enum fmd_head_type {
	FMD_HEAD_SLD = 0,        /* Head presents as single-LD */
	FMD_HEAD_MLD,            /* Head presents as multi-LD */
	/*
	 * Not known: the LD Map was not read whole, the head's Port Number
	 * was not read, or no LD is mapped to it. What a head presents
	 * follows from how many LDs are mapped to it (Section 2.5), which
	 * only the whole map tells.
	 */
	FMD_HEAD_UNKNOWN,
};

static inline const char *fmd_head_presentation_name(enum fmd_head_type p)
{
	return p == FMD_HEAD_SLD ? "SLD" : p == FMD_HEAD_MLD ? "MLD" : "unknown";
}

/* The Connected Device Type of the port of a head that presents @p, known */
static inline enum fmd_conn_dev_type fmd_head_conn_type(enum fmd_head_type p)
{
	return p == FMD_HEAD_MLD ? FMD_CONN_MLD : FMD_CONN_SLD;
}

/*
 * Head State
 */
enum fmd_head_state {
	FMD_HEAD_DISABLED = 0,
	FMD_HEAD_ENABLED,
};

/*
 * Head - CXL port on a Multi-Headed Device
 *
 * Each head represents a CXL upstream port connecting to a host.
 * - MH-SLD: 1:1 mapping between heads and LDs
 * - MH-MLD: Multiple LDs mapped per head (1-16 LDs each)
 *
 * The mapping from pool LDs to this head is tracked in fmd_ld:
 * - fmd_ld.binding_point_id == head_id indicates LD is mapped here
 * - fmd_ld.visible_ld_id is the head-local LD-ID the host sees, if known
 *
 * Child of fmd_mhd.
 */
struct fmd_head {
	struct fmd_component base;

	uint8_t head_id;                     /* 0 to num_heads-1 */
	/*
	 * Port Number of Get Head Info (Table 7-64). It is what the LD Map
	 * of Get Multi-Headed Info names a head by: "Port number of the head
	 * to which each LD is assigned" (Table 7-61). Not the head's index.
	 */
	uint8_t port_number;
	bool port_number_valid;
	enum fmd_head_type presentation;     /* How this head appears to host */
	enum fmd_head_state state;

	/*
	 * LDs the LD Map maps to this head, over the whole map: pool LDs
	 * past FMD_MAX_LD_POOL included, which are not kept as components.
	 * Only a count if the map was read whole (ld_map_complete).
	 */
	uint8_t ld_count;                    /* Number of LDs assigned to head */

	/* Link properties (from Get MHD Info) */
	uint8_t max_link_width;
	uint8_t negotiated_link_width;

	/* Host attachment info */
	char attached_host_id[FMD_MAX_ID_LEN]; /* Connected host, if known */

	/*
	 * The switch port this head is on, NULL if it is on a host directly.
	 * A head is a CXL port of the device (CXL r4.0 Section 2.5), so each
	 * head has a link of its own: the heads of one device are on
	 * different ports, of one switch or of several.
	 */
	struct fmd_port *port;
};

/*
 * What a CCI that reaches a Multi-Headed device is, as cxl-fmd takes it.
 *
 * "Multi-Headed Devices shall expose a dedicated Component Command
 * Interface (CCI), the LD Pool CCI, for management of all LDs within the
 * device. The LD Pool CCI may be exposed as an MCTP-based CCI or can be
 * accessed via the Tunnel Management Command command through a head's
 * Mailbox CCI" (CXL r4.0 Section 2.5), and "The FMLD within each head of
 * an MH-MLD shall expose and manage only the LDs that are mapped to that
 * head" (Section 2.5.1). No command says which a CCI is: the role is
 * inferred from what the CCI answers (see the roles).
 */
enum fmd_cci_role {
	FMD_CCI_UNKNOWN = 0,	/* the device's, by its serial number; no more known */
	/*
	 * The LD Pool CCI: it answered Get Multi-Headed Info (5500h) with
	 * no tunnel. The MHD command set "is required on the LD Pool CCI"
	 * (Section 7.6.7.5); that it is not answered elsewhere is cxl-fmd's
	 * inference.
	 */
	FMD_CCI_POOL,
	/*
	 * A head's Mailbox CCI, through which the LD Pool CCI is reached
	 * with the Tunnel Management Command, Target Type 1 (Section
	 * 7.6.7.3.1). Discovery finds none (no tunnelled probe is sent).
	 */
	FMD_CCI_HEAD_MAILBOX,
	/*
	 * The FM-owned LD of a head that presents an MLD: it answered Get LD
	 * Info (5400h) and not Get Multi-Headed Info. It sees only that
	 * head's LDs, by head-local LD-IDs (Section 2.5.1), and is not sent
	 * commands for the pool.
	 */
	FMD_CCI_HEAD_FMLD,
};

/*
 * One way to reach a device: an endpoint, and the path through it, if
 * any, to the CCI whose role this is. A switch-attached head is reached
 * on the switch's endpoint through its port.
 */
struct fmd_route {
	struct cxlmi_endpoint *ep;
	enum fmd_cci_role role;
	struct fmd_path path;		/* from ep to the CCI: no hops for none */
	int head;			/* index of the head the CCI is of; -1 if not known */
	uint16_t msg_limit;		/* as fmd_component.msg_limit */
};

#define FMD_MAX_ROUTES 8

/*
 * Multi-Headed Device (MHD)
 *
 * A Type 3 device with multiple CXL upstream ports (heads), allowing
 * multiple hosts to share the device's memory. Can present as:
 * - MH-SLD: Each head sees one LD (1:1 head-to-LD mapping)
 * - MH-MLD: Each head sees multiple LDs (up to 16 per head)
 *
 * Uses LD Pool CCI for device-wide LD management.
 * Individual heads may use head-local CCIs for binding.
 *
 * Children: fmd_head nodes, fmd_ld nodes (pool LDs), fmd_mem_domain
 */
struct fmd_mhd {
	struct fmd_component base;

	/* CCI Identify (0001h) response */
	struct cxlmi_cmd_identify_rsp identify;

	/* Supported CCI commands bitmask */
	uint64_t supported_cmds;

	/*
	 * The CCIs the device was found on, each with its role. base.ep is
	 * the one discovery read the device on. See fmd_mhd_pool_route().
	 */
	struct fmd_route routes[FMD_MAX_ROUTES];
	int nroutes;

	/* Multi-Head configuration (from Get MHD Info or identify) */
	uint8_t num_heads;                   /* Number of heads (CXL ports) */

	/* LD Pool configuration */
	uint8_t total_lds;                   /* Total LDs in pool */
	uint8_t max_lds;                     /* Maximum pool size */
	uint8_t memory_granularity;          /* 256MB units */
	/*
	 * The whole LD Map of Get Multi-Headed Info (5500h) was read, all
	 * total_lds entries of it, though only FMD_MAX_LD_POOL LDs are
	 * kept: each head's ld_count is then what the device maps to it.
	 */
	bool ld_map_complete;

	/*
	 * Get LD Info (5400h) Memory Size on the LD Pool CCI, as for an MLD
	 * (struct fmd_mld). Not valid if the LD Pool CCI does not answer it:
	 * nothing requires it to (cxl-fmd's reading of Section 7.6.7.5).
	 */
	uint64_t pool_capacity;
	bool pool_capacity_valid;

	/* QoS capability */
	uint8_t qos_telemetry_capability;    /* Bit 0: Egress Port Backpressure */

	/* QoS Control (device-wide, from Get QoS Control 5403h) */
	struct {
		bool enabled;
		bool temp_throughput_reduction_enabled;
		uint8_t egress_moderate_pct;
		uint8_t egress_severe_pct;
		uint8_t backpressure_sample_interval;
		uint16_t reqcmp_basis;
		uint16_t completion_collection_interval;
	} qos_control;

	/* QoS Status (device-wide, from Get QoS Status 5405h) */
	struct {
		bool backpressure_avg_valid;
		uint8_t backpressure_avg_pct;
	} qos_status;

	/* Dynamic capacity capabilities (NULL if not a DCD) */
	struct fmd_dcd_info *dcd;
	/* Get DCD Info failed for the moment: asked again (fmd_dcd_retry_pending()) */
	bool dcd_pending;
	struct fmd_retry dcd_retry;
};


/*
 * Memory Domain - addressable memory region
 *
 * Child of fmd_sld, fmd_mld or fmd_mhd.
 * Children: fmd_mem_chunk
 */
struct fmd_mem_domain {
	struct fmd_component base;

	uint64_t capacity;
	uint64_t remaining;

	/* the number in the Id of the next chunk a POST makes: only goes up */
	unsigned int next_chunk;

	/* QoS settings */
	struct {
		bool enabled;
		uint8_t egress_moderate_pct;
		uint8_t egress_severe_pct;
	} qos;
};

/*
 * Memory Chunk - allocated memory region
 *
 * Child of fmd_mem_domain.
 */
struct fmd_mem_chunk {
	struct fmd_component base;

	uint64_t base_address;
	uint64_t size;
	char address_range_type[16];       /* "PMEM", "Volatile", or "" if not known */
	/*
	 * The LD whose allocation the chunk is part of: an LD-ID of an MLD,
	 * a pool index of a Multi-Headed device, -1 for none (an SLD's
	 * chunk). Its URIs are built from it when served.
	 */
	int backing_ld;
	/*
	 * A Volatile chunk of an SLD whose Set Partition Info (4101h) was not
	 * Immediate: "the change in partitioning shall become the "next"
	 * configuration, to become active on the next reset" (CXL r4.0
	 * Table 8-311). Until Get Partition Info (4100h) shows it active it
	 * is served StandbyOffline and is in no Connection, and it keeps its
	 * range of the domain, so that no other chunk takes it (cxl-fmd's
	 * choices): see fmd_sld_partition_refresh(). @staged_vmem is the Next
	 * Volatile Capacity it was staged with, in units of 256 MB. Which
	 * resets the device says it waits for is its SLD's
	 * set_partition_effect.
	 *
	 * @removing is a staged chunk that was active, and whose DELETE
	 * staged a decrease: the device keeps the capacity active until the
	 * reset. It is served and kept as a staged one is, and goes once a
	 * read shows no change pending (fmd_sld_chunk_deleted()); its
	 * @staged_vmem is the Next Volatile Capacity of the decrease.
	 */
	bool staged;
	bool removing;
	uint64_t staged_vmem;
};


/*
 * Dynamic Capacity policies: the FMD_DC_ADD_* and FMD_DC_REL_* masks are those
 * of Get DCD Info (CXL r4.0 Table 7-65), whose Bit[3] of the add policies
 * "Must be 0": cxl-fmd uses it for Enable Shared Access, which a device
 * cannot advertise. The FMD_DC_POLICY_* values are the Selection Policy of
 * Table 7-72 and the Removal Policy of Table 7-73.
 */
#define FMD_DC_ADD_FREE            0x01
#define FMD_DC_ADD_CONTIGUOUS      0x02
#define FMD_DC_ADD_PRESCRIPTIVE    0x04
#define FMD_DC_ADD_SHARED_ACCESS   0x08

#define FMD_DC_REL_TAG_BASED       0x01
#define FMD_DC_REL_PRESCRIPTIVE    0x02

/* Initiate DC Add (5604h) selection policy values */
#define FMD_DC_POLICY_FREE          0
#define FMD_DC_POLICY_CONTIGUOUS    1
#define FMD_DC_POLICY_PRESCRIPTIVE  2
#define FMD_DC_POLICY_SHARED_ACCESS 3

/* Initiate DC Release (5605h) flags */
#define FMD_DC_REL_POLICY_MASK      0x0F
#define FMD_DC_REL_POLICY_TAG_BASED 0
#define FMD_DC_REL_POLICY_PRESCRIPTIVE 1
#define FMD_DC_REL_FORCED_REMOVAL   0x10
#define FMD_DC_REL_SANITIZE         0x20

/*
 * DC region flags: 5601h Region Configuration, Attributes1 byte
 * (CXL r4.0 Table 7-68). Bit positions follow the CDAT DSMAS Flags field.
 */
#define FMD_DC_REGION_NONVOLATILE   (1 << 2)
#define FMD_DC_REGION_SHAREABLE     (1 << 3)
#define FMD_DC_REGION_HW_COHERENT   (1 << 4)
#define FMD_DC_REGION_INTERCONNECT_DCM (1 << 5)
#define FMD_DC_REGION_READ_ONLY     (1 << 6)

/*
 * Whether a host's extents are those of its last Get DC Region Extent
 * Lists (5603h): never read, read, kept from an earlier read after the
 * last one failed (STALE), or to be read again (DIRTY): a DC event record
 * named the host, the log overflowed, a command to it was accepted and it
 * is about to be read, or a command's outcome is not known, and the host
 * has not been read since. A record that is cleared is not reported
 * again, so STALE and DIRTY hosts are read again on every --event-poll
 * tick until a read completes (cxl-fmd's choice; see
 * fmd_dcd_retry_stale()).
 */
enum fmd_dc_sync {
	FMD_DC_SYNC_NEVER = 0,		/* not read yet */
	FMD_DC_SYNC_OK,			/* the last read completed */
	FMD_DC_SYNC_STALE,		/* the last read failed */
	FMD_DC_SYNC_DIRTY,		/* to be read: a record, an overflow or a command */
};

/* Whether a host's DC state is not known to be what the device has now */
static inline bool fmd_dc_sync_behind(enum fmd_dc_sync sync)
{
	return sync == FMD_DC_SYNC_STALE || sync == FMD_DC_SYNC_DIRTY;
}

/*
 * One Dynamic Capacity Tag Information entry of Dynamic Capacity List Tags
 * (5608h, Table 7-78): the bitmaps are kept as the device sent them, bit n
 * of byte n / 8 for LD n.
 */
struct fmd_dc_tag {
	uint8_t tag[FMD_DC_TAG_LEN];
	bool    fm_ref;                             /* Flags Bit[0], FM Holds Reference */
	uint8_t ref[FMD_DC_LD_BITMAP_BYTES];        /* Reference Bitmap: LDs that accepted */
	uint8_t pend[FMD_DC_LD_BITMAP_BYTES];       /* Pending Reference Bitmap */
};

/* The device's tag list, as the last complete 5608h read gave it */
struct fmd_dc_tags {
	struct fmd_dc_tag *v;
	uint32_t n;
	uint32_t gen;                       /* Generation Number (Table 7-77) */
	uint8_t  validity;                  /* Validity Bitmap: Bit[0] ref, Bit[1] pending */
	bool     known;                     /* the last read completed */
	bool     unsupported;               /* the device answered Unsupported */
	time_t   read_at;                   /* when the last complete read was; 0: never */
};

/*
 * The tag list is not known for a reason other than the device answering
 * Unsupported: a read failed, or kept changing, or none was made. What it
 * would say (an add an LD has not answered, an FM reference) is not known.
 */
static inline bool fmd_dc_tags_failed(const struct fmd_dc_tags *tags)
{
	return !tags->known && !tags->unsupported;
}

/* Bit @ld of a 5608h LD bitmap; false past LD 255 */
static inline bool fmd_dc_bm_test(const uint8_t *bm, unsigned int ld)
{
	return ld <= FMD_DC_MAX_HOST_ID && ((bm[ld / 8] >> (ld % 8)) & 1);
}

/* How a mock host answers (struct fmd_dcd_info's mock_host) */
enum fmd_dc_mock_answer {
	FMD_DC_MOCK_ALL,	/* accepts, or releases, all of it */
	FMD_DC_MOCK_PART,	/* the first half of an add; the first extent of a release */
	FMD_DC_MOCK_NONE,	/* accepts none of an add */
	FMD_DC_MOCK_NEVER,	/* does not answer */
};

struct fmd_dc_mock_host {
	bool set;			/* the file has "host_response" */
	int after_ticks;		/* turns of the event loop before it answers */
	enum fmd_dc_mock_answer add;
	enum fmd_dc_mock_answer release;
};

/*
 * Mock only: an add a host has not answered, or a release it has not
 * carried out: its capacity, as offsets into the host's region (@phys),
 * and the turns of the event loop left before the host answers.
 */
struct fmd_dc_mock_piece {
	uint64_t phys;
	uint64_t len;
	uint16_t shared_seq;
};

struct fmd_dc_mock_offer {
	int host_id;
	uint8_t tag[FMD_DC_TAG_LEN];
	uint8_t region_id;
	int ticks;
	int n;
	struct fmd_dc_mock_piece *pieces;
	struct fmd_dc_mock_offer *next;
};

/* DC event record handles kept read and not cleared: a page of them */
#define FMD_DC_UNCLEARED_MAX 20
/* adds that ended unanswered whose record may still come, a device */
#define FMD_DC_OWED_MAX 8

/*
 * Device-wide Dynamic Capacity capabilities
 *
 * From FM-API Get DCD Info (5600h). Attached to fmd_sld, fmd_mld or
 * fmd_mhd when the device supports dynamic capacity. Redfish exposes it as
 * PCIeDevice.CXLDevice/DynamicCapacity.
 */
struct fmd_dcd_info {
	uint8_t  num_hosts;
	uint8_t  num_regions;               /* Supported DC regions (1..8) */
	uint16_t add_policies;              /* FMD_DC_ADD_* bitmask */
	uint16_t release_policies;          /* FMD_DC_REL_* bitmask */
	uint8_t  sanitize_cfg_mask;         /* bit N: region N sanitize configurable */
	uint64_t total_dc_capacity;         /* bytes */
	uint64_t blk_sz_mask[FMD_MAX_DC_REGIONS]; /* bit n: 2^n byte block supported */

	/* Per-host counters for SLDs (MLD/MHD keep them on fmd_ld) */
	uint32_t extents_supported;
	uint32_t extents_available;
	uint32_t tags_supported;
	uint32_t tags_available;

	/* Host 0's 5603h state for SLDs (MLD/MHD keep it on fmd_ld) */
	uint32_t dc_ext_gen;
	uint8_t  dc_sync;                   /* enum fmd_dc_sync */
	int      dc_sync_err;
	time_t   dc_regions_read;           /* as on fmd_ld */
	time_t   dc_extents_read;

	/* Dynamic Capacity List Tags (5608h); the mock builds its own */
	struct fmd_dc_tags tags;

	/*
	 * Hardware: the handles of the DC event records read and not yet
	 * cleared (a Clear Event Records that failed): they are read again,
	 * and are not the answer to an add sent after them
	 */
	uint16_t dc_uncleared[FMD_DC_UNCLEARED_MAX];
	int n_dc_uncleared;
	/*
	 * Hardware: the adds that ended, or were deleted, with no answer of
	 * their host seen (fmd_dc_add_unanswered()). A zero-length Add
	 * Capacity Response record read later may be one of theirs
	 * (dc_owed_take()), and is then not taken as the answer of an add
	 * that is followed, whichever of the two was sent first.
	 * Kept in memory only.
	 */
	struct fmd_dc_owed {
		int host_id;
		uint8_t tag[FMD_DC_TAG_LEN];
	} dc_owed[FMD_DC_OWED_MAX];
	int n_dc_owed;
	/*
	 * Hardware: the adds that ended on capacity in the extent list, or
	 * were deleted while held on the tag's Reference Bitmap, with no
	 * record with capacity of their host and Tag read while they ran.
	 * That record, read later, is theirs, and not the answer of an add
	 * in dc_owed. Kept in memory only.
	 */
	struct fmd_dc_owed dc_cap_due[FMD_DC_OWED_MAX];
	int n_dc_cap_due;

	/* Mock only: FM-referenced capacity no host holds */
	struct fmd_dc_mock_hold *mock_orphans;
	/* Mock only: the tags the FM holds a reference on (5606h) */
	uint8_t (*mock_refs)[FMD_DC_TAG_LEN];
	uint32_t n_mock_refs;
	/*
	 * Mock only: the file's "tags" entries, merged into every 5608h list
	 * the mock builds; their Pending Reference Bitmap bits model adds a
	 * device's 5603h does not list (cxl-fmd's mock, docs/mock-topology.md)
	 */
	struct fmd_dc_tag *mock_tags;
	uint32_t n_mock_tags;
	/*
	 * Mock only: a fault of the file had the last read of the tag list
	 * fail, and no read of it has completed since (src/dcd.c)
	 */
	bool mock_tags_unread;
	/*
	 * Mock only: how the mock's hosts answer an add or a release, the
	 * file's "host_response" (docs/mock-topology.md). Without one a host
	 * answers at once, as the command is carried out.
	 */
	struct fmd_dc_mock_host mock_host;
	/* Mock only: adds the hosts have not answered, and releases */
	struct fmd_dc_mock_offer *mock_offers;
	struct fmd_dc_mock_offer *mock_releases;
};

/*
 * DC Region - one host's view of a dynamic capacity region
 *
 * From FM-API Get Host DC Region Configuration (5601h).
 * Child of fmd_sld (host 0) or of the fmd_ld the host is bound to.
 * Redfish: CXLLogicalDevices/{ld}/MemoryRegions/{region}
 */
struct fmd_dc_region {
	struct fmd_component base;

	uint8_t  region_id;                 /* 0..num_regions-1 */
	uint16_t host_id;                   /* FM-API Host ID */
	uint64_t base_dpa;                  /* Region Base */
	uint64_t decode_len;                /* Region Decode Length */
	uint64_t region_len;                /* Region Length */
	uint64_t block_size;                /* Region Block Size */
	uint8_t  flags;                     /* FMD_DC_REGION_* */
	bool     sanitize_on_release;
};

/*
 * DC Extent - one host's extent
 *
 * One entry of the Extent List that Get DC Region Extent Lists (5603h)
 * returns "for the specified host" (Table 7-71), keyed by Host ID and
 * Starting DPA. "The DPA ranges exposed by the device to each host are
 * independent of one another" (Section 9.13.3), so the same DPA on two
 * hosts is two extents, and capacity two hosts share is one extent per
 * host with the same Tag. Child of the fmd_sld/fmd_mld/fmd_mhd.
 * Redfish: PCIeDevices/{dev}/MemoryExtents/ext_<ld>_<dpa>
 */
struct fmd_dc_extent {
	struct fmd_component base;

	uint16_t host_id;                   /* Host ID (LD-ID) whose list has it */
	uint64_t start_dpa;                 /* in this host's DPA space */
	uint64_t len;
	uint8_t  tag[FMD_DC_TAG_LEN];       /* all zero: no tag (cxl-fmd's choice) */
	uint16_t shared_seq;
	uint8_t  region_id;                 /* this host's region, or FMD_DC_REGION_NONE */
	/*
	 * Which extent of this run it is: given when the host is first seen
	 * with an extent at this DPA (fmd_dc_extent_add()), and kept while
	 * each read of the host lists one there. Capacity released and added
	 * again at the DPA, with a read between that did not list it, is
	 * another extent with the Id of the first: this tells them apart in
	 * the entity tag (fmd_dc_extent_etag()). One released and added again
	 * between two reads is not told apart by it.
	 */
	uint64_t seq;
	/*
	 * Mock only: the topology file has the host not answered the add. The
	 * mock's 5608h list and its Prescriptive release take it; Redfish
	 * does not show it, and nothing read from a device sets it.
	 */
	bool     pending;
};

/*
 * Mock only: capacity an FM reference keeps allocated that no host holds
 * any more (Section 7.6.7.6.7). It is not an extent of any host's list,
 * so it is no MemoryExtent; it counts against the region it is in.
 * @phys is the offset from the region base.
 */
struct fmd_dc_mock_hold {
	uint8_t  tag[FMD_DC_TAG_LEN];
	uint8_t  region_id;
	uint16_t shared_seq;                /* given back by Enable Shared Access */
	uint64_t phys;
	uint64_t len;
	struct fmd_dc_mock_hold *next;
};


/*
 * Host System - CXL memory initiator
 *
 * Represents a host that can access CXL memory. For switch-attached
 * topologies, hosts connect via VCS upstream ports (USPs). For direct-
 * attached devices, the host is implicit.
 *
 * Hosts are Redfish Systems with Fabric Endpoints (EntityRole=Initiator).
 */
struct fmd_host {
	struct fmd_component base;

	char name[64];               /* Human-readable name */

	/*
	 * Switch attachment (for switch-attached hosts). A VCS ID is the
	 * switch's: VCS 0 of one switch and VCS 0 of another are two hosts,
	 * and a host is given only what is on the switch its root port is on.
	 */
	char switch_id[FMD_MAX_ID_LEN]; /* switch whose VCS this host is on */
	uint8_t vcs_id;              /* VCS this host connects through */
	uint8_t usp_port_id;         /* USP port number */

	/* Direct-attached flag (no switch involved) */
	bool direct_attached;
};


/*
 * Connection Access Capabilities (bitmask)
 */
#define FMD_ACCESS_READ  0x01
#define FMD_ACCESS_WRITE 0x02

/*
 * Connections derived from the switch (src/conn_view.c)
 *
 * A switch-attached Connection is a vPPB binding, as last read with Get
 * Virtual CXL Switch Info (5200h): the FM "issues Get Virtual CXL Switch
 * Info for each enabled VCS to check for all bound vPPBs in the system
 * and create a list of binding targets" (CXL r4.0 Section 7.6.6.2). No
 * field of it records who made a binding, and bindings exist that
 * cxl-fmd never made, so none is stored: a Connection is computed, when
 * it is needed, from the VCS tables and the binds and unbinds cxl-fmd has
 * under way. That a Connection is a binding is cxl-fmd's choice.
 */

/* LD ID of a bind target that is not an LD: "Must be FFFFh for other EP types" (Table 7-35) */
#define FMD_LD_NONE 0xFFFF

/* Room for a Connection ID: "{switch}_vcs{V}_vppb{P}_p{N}_ld{L}" */
#define FMD_CONN_ID_LEN 160

/*
 * What a vPPB is bound to, and where: the fields of Bind vPPB (Table
 * 7-35), with the switch. @ld_id is FMD_LD_NONE unless the Binding Status
 * is 03h, Bound LD.
 */
struct fmd_bind_key {
	char     switch_id[FMD_MAX_ID_LEN];
	uint8_t  vcs_id;		/* Virtual CXL Switch ID, not an index */
	uint8_t  vppb_id;		/* index of the vPPB within the VCS */
	uint8_t  port_id;		/* Physical Port ID */
	uint16_t ld_id;			/* LD-ID, or FMD_LD_NONE */
};

enum fmd_bind_op_kind {
	FMD_BIND_OP_BIND,		/* Bind vPPB (5201h) */
	FMD_BIND_OP_UNBIND,		/* Unbind vPPB (5202h) */
};

/*
 * A vPPB's binding as last read with Get Virtual CXL Switch Info (Table
 * 7-34): its Binding Status, its Bound Port ID ("Valid only when Binding
 * Status is 02h or 03h"; 0 otherwise) and its Bound LD ID ("Valid only when
 * vPPB[Start vPPB] Binding Status is 03h"; FMD_LD_NONE otherwise). @read is
 * false when its VCS could not be read the last time it was asked for, or
 * has no such vPPB: then nothing is known of it.
 */
struct fmd_vppb_seen {
	bool read;
	enum fmd_vppb_binding_status status;
	uint8_t port_id;
	uint16_t ld_id;
};

/* vPPB @vppb_id of VCS @vcs_id of @sw, as its table has it now */
void fmd_vppb_seen(struct fmd_switch *sw, uint8_t vcs_id, uint8_t vppb_id,
		   struct fmd_vppb_seen *seen);

/*
 * A bind or an unbind the switch is carrying out in the background for
 * cxl-fmd. It lives only while that runs: a vPPB being bound or unbound
 * reads 01h, and its Bound Port ID is "Valid only when Binding Status is
 * 02h or 03h" and its Bound LD ID "Valid only when vPPB[Start vPPB]
 * Binding Status is 03h" (Table 7-34), so what it is becoming is known
 * only from here. Kept on ctx->binding_ops,
 * fabric_lock held exclusively to change, shared to read.
 */
struct fmd_binding_op {
	struct fmd_bind_key key;
	enum fmd_bind_op_kind kind;
	uint8_t unbind_option;		/* Unbind Option (Table 7-36), for an unbind */
	/*
	 * The vPPB as read before the command was sent, after the VCSs
	 * were read for it: a vPPB that already read what the command asks
	 * for shows nothing of the command when it reads that afterwards
	 * (task_judge()). Of a forced unbind sent while an unbind runs, the
	 * vPPB before the first: it is the same unbind.
	 */
	struct fmd_vppb_seen before;
	char task_id[FMD_TASK_ID_LEN];
	/*
	 * Its task is Interrupted: the switch could not be asked how it went.
	 * Kept until the vPPB, read again, no longer reads 01h
	 * (fmd_tasks_reconcile()), or its switch is gone.
	 */
	bool lost;
	/*
	 * The sequence number of the binding it is of (struct
	 * fmd_binding_inst): of an unbind, the one the binding has; of a
	 * bind, one given for the binding being made. The Connection's
	 * entity tag is made of it while the op stands.
	 */
	uint64_t seq;
	struct fmd_binding_op *next;
};

/*
 * A binding this run of cxl-fmd made. Advisory only: it feeds the
 * Oem.Cxl.Origin of a switch-attached Connection ("Service" or
 * "Discovered"; a direct-attached one's is "Inferred" or "Configured"),
 * and never decides whether a Connection exists. Dropped when the vPPB
 * no longer holds the key (kept while cxl-fmd's unbind of it is under way,
 * until it is over), and lost on a restart: nothing the switch
 * reports says who made a binding (Table 7-34, Table 7-80). Kept on
 * ctx->binding_marks, under fabric_lock as the operations are.
 */
struct fmd_binding_mark {
	struct fmd_bind_key key;
	struct fmd_binding_mark *next;
};

/*
 * A binding a vPPB holds, as one of the bindings there have been: a
 * Connection's ID is computed from the key, so a binding that is undone
 * and made again has the ID of the one before it, and @seq is what tells
 * the two apart (the Connection's entity tag is made of it,
 * fmd_conn_etag()). Given when the binding is first seen held (before the
 * server starts, for those there are then), or made by this run
 * (fmd_binding_mark_add()), and dropped when the vPPB no longer holds the
 * key (fmd_binding_marks_prune()); while cxl-fmd's unbind of it is under
 * way, and the vPPB reads 01h, it is kept until the unbind is over
 * (fmd_binding_op_remove()), as its mark is. A binding undone
 * and made again by something else between two reads of the switch is not
 * told apart: the vPPB was never seen without it. Kept on
 * ctx->binding_insts, under fabric_lock as the marks are.
 */
struct fmd_binding_inst {
	struct fmd_bind_key key;
	uint64_t seq;
	struct fmd_binding_inst *next;
};

enum fmd_conn_kind {
	FMD_CONN_SWITCH,		/* a vPPB binding */
	FMD_CONN_DIRECT,		/* a device on a host's link, no switch */
};

/* What a Connection's Status says. Their meaning is cxl-fmd's choice. */
enum fmd_conn_state {
	FMD_CONN_ENABLED,		/* bound, and the target is known */
	FMD_CONN_STARTING,		/* a bind of it is under way */
	FMD_CONN_UPDATING,		/* an unbind of it is under way */
	FMD_CONN_ABSENT,		/* bound, and no device is on the port */
	FMD_CONN_UNRESOLVED,		/* bound, and what it reaches is not known */
};

/*
 * A Connection, computed by the functions below.
 *
 * LIFETIME: a view holds raw pointers into the topology, the VCS tables
 * and ctx->binding_ops. It is valid only while the caller holds both
 * ctx->fabric_lock (shared or exclusive) and the topology read lock, as it
 * did when the view was computed. Copy what is needed (the ID, the key:
 * switch, VCS, vPPB, port and LD) before letting either go. No view, nor
 * any pointer taken from one, may be kept across a lock release or across
 * a Bind vPPB (5201h) or Unbind vPPB (5202h) sent to the switch, which
 * reads the VCSs again. The functions take no locks themselves.
 */
struct fmd_conn_view {
	char id[FMD_CONN_ID_LEN];
	enum fmd_conn_kind kind;
	struct fmd_bind_key key;		/* FMD_CONN_SWITCH only */
	const struct fmd_host *host;		/* the initiator */
	const struct fmd_switch *sw;		/* NULL for FMD_CONN_DIRECT */
	/*
	 * What the binding reaches: an SLD, an LD of an MLD or a pool LD
	 * of a Multi-Headed device, or a head that presents an MLD (see
	 * fmd_bind_target()). NULL if no device is on the port, or the
	 * binding reaches nothing cxl-fmd knows on it.
	 */
	const struct fmd_component *target;
	const struct fmd_component *device;	/* the SLD, MLD or MHD; NULL if gone */
	const struct fmd_ld *ld;		/* the target if it is an LD, else NULL */
	const struct fmd_head *head;		/* the head of an MHD, if any */
	enum fmd_conn_state state;
	const struct fmd_binding_op *op;	/* the bind or unbind under way */
	bool made_here;				/* a struct fmd_binding_mark has it */
};


/*
 * Hash table for O(1) component lookup
 */
struct fmd_hash_table {
	struct fmd_component *buckets[FMD_HASH_BUCKETS];
	int count;
};

/*
 * Topology - tree representation of the CXL fabric
 */
struct fmd_topology {
	pthread_rwlock_t lock;

	/* Root of the tree */
	struct fmd_fabric *root;

	/* Hash table for O(1) lookup by ID */
	struct fmd_hash_table components;

	/* Generation counter for change tracking */
	uint32_t generation;

	/* this run's boot id (FMD_BOOT_ID_LEN), in Task and POSTed chunk Ids */
	char boot_id[FMD_BOOT_ID_LEN];

	/*
	 * Switches, ports, devices, LDs and hosts added and removed since
	 * the start: what changed, not only how many there are now.
	 */
	unsigned int added;
	unsigned int removed;
};


struct fmd_redfish {
	struct MHD_Daemon *daemon;
};


/* src/sysfs.c: what the kernel says of a /dev/cxl node, read from sysfs */
enum fmd_sysfs_kind {
	/* a Type 3 memory device: Identify is not sent */
	FMD_SYSFS_TYPE3,
	/* of class 0C0B00h, or with no sysfs not named memN: it is sent */
	FMD_SYSFS_IDENTIFY,
	/* anything else: not discovered */
	FMD_SYSFS_SKIP,
};

/*
 * A PID binding an ISL that went down was on (fmd_pbr_sync()): "The FM
 * requires an inventory of users of an ISL to correctly resolve an ISL
 * Down event" (CXL r4.0 Section 7.7.11.4.1). vPPB vppb of VCS vcs of the
 * Host ES hes, bound to ds_pid, and VCS ds_vcs of the Downstream ES des,
 * bound to host_pid, as they were read when the ISL went down, before any
 * route was written round it; where, the end of the ISL their routes went
 * out ("port N of <switch>"). Each half is unbound (src/pid_bind.c) once
 * its switch is reached, and is done once it reads unbound: vdsp_done,
 * vusp_done. A try that does not get there backs off (retry).
 */
struct fmd_isl_user {
	char hes[FMD_MAX_ID_LEN];
	uint8_t vcs;
	uint8_t vppb;
	char des[FMD_MAX_ID_LEN];
	uint8_t ds_vcs;
	uint16_t host_pid;
	uint16_t ds_pid;
	char where[FMD_MAX_ID_LEN + 16];
	bool vdsp_done;
	bool vusp_done;
	struct fmd_retry retry;
};

struct fmd_ctx {
	/* libcxlmi context */
	struct cxlmi_ctx *cxlmi;

	/* Discovered topology */
	struct fmd_topology topology;

	/* Binds and unbinds under way, and bindings made by this run (src/conn_view.c) */
	struct fmd_binding_op *binding_ops;
	struct fmd_binding_mark *binding_marks;
	struct fmd_binding_inst *binding_insts;
	uint64_t binding_seq;		/* the last one given */
	uint64_t dc_extent_seq;		/* the same of extents, under dcd_lock */
	/*
	 * The Connection whose switch the request under way has read for
	 * its If-Match or If-None-Match (fmd_redfish_connection_read()):
	 * the unbind it then asks for does not read again before it looks
	 * the Connection up, so that it is the one the condition was
	 * evaluated against. Set and
	 * cleared within one request, under fabric_lock held for writing.
	 */
	char unbind_read[FMD_CONN_ID_LEN];

	/* Redfish HTTP server */
	struct fmd_redfish redfish;

	/* Mock topology (NULL if using real hardware) */
	struct fmd_mock_fabric *mock_fabric;

	/* Runtime state */
	enum fmd_log_level log_level;

	/*
	 * The fds of the endpoints libcxlmi listens to for Event
	 * Notifications, and those endpoints (src/events.c): notify_cap of each
	 */
	struct pollfd *notify_fds;
	struct cxlmi_endpoint **notify_eps;
	size_t notify_cap;
	/*
	 * The kernel cannot listen to one endpoint (Linux before 6.17): said,
	 * and cxl-fmd listens with wildcard sockets of its own, for MCTP
	 * message types 08h and 07h on every network (-1 if not open), opened
	 * by the first endpoint asked, and one not open by the next, unless
	 * refused for EACCES (src/events.c)
	 */
	bool notify_wildcard;
	int notify_sd[2];
	int notify_wildcard_err[2];	/* why each last failed, or 0 */
	/* no CAP_NET_BIND_SERVICE, an endpoint another process listens to: said */
	bool notify_denied, notify_in_use;
	int64_t next_dc_poll_ms;	/* CLOCK_MONOTONIC, 0 = not armed */
	int64_t next_rescan_ms;		/* likewise, for fmd_rescan() */

	/*
	 * What cxl-fmd keeps of each endpoint is hung off it, with
	 * cxlmi_endpoint_set_userdata() (struct fmd_endpoint, in
	 * src/discovery.c): whether it is known or to be retried, and
	 * whether it was opened through the kernel's mailbox (/dev/cxl),
	 * whose event logs are not the FM's (fmd_endpoint_owns_events()),
	 * with what its device in sysfs says it is (fmd_sysfs_identify()).
	 * How many endpoints have been discovered, or found to be a known
	 * device, which numbers the next; and how many answered Identify but
	 * could not be discovered for the moment, and are asked again.
	 */
	int nknown_eps;
	int nretry_eps;
	/*
	 * Serializes DCD state changes (refresh, event drain, add/release)
	 * across the event loop and the Redfish threads. The topology rwlock
	 * only covers single add/remove calls, not a whole refresh.
	 */
	pthread_mutex_t dcd_lock;

	/* Operations in the background (src/tasks.c), newest first */
	struct fmd_task *tasks;
	int task_next_id;

	/* The operation journal (src/journal.c); NULL when there is none */
	struct fmd_journal *journal;

	/*
	 * The state of the fabric: the topology, the VCS tables of the
	 * switches, the connections, and everything hanging off them. None of
	 * it has a lock of its own, and a change spans several of them and
	 * commands to the hardware: a bind reads the VCSs, picks a vPPB, sends
	 * the command and reads them again.
	 *
	 *  - A request that only reads (GET) holds it shared. Any number run
	 *    at once, on the threads of the HTTP server.
	 *  - A request that changes anything holds it exclusively, and so
	 *    does the event loop while it brings dynamic capacity up to date.
	 *
	 * libcxlmi takes no locks: commands on an endpoint are the caller's
	 * to keep apart. Whoever holds this exclusively is the only one
	 * sending any. The few commands a reader sends are kept apart by
	 * fmd_cci_read_lock().
	 *
	 * Taken before dcd_lock. Writers are preferred, so that a stream of
	 * readers does not keep a change waiting.
	 */
	pthread_rwlock_t fabric_lock;

	/* Configuration */
	struct {
		uint16_t port;
		bool scan_mctp;
		bool scan_ioctl;
		/*
		 * --allow-mctp-restricted: send the commands Table 8-308
		 * marks O4 for MCTP (see fmd_mctp_restricted_allowed())
		 */
		bool allow_mctp_restricted;
		unsigned int event_poll_sec;	/* 0 disables */
		unsigned int rescan_sec;	/* 0 disables */
		unsigned int http_threads;	/* threads serving requests */
		char *mock_topology_path;
		char *state_dir;		/* --state-dir: the journal's */
		/*
		 * --pbr-manage: register as the primary FM of PBR switches
		 * (fmd_pbr_claim()) and write to them. Without it cxl-fmd
		 * only observes a PBR fabric. Never set with --check.
		 */
		bool pbr_manage;
		/* --fm-pid: this FM's own PID, FMD_PID_NONE if not given */
		uint16_t fm_pid;
		/*
		 * --pbr-isl-latency-ns: the latency of an ISL, for the
		 * latency of a PID binding that is not given (src/pid_bind.c);
		 * 0 if not given
		 */
		unsigned int pbr_isl_latency_ns;
		/*
		 * --pbr-pids: the PIDs cxl-fmd assigns are of first to last
		 * (fmd_pid_alloc()). Only a range that was given is checked
		 * not to hold fm_pid: fmd_pbr_pid_map() has it in use.
		 */
		uint16_t pid_first, pid_last;
		/* cleared by --no-pbr: no PBR command at all is sent */
		bool pbr_probe;
	} config;

	/* What cxl-fmd is to a PBR fabric (src/pbr.c) */
	struct fmd_pbr_ctx {
		/*
		 * The UUID this FM registers with (Claim Ownership, CXL r4.0
		 * Table 8-304) and knows its own switches by (Identify PBR
		 * Component, Table 8-303), in the order RFC 4122 writes it;
		 * see fmd_fm_identity_load()
		 */
		uint8_t fm_uuid[16];
		bool fm_uuid_valid;
		/*
		 * The claims (claim_id, claim_made of struct fmd_pbr_switch) of
		 * switches that were being discovered and could not be
		 * for the moment, and so were not kept: each by the
		 * endpoint and the Device Serial Number of Identify, with
		 * the PID it assigned and, of one whose outcome was not
		 * read, the Id of its record ("" otherwise) and what Claim
		 * Ownership returned. See fmd_pbr_claim_keep().
		 */
		struct fmd_pbr_pending {
			struct cxlmi_endpoint *ep;
			uint64_t serial;
			char id[FMD_TASK_ID_LEN];
			int rc;
			uint16_t pid;
		} *pending;
		int npending;
		/* the last assign_due of struct fmd_pbr_switch */
		unsigned int assign_seq;
		/*
		 * fmd_pbr_sync(): what a pass may spend, FMD_PBR_PASS_BUDGET
		 * if 0 (the tests set it); what is left of it in the pass
		 * under way; and the last port a pass that ran out of it
		 * looked at, sw "" if the last pass ended: the next one goes
		 * on after it.
		 */
		unsigned int budget;
		unsigned int pass_left;
		int pass_added;		/* switches the pass has added */
		struct fmd_pbr_cursor {
			char sw[FMD_MAX_ID_LEN];
			int port;
		} cursor;
		/*
		 * The last switch whose DRTs a pass that ran out of what it
		 * may spend brought to the routes of the fabric, "" if the
		 * last pass got to them all: the next goes on after it
		 */
		char drt_cursor[FMD_MAX_ID_LEN];
		/* said once: no route is written, and no port is assigned a
		 * PID, without a journal */
		bool no_journal_said;
		/* said once while an ISL is down: no route is written */
		bool isl_hold_said;
		/*
		 * Under --pbr-manage: the PID bindings an ISL that went down
		 * was on (allocated), until both halves of each are unbound
		 * (src/pid_bind.c); whether the last pass brought the DRTs
		 * of every switch of the routes to them and wrote nothing
		 * (drt_quiet); Set DRT commands sent (drt_sets); and whether
		 * every ISL that is down is resolved: routed round, and what
		 * was on it unbound as far as its switches are reached. Of
		 * an ISL being taken back (port->isl.taking): whether the
		 * last pass found every entry its routes change Invalid in
		 * each switch reached (isl_broken).
		 */
		struct fmd_isl_user *isl_users;
		int nisl_users;
		bool drt_quiet;
		unsigned int drt_sets;
		bool isl_resolved;
		bool isl_broken;
	} pbr;
};

static inline bool fmd_is_mock(struct fmd_ctx *ctx)
{
	return ctx->config.mock_topology_path != NULL;
}

#define FMD_DEFAULT_EVENT_POLL_SEC 10
#define FMD_DEFAULT_RESCAN_SEC     30
/* the longest --event-poll and --rescan interval: a day */
#define FMD_MAX_INTERVAL_SEC       86400

struct fmd_ctx *fmd_ctx_new(void);
void fmd_ctx_free(struct fmd_ctx *ctx);


/* Draw a boot id (FMD_BOOT_ID_LEN) for this run into @buf */
void fmd_boot_id_draw(char *buf, size_t len);
int fmd_topology_init(struct fmd_topology *topo);
void fmd_topology_cleanup(struct fmd_topology *topo);

/*
 * Add component to topology (handles tree insertion and hash table).
 * Returns 0, or -EEXIST, with nothing changed, if a component has its Id
 * already (-EINVAL with no topology). @comp is the topology's from the
 * call on, whatever it returns: on an error it has been freed, and the
 * caller is neither to use nor to free it.
 */
int fmd_topology_add(struct fmd_topology *topo, struct fmd_component *comp,
		     struct fmd_component *parent);

/* Remove component and all children from topology */
int fmd_topology_remove(struct fmd_topology *topo, struct fmd_component *comp);

/* Find component by ID (O(1) via hash table) */
struct fmd_component *fmd_topology_find(struct fmd_topology *topo, const char *id);

/* Type-specific finders */
struct fmd_switch *fmd_topology_find_switch(struct fmd_topology *topo, const char *id);
struct fmd_port *fmd_topology_find_port(struct fmd_topology *topo,
					const char *switch_id, uint8_t port_num);
struct fmd_sld *fmd_topology_find_sld(struct fmd_topology *topo, const char *id);
struct fmd_mld *fmd_topology_find_mld(struct fmd_topology *topo, const char *id);
struct fmd_ld *fmd_topology_find_ld(struct fmd_topology *topo,
				    const char *mld_id, uint8_t ld_id);
struct fmd_mem_domain *fmd_topology_find_domain(struct fmd_topology *topo, const char *id);
struct fmd_mem_chunk *fmd_topology_find_chunk(struct fmd_topology *topo, const char *id);
struct fmd_mhd *fmd_topology_find_mhd(struct fmd_topology *topo, const char *id);
struct fmd_head *fmd_topology_find_head(struct fmd_topology *topo,
					const char *mhd_id, uint8_t head_id);

/*
 * Port @port_number of @sw, LD @ld_id (pool index of a Multi-Headed
 * device) of memory device @dev, head @head_id of @mhd, found among the
 * component's children: NULL if there is none. No lock is taken.
 */
struct fmd_port *fmd_switch_find_port(const struct fmd_switch *sw, int port_number);
struct fmd_ld *fmd_device_find_ld(const struct fmd_component *dev, int ld_id);
struct fmd_head *fmd_mhd_find_head(struct fmd_mhd *mhd, int head_id);

/* The Identify Serial Number of a switch or memory device, 0 for others */
uint64_t fmd_component_serial(const struct fmd_component *c);

/* Count children of specific type */
int fmd_component_count_children(struct fmd_component *comp, enum fmd_component_type type);

/* Thread safety helpers */
void fmd_topology_rdlock(struct fmd_topology *topo);
void fmd_topology_rdunlock(struct fmd_topology *topo);
void fmd_topology_wrlock(struct fmd_topology *topo);
void fmd_topology_wrunlock(struct fmd_topology *topo);


struct fmd_fabric *fmd_fabric_create(const char *id);
struct fmd_switch *fmd_switch_create(const char *id);
struct fmd_port *fmd_port_create(const char *id, uint8_t port_number);
struct fmd_sld *fmd_sld_create(const char *id);
struct fmd_mld *fmd_mld_create(const char *id);
struct fmd_ld *fmd_ld_create(const char *id, uint8_t ld_id);
struct fmd_mem_domain *fmd_domain_create(const char *id);
struct fmd_mem_chunk *fmd_chunk_create(const char *id);
struct fmd_host *fmd_host_create(const char *id);
struct fmd_mhd *fmd_mhd_create(const char *id);
struct fmd_head *fmd_head_create(const char *id, uint8_t head_id);
struct fmd_dc_region *fmd_dc_region_create(const char *id, uint8_t region_id,
					   uint16_t host_id);
struct fmd_dc_extent *fmd_dc_extent_create(const char *id);

/* The offset fmd_chunk_create_in_domain() is to choose itself */
#define FMD_CHUNK_OFFSET_AUTO UINT64_MAX

/*
 * Create a memory chunk in a domain with full configuration. The chunk
 * lies within the domain: [offset, offset + size) within [0, capacity).
 * offset = FMD_CHUNK_OFFSET_AUTO places it at the lowest offset where it
 * fits (first fit). @backing_ld is the chunk's backing_ld, -1 for none.
 * Returns NULL on error (insufficient capacity, out of the domain, overlap,
 * no free range of that size, etc.).
 */
struct fmd_mem_chunk *fmd_chunk_create_in_domain(
	struct fmd_topology *topo,
	struct fmd_mem_domain *domain,
	uint64_t size,
	uint64_t offset,
	const char *address_range_type,
	int backing_ld);
/*
 * The same, Id @id: a chunk made again after a restart (src/journal.c).
 * NULL also if some component has @id.
 */
struct fmd_mem_chunk *fmd_chunk_create_in_domain_id(
	struct fmd_topology *topo,
	struct fmd_mem_domain *domain,
	const char *id,
	uint64_t size,
	uint64_t offset,
	const char *address_range_type,
	int backing_ld);

/*
 * Remove a memory chunk from its domain.
 * Returns 0 on success, -1 on error.
 */
int fmd_chunk_remove(struct fmd_topology *topo, struct fmd_mem_chunk *chunk);

/*
 * Connections derived from the switch (src/conn_view.c). See struct
 * fmd_conn_view for the locks the caller holds, and how long what they
 * return stays valid. None of them sends a command.
 */

/*
 * What a binding of physical port @port, with LD-ID @ld_id (FMD_LD_NONE
 * for the whole port), reaches. NULL if @port is NULL or nothing on it is
 * reached that way.
 *
 *  - the SLD on the port, bound whole;
 *  - LD @ld_id of the MLD on the port: "If the bind target is a physical
 *    port connected to an MLD, then a corresponding LD-ID must also be
 *    specified" (CXL r4.0 Section 7.6.7.2.2);
 *  - the port is a head of a Multi-Headed device, bound whole: the one
 *    pool LD mapped to the head, "A head with one LD mapped shall present
 *    itself as an SLD" (Section 2.5);
 *  - the port is a head that presents an MLD, bound by an LD-ID: the
 *    head. "The MH-MLD maps the LD-IDs received at a head to the
 *    device-wide LD index in the MH-MLD's LD pool" (Section 2.5.1) by no
 *    rule the FM is told.
 */
struct fmd_component *fmd_bind_target(const struct fmd_port *port, uint16_t ld_id);

/* A pool LD of a Multi-Headed device: the head it is mapped to, if any */
struct fmd_head *fmd_ld_head(const struct fmd_ld *ld);

/*
 * The pool LD a head that presents an SLD reaches: the one LD mapped to
 * it ("In MH-SLDs, there is a 1:1 mapping between heads and LDs", Section
 * 2.5). NULL if the head presents an MLD, or what it presents is not
 * known (FMD_HEAD_UNKNOWN), or it is mapped to no LD kept or to more than
 * one.
 */
struct fmd_ld *fmd_head_whole_ld(const struct fmd_head *head);

const char *fmd_range_type(const struct cxlmi_cmd_memdev_identify_rsp *id,
			   const struct cxlmi_cmd_memdev_get_partition_info_rsp *part);
bool fmd_range_type_possible(const struct cxlmi_cmd_memdev_identify_rsp *id,
			     const struct cxlmi_cmd_memdev_get_partition_info_rsp *part,
			     const char *type);
bool fmd_partitionable(const struct cxlmi_cmd_memdev_identify_rsp *id);
json_t *fmd_chunk_range_type(const struct fmd_mem_chunk *chunk);

/*
 * The LD of @dev (an MLD or a Multi-Headed device) that chunk @chunk is
 * on, its backing_ld; NULL if it has none, or @dev has no such LD.
 */
const struct fmd_ld *fmd_chunk_ld(const struct fmd_component *dev,
				  const struct fmd_mem_chunk *chunk);

bool fmd_bind_key_eq(const struct fmd_bind_key *a, const struct fmd_bind_key *b);

/*
 * The Connection ID of a switch-attached binding,
 * "{switch}_vcs{V}_vppb{P}_p{N}", with "_ld{L}" for an LD (cxl-fmd's
 * choice). The vPPB is in it so that a stale ID never names a later
 * binding of the same target or of the same vPPB.
 */
int fmd_conn_id_format(const struct fmd_bind_key *key, char *buf, size_t size);

/*
 * The key a switch-attached Connection ID names: parsed from the right,
 * since a switch ID may hold '_'. -EINVAL unless @id is exactly what
 * fmd_conn_id_format() makes of it.
 */
int fmd_conn_id_parse(const char *id, struct fmd_bind_key *key);

typedef int (*fmd_conn_cb)(const struct fmd_conn_view *v, void *arg);

/*
 * Each Connection: for each enabled VCS of each switch that has a host
 * (fmd_vcs_host(): a Downstream ES VCS has one only when the vPPB of a
 * Host ES that is bound to it is resolved), each vPPB but
 * the USP's (vPPB 0, "the USP vPPB, then the DSP vPPBs", Section 7.1.4) that
 * is bound (02h or 03h) or that a bind under way names, to a port that is
 * a memory device's, or that has none. A vPPB bound to a PCIe device, a
 * Type 1 or Type 2 device or a switch, and one with a Bound PID (04h, made
 * with Configure PID Binding, not Bind vPPB), give none. Then the
 * direct-attached Connections, which have no vPPB (FMD_CONN_DIRECT): the
 * only direct-attached host with each SLD and MLD on no switch, and each
 * head of a Multi-Headed device on no switch with the host it is attached
 * to, if that is known. Both are cxl-fmd's choice.
 *
 * @cb's non-zero return stops the walk and is returned.
 */
int fmd_conn_for_each(const struct fmd_ctx *ctx, fmd_conn_cb cb, void *arg);

/* The Connection @id; -ENOENT if there is none, or its vPPB no longer holds it */
int fmd_conn_lookup(const struct fmd_ctx *ctx, const char *id,
		    struct fmd_conn_view *v);

/*
 * The Connection of VCS @vcs_id of @sw to port @port_id and LD @ld_id
 * (FMD_LD_NONE for the whole port), on any of its vPPBs, a bind under way
 * included. -ENOENT if there is none.
 */
int fmd_conn_find_target(const struct fmd_ctx *ctx, const struct fmd_switch *sw,
			 uint8_t vcs_id, uint8_t port_id, uint16_t ld_id,
			 struct fmd_conn_view *v);

/*
 * Each memory chunk a Connection makes reachable: every chunk of an SLD,
 * the chunks on an LD, none when the target is the head of a switch-attached
 * device or is unknown. A direct-attached MLD's are all of its chunks, and
 * those of a direct-attached head the chunks of the pool LDs mapped to it.
 * A staged chunk (struct fmd_mem_chunk) is none: it is not active yet.
 * @cb's non-zero return stops the walk and is returned.
 */
int fmd_conn_for_each_chunk(const struct fmd_conn_view *v,
			    int (*cb)(const struct fmd_mem_chunk *chunk, void *arg),
			    void *arg);

/*
 * The binds and unbinds under way. fabric_lock held exclusively to add or
 * remove, shared to look.
 */
struct fmd_binding_op *fmd_binding_op_add(struct fmd_ctx *ctx,
					  const struct fmd_bind_key *key,
					  enum fmd_bind_op_kind kind,
					  uint8_t unbind_option,
					  const char *task_id,
					  const struct fmd_vppb_seen *before);
/* The op on vPPB @vppb_id of VCS @vcs_id of switch @switch_id */
struct fmd_binding_op *fmd_binding_op_find(const struct fmd_ctx *ctx,
					   const char *switch_id,
					   uint8_t vcs_id, uint8_t vppb_id);
/* The op on port @port_id, LD @ld_id of switch @switch_id, in any VCS */
struct fmd_binding_op *fmd_binding_op_find_target(const struct fmd_ctx *ctx,
						  const char *switch_id,
						  uint8_t port_id, uint16_t ld_id);
void fmd_binding_op_remove(struct fmd_ctx *ctx, struct fmd_binding_op *op);

/* The bindings this run made: fabric_lock as for the operations */
int fmd_binding_mark_add(struct fmd_ctx *ctx, const struct fmd_bind_key *key);
bool fmd_binding_mark_find(const struct fmd_ctx *ctx, const struct fmd_bind_key *key);
/*
 * Drop the marks and the sequence numbers of switch @switch_id (each
 * switch's, if NULL) whose vPPB no longer holds them, or whose switch is
 * gone, but those of a binding cxl-fmd's unbind of which is under way; and
 * give a sequence number to each binding that has none. fabric_lock held
 * for writing, or the server not started.
 */
void fmd_binding_marks_prune(struct fmd_ctx *ctx, const char *switch_id);

/*
 * Take the binding of @key as one made now: it has a sequence number no
 * binding had before. fabric_lock held for writing.
 */
int fmd_binding_inst_renew(struct fmd_ctx *ctx, const struct fmd_bind_key *key);
/*
 * The binding of @key is not known to be the one it was (an unbind the
 * switch did not fail, and the vPPB not read unbound after it): not this
 * run's, and one with a number no binding had, whatever its mark and
 * number were. fabric_lock held for writing.
 */
void fmd_binding_unknown(struct fmd_ctx *ctx, const struct fmd_bind_key *key);
/* The sequence number of the binding of @key; 0 if it was given none */
uint64_t fmd_binding_inst_seq(const struct fmd_ctx *ctx,
			      const struct fmd_bind_key *key);
/*
 * The sequence number of the binding Connection @v is of: its op's while a
 * bind or an unbind of it is under way, else the one the vPPB's binding
 * has; 0 for a direct-attached Connection, which is no binding.
 */
uint64_t fmd_conn_seq(const struct fmd_ctx *ctx, const struct fmd_conn_view *v);

/*
 * The entity tag of Connection @v, whose representation is @json: a
 * strong one (RFC 9110 Section 8.8.1), quoted as the ETag field has it,
 * into @buf, which holds FMD_ETAG_LEN bytes. It is made of this run's
 * boot id, of the binding's sequence number and of @json, so that it is
 * another whenever the representation is, and for a binding made again
 * with the representation of the one before it.
 */
#define FMD_ETAG_LEN 19
void fmd_conn_etag(const struct fmd_ctx *ctx, const struct fmd_conn_view *v,
		   const json_t *json, char *buf, size_t len);
/*
 * The same of a MemoryExtent, made of the boot id, of the extent's
 * sequence number (struct fmd_dc_extent) and of @json.
 */
void fmd_dc_extent_etag(const struct fmd_ctx *ctx, const struct fmd_dc_extent *ext,
			const json_t *json, char *buf, size_t len);

/* Free the operations, the marks and the sequence numbers */
void fmd_binding_state_free(struct fmd_ctx *ctx);

/**
 * fmd_topology_find_host - Find a host by ID
 * @topo: Topology
 * @id: Host ID
 *
 * Return: Pointer to host, or NULL if not found
 */
struct fmd_host *fmd_topology_find_host(struct fmd_topology *topo, const char *id);

/* Free a component (does not remove from tree - use fmd_topology_remove) */
void fmd_component_free(struct fmd_component *comp);

/*
 * vPPB Binding Resolution
 *
 * Resolve vPPB port and LD pointers for a switch after all devices
 * are discovered/parsed.
 */
void fmd_switch_resolve_vppb_bindings(struct fmd_topology *topo, struct fmd_switch *sw);

/*
 * Check the topology against what the CXL specification lets a fabric be
 * (src/validate.c). Logs each violation with the rule it breaks and returns
 * how many there are.
 */
int fmd_topology_validate(struct fmd_ctx *ctx);

/*
 * A bind or unbind that the switch carries out in the background
 * (src/tasks.c). All of these are called with fabric_lock held exclusively,
 * except fmd_tasks_running() and fmd_tasks_poll(), which take it.
 */
enum fmd_task_kind {
	FMD_TASK_BIND,
	FMD_TASK_UNBIND,
	FMD_TASK_DC_ADD,	/* Initiate Dynamic Capacity Add (5604h) */
	FMD_TASK_DC_RELEASE,	/* Initiate Dynamic Capacity Release (5605h) */
	FMD_TASK_PID_BIND,	/* Configure PID Binding (5706h), Bind */
	FMD_TASK_PID_UNBIND,	/* Configure PID Binding (5706h), Unbind */
};
enum fmd_task_state {
	FMD_TASK_RUNNING,
	FMD_TASK_COMPLETED,
	FMD_TASK_EXCEPTION,
	FMD_TASK_INTERRUPTED,	/* lost: not asked about, settled by a read */
};

/* What is known of how a task in Exception failed */
enum fmd_task_outcome {
	FMD_TASK_OBSERVED,	/* the switch logged it failed, or the vPPB is
				   not what was asked: no return code */
	FMD_TASK_RC,		/* the switch's return code, rc */
	FMD_TASK_UNKNOWN,	/* the switch, or the DCD, is gone: what it did
				   is not known */
	FMD_TASK_UNPROVEN,	/* the switch was not asked, and the vPPB reads
				   what was asked as it did, or may have, before
				   the command: what it did is not known */
	FMD_TASK_DC_REFUSED,	/* the host was seen to accept none of an add */
};

/* One extent of a DC task: the host's DPA range, its Tag and region */
struct fmd_dc_range {
	uint64_t dpa;
	uint64_t len;
	uint8_t  tag[FMD_DC_TAG_LEN];
	uint8_t  region_id;
};

/*
 * What a Dynamic Capacity add or release task follows (src/dcd.c): the
 * request as it was sent, recorded before the command, and the host's
 * extents before it (the baseline). Extents are copies: the host's own are
 * freed when it is read again.
 */
struct fmd_dc_task {
	char dev_id[FMD_MAX_ID_LEN];		/* the DCD */
	char chassis_id[FMD_MAX_ID_LEN];	/* of the request's URI */
	char ld_id[16];				/* {ld} of the action; "" for DELETE */
	char ext_id[48];			/* the MemoryExtent a DELETE named */
	int host_id;
	uint8_t policy;				/* FMD_DC_POLICY_* or FMD_DC_REL_POLICY_* */
	uint8_t region_id;			/* an add's RegionNumber */
	uint8_t tag[FMD_DC_TAG_LEN];
	uint64_t length;			/* bytes: Free/Contiguous add, Tag-based release */
	bool forced;
	bool sanitize;
	char *body;				/* the request body, NULL for a DELETE */
	struct fmd_dc_range *req;		/* a Prescriptive release's extents */
	int n_req;
	struct fmd_dc_range *base;		/* the host's extents before the command */
	int n_base;
	uint32_t base_gen;			/* their Extent List Generation Number */
	bool pend_seen;				/* the host seen pending for the tag since */
	bool none_record;			/* an Add Capacity Response record with
						   no capacity was taken to be this
						   add's (or the mock host refused it) */
	bool partial;				/* Completed with less than asked */
	/*
	 * No response to the command could be read: the device may or may
	 * not have carried it out. The task follows the host as for one it
	 * accepted, and ends in Exception, "Outcome unknown", after
	 * FMD_DC_QUIET_READS complete reads of the host that show nothing
	 * of it (quiet_reads), or on a DELETE of its monitor. A read counts
	 * only fmd_dc_quiet_floor_ms() after the command or the last read
	 * that counted (quiet_ms, CLOCK_MONOTONIC).
	 */
	bool unknown_send;
	int quiet_reads;
	int64_t quiet_ms;
	/*
	 * The device answered the command with Success: in the journal too
	 * (fmd_journal_dc_accepted()), so that the task made again after a
	 * restart is not one whose response could not be read.
	 */
	bool accepted;
	/*
	 * An add's: before it, the host's LD was in the Reference Bitmap of
	 * the tag, or whether it was is not known (no tag list read, or
	 * Reference Bitmaps not valid). Such an add is not held on that bit
	 * (dc_add_ref_accepted() in src/dcd.c).
	 */
	bool base_ref;
	/*
	 * An add held at the last read of both of its host's lists because
	 * the tag list has its host as one that accepted and the extent list
	 * has none of it: a DELETE of its monitor ends it too. A read of its
	 * host that failed, after which the host's tasks are not judged
	 * (dc_tasks_judge() in src/dcd.c), or whose tag list could not be
	 * read (dc_judge_add()), leaves it as it was.
	 */
	bool ref_held;
	/*
	 * an add's: the DC event records read and not cleared before it,
	 * and not cleared since
	 */
	uint16_t pre_handles[FMD_DC_UNCLEARED_MAX];
	int n_pre_handles;
	bool ambiguous_record;			/* a zero-length record it or
						   another add may own: a DELETE
						   of its monitor ends it too */
	bool own_record;			/* such a record, of no Tag, was
						   read while it was the one add of
						   its host and none was owed: its
						   answer, if the device had it, has
						   been read */
	bool cap_record;			/* a record with capacity of its
						   host and Tag was read while it
						   ran */
	struct fmd_dc_range *done;		/* added, or released, as last observed */
	int n_done;
	/*
	 * An add's: what a read of its host after the command showed of it
	 * and did not end it on: the capacity listed that the baseline has
	 * not, as last listed (seen), or its LD in the Reference Bitmap of
	 * the tag where it was not before, with none of it listed
	 * (ref_seen). The host accepted, whatever a later read has: with
	 * neither left, it gave the capacity back (dc_judge_add() in
	 * src/dcd.c). In the journal too (fmd_journal_dc_seen()).
	 */
	struct fmd_dc_range *seen;
	int n_seen;
	bool ref_seen;
};

/*
 * Complete reads of its host, showing nothing of it, after which a task
 * whose command had no response that could be read ends (cxl-fmd's
 * choice, decision 11 of the follow-up review; to be revisited once how
 * long hosts take to answer an offer is known). Only reads a floor of
 * time apart count.
 */
#define FMD_DC_QUIET_READS 3

/*
 * The least time between two of those reads, and between the command and
 * the first: the --event-poll interval, or the default one when the timer
 * is off (cxl-fmd's choice). The host is read on other occasions too (a
 * request for it, a record that names it), and the count is not to pass
 * in less than FMD_DC_QUIET_READS of those intervals. See dc_quiet_read().
 */
int64_t fmd_dc_quiet_floor_ms(const struct fmd_ctx *ctx);

/*
 * The latency and bandwidth of the path between a host and a Downstream ES
 * VCS, as Configure PID Binding (5706h, Table 7-127) takes them: the
 * Latency Entry Base Unit, Latency Entry, BW Entry Base Unit and BW Entry
 * "as defined in ACPI HMAT System Locality Latency and Bandwidth
 * Information Structure", "Reserved when the binding target is a Host ES
 * VCS"
 */
struct fmd_pid_hmat {
	uint64_t lat_base;
	uint16_t lat;
	uint64_t bw_base;
	uint16_t bw;
	/* not asked for: computed for the path (src/pid_bind.c) */
	bool lat_unset;
	bool bw_unset;
};

/*
 * The steps of a PID binding task (src/pid_bind.c). "The Configure PID
 * Binding command (5706h) is used to bind Downstream ES VCS vUSPs to Host
 * ES vDSPs in a two-step operation. First, a binding command is sent to
 * the Downstream ES ... A binding command is also sent to the Host ES"
 * (CXL r4.0 Section 7.7.12.3). An unbind goes the other way about: the
 * vDSP, then the vUSP (Section 7.7.11.4.1). FMD_PID_STEP_UNDO undoes the
 * first step when the second failed.
 */
enum fmd_pid_step {
	FMD_PID_STEP_FIRST,
	FMD_PID_STEP_SECOND,
	FMD_PID_STEP_UNDO,
};

/*
 * What a PID binding task binds or unbinds: vPPB task->vppb_id of VCS
 * task->vcs_id of the Host ES task->switch_id, and VCS ds_vcs of the
 * Downstream ES des_id. host_pid is the PID of the Host Edge Port of that
 * VCS, which the Downstream ES VCS is bound to; ds_pid that of the Fabric
 * Port of the Downstream ES that is the USP of its VCS, which the vDSP is
 * bound to. Both are fixed when the task is made, and so is hmat.
 */
struct fmd_pid_task {
	char des_id[FMD_MAX_ID_LEN];
	uint8_t ds_vcs;
	uint16_t host_pid;
	uint16_t ds_pid;
	struct fmd_pid_hmat hmat;
	enum fmd_pid_step step;
	bool waiting;			/* the step's 5706h runs in the background */
	bool lost;			/* ... or had no response: what the switch
					   reads says, once 0002h shows nothing
					   under way */
	bool half;			/* a bind whose Downstream ES VCS reads
					   host_pid already: its step is neither
					   sent nor undone */
	bool only;			/* the step it starts at is all it does,
					   nothing undone: the half of a binding
					   an ISL that went down was on, whose
					   switch is reached (fmd_pid_isl_unbind()) */
	uint16_t step2_rc;		/* how the second step failed, for the
					   message once it is undone */
	char step2_why[96];
};

struct fmd_task {
	char id[FMD_TASK_ID_LEN];            /* "{boot}-{n}" */
	enum fmd_task_kind kind;
	enum fmd_task_state state;
	int percent;                         /* Percentage Complete of 0002h */
	int failed_polls;                    /* 0002h reads that failed in a row */
	int unobserved;                      /* 0002h said over, and the vPPB
						was not seen settled */
	char switch_id[FMD_MAX_ID_LEN];
	uint8_t vcs_id;
	uint8_t vppb_id;
	uint8_t port_id;                     /* what is bound, or unbound */
	uint16_t ld_id;                      /* FMD_LD_NONE for a whole port */
	struct fmd_vppb_seen before;         /* the vPPB before the command:
						its op's (struct fmd_binding_op) */
	char connection_id[FMD_CONN_ID_LEN];
	/*
	 * Of a bind that succeeded: the sequence number of the binding it
	 * made (fmd_conn_seq()). Its monitor answers with the Connection
	 * only while the Connection is of that binding, and not with one
	 * made later under the same ID. 0: not known.
	 */
	uint64_t binding_seq;
	time_t start;
	time_t end;                          /* 0 while running */
	char message[256];                   /* how it ended, or how it goes */
	enum fmd_task_outcome outcome;       /* of an Exception */
	uint16_t rc;                         /* FMD_TASK_RC: Table 8-208 code */
	struct fmd_dc_task *dc;              /* FMD_TASK_DC_*: what it follows */
	struct fmd_pid_task *pid;            /* FMD_TASK_PID_*: what it binds */
	/*
	 * Made again from the journal at start-up (src/journal.c): the
	 * operation of an earlier run that had not ended. Served Interrupted,
	 * with Oem.Cxl.OperatorDecision, until it ends; a DELETE of its
	 * monitor ends it (fmd_task_cancellable()).
	 */
	bool recovered;
	/* ... and its switch or device has not been seen since: kept */
	bool unseen;
	struct fmd_task *next;
};

static inline bool fmd_task_is_dc(const struct fmd_task *task)
{
	return task->kind == FMD_TASK_DC_ADD || task->kind == FMD_TASK_DC_RELEASE;
}

static inline bool fmd_task_is_pid(const struct fmd_task *task)
{
	return task->kind == FMD_TASK_PID_BIND || task->kind == FMD_TASK_PID_UNBIND;
}

/* A task that follows a vPPB bound to a port or an LD (Bind or Unbind vPPB) */
static inline bool fmd_task_is_vppb(const struct fmd_task *task)
{
	return task->kind == FMD_TASK_BIND || task->kind == FMD_TASK_UNBIND;
}

/* What a bind or unbind task does, as its messages and journal name it */
static inline const char *fmd_task_bind_verb(enum fmd_task_kind kind)
{
	return kind == FMD_TASK_BIND ? "bind" : "unbind";
}

/*
 * PID bindings (src/pid_bind.c): Configure PID Binding (5706h, CXL r4.0
 * Section 7.7.13.7) of a vDSP of a Host ES and a Downstream ES VCS, in the
 * two steps of Section 7.7.12.3, under --pbr-manage and with a journal.
 *
 * fmd_pid_task_start() binds vPPB @vppb_id of VCS @vcs_id of @hes to VCS
 * @ds_vcs of @des with the latency and bandwidth @hmat (@bind; NULL, or
 * lat_unset, bw_unset: computed for the path), or unbinds the vPPB from
 * the Downstream ES VCS it leads to (@des NULL, @hmat NULL). What may be
 * bound to what is checked first (the bind rule, see src/pid_bind.c),
 * then the task is made, and the first step is recorded and sent (the
 * second, for half a binding). Returns FMD_OP_STARTED with the task in
 * *@task, listed: the rest goes on in fmd_tasks_poll(), a step with no
 * response included. Otherwise nothing is listed, and it returns -EPERM
 * if PID bindings are not managed (no --pbr-manage, or no journal),
 * -ENOENT if there is no such VCS or vPPB, -EINVAL if the bind rule
 * refuses it (why in @why), -EBUSY if a PID binding task holds the vPPB
 * or the Downstream ES VCS, -ENOMEM, FMD_JOURNAL_UNAVAILABLE if the
 * record could not be written (nothing is sent), or what the first
 * Configure PID Binding was refused with: -EAGAIN for Busy or Retry
 * Required twice, -EOPNOTSUPP for Unsupported, -EPROTO for Invalid
 * Input, -EIO for another return code. fabric_lock held exclusively.
 */
int fmd_pid_task_start(struct fmd_ctx *ctx, bool bind, struct fmd_switch *hes,
		       uint8_t vcs_id, uint8_t vppb_id, struct fmd_switch *des,
		       uint8_t ds_vcs, const struct fmd_pid_hmat *hmat,
		       struct fmd_task **task, char *why, size_t len);

/* The PID binding task @task goes on: called by fmd_tasks_poll() */
void fmd_pid_task_poll(struct fmd_ctx *ctx, struct fmd_task *task);

/*
 * Whether a PID binding task that is not over holds vPPB @vppb_id of VCS
 * @vcs_id of switch @switch_id (@vppb_id < 0: any vPPB of that VCS, the
 * Downstream ES VCS of a task included)
 */
bool fmd_pid_task_holds(const struct fmd_ctx *ctx, const char *switch_id,
			uint8_t vcs_id, int vppb_id);

/* Whether --pbr-manage and a journal let cxl-fmd bind PIDs */
bool fmd_pid_managed(const struct fmd_ctx *ctx);

/*
 * The PID bindings an ISL that went down was on (ctx->pbr.isl_users),
 * unbound: "Unbinding any affected VHs' vDSP; Unbinding any affected VHs'
 * vUSP" (CXL r4.0 Section 7.7.11.4.1). Called by fmd_pbr_sync() once the
 * routes go round the ISL (ctx->pbr.drt_quiet). Each that is still bound
 * is unbound by a task of its own (FMD_TASK_PID_UNBIND), the vDSP first
 * and then the Downstream ES VCS, each step journaled, or the half whose
 * switch is reached alone if the other is not (a fabric cut in two):
 * nothing is sent to a switch that is not. A half is done once its switch
 * reads it unbound, and the binding is dropped from the list once both
 * are. Returns how many halves are left that could be unbound now (their
 * switch is reached, and the tries have not given up). fabric_lock held
 * exclusively.
 */
int fmd_pid_isl_unbind(struct fmd_ctx *ctx);

/*
 * Mock: what @device does with the @opcode cxl-fmd would now send it, by
 * the "faults" of the topology file (docs/mock-topology.md, Faults).
 * Called once for each command a mock stands in for, where it would be
 * sent, a read among them. Returns 0 if the device carries it out and says
 * so, as a mock does; otherwise what libcxlmi would return, a CXL return
 * code or a negative errno: -ETIMEDOUT for a response that did not come,
 * -EPROTO for one shorter than the command's output payload. *@acted says
 * whether the device carried the command out all the same ("response_lost",
 * and "short_response" to a command that changes what it holds). Sleeps for
 * the "delay_ms" of the fault first, under the caller's locks, as a command
 * to a device is waited for.
 */
int fmd_mock_fault(struct fmd_ctx *ctx, const char *device, uint16_t opcode,
		   bool *acted);

/*
 * Mock: Configure PID Binding @req to @sw, emulated: what it answers, as
 * fmd_pid_task_start() would get it of a switch. A fault of the topology's
 * "pbr_faults" that is due is answered. With "bind_time_ms" the switch
 * carries it out in the background, as a switch does, and
 * fmd_switch_bg_status() ends it.
 */
int fmd_mock_pid_binding(struct fmd_switch *sw,
			 const struct cxlmi_cmd_fmapi_configure_pid_binding_req *req);
/* Mock: what an emulated Configure PID Binding @req does to @sw */
void fmd_mock_pid_apply(struct fmd_switch *sw,
			const struct cxlmi_cmd_fmapi_configure_pid_binding_req *req);

/* @task, made, is listed: it runs from now on */
void fmd_task_list(struct fmd_ctx *ctx, struct fmd_task *task);
/* @task is over: Completed if @ok, else an Exception known as @outcome */
void fmd_task_end(struct fmd_ctx *ctx, struct fmd_task *task, bool ok,
		  enum fmd_task_outcome outcome, const char *message);
/*
 * @task is over, an Exception whose outcome is not known
 * (FMD_TASK_UNKNOWN): its journal record is left open, for the next start
 * to end on what the device reads (fmd_journal_recover())
 */
void fmd_task_end_unknown(struct fmd_ctx *ctx, struct fmd_task *task,
			  const char *message);

/*
 * A task for the bind or unbind of @key on @sw, made before the command is
 * sent, so that nothing has to be allocated once the switch has started it:
 * NULL if it cannot be made, and then nothing is to be sent. Its before is
 * the vPPB as @sw's table has it now, which the caller has just read, and
 * gives its op (fmd_binding_op_add()). It is nobody's
 * until fmd_task_activate(); fmd_task_discard() frees it if the command
 * was not started in the background.
 */
struct fmd_task *fmd_task_alloc(struct fmd_ctx *ctx, enum fmd_task_kind kind,
				struct fmd_switch *sw,
				const struct fmd_bind_key *key);
/*
 * @sw has started the operation of @task in the background: the task is
 * listed, and takes over the struct fmd_binding_op of its vPPB, which the
 * caller added before it sent the command, and frees it when the task ends;
 * the task's before is then the op's. If there is no op one is added with
 * @unbind_option and the task's before; if that cannot be, the task is
 * freed and NULL returned.
 */
struct fmd_task *fmd_task_activate(struct fmd_ctx *ctx, struct fmd_task *task,
				   uint8_t unbind_option);
/*
 * @task, listed (fmd_task_activate()), is Interrupted with @message: its op
 * is kept, lost, and fmd_tasks_reconcile() ends it on the first read of
 * the VCSs that sees its vPPB settled. For an operation whose outcome the
 * switch's answer and the vPPB, read after it, do not agree on, or that
 * could not be read (FMD_OP_UNCONFIRMED).
 */
void fmd_task_interrupt(struct fmd_ctx *ctx, struct fmd_task *task,
			const char *message);
void fmd_task_discard(struct fmd_task *task);
/* fmd_task_alloc() and fmd_task_activate() */
struct fmd_task *fmd_task_start(struct fmd_ctx *ctx, enum fmd_task_kind kind,
				struct fmd_switch *sw,
				const struct fmd_bind_key *key,
				uint8_t unbind_option);
/* what fmd_task_alloc() allocates with; tests replace it */
extern void *(*fmd_task_calloc)(size_t nmemb, size_t size);
/*
 * A task for a Dynamic Capacity add or release (@kind FMD_TASK_DC_*), made
 * before the command is sent: NULL if it cannot be made, and then nothing
 * is to be sent. It is nobody's until fmd_dc_task_list(); free it with
 * fmd_task_discard() if the command is not carried out.
 */
struct fmd_task *fmd_dc_task_new(struct fmd_ctx *ctx, enum fmd_task_kind kind);
/* the device accepted the command of @task: it is listed, Running */
void fmd_dc_task_list(struct fmd_ctx *ctx, struct fmd_task *task);
/* @task is over: Completed if @ok, else Exception with @outcome */
void fmd_dc_task_end(struct fmd_ctx *ctx, struct fmd_task *task, bool ok,
		     enum fmd_task_outcome outcome, const char *message);
struct fmd_task *fmd_task_find(struct fmd_ctx *ctx, const char *id);
/*
 * Whether a DELETE of @task's monitor ends it: a DC task, Running, whose
 * command had no response that could be read (dc->unknown_send), an add
 * held on the tag's Reference Bitmap (dc->ref_held) or left ambiguous by
 * an Add Capacity Response record (dc->ambiguous_record), or a task made
 * again from the journal that has not ended (task->recovered)
 */
bool fmd_task_cancellable(const struct fmd_task *task);
/* unlist @task and free it; fabric_lock held exclusively, and dcd_lock */
void fmd_task_remove(struct fmd_ctx *ctx, struct fmd_task *task);
bool fmd_tasks_running(struct fmd_ctx *ctx);
/*
 * A task made again from the journal (src/journal.c), under its Id of the
 * earlier run, @id: a bind or unbind of @key on switch @key->switch_id,
 * whose vPPB read @before before the command, Interrupted with its op lost
 * (fmd_tasks_reconcile() ends it), or a DC task with @dc (taken over), in
 * the shape of one whose command had no response that could be read.
 * @unseen: its switch or device has not been seen since the restart.
 * NULL if out of memory.
 */
struct fmd_task *fmd_task_recover_vppb(struct fmd_ctx *ctx, const char *id,
				       enum fmd_task_kind kind,
				       const struct fmd_bind_key *key,
				       const struct fmd_vppb_seen *before,
				       uint8_t unbind_option, bool unseen);
struct fmd_task *fmd_task_recover_dc(struct fmd_ctx *ctx, const char *id,
				     enum fmd_task_kind kind,
				     struct fmd_dc_task *dc, bool unseen);
/* the next Id of this run, "{boot}-{n}", for an operation with no task */
void fmd_op_id(struct fmd_ctx *ctx, char *buf, size_t len);
void fmd_tasks_poll(struct fmd_ctx *ctx);

/* Whether the PID binding task @task waits for a step that went to @sw */
bool fmd_pid_task_asks(struct fmd_ctx *ctx, const struct fmd_task *task,
		       const struct fmd_switch *sw);

/* Whether a task that is Running asks @sw how its background operation goes */
bool fmd_tasks_follow(struct fmd_ctx *ctx, const struct fmd_switch *sw);

/*
 * Mock: the background operations of @sw whose time is up and that no task
 * follows (one whose response was lost, one whose task gave up asking) are
 * over, as they are in a switch that is not asked. One a task follows is
 * over when the task asks (fmd_switch_bg_status()): the switch is busy
 * until then, and the task has the operation's return code. fabric_lock is
 * held exclusively.
 */
void fmd_mock_bg_settle(struct fmd_ctx *ctx, struct fmd_switch *sw);

/* Mock: the hosts to be read again are, as fmd_dcd_retry_stale() reads them */
void fmd_dc_mock_reread(struct fmd_ctx *ctx);
void fmd_tasks_free(struct fmd_ctx *ctx);
/*
 * The VCSs of @sw have just been read, @refresh_rc as fmd_vcs_refresh()
 * returns: each Interrupted task on @sw whose vPPB was read and no longer
 * reads 01h ends on what it reads. Called by fmd_vcs_refresh().
 */
void fmd_tasks_reconcile(struct fmd_ctx *ctx, struct fmd_switch *sw,
			 int refresh_rc);

/*
 * fmd_vppb_bind() and fmd_vppb_unbind() return this when the switch has
 * started the operation and has not finished it.
 */
#define FMD_OP_STARTED 1
/*
 * ... and this when the switch answered Success at once, and the read of
 * the vPPB after it does not show the operation done: the VCS could not be
 * read, or the vPPB holds something else (cxl-fmd's choice). The caller
 * follows it with a task, Interrupted, which the next read of the VCS
 * settles (fmd_task_interrupt()).
 */
#define FMD_OP_UNCONFIRMED 3

/*
 * The operation journal (src/journal.c): with --state-dir, each command
 * that changes the fabric (Bind vPPB 5201h, Unbind vPPB 5202h, Set LD
 * Allocations 5402h, Set Partition Info 4101h, Initiate Dynamic Capacity
 * Add 5604h and Release 5605h, Claim Ownership 0701h) has a record
 * written, and on the disk (fdatasync), before it is sent, and another
 * when its operation is over. What a restart finds without the second is
 * made again from the first: the task under its Id, Interrupted, with its
 * hold, or the fence of the LD or SLD, and settled on what the device
 * shows; a claim holds nothing, and ends on whom the switch names as its
 * primary FM. The format and every rule of it are cxl-fmd's.
 *
 * Each fmd_journal_*() that writes a record before a command returns 0, or
 * -EIO when it could not be written and synced: then nothing is to be
 * sent, and the request is answered FMD_JOURNAL_UNAVAILABLE (503). All of
 * them do nothing, and return 0, with no journal (ctx->journal NULL).
 */
#define FMD_JOURNAL_UNAVAILABLE 7
#define FMD_JOURNAL_FILE "journal.jsonl"
#define FMD_JOURNAL_LOCK "journal.lock"
#define FMD_JOURNAL_VERSION 1
/* the file is written again with only the records not ended past this */
#define FMD_JOURNAL_COMPACT_BYTES (1024 * 1024)
/* the most of a request's body a record keeps */
#define FMD_JOURNAL_BODY_MAX 4096

/*
 * Open the journal in @dir, made if it is not there: take its lock (-EBUSY
 * if another cxl-fmd has it), read what it holds, cut a last line a crash
 * left part-written. -EPROTO for a file of another version, or with a
 * line that cannot be read before its last, -ENOMEM if a record of it
 * could not be kept: nothing is started on it, and no record of the file
 * is lost.
 */
int fmd_journal_open(struct fmd_ctx *ctx, const char *dir);
/*
 * After discovery, before any request: make again what the records not
 * ended stand for, end those settled, and write the file again with the
 * rest (fmd_journal_compact()). -ENOMEM if a bind, an unbind or a DC task
 * could not be made again: what it held is not held, no request is to be
 * taken, and the file is not written again.
 */
int fmd_journal_recover(struct fmd_ctx *ctx);
int fmd_journal_compact(struct fmd_ctx *ctx);
/* close it, ending nothing: what is under way is so at the next start */
void fmd_journal_close(struct fmd_ctx *ctx);
/* a bind or unbind of @task (its Id, key and before), about to be sent */
int fmd_journal_vppb(struct fmd_ctx *ctx, const struct fmd_task *task,
		     uint8_t unbind_option);
/* Set LD Allocations of @ld of @dev from @old to @new bytes, for @chunk_id */
int fmd_journal_ld_alloc(struct fmd_ctx *ctx, const char *id,
			 const struct fmd_component *dev, const struct fmd_ld *ld,
			 uint64_t old, uint64_t new, const char *chunk_id);
/*
 * Set Partition Info of @dev (@ld of an MLD, else NULL) to @next volatile
 * (256 MB units), for a chunk @what ("POST", "DELETE") or a "PATCH" of its
 * Memory (@chunk NULL); @before as last read
 */
int fmd_journal_partition(struct fmd_ctx *ctx, const char *id,
			  const struct fmd_component *dev, const struct fmd_ld *ld,
			  const char *what, const struct fmd_mem_chunk *chunk,
			  uint64_t next,
			  const struct cxlmi_cmd_memdev_get_partition_info_rsp *before);
/* a DC add or release of @task: its request, baseline and hold */
int fmd_journal_dc(struct fmd_ctx *ctx, const struct fmd_task *task);
/*
 * The device answered the command of the DC task @id with Success: its
 * record is written again saying so. Not synced, and a failure is only
 * warned of: without it the next start takes the task as one whose
 * response could not be read, as it did every task before.
 */
void fmd_journal_dc_accepted(struct fmd_ctx *ctx, const char *id);
/*
 * The host of the add @id was seen in the Pending Reference Bitmap of its
 * tag after the command: its record is written again saying so
 * ("pend_seen"), as for fmd_journal_dc_accepted(). Without it the next
 * start does not refuse the add on a bit that has gone, nor read its
 * host's extents again for one.
 */
void fmd_journal_dc_pend_seen(struct fmd_ctx *ctx, const char *id);
/*
 * The baseline of the DC add @task changed (dc_base_trim(), or its
 * base_ref): its record is written again with it. Not synced, and a failure is only warned of:
 * without it the next start judges the add against the baseline of before
 * the command.
 */
void fmd_journal_dc_baseline(struct fmd_ctx *ctx, const struct fmd_task *task);
void fmd_journal_dc_seen(struct fmd_ctx *ctx, const struct fmd_task *task);
/*
 * Claim Ownership (0701h) of @sw, Operation 00h, with this FM's PID and
 * UUID (config.fm_pid, pbr.fm_uuid) and @assigned_pid for the switch,
 * about to be sent along the switch's path. It ends (fmd_journal_end())
 * FMD_CLAIM_DONE, FMD_CLAIM_LOST or FMD_CLAIM_FAILED, as Identify PBR
 * Component (0700h) read after it shows.
 */
#define FMD_CLAIM_DONE   "done"		/* its primary FM is this one */
#define FMD_CLAIM_LOST   "lost"		/* its primary FM is another */
#define FMD_CLAIM_FAILED "failed"	/* it has no primary FM */
int fmd_journal_pbr_claim(struct fmd_ctx *ctx, const char *id,
			  const struct fmd_switch *sw, uint16_t assigned_pid);
/*
 * Claim Ownership (0701h) of @sw, Operation 02h, Update PID: the switch,
 * whose primary FM is this one, is to have @assigned_pid in place of the
 * PID it has, about to be sent along the switch's path. It ends
 * FMD_UPDATE_PID_DONE if Identify PBR Component (0700h) read after it
 * shows that PID, FMD_UPDATE_PID_FAILED if it shows another, and
 * FMD_UPDATE_PID_UNKNOWN if it could not be read.
 */
#define FMD_UPDATE_PID_DONE    "done"
#define FMD_UPDATE_PID_FAILED  "failed"
#define FMD_UPDATE_PID_UNKNOWN "unknown"
int fmd_journal_pbr_update_pid(struct fmd_ctx *ctx, const char *id,
			       const struct fmd_switch *sw,
			       uint16_t assigned_pid);
/*
 * Set DRT (5709h) of @sw, about to be sent along the switch's path: the @n
 * entries from @start of its DPID Routing Table @drt become @entries, and
 * were @replaced as last read. It ends FMD_DRT_DONE if the switch returned
 * Success, FMD_DRT_FAILED if it returned anything else, and
 * FMD_DRT_UNKNOWN if no response was read: the entries are read again
 * before anything more is made of them (fmd_pbr_sync()).
 */
#define FMD_DRT_DONE    "done"
#define FMD_DRT_FAILED  "failed"
#define FMD_DRT_UNKNOWN "unknown"
int fmd_journal_pbr_drt(struct fmd_ctx *ctx, const char *id,
			const struct fmd_switch *sw, uint8_t drt, uint16_t start,
			unsigned int n,
			const struct cxlmi_cmd_fmapi_drt_entry *entries,
			const struct cxlmi_cmd_fmapi_drt_entry *replaced);
/*
 * Set RGT (570Bh) of @sw, about to be sent along the switch's path: entry
 * @index of its Routing Group Table @rgt becomes @entry, and was
 * @replaced as last read (Table 7-137). It ends FMD_DRT_DONE if the switch
 * returned Success, FMD_DRT_FAILED if it returned anything else, and
 * FMD_DRT_UNKNOWN if no response was read: the entry is read again before
 * anything more is made of it (fmd_pbr_sync()).
 */
int fmd_journal_pbr_rgt(struct fmd_ctx *ctx, const char *id,
			const struct fmd_switch *sw, uint8_t rgt, uint8_t index,
			const struct cxlmi_cmd_fmapi_rgt_entry *entry,
			const struct cxlmi_cmd_fmapi_rgt_entry *replaced);
/*
 * Configure PID Assignment (5704h) of @sw, about to be sent along the
 * switch's path: an Assign PID of the @n entries of @list, each to a target
 * that has no PID. It ends on what Get PID Target List (5703h), read after
 * the command, shows: FMD_PIDS_DONE if every target has the PID it was to
 * have, FMD_PIDS_FAILED if one has not. If the list could not be read it
 * ends on what the command returned: FMD_PIDS_DONE for Success, and
 * FMD_PIDS_UNKNOWN for anything else, as nothing says how much of a list
 * a switch that refuses it has carried out.
 */
#define FMD_PIDS_DONE    "done"
#define FMD_PIDS_FAILED  "failed"
#define FMD_PIDS_UNKNOWN "unknown"
int fmd_journal_pbr_pids(struct fmd_ctx *ctx, const char *id,
			 const struct fmd_switch *sw,
			 const struct cxlmi_cmd_fmapi_pid_assignment *list,
			 unsigned int n);
/*
 * The operation of record @id is over, @result saying how: written, not
 * synced (a record lost only has a restart look again). Nothing for an @id
 * with no record.
 */
/*
 * The record of the step of PID binding task @task that is about to be
 * sent (struct fmd_pid_task): one under the task's Id for each step, the
 * last of which is the one under way. It ends with the task.
 */
int fmd_journal_pid(struct fmd_ctx *ctx, const struct fmd_task *task);
void fmd_journal_end(struct fmd_ctx *ctx, const char *id, const char *result);
/* how many records are not ended */
int fmd_journal_open_ops(struct fmd_ctx *ctx);
/* what a record is synced with; tests replace it */
extern int (*fmd_journal_sync)(int fd);

/*
 * The FM UUID (src/pbr.c): a PBR component names its primary FM by PID and
 * UUID (CXL r4.0 Tables 8-303 and 8-305), and Table 8-304 has no operation
 * that gives a registration up, so the UUID cxl-fmd registers with has to
 * be the same in every run: it is kept in FMD_FM_UUID_FILE of the state
 * directory, one line, as RFC 4122 writes a UUID. The file, its place and
 * its format are cxl-fmd's.
 *
 * fmd_fm_identity_load() reads it from @dir into ctx->pbr. With no file:
 * @create (--pbr-manage) draws a version 4 UUID and writes the file, mode
 * 0600, synced with its directory before this returns; else there is no
 * identity (fm_uuid_valid stays false) and nothing is written. A file that
 * is there is never written, with @create or without: a new UUID would
 * leave the switches registered with the old one to no FM.
 *
 * Returns 0, -EPROTO for a file that does not hold one UUID (or holds the
 * nil UUID), or another negative errno when the file cannot be read, drawn
 * or written and synced: then cxl-fmd does not start.
 */
#define FMD_FM_UUID_FILE "fm-uuid"
/* a UUID as text: 36 characters and the NUL */
#define FMD_UUID_STR_LEN 37
int fmd_fm_identity_load(struct fmd_ctx *ctx, const char *dir, bool create);
/*
 * The @len characters of @text as a UUID: the 36 of RFC 4122 Section 3, of
 * either case, and then nothing or one newline. False if they are not one,
 * or are the nil UUID, which names no FM.
 */
bool fmd_uuid_parse(const char *text, size_t len, uint8_t uuid[16]);
/* @uuid as RFC 4122 writes it, in lower case, into @buf (FMD_UUID_STR_LEN) */
void fmd_uuid_format(const uint8_t uuid[16], char *buf, size_t len);

/*
 * Whether @sw is a PBR switch (src/pbr.c), and whose: sent to a switch
 * that is in no topology yet, or again to one that is only observed.
 * Never called with --no-pbr. Every command goes along the switch's path.
 *
 *  - Identify PBR Component (0700h). Unsupported: not a PBR switch
 *    (FMD_PBR_NOT), as is a switch that answers with no PID in any field
 *    and then answers Identify Switch Device (5100h), which a PBR switch
 *    "shall" fail for an FM that is not its primary (Section 7.7.12.2);
 *    that answer is kept for the switch's discovery. 5100h Unsupported:
 *    a PBR switch with no primary FM (FMD_PBR_UNOWNED).
 *  - No primary FM and a PID of its own: FMD_PBR_UNOWNED, with no 5100h.
 *    That only a PBR component has a PID is cxl-fmd's reading: nothing
 *    in Table 8-303 keeps another component from reporting one.
 *  - A primary FM with this FM's UUID: FMD_PBR_SELF. The CEL is read,
 *    which lists the five commands alone to any other FM, and Identify
 *    PBR Switch (5700h) sent; see incomplete and refused.
 *  - A primary FM with another UUID: FMD_PBR_OTHER.
 *  - With --pbr-manage, an FMD_PBR_UNOWNED switch that has a PID is claimed
 *    (fmd_pbr_claim()), along its path if it is behind another switch
 *    (Section 7.7.12.2 step 3), and 0700h sent again whatever the claim
 *    returned:
 *    the switch is what that answer says, by the rules above, and the
 *    record of the claim ends on it. Still FMD_PBR_UNOWNED, the claim is
 *    its last_error, and it is claimed again at a later call, when
 *    claim_retry says. If that 0700h fails, nothing is known of the
 *    claim: the switch keeps the record (claim_id), is sent no claim at
 *    the next call, and the record ends on the 0700h of that call, by the
 *    same rules. A switch that is in no topology is not kept: its caller
 *    keeps the claim for it (fmd_pbr_claim_keep(), fmd_pbr_claim_take()).
 *    A record cxl-fmd stops with is left for the next start to end
 *    (fmd_journal_recover()).
 *  - With --pbr-manage, an FMD_PBR_UNOWNED switch that has no PID is not
 *    claimed here, and is only observed: the PID it is assigned is to be
 *    one that no switch has, and the switches found after it in the same
 *    pass have not said theirs yet. It is marked (assign_due) for
 *    fmd_pbr_assign().
 *
 * Returns 0 if the switch is to be read (it is not a PBR switch, or it is
 * this FM's own and not refused), 1 if it is only to be observed
 * (fmd_pbr_observe_only()), and -EAGAIN if a command failed for the moment
 * (enum fmd_probe): then @sw is as it was, but for a claim that was sent
 * (claim_made, claim_id), and is to be asked again.
 */
int fmd_pbr_probe(struct fmd_ctx *ctx, struct fmd_switch *sw);

/*
 * Claim @sw, a switch of the topology that fmd_pbr_probe() left to be
 * assigned a PID (assign_due), once every endpoint of the pass has been
 * discovered or, for a switch behind another, once fmd_pbr_sync() has
 * looked for those, and in the order the switches were found: the claim
 * and what follows it in fmd_pbr_probe(), from the answer the switch gave
 * in this pass, which is not asked for again.
 * Returns what fmd_pbr_probe() does, and 1 for a switch that is not so
 * marked.
 */
int fmd_pbr_assign(struct fmd_ctx *ctx, struct fmd_switch *sw);

/*
 * A claim whose outcome fmd_pbr_probe() could not read (sw->pbr.claim_id)
 * is lost with a switch that is freed because it could not be discovered
 * for the moment, and the switch as it is found again would be claimed a
 * second time, with the record of the first still open. So is the PID of
 * a claim that was read back, of a switch that could not be read after it
 * (sw->pbr.claim_made): no switch of the topology has it then, and it is
 * not free. So the claim outlives the switch, in ctx->pbr.pending, by the
 * endpoint the switch is on, or is reached on behind another switch
 * (fmd_switch_remote_add()), and its serial number:
 *
 *  - fmd_pbr_claim_keep() before @sw is freed. Returns 0, also if @sw has
 *    no such claim, and -ENOMEM if the claim could not be kept: then the
 *    switch is not to be discovered again in this run.
 *  - fmd_pbr_claim_take() gives a claim that was kept back to @sw, the
 *    same switch found again, before fmd_pbr_probe() is called for it.
 *  - fmd_pbr_cleanup() frees those that are left, of endpoints cxl-fmd
 *    stopped trying or stops with. Their records stay open for the next
 *    start (fmd_journal_recover()).
 */
int fmd_pbr_claim_keep(struct fmd_ctx *ctx, const struct fmd_switch *sw);
void fmd_pbr_claim_take(struct fmd_ctx *ctx, struct fmd_switch *sw);
void fmd_pbr_cleanup(struct fmd_ctx *ctx);

/*
 * Register this FM as the primary FM of @sw, a PBR switch whose Identify
 * PBR Component as last read (sw->pbr.id) shows none: Claim Ownership
 * (0701h), Operation "00h = Register Primary FM and assign PID" (CXL r4.0
 * Table 8-304), with the FM PID of --fm-pid, the FM UUID, and as Assigned
 * PID the PID the switch has, which it keeps; for a switch that has none,
 * the lowest PID of --pbr-pids that is not in use (fmd_pbr_pid_map(),
 * fmd_pid_alloc()) and that no DPID Routing Table of a switch this FM
 * reads has a valid entry for: each such table is asked for the entry (Get
 * DRT, 5708h) before the claim. An entry for a PID that nothing known has
 * is the route to something cxl-fmd does not see, and a PID this FM
 * assigned would be its own to write the entries of. The claim is sent
 * along the switch's path, after its record (fmd_journal_pbr_claim()) is
 * synced.
 *
 * Nothing is sent, and nothing recorded: without --pbr-manage; to a
 * switch with a primary FM, or reached through no endpoint (a mock's);
 * with no FM UUID, no FM PID or no journal; to a switch whose PID is the
 * FM's, or is in use elsewhere in the fabric; to one with no PID when no
 * PID of --pbr-pids is free; and if the record cannot be synced.
 *
 * Returns 0 if the claim was sent: @id (of @len bytes, FMD_TASK_ID_LEN)
 * is then its record and *@cmd_rc what libcxlmi returned. That is not
 * what came of it: a response lost can be of a registration made, and
 * Table 8-304 has no operation that gives one up. The caller reads
 * Identify PBR Component again, and ends the record on what it shows
 * (FMD_CLAIM_DONE, FMD_CLAIM_LOST, FMD_CLAIM_FAILED). Returns 1 if the
 * switch is not to be claimed, -EIO if the record could not be written,
 * and -EAGAIN if a table could not be read for now, so that no PID is
 * known to be free: the caller tries again later (claim_retry).
 */
int fmd_pbr_claim(struct fmd_ctx *ctx, struct fmd_switch *sw, char *id,
		  size_t len, int *cmd_rc);

/*
 * The PIDs in use in the fabric, as far as cxl-fmd has seen, into @map:
 *  - FFFh, which is no PID, and the PID of --fm-pid: "FMs connected to a
 *    PBR switch via an MCTP-based CCI also consume a PID" (CXL r4.0
 *    Section 7.7.6.5);
 *  - of every PBR switch of the topology, what Identify PBR Component
 *    (0700h, Table 8-303) gave last: its PID and the PIDs of its primary
 *    and secondary FM;
 *  - the PID a claim assigned, of each switch that has not been read
 *    since: a claim whose outcome is not known, or a switch that could
 *    not be read after it (claim_id, claim_made and claim_pid of struct
 *    fmd_pbr_switch, and ctx->pbr.pending);
 *  - the Bound PID of every vPPB that is bound to one (5201h), and the
 *    PID every Downstream ES VCS is bound to (5705h);
 *  - the PID of every target of Get PID Target List (5703h), and the PID
 *    every port received from its link partner (5702h).
 * With @but, a switch that need not be in the topology, the PIDs in use
 * elsewhere than as the PID of @but: not its own PID, nor that of a claim
 * of it, nor a PID a port received from @but itself (a link partner whose
 * Link Partner ID is that of @but: what a port of @but says its PID is,
 * is not in use elsewhere); and the PIDs of the FMs it names.
 *
 * The PIDs of what cxl-fmd does not read are not in it: those behind a
 * switch that is not this FM's, or that is not reached.
 */
void fmd_pbr_pid_map(struct fmd_ctx *ctx, struct fmd_pid_map *map,
		     const struct fmd_switch *but);

/*
 * Get PBR Link Partner Info (5702h, CXL r4.0 Tables 7-117 to 7-119) for
 * @nports ports of @sw, which are ends of PBR links (fmd_port_pbr_link()),
 * as many at a time as fit a response: into @lp, one for each port in the
 * order of @ports, valid if the switch gave a block for that port. Nothing
 * is sent, and none is valid, unless this FM is the switch's primary FM and
 * the switch is not incomplete. A request of several ports that the switch
 * refuses is sent again port by port, so that one port it will not answer
 * for does not hide the others. Unsupported makes the switch incomplete,
 * as 5702h is "MPSW = Mandatory for PBR Switches" (Table 8-397).
 *
 * Returns 0, or -EAGAIN if a request failed for the moment: what is in @lp
 * then says nothing, and what the ports had stands.
 */
int fmd_pbr_link_partners(struct fmd_ctx *ctx, struct fmd_switch *sw,
			  const uint8_t *ports, int nports,
			  struct fmd_link_partner *lp);

/*
 * Read what only a PBR switch has, of @sw whose primary FM is this one and
 * that is not incomplete; nothing is sent to another. Called when the
 * switch has been read as any switch is (5100h, 5101h with 5702h for its
 * PBR links, 5200h), at discovery and at each re-scan:
 *  - Get PID Target List (5703h, Tables 7-120 to 7-122), from Start Index
 *    0 until Total Number of Targets are read, as many at a time as fit a
 *    response, into pbr.targets;
 *  - Get Table Descriptors (5707h, Tables 7-128 to 7-130) into pbr.tables.
 *    Its response has no total: as many are asked for as Identify PBR
 *    Switch (5700h) counts DRTs and RGTs, which is cxl-fmd's reading of
 *    "descriptors of the DPID Routing Tables and Routing Group Tables in a
 *    PBR Switch", until that many are read or the switch returns none.
 *  - Get PID Binding (5705h, Tables 7-125 and 7-126) of each Downstream ES
 *    VCS (fmd_vcs_ds_es()) that 5200h read, into its pid_binding, with
 *    Target vPPB 0. It is not sent for any other VCS: what a vPPB of a
 *    Host ES VCS is bound to, 5200h has said (Bound PID, Table 7-34).
 * A list is replaced when it has been read whole, and is left as it was
 * if a command fails for the moment (-EAGAIN: read at the next re-scan).
 * So is a PID binding, but for one the switch does not give because a
 * background operation is in the way: Get PID Binding has the Command
 * Effect "Background Operation", and one answered Background Command
 * Started gave no payload, nor did one answered Busy. That binding is not
 * read (pid_binding.read), whatever was read of it before, until a later
 * call reads it: that the answer is not waited for is cxl-fmd's choice.
 * A command answered Unsupported makes the switch incomplete, with it as
 * the last error: all three are "MPSW" (Table 8-397). The PID bindings do
 * not hold the switch back from the state Read, and their failure for the
 * moment is not in what is returned: 0 otherwise.
 */
int fmd_pbr_switch_read(struct fmd_ctx *ctx, struct fmd_switch *sw);

/*
 * The Downstream ES VCS that @vppb of @vcs of @sw leads to, with its
 * switch in @ds_sw if that is not NULL; NULL if there is not exactly one.
 * @vppb is one with a Bound PID (Binding Status 04h), in a VCS that is
 * enabled and is no Downstream ES VCS itself: a vDSP of a Host ES.
 *
 * "First, a binding command is sent to the Downstream ES, assigning the
 * PID of the Host edge port to a Downstream ES VCS ... A binding command
 * is also sent to the Host ES, assigning the PID of the desired Downstream
 * ES FPort and associating the binding with a specified vDSP" (CXL r4.0
 * Section 7.7.12.3). So the VCS it leads to is a Downstream ES VCS
 *  - whose USP ID is a Fabric Port that has the Bound PID of @vppb, as Get
 *    PID Target List (5703h) of its switch has it, and
 *  - whose PID binding was read (5705h) and is a PID of the Host Edge Port
 *    of @vcs: a target of @sw of that type, with the VCS ID of @vcs and
 *    its USP ID as the Physical Port ID.
 * Fabric Ports may share a PID, and several VCSs one Fabric Port: "If
 * multiple vDSP bindings use the same PID for the Downstream ES, different
 * PIDs for the USP can distinguish their bindings" (Section 7.7.6.5). When
 * they do not, two VCSs are what the vPPB may lead to, and nothing that is
 * read says which: it is not resolved. Nor is it while a list or a
 * binding it needs is not read, which is so of a switch that is not this
 * FM's. The caller holds the topology lock, or is the only one using the
 * topology.
 */
const struct fmd_vcs *fmd_pbr_resolve_binding(const struct fmd_ctx *ctx,
					      const struct fmd_switch *sw,
					      const struct fmd_vcs *vcs,
					      const struct fmd_vppb *vppb,
					      const struct fmd_switch **ds_sw);

/*
 * Get PID Binding (5705h) of Downstream ES VCS @vcs of @sw alone, as
 * fmd_pbr_switch_read() reads it, into its pid_binding. Returns 0 if it was
 * read, -EAGAIN if it was not for the moment (pid_binding.read is cleared
 * if a background operation kept it back), -ENOTSUP if the switch is not
 * one this FM reads (or has just been found incomplete), -EINVAL if @vcs
 * is no Downstream ES VCS. Of a mock switch nothing is sent: what it holds
 * is what was read, 0 if it was.
 */
int fmd_pbr_binding_read(struct fmd_ctx *ctx, struct fmd_switch *sw,
			 struct fmd_vcs *vcs);

/*
 * Free what fmd_pbr_switch_read() read of a switch, which then has none,
 * and what fmd_pbr_assign_pids() kept of its targets
 */
void fmd_pbr_switch_unread(struct fmd_pbr_switch *pbr);

/* What is kept of target @target_id, @instance of @sw; NULL if nothing */
static inline const struct fmd_pid_try *
fmd_pbr_pid_try(const struct fmd_switch *sw, uint16_t target_id,
		uint8_t instance)
{
	for (int i = 0; i < sw->pbr.npid_tries; i++) {
		if (sw->pbr.pid_tries[i].target_id == target_id &&
		    sw->pbr.pid_tries[i].instance == instance)
			return &sw->pbr.pid_tries[i];
	}
	return NULL;
}

/*
 * Get PID Target List (5703h) of @sw alone, as fmd_pbr_switch_read() reads
 * it: 0, -EAGAIN if it failed for the moment, and -ENOTSUP if the switch
 * has the command not, and is incomplete from here on. Nothing is sent,
 * and -ENOTSUP returned, if @sw is not read as a PBR switch of this FM.
 */
int fmd_pbr_targets_read(struct fmd_ctx *ctx, struct fmd_switch *sw);

/*
 * Assign a PID to each target of @sw that has none (Configure PID
 * Assignment, 5704h, CXL r4.0 Tables 7-123 and 7-124, Operation Assign
 * PID), under --pbr-manage and with a journal only; of a switch that is
 * read as a PBR switch of this FM, along its path. Called by
 * fmd_pbr_sync(), which says when.
 *
 * Which targets: each of Get PID Target List (5703h) that is a Fabric
 * Port, a Host Edge Port or a Downstream Edge Port, has the Instance ID 0
 * and the PID FFFh, "FFFh if unassigned" (Table 7-122). The further PIDs
 * of a Host Edge Port ("may be assigned more than one PID") are for what
 * is bound to it, and are not assigned here. Each gets a PID of its own,
 * a Fabric Port too, though those of a switch may share one: "PID has
 * already been assigned to another target within the switch" is an
 * Invalid Input of the command.
 *
 * Which PIDs: the lowest of --pbr-pids that nothing known has
 * (fmd_pbr_pid_map(), fmd_pid_alloc()), so never the PID of the FM. With
 * none free the targets that are left keep FFFh, which is said once.
 *
 * As many targets go in one command as the switch's Message Payload limit
 * has room for, each command with its record (fmd_journal_pbr_pids()),
 * synced before it is sent. Then the list is read again, whatever the
 * commands returned, and that says which targets have their PID. The
 * switch "does not update the corresponding DRT entries": no route is
 * written here.
 *
 * A target that has not the PID asked for:
 *  - after Invalid Input, or Success, of a command for it alone: the PID
 *    is not asked for again, of any switch, and the target is tried with
 *    another at the next pass, FMD_PBR_PID_TRIES times in all; then it is
 *    left with none, until cxl-fmd is restarted;
 *  - after Invalid Input, or Success, of a command for several: nothing
 *    says which entry was refused, so each target of the switch is asked
 *    for alone from then on, until all have a PID;
 *  - after anything else (Retry Required, Busy, Internal Error, no
 *    response): tried again, with backoff (pbr.pids_retry), and after
 *    FMD_RETRY_MAX of those in a row not before cxl-fmd is restarted.
 *    Unsupported is the last try at once.
 * If the list cannot be read after a command, the PIDs asked for are in
 * use until it is, and nothing is assigned to the switch before.
 *
 * Returns how many commands it sent, the readings of the list included.
 */
int fmd_pbr_assign_pids(struct fmd_ctx *ctx, struct fmd_switch *sw);

/*
 * The Link Partner ID @sw sends: the first 16 bytes of its Identify Output
 * Payload (Section 7.7.11.5.1; Table 8-216: PCIe Vendor ID, Device ID,
 * Subsystem Vendor ID, Subsystem ID, Device Serial Number, little-endian)
 */
void fmd_switch_link_id(const struct fmd_switch *sw, uint8_t id[16]);

/*
 * The port at the far end of the PBR link of @port, by what @port received
 * (lp): the port numbered Far End Port ID of the switch of the topology
 * whose Link Partner ID it names. NULL if @port has received none, if the
 * partner is not a PBR switch (a GFD), if no switch of the topology has
 * that ID, or that switch no such port. A Device Serial Number of 0 names
 * no switch, as it names no device at discovery. Nothing is kept: it is
 * looked up each time, so nothing is left behind when a switch goes.
 */
struct fmd_port *fmd_port_peer(struct fmd_topology *topo,
			       const struct fmd_port *port);

/*
 * Whether @port is one end of an Inter-Switch Link both ends agree on: it
 * has a peer (fmd_port_peer()), and the peer has received this switch's
 * Link Partner ID and this port's number. A peer that says otherwise, or
 * has not been read (a switch that is not this FM's), makes the link
 * asymmetric: it is known, and is not to be routed over.
 */
bool fmd_port_isl(struct fmd_topology *topo, const struct fmd_port *port);

/*
 * Whether @port is one end of an Inter-Switch Link (fmd_port_isl()) that
 * is down: the link of the port, or of its peer, as each was read last
 * (Get Physical Port State, 5101h), is not up. "An ISL going down may
 * affect one or more VHs ... Once the link goes down the switch reports
 * the event to its primary FM" (CXL r4.0 Section 7.7.11.4.1). That
 * section names no record: cxl-fmd takes it to be the Physical Switch
 * Event Record (Table 7-79) a switch has for a port, Event Type 00h,
 * Link State Change, which has the port read again, as a re-scan does.
 * The link partner the port received is kept (5702h is still read, and
 * what the far end said before stays if it is refused), so the ISL stays
 * known while it is down: that is the inventory the FM keeps of it
 * (Section 7.7.11.4), the peer found as fmd_port_peer() finds it.
 */
bool fmd_port_isl_down(struct fmd_topology *topo, const struct fmd_port *port);

/*
 * Whether an ISL between switches this FM is the primary FM of is down
 * (fmd_port_isl_down()) and not resolved, with a switch and a port of it
 * at one end in @sw and @port, either may be NULL. While one is, no PID
 * binding is made (fmd_pid_task_start()). Without --pbr-manage nothing
 * resolves it, and no DRT entry is written either. Under --pbr-manage
 * (fmd_pbr_sync()) the PID bindings on it are listed first
 * (ctx->pbr.isl_users), then the routes go round it, far side first, and
 * then the bindings are unbound; it is resolved once the DRTs of every
 * switch that is reached are those routes, and nothing listed is left
 * bound on a switch that is reached. One that came up again holds too
 * while it is being taken back into the routes (port->isl.taking). The
 * caller holds the topology lock.
 */
bool fmd_pbr_isl_held(struct fmd_ctx *ctx, const struct fmd_switch **sw,
		      int *port);

/*
 * Whether the PID binding of vPPB @vppb of VCS @vcs of the Host ES @hes,
 * resolved to a Downstream ES VCS (fmd_pbr_resolve_binding()), is on an
 * ISL that is down: it is listed as on one (ctx->pbr.isl_users) and its
 * vDSP is not unbound yet, or, of an ISL down that is not resolved, the
 * Host PID it is bound to, routed from the Downstream ES, or the PID it
 * is bound to, routed from @hes, goes out a port that is one end of one
 * (fmd_port_isl_down()), as the switches were last routed
 * (fmd_route_compute_written()). That end is named in @where, "port N of
 * <switch>". "The FM manages any required topology changes associated
 * with an ISL Link Down event, including clearing the PID binding between
 * the Upstream ES and Downstream ES VCSs" (CXL r4.0 Section 7.7.12.6.3).
 * The caller holds the topology lock.
 */
bool fmd_pbr_binding_isl_down(struct fmd_ctx *ctx, const struct fmd_switch *hes,
			      const struct fmd_vcs *vcs,
			      const struct fmd_vppb *vppb, char *where,
			      size_t len);

/*
 * The same of Downstream ES VCS @vcs of @sw, through the vPPB bound to it,
 * or listed as on one with its own half not unbound yet
 */
bool fmd_pbr_vcs_isl_down(struct fmd_ctx *ctx, const struct fmd_switch *sw,
			  const struct fmd_vcs *vcs, char *where, size_t len);

/* Whether a port of @sw is one end of an ISL that is down */
bool fmd_switch_isl_down(struct fmd_topology *topo,
			 const struct fmd_switch *sw);

/*
 * An ISL went down (fmd_port_isl_down()), which the port of @sw that was
 * read again says: whether each switch behind another is still where its
 * path leads is asked at once (fmd_pbr_path_check()), the switches a
 * path goes through first, so that one that is not is sent nothing from
 * then on (pbr.unreachable) and not only from the next re-scan. The ISL
 * is resolved by the next re-scan, under --pbr-manage (fmd_pbr_sync()).
 * Called with fabric_lock held exclusively.
 */
void fmd_pbr_isl_down(struct fmd_ctx *ctx, struct fmd_switch *sw);

/*
 * Find the switches behind those of the topology that this FM is the
 * primary FM of and has read ("FM explores all switch ports", CXL r4.0
 * Section 7.7.12.2 step 2), and add them. Nothing is written: no claim, no
 * PID, no route. Called when the topology was discovered and at every
 * re-scan, with the fabric lock held exclusively; not for a mock topology,
 * nor with --no-pbr.
 *
 * Breadth first, the switches by how many switches they are behind and
 * then by Id, the ports of each by number: for each port whose link is up
 * and that received the Link Partner Info of a PBR switch (lp) that no
 * switch of the topology has the ID of,
 *
 *  - the path is that of the switch and one hop out the port (Fabric Crawl
 *    Out, 5701h, with the port number as its target). A path of more than
 *    FMD_PBR_MAX_LAYERS hops is not sent along, and the switch is not
 *    found before the one in front of it is reached by its PID.
 *  - Identify (0001h) is sent along it. The switch is made only if what
 *    answers is a switch whose first 16 bytes of Identify are the Link
 *    Partner ID the port received (Section 7.7.11.5.1): its Id is
 *    cxl_<serial>, as on an endpoint of its own, its endpoint that of the
 *    switch it is behind, and its path the one it answered along.
 *  - fmd_pbr_probe() says whose it is, with no 5100h: only a PBR switch
 *    sends Link Partner Info. One that is not this FM's is added and only
 *    observed (state Identified). With --pbr-manage one that has no
 *    primary FM is claimed, as fmd_pbr_probe() claims, along that path:
 *    in that call if it keeps the PID it has, and then it is this FM's;
 *    by fmd_pbr_assign() after a pass that looked at every port if it
 *    is to be assigned one, as only then has every neighbour said its
 *    PID, and then its ports are gone through at the next pass.
 *  - One that is this FM's and has a PID is sent Identify along the path
 *    of that PID alone, [PBR_PID pid] from the endpoint, which the DRTs
 *    carry there and back if they were written so. If the same switch
 *    answers, that is its path from then on (state Routed). Then it is
 *    read as a switch on an endpoint is, along its path (state Read), and
 *    its ports are gone through in the same pass.
 *
 * A switch that is known and no longer where it was found
 * (pbr.unreachable, fmd_pbr_path_check()) is looked for as one that is not
 * known: if it answers Identify out the port, it is behind that port from
 * then on, along that path, and is read again at the next re-scan. No
 * switch is looked for through it until then.
 *
 * A switch found before that is this FM's, has a PID and is still reached
 * out a port is tried by its PID again, from the port it was found
 * through.
 *
 * Under --pbr-manage, and with a journal, a switch that is read is routed
 * before it is asked by its PID: the DRT entries it needs, as
 * fmd_route_compute() gives them, are read (Get DRT, 5708h) and those that
 * are missing written (Set DRT, 5709h), each with a record
 * (fmd_journal_pbr_drt()), far side first: on the switch its entries for
 * the PID of the FM and of the switch on the endpoint, then its PID on
 * each switch from the one it is behind back to the one on the endpoint.
 * It is then asked Identify PBR Component by its PID, and reached by it.
 * An entry that is valid and is another, for a PID that is this FM's
 * alone, is adopted if it goes out a link both ends agree on, the routes
 * with it pass fmd_route_check() and the switch answers by it, and written
 * over otherwise; one for a PID that is not this FM's alone is never
 * written. Why a switch is not routed is its pbr.route_cond, and the
 * switch, the DRT and the entry are in its pbr.last_error. Nothing is
 * written, nor read of a DRT, without --pbr-manage.
 *
 * What fails is tried again at later passes with backoff (lp_retry
 * of the port, reach_retry of the switch), and never given up, but for a
 * switch that was sent a claim that could not be kept for it, and for one
 * that cannot be added as a component has its name.
 *
 * Under --pbr-manage, and with a journal, a pass that looked at every port
 * and had nothing to send for it, with no switch to find, claim, read or
 * route, assigns a PID to each target of the switches it reads that has
 * none: fmd_pbr_assign_pids(), the switches in the order above. The
 * switches come first: a PID of --pbr-pids that a switch not found yet has
 * is not known to be in use. Each Configure PID Assignment, and each
 * reading of the list for it, counts 1 of what the pass may spend, and a
 * switch is begun while something of that is left.
 *
 * Such a pass then brings the DRTs of the switches to the routes of the
 * whole fabric, every PID fmd_route_compute() gives a route for: those of
 * the switches, of their edge ports and Fabric Ports, and the FM's. The
 * switches are those that are read and reached, on an endpoint or by their
 * PID, and the PIDs those of such switches: one that is not reached by its
 * PID yet is routed as above first. They are taken far side first, by how
 * far they are from the switch on the endpoint in the tree of the routes,
 * then by Id. Of each, every DRT is read (Get DRT, 5708h: the entries of
 * the PIDs in as few commands as the Message Payload limit allows), and:
 *
 *  - an entry that is what cxl-fmd would write is left: a fabric that is
 *    as it is to be is read, and nothing is written to it;
 *  - one that is not valid is written (Set DRT, 5709h: the entries next
 *    to one another in one command, each command with its record);
 *  - one that is valid and another, for a PID that is this FM's alone, is
 *    kept if every DRT of the switch has it out the same port and that is
 *    a link both ends agree on (pbr.drt_kept), and written over otherwise.
 *    The routes with what is kept, here and by the other switches, have to
 *    pass fmd_route_check(): if they do not, what this switch kept is
 *    written over, and if they still do not nothing is written to it
 *    (FMD_ROUTE_COND_CYCLE);
 *  - one for a PID that is not this FM's alone (a PID of a port is its
 *    alone when nothing else that is known has it but the ports of that
 *    switch) is never written: the switch has FMD_ROUTE_COND_CONFLICT and
 *    the entry in its pbr.last_error, and its other entries are written;
 *  - an entry for a PID that has no route is not read: left alone.
 *
 * A switch whose entries cannot be read or written is tried again at
 * later passes, with backoff (pbr.drt_retry, never given up); if it gave
 * no answer at all, no other switch is asked in that pass. An entry that
 * was written is not read back by the same pass: the next one reads it
 * with the rest, and if it is not what the last one wrote (pbr.drt_wrote),
 * the Set DRT was answered Success and did not hold. The entry is written
 * again, and the switch is in the same case as one whose Set DRT failed:
 * FMD_ROUTE_COND_UNVERIFIED, the entry in its pbr.last_error (5709h), and
 * tried again with the same backoff, until a pass reads the entry as it
 * was written. Each Get DRT
 * and Set DRT counts 1 of what the pass may spend, a switch is begun while
 * something of that is left, and the next such pass goes on with the
 * switch after the last (pbr.drt_cursor).
 *
 * A route out a Routing Group (fmd_pbr_rgt_usable(), see
 * fmd_route_compute()) is an RGT index (Entry Type 10b, Table 7-133) in
 * every DRT, naming one entry of each RGT the DRTs are associated with
 * (Get DRT, Associated RGT Index): the first the DRTs name for the PIDs of
 * that group and no other, or else the first no entry read names. Those
 * RGTs are read from entry 0 as far as that takes (Get RGT, 570Ah: no
 * command says how many entries an RGT has). An entry with the ports of
 * the group, in any order, is left (adopted); another is written (Set
 * RGT, 570Bh, with its record: fmd_journal_pbr_rgt()) before the Set DRT
 * that names it, every port primary, in the first of the architected
 * modes the switch supports (Table 7-114, Bh). A DRT
 * entry that names an RGT entry is kept as above if its ports are links
 * both ends agree on, unless they are some of those of the group, or
 * cxl-fmd wrote that RGT entry (pbr.rgt_had). A switch that answers Get RGT
 * or Set RGT Unsupported or Invalid Input, or whose DRT is associated with
 * an RGT it does not list, has pbr.rgt_off: its routes are each out one
 * port from the next pass on. Before anything is written in a pass, an RGT
 * entry of pbr.rgt_had that has a port that is down, and another that is
 * up, is written without it (CXL r4.0 Section 7.7.11.4.1: "Clearing any
 * affected multi-path in a switch's RGT").
 *
 * A pass spends FMD_PBR_PASS_BUDGET at the most (see there), and the next
 * one goes on with the port after the last this one looked at, around to
 * the first. Returns how many switches it added.
 */
int fmd_pbr_sync(struct fmd_ctx *ctx);

/*
 * Whether @sw is what answers along its path now, for a command that is
 * sent between two re-scans and that another component is not to get: a
 * Clear Event Records takes the records of whatever it reaches. A path
 * that ends with a hop out a port leads to whatever is on that port, which
 * may be another switch since fmd_pbr_path_check() last looked: Identify
 * is sent along it, and the first 16 bytes compared with those of @sw, as
 * when it was found. One command. A switch on an endpoint of its own, and
 * one reached by its PID, which leads to what has that PID, are not asked.
 *
 * Returns true if it is @sw, or was not asked. False if Identify got no
 * answer, or a return code: nothing is known, and the caller sends nothing
 * for now. False as well if another component answered, and @sw is then
 * marked as fmd_pbr_path_check() marks it (pbr.unreachable), with a
 * warning when that is new: nothing is sent to it until a re-scan finds it
 * again. The caller holds the topology lock for writing.
 */
bool fmd_pbr_path_answers(struct fmd_ctx *ctx, struct fmd_switch *sw);

/*
 * Get DRT (5708h, CXL r4.0 Tables 7-131 to 7-133) of @sw, along its path:
 * the @n entries from @start of its DPID Routing Table @drt, into @entries,
 * in as many commands as the switch's Message Payload limit asks for, and
 * its Associated RGT Index ("Index of RGT used by this DRT") into @rgt if
 * that is not NULL.
 * Returns what libcxlmi returned of the first that failed, 0 if none did,
 * -EPROTO for a reply of other entries than were asked for, or -ENOMEM.
 */
int fmd_pbr_drt_get(struct fmd_switch *sw, uint8_t drt, uint16_t start,
		    unsigned int n, struct cxlmi_cmd_fmapi_drt_entry *entries,
		    uint8_t *rgt);

/*
 * Get RGT (570Ah, CXL r4.0 Tables 7-135 to 7-137) of @sw, along its path:
 * the @n entries from @start of its Routing Group Table @rgt, into
 * @entries, in as many commands as the switch's Message Payload limit asks
 * for. Returns what libcxlmi returned of the first that failed, 0 if none
 * did, -EPROTO for a reply of other entries, or of another RGT, than were
 * asked for, or -ENOMEM.
 */
int fmd_pbr_rgt_get(struct fmd_switch *sw, uint8_t rgt, uint16_t start,
		    unsigned int n, struct cxlmi_cmd_fmapi_rgt_entry *entries);

/*
 * Whether @sw, a switch of the topology, is still where its path leads:
 * asked at a re-scan before anything is sent to it, as what is sent along
 * the path of a switch that is no longer there reaches whatever is there
 * now. True for a switch on an endpoint of its own. For one behind another
 * (fmd_pbr_sync()):
 *
 *  - Every command along a path is carried out by the switch on the
 *    endpoint first, and one out a port by the switch that has the port:
 *    both must be read as PBR switches of this FM. No switch is reached
 *    through one that is not.
 *  - A path that ends out a port leads to the switch if the port, read
 *    again before this is called, has a link that is up and has received
 *    the switch's Link Partner ID. The path is then that of the switch
 *    with the port, and the port: @sw is given it if it had another.
 *  - The path of its PID alone leads wherever the DRTs lead that PID now:
 *    Identify is sent along it, and the switch is reached by it if what
 *    answers is the switch. If not, it is reached out the port again, as
 *    above.
 *
 * A switch that fails this is marked (pbr.unreachable), which is said
 * once, and is sent nothing: it stays in the topology as it was read
 * last, until this succeeds again or fmd_pbr_sync() finds it behind
 * another port.
 */
bool fmd_pbr_path_check(struct fmd_ctx *ctx, struct fmd_switch *sw);

/*
 * At a re-scan, before anything else is sent to @sw, a switch whose
 * primary FM is this one (and not refused): whose it is now, and which PID
 * it has (Identify PBR Component, 0700h, along its path). Nothing in the
 * specification tells an FM that another has taken a switch, or that it
 * was reset; the switch says so here.
 *
 *  - This FM's still: its PID is taken as it is now. A PID that changed is
 *    routed as any other PID is (fmd_pbr_sync()), and a switch reached by
 *    the PID it had is reached out the port it was found behind until it
 *    is routed by the new one.
 *  - Another FM's: only observed from then on, as one found so is
 *    (fmd_pbr_observe_only()): nothing more is written to it, nor sent
 *    through it, and what was read of it as its primary FM is dropped.
 *    The records of the journal that are of it are left as they are.
 *  - No primary FM, as after a reset: under --pbr-manage it is claimed
 *    again (fmd_pbr_probe()), with the PID it had if it has none and
 *    nothing else has that PID; only observed otherwise.
 *
 * Returns 0 if the switch is to be read as before, 1 if it is not (only
 * observed now, or to be claimed when the pass ends), 2 if it was claimed
 * again and is to be read as a switch found anew (fmd_switch_set_up()),
 * and -EAGAIN if it could not say for the moment: it is not read again in
 * this re-scan, and is kept as it was. A switch that answers 0700h
 * Unsupported is kept as it was (0).
 */
int fmd_pbr_recheck(struct fmd_ctx *ctx, struct fmd_switch *sw);

/*
 * How many switches @sw was found behind, one behind the other, back to
 * a switch on an endpoint of its own (pbr.parent): 0 for that one
 */
int fmd_pbr_switch_depth(struct fmd_ctx *ctx, const struct fmd_switch *sw);

/*
 * A switch found behind @via, out its port @port (src/discovery.c, for
 * fmd_pbr_sync()): made with @identify, which it answered along @path from
 * the endpoint of @via, asked whose it is (fmd_pbr_probe()) and added to
 * the topology, in @sw. Returns 0 if it is to be read (fmd_switch_set_up()),
 * 1 if it is only observed, and a negative value if it was not added:
 * -EAGAIN if it could not say for the moment, -ENOTSUP if it is no PBR
 * component by its own account, -EEXIST if a component of the topology
 * has its Id (the same Device Serial Number, and another Link Partner ID),
 * which is seen before it is asked anything, so that it is not claimed,
 * and -ECANCELED if it was sent a claim that could not be kept for it
 * (fmd_pbr_claim_keep()). After either of the last two it is not to be
 * looked for again while the port has this link partner.
 */
int fmd_switch_remote_add(struct fmd_ctx *ctx, const struct fmd_switch *via,
			  uint8_t port, const struct fmd_path *path,
			  const struct cxlmi_cmd_identify_rsp *identify,
			  struct fmd_switch **sw);

/*
 * Read a switch of the topology that cxl-fmd may read (not
 * fmd_pbr_observe_only()) for the first time: see discover_switch()
 */
int fmd_switch_set_up(struct fmd_ctx *ctx, struct fmd_switch *sw);

/*
 * @sw is reached on @ep along @path from now on, and so is what is under
 * it: its ports, and the devices on them that were reached through it.
 * @msg_limit is the switch's own on an endpoint of its own (no hops), 0 if
 * not known; along a path it is what the path can carry
 * (fmd_path_msg_limit()), whatever is given.
 */
void fmd_switch_reached(struct fmd_ctx *ctx, struct fmd_switch *sw,
			struct cxlmi_endpoint *ep, const struct fmd_path *path,
			uint16_t msg_limit);

/*
 * Mark each PBR switch of the topology whose PID is in use elsewhere as
 * well (fmd_pbr_pid_map() but the switch): the PID of another switch, as
 * fabrics that were initialized statically, or by different FMs, can
 * have; of an FM; one a vPPB is bound to; or one a PID target has or a
 * port received from a link partner that is not the switch itself. Each
 * such switch is marked (pbr.pid_conflict), with a warning when that is
 * new, and nothing is sent: which of them is to have another PID is not
 * cxl-fmd's to tell here. Called when the topology was discovered, and at
 * every re-scan. Returns how many switches are marked.
 */
int fmd_pbr_pid_conflicts(struct fmd_ctx *ctx);

/*
 * Under --pbr-manage, with a journal: a PID that a switch of this FM has
 * and another component of this FM's has as well (fmd_pbr_pid_conflicts()):
 * another switch of its own, a PID target of one, or the FM itself. Which
 * of them keeps it is cxl-fmd's to tell, as each is this FM's: the switch
 * on an endpoint, then one reached by that PID, then the one found first
 * (fewer switches away, then the lower Id), and a target or the FM ahead
 * of any switch. Each other switch that has it is given a PID that nothing
 * has (--pbr-pids) with Claim Ownership, Operation 02h, Update PID ("valid
 * only when received from the primary FM", Section 8.2.10.8.2), sent along
 * its path, with its record (fmd_journal_pbr_update_pid()); Identify PBR
 * Component read after it says what it has. Its routes are then written
 * as those of any switch that has a PID with none (fmd_pbr_sync()). A PID
 * that a component of another FM, or one not known to be this FM's, has
 * as well is left as it is: nothing of another FM's is changed. Nor is
 * one of the switch on the endpoint, which every route back uses, nor of
 * a switch reached by that PID. Returns how many were given another PID.
 */
int fmd_pbr_pid_update(struct fmd_ctx *ctx);

/*
 * Routes of a PBR fabric (src/route.c): which port each switch sends a
 * message out by its Destination PID. Nothing here sends a command, reads
 * a clock or logs: the routes are worked out of what the topology holds,
 * and checked, and it is for the caller to write them.
 *
 * One route is one entry of a DPID Routing Table: "A DRT has 4096 entries
 * and is indexed by a DPID", and an entry may hold "a single physical port
 * number" (CXL r4.0 Section 7.7.6.3; Entry Type 01b of Table 7-133). The
 * same entry is meant for every DRT of the switch: a route depends on the
 * destination alone, not on the port a message came in by.
 */
struct fmd_pid_route {
	const struct fmd_switch *sw;
	uint16_t pid;		/* the DPID */
	uint8_t port;		/* physical port number of the egress port */
	/*
	 * A Routing Group, if ngroup is not 0: the switch sends the message
	 * out any of the ngroup (2 to FMD_RGT_PORTS) ports of group, of
	 * which group[0] is port. "DRT entries that contain an RGT index
	 * are required when multiple egress ports need to be specified for
	 * use with dynamic routing", and "Cases that require static routing
	 * must always use the first list entry" (Section 7.7.6.3): port is
	 * the one a message that is routed statically goes out by.
	 */
	uint8_t ngroup;
	uint8_t group[FMD_RGT_PORTS];
};

/*
 * A switch of the spanning tree the routes follow: the switch it is behind
 * (NULL for the root, the switch the FM is on), the port of each that is
 * an end of the Inter-Switch Link between them, and how many links it is
 * from the root.
 */
struct fmd_route_node {
	const struct fmd_switch *sw;
	const struct fmd_switch *parent;
	uint8_t port;
	uint8_t parent_port;
	unsigned int depth;
};

/*
 * A set of routes, with at most one for a switch and a PID
 * (fmd_route_put()), and for one that fmd_route_compute() made, the tree
 * they follow. The switches are those of the topology it was made of, and
 * it is of no use once that has changed. Zeroed, it is the empty set.
 */
struct fmd_route_set {
	struct fmd_pid_route *routes;
	int nroutes;
	int cap;
	struct fmd_route_node *tree;	/* by switch Id; none if not computed */
	int nnodes;
	/* PIDs that have no route because two destinations have them */
	int conflicts;
};

/*
 * The route of @sw for @pid is out @port: added, or changed if there is
 * one. Returns 0, or -ENOMEM.
 */
int fmd_route_put(struct fmd_route_set *set, const struct fmd_switch *sw,
		  uint16_t pid, uint8_t port);
/*
 * The route of @sw for @pid is out the @n ports of @ports, a Routing
 * Group with @ports[0] first (n 1: out that port alone): added, or
 * changed if there is one. Returns 0, -ENOMEM, or -EINVAL for @n 0 or
 * over FMD_RGT_PORTS.
 */
int fmd_route_put_group(struct fmd_route_set *set, const struct fmd_switch *sw,
			uint16_t pid, const uint8_t *ports, int n);
/* The route of @sw for @pid, NULL if there is none */
const struct fmd_pid_route *fmd_route_find(const struct fmd_route_set *set,
				       const struct fmd_switch *sw,
				       uint16_t pid);
/* The switch of the tree of @set that is @sw, NULL if it is not in it */
const struct fmd_route_node *fmd_route_node(const struct fmd_route_set *set,
					    const struct fmd_switch *sw);
void fmd_route_set_free(struct fmd_route_set *set);

/*
 * The routes of the fabric of @topo, into @set (which must be the empty
 * set), for an FM whose PID is @fm_pid (FMD_PID_NONE: it has none). Returns
 * 0, or -ENOMEM with @set empty. The caller holds the topology lock.
 *
 * The switches routed are those whose primary FM is this one, that have a
 * PID and are not incomplete; the links, those between two Fabric Ports of
 * two of them whose links are up and that both ends agree on
 * (fmd_port_isl()), but for one left out a while after it came up again
 * (port->isl.damp). The switches form trees, one from each switch on an
 * endpoint of its own that is not in an earlier one, taken by Id: breadth
 * first, a switch behind the one nearest the root, then of the lowest Id,
 * then out its lowest port. A switch no tree reaches has no routes. Every
 * route follows the tree of its switch, so that "the dependencies must not
 * be allowed to form a closed loop" (Section 7.7.5.1) holds by
 * construction: see src/route.c.
 *
 * In each tree, with toward(S, T) the port of S on the way to T:
 *
 *  - the PID of a switch T: toward(S, T) on every other switch S. None on
 *    T, where "transactions that target this PID are processed by central
 *    logic or by FW within the switch" (Section 7.7.6.5).
 *  - the PID of a Host Edge or Downstream Edge Port of T (Get PID Target
 *    List): toward(S, T) on every other switch, and on T the port itself.
 *  - @fm_pid: toward(S, root) on every switch but the root, which the FM
 *    is on. That PID "is used to direct transactions to the FM, such as
 *    Event Notifications generated by components owned by the FM"
 *    (Section 7.7.6.5), and the responses to its requests.
 *  - a PID f of Fabric Ports of T. A message to f is one of a vDSP/vUSP
 *    binding, which "is received by an FPort that is bound to" the vUSP or
 *    vDSP it is for (Section 7.7.6.4): it has to come in by a port that
 *    has f. So each switch N at the far end of such a port sends it out
 *    its end of the link (the lowest port, if several), and any other
 *    switch S toward the nearest such N, unless the way there leaves T by
 *    a port that has f, which would send it out the port it is to come in
 *    by. A switch with no such N has no route for f: those on T's side of
 *    a link of the tree do not reach the PID of T's port on that link.
 *
 * A PID that two of those have (two switches; a switch and a port; ports
 * of two switches; two edge ports) gets no route and is counted in
 * conflicts. The Fabric Ports of one switch may share a PID ("A fabric
 * port may be assigned one PID that can be shared among multiple fabric
 * ports", Section 7.7.13.4).
 *
 * Policy tree+parallel: a switch whose Routing Group Tables cxl-fmd uses
 * (fmd_pbr_rgt_usable()) sends a message to the PID of another switch, of
 * an edge port of another, or of the FM, which the tree has it send to a
 * switch N over a link, out a Routing Group (struct fmd_pid_route): that
 * port first, then each other port of it that is a link to N, by number,
 * FMD_RGT_PORTS at the most. Links between the same two switches go the
 * same way, so the routes, and the forwarding dependencies of each, follow
 * the tree as they did. A PID of Fabric Ports is not routed so: a message
 * to it has to come in by a port that has it, and one of a vDSP/vUSP
 * binding "always uses static routing" anyway (Section 7.7.6.4).
 */
int fmd_route_compute(struct fmd_topology *topo, uint16_t fm_pid,
		      struct fmd_route_set *set);

/*
 * The routes fmd_route_compute() gives with every link it takes as an ISL
 * up, those that are down included, but for those whose going down was
 * taken in (port->isl.down), which the routes go round, and those left
 * out after they came up again (port->isl.damp): these are the routes
 * the switches were last brought to (no DRT entry is written while an ISL
 * that went down is not taken in, fmd_pbr_isl_held()), the ones that go
 * over a link that went down since.
 */
int fmd_route_compute_written(struct fmd_topology *topo, uint16_t fm_pid,
			      struct fmd_route_set *set);

/*
 * The routes fmd_route_compute() gives with every ISL taken as up, down or
 * left out: those of the tree with every link it ever had. What a switch
 * has of them for a PID that has no route now is what is left of a link
 * that went down (fmd_pbr_sync()).
 */
int fmd_route_compute_linked(struct fmd_topology *topo, uint16_t fm_pid,
			     struct fmd_route_set *set);

/*
 * The routes fmd_route_compute() gives with the ISLs that are being taken
 * back taken as up (port->isl.taking): those the switches are brought to
 * next (fmd_pbr_sync()).
 */
int fmd_route_compute_taking(struct fmd_topology *topo, uint16_t fm_pid,
			     struct fmd_route_set *set);

/* What fmd_route_check() found wrong with a set of routes */
enum fmd_route_fault {
	FMD_ROUTE_OK,
	/*
	 * A message to pid, sent from sw, is lost: a switch on its way has
	 * no route for it, or one out a port that is no link of the fabric
	 */
	FMD_ROUTE_UNREACHABLE,
	/* A message to pid, sent from sw, comes back to a switch it left */
	FMD_ROUTE_LOOP,
	/*
	 * The forwarding dependencies form a closed loop (Section 7.7.5.1):
	 * sw, out port, is one link of it, and pid a PID routed over it
	 */
	FMD_ROUTE_CYCLE,
	/*
	 * pid is a PID of Fabric Ports of sw, and sw sends it out one of
	 * them (port), or is where it is lost, having come in by another
	 */
	FMD_ROUTE_FPORT,
};

struct fmd_route_result {
	enum fmd_route_fault fault;
	const struct fmd_switch *sw;
	uint16_t pid;
	uint8_t port;
};

/*
 * Whether @set, any set of routes of the switches of @topo, is safe to
 * route the fabric by. The switches, links, trees and PIDs are taken as
 * fmd_route_compute() takes them, and a route of any other switch is not
 * looked at. Returns 0 if it is, a negative errno (-ENOMEM, or -EINVAL for
 * a set that has two different routes of one switch for one PID, one for
 * FFFh, or a Routing Group whose first port is not the route's port or
 * that has more than FMD_RGT_PORTS), or the first fault found, which is
 * also in @res (may be NULL) with where. A route out a Routing Group is
 * taken for each of its ports, as the switch may send a message out any:
 *
 *  - no switch sends a PID of its Fabric Ports out one of the ports that
 *    have it (FMD_ROUTE_FPORT);
 *  - a message is followed from every switch for every PID it has a route
 *    for, and for every PID it has to reach: the PID of each other switch
 *    of its tree, of each edge port of one, the FM's from every switch but
 *    the root, and a Fabric Port's from the switch at the far end. It must
 *    arrive, where a switch takes it: its own PID, the FM's on the root,
 *    an edge port's when the route is out that port, a Fabric Port's when
 *    it came in by a port that has it. A PID that is in conflict need not
 *    be reached, but what there is of it must not be lost either.
 *  - the forwarding dependencies have no closed loop. "When messages are
 *    forwarded through PBR switches from one Fabric Port to another, a
 *    dependency is created - acceptance of arriving messages into one PBR
 *    Fabric Port is conditional upon the ability to transmit messages out
 *    of another" (Section 7.7.5.1): one from a link, in one direction, to
 *    each link a switch sends on what came in by it. A link a message
 *    arrives by, to leave the fabric or be taken there, depends on none.
 */
int fmd_route_check(struct fmd_topology *topo, uint16_t fm_pid,
		    const struct fmd_route_set *set,
		    struct fmd_route_result *res);

/*
 * Whether the routes of @sw go out Routing Groups where they can
 * (fmd_route_compute()): its primary FM is this one, the CEL it gave lists
 * Get RGT (570Ah) and Set RGT (570Bh), Identify PBR Switch counts RGTs
 * and says that a dynamic routing mode of Table 7-87 is supported, Get
 * Table Descriptors lists an RGT a Set RGT can name, and none of them was
 * found not to be what the switch said it is (pbr.rgt_off).
 */
bool fmd_pbr_rgt_usable(const struct fmd_switch *sw);

/*
 * A switch cxl-fmd only observes: a PBR switch whose primary FM it is not,
 * or that refuses it. It is in the topology with what Identify and
 * Identify PBR Component say of it, without ports or VCSs, and is sent
 * nothing else: "A PBR device shall accept only the following commands
 * from an FM that is not registered as the primary FM: Identify, Get
 * Supported Logs, Get Log, Identify PBR Component, Claim Ownership"
 * (Section 7.7.12.2).
 */
static inline bool fmd_pbr_observe_only(const struct fmd_switch *sw)
{
	return sw->pbr.owner == FMD_PBR_UNOWNED ||
	       sw->pbr.owner == FMD_PBR_OTHER ||
	       (sw->pbr.owner == FMD_PBR_SELF && sw->pbr.refused);
}

/*
 * The bit of @opcode in fmd_pbr_switch.cel_pbr, -1 if it has none: bits
 * 0-15 are 0700h-070Fh, bits 16-63 are 5700h-572Fh (cxl-fmd's layout)
 */
static inline int fmd_pbr_cel_bit(uint16_t opcode)
{
	if (opcode >= 0x0700 && opcode <= 0x070f)
		return opcode - 0x0700;
	if (opcode >= 0x5700 && opcode <= 0x572f)
		return 16 + opcode - 0x5700;
	return -1;
}

/* Whether the CEL @sw gave its primary FM lists PBR command @opcode */
static inline bool fmd_pbr_cel_has(const struct fmd_switch *sw, uint16_t opcode)
{
	int bit = fmd_pbr_cel_bit(opcode);

	return bit >= 0 && (sw->pbr.cel_pbr[bit / 16] & (1u << (bit % 16)));
}

/*
 * The CEL of @comp, read through @ti (src/discovery.c), as the bitmap
 * fmd_pbr_cel_has() reads. Returns 0, or -1 if the CEL could not be read.
 */
int fmd_cel_read_pbr(struct fmd_ctx *ctx, const struct fmd_component *comp,
		     struct cxlmi_tunnel_info *ti, uint16_t cel_pbr[4]);

/*
 * Background Operation Status (0002h) of a switch, for an operation with
 * @opcode. Returns 1 while it is in progress, with @percent; 0 when it is
 * over, with its return code in @rc; negative if the switch cannot be asked.
 */
int fmd_switch_bg_status(struct fmd_ctx *ctx, struct fmd_switch *sw,
			 uint16_t opcode, int *percent, uint16_t *rc);

/*
 * Around a command that a request sends while it holds fabric_lock shared:
 * two such requests must not have commands on one endpoint at once.
 */
void fmd_cci_read_lock(void);
void fmd_cci_read_unlock(void);

/*
 * Threads of the HTTP server: how many requests can be in hand at once.
 * Requests that only read run together on them; -N sets the number.
 */
#define FMD_DEFAULT_HTTP_THREADS 8
#define FMD_MAX_HTTP_THREADS     256

/*
 * A VCS of a switch by its Virtual CXL Switch ID, and a vPPB of a VCS by its
 * vPPB ID. sw->vcs holds the VCSs that are active, in the order they were
 * read: a VCS ID is not an index into it.
 */
struct fmd_vcs *fmd_switch_find_vcs(struct fmd_switch *sw, uint8_t vcs_id);
struct fmd_vppb *fmd_vcs_find_vppb(struct fmd_vcs *vcs, uint8_t vppb_id);

/*
 * Whether @vcs of @sw is a Downstream ES VCS: one that is enabled and
 * whose USP ID names a Fabric Port of the switch. The USP ID is the
 * "Physical Port ID of the current VCS's Upstream Port, or the current
 * VCS's fabric physical Port ID of a Downstream ES VCS. Valid only when
 * the VCS is enabled" (Table 7-34), and a Fabric Port is a port whose
 * Current Port Configuration State is 5h (Table 7-20), which only a PBR
 * switch has. It is derived each time from the VCS and the port as they
 * were last read, and kept nowhere. No lock is taken.
 *
 * Such a VCS has no root port above it on its own switch: "the remote
 * switch presents a VCS that is connected to one of the Host ES vPPBs",
 * and the host finds "a single link between a virtualized DSP (vDSP) in
 * the Host ES and a virtualized USP (vUSP) in the Downstream ES" (Section
 * 7.7.6.1). So no host is made for it: its host is that of the Host ES
 * VCS it is bound to with Configure PID Binding (Section 7.7.12.3).
 */
bool fmd_vcs_ds_es(const struct fmd_switch *sw, const struct fmd_vcs *vcs);

/*
 * The Host ES VCS Downstream ES VCS @vcs of @sw is bound to, with its
 * switch in @host_sw if that is not NULL: the one VCS with a vPPB that
 * leads to @vcs (fmd_pbr_resolve_binding()). NULL if @vcs is no
 * Downstream ES VCS (fmd_vcs_ds_es()), if no vPPB is resolved to it, or if
 * vPPBs of two VCSs are: nothing read says which one it is bound to. The
 * caller holds the topology lock, or is the only one using the topology.
 */
const struct fmd_vcs *fmd_vcs_host_es(const struct fmd_ctx *ctx,
				      const struct fmd_switch *sw,
				      const struct fmd_vcs *vcs,
				      const struct fmd_switch **host_sw);

/*
 * The host of @vcs of @sw: the one that was made for that VCS of that
 * switch, NULL if it has none. None is made for a Downstream ES VCS
 * (fmd_vcs_ds_es()): its host is that of the Host ES VCS it is bound to,
 * the one VCS with a vPPB that leads to it (fmd_pbr_resolve_binding()).
 * It has none while no vPPB is resolved to it, or vPPBs of two VCSs are.
 * The caller holds the topology lock, or is the only one using the
 * topology.
 */
const struct fmd_host *fmd_vcs_host(const struct fmd_ctx *ctx,
				    const struct fmd_switch *sw,
				    const struct fmd_vcs *vcs);

/* Largest Message Payload to send to @comp or to ask of it: the minimum
 * every component supports unless discovery learnt better. */
static inline size_t fmd_cci_msg_limit(const struct fmd_component *comp)
{
	return comp && comp->msg_limit ? comp->msg_limit : FMD_CCI_MSG_MIN;
}

/*
 * How many list entries of @entry bytes to ask @comp for at once, in a
 * payload that has @fixed bytes besides the list: at least 1, at most @max.
 */
static inline unsigned int fmd_cci_list_fit(const struct fmd_component *comp,
					    size_t fixed, size_t entry,
					    unsigned int max)
{
	size_t limit = fmd_cci_msg_limit(comp);
	size_t n = limit > fixed ? (limit - fixed) / entry : 0;

	if (n < 1)
		n = 1;
	return n < max ? (unsigned int)n : max;
}

/*
 * The vPPB that physical port @port_id is bound to, or that LD @ld_id of the
 * MLD on it is bound to when @ld_id is not FFFFh, with its VCS in @user.
 * NULL if the port, or that LD, is unused and so may be bound.
 */
struct fmd_vppb *fmd_switch_bind_target_user(struct fmd_switch *sw,
					     uint8_t port_id, uint16_t ld_id,
					     struct fmd_vcs **user);

/*
 * Memory Resource Creation
 *
 * Create memory domain and chunk resources for devices.
 * Used by both hardware discovery and mock topology loading.
 */
int fmd_create_sld_memory_resources(struct fmd_ctx *ctx, struct fmd_sld *sld);
int fmd_create_mld_memory_resources(struct fmd_ctx *ctx, struct fmd_mld *mld);
int fmd_create_mhd_memory_resources(struct fmd_ctx *ctx, struct fmd_mhd *mhd);

/*
 * Make the domain of MLD or Multi-Headed device @dev what its LDs and
 * Memory Size now are: made if it has none and there is capacity, its
 * capacity and what is left recomputed (see fmd_create_mld_memory_resources()),
 * and the chunks of each LD made to add up to the LD's allocation. What an
 * LD gained is a chunk of its own, {dev}_ld{N}_chunk if no component has
 * that Id, placed first fit (in as many pieces as the free ranges it takes,
 * if it fits in none); what it lost comes off its chunks, the newest
 * first, and a chunk left with nothing goes. Returns 0 or an error.
 */
int fmd_ld_domain_sync(struct fmd_ctx *ctx, struct fmd_component *dev);

/*
 * CCI Tunneling
 * Every component has a pointer to the endpoint it is reached through
 * (comp->ep), inherited from the component that was discovered on that
 * endpoint. No tree walking needed.
 *
 * Tunneling logic:
 * - SLD: no tunneling on its own endpoint; one on a switch port cannot be
 *   reached through the switch at all (fmd_sld_behind_switch())
 * - MLD commands: CXLMI_TUNNEL_SWITCH(port) if behind switch
 * - LD commands: CXLMI_TUNNEL_MLD(ld) or CXLMI_TUNNEL_SWITCH_MLD(port, ld)
 *
 * Usage (with libcxlmi inline macros):
 *   cxlmi_cmd_identify(comp->ep, CXLMI_NO_TUNNEL, &rsp);
 *   cxlmi_cmd_fmapi_get_ld_info(mld->base.ep, CXLMI_TUNNEL_SWITCH(port), &rsp);
 *   cxlmi_cmd_memdev_identify(ld->base.ep, CXLMI_TUNNEL_SWITCH_MLD(port, ld), &rsp);
 *
 * A path that is kept, as a route of a Multi-Headed device is, is a
 * struct fmd_path, made into a libcxlmi tunnel only to send.
 */

/* The number of hops of @path */
static inline int fmd_path_len(const struct fmd_path *path)
{
	int n = 0;

	while (n < CXLMI_TUNNEL_MAX_HOPS && path->hop[n].type)
		n++;
	return n;
}

/* Whether @a and @b are the same path */
static inline bool fmd_path_equal(const struct fmd_path *a,
				  const struct fmd_path *b)
{
	for (int i = 0; i < CXLMI_TUNNEL_MAX_HOPS; i++)
		if (a->hop[i].type != b->hop[i].type ||
		    a->hop[i].id != b->hop[i].id)
			return false;
	return true;
}

/*
 * Add a hop of @type to @id after the last hop of @path. Returns 0,
 * -E2BIG if the path has as many hops as a libcxlmi tunnel can have, or
 * -EINVAL if @type is no hop; the path is as it was on an error.
 */
int fmd_path_append(struct fmd_path *path, uint8_t type, uint16_t id);

/*
 * @path as text in @buf of @n bytes, its hops in order, e.g.
 * "PBR_PID 020h > PORT 3"; nothing for a path of no hops. A PID is in
 * hexadecimal, as the specification writes one. Returns what snprintf()
 * would: the length of the whole text, which is cut if @n is not more.
 */
int fmd_path_format(const struct fmd_path *path, char *buf, size_t n);

/* Whether @hop is a Fabric Crawl Out (5701h), not a Tunnel Management
 * Command (5300h) */
static inline bool fmd_hop_is_pbr(const struct fmd_hop *hop)
{
	return hop->type == CXLMI_TUNNEL_HOP_PBR_PORT ||
	       hop->type == CXLMI_TUNNEL_HOP_PBR_PID;
}

/* Whether a hop of @path is through a PBR fabric */
static inline bool fmd_path_has_pbr(const struct fmd_path *path)
{
	int len = fmd_path_len(path);

	for (int i = 0; i < len; i++)
		if (fmd_hop_is_pbr(&path->hop[i]))
			return true;
	return false;
}

/*
 * Whether a request sent along @path has no more layers of tunnelling
 * than its target processes: FMD_PBR_MAX_LAYERS if a hop is through a PBR
 * fabric, FMD_MHD_MAX_LAYERS if none is.
 */
static inline bool fmd_path_ok(const struct fmd_path *path)
{
	return fmd_path_len(path) <= (fmd_path_has_pbr(path) ?
				      FMD_PBR_MAX_LAYERS : FMD_MHD_MAX_LAYERS);
}

/*
 * How many bytes of the request payload of the command sent to the
 * endpoint the hops of @path take, before the payload of the command sent
 * along it: a tunnel header and a CCI message header a hop.
 */
static inline size_t fmd_path_overhead(const struct fmd_path *path)
{
	int len = fmd_path_len(path);
	size_t n = 0;

	for (int i = 0; i < len; i++)
		n += FMD_CCI_MSG_HDR + (fmd_hop_is_pbr(&path->hop[i]) ?
					FMD_CCI_CRAWL_OUT_HDR :
					FMD_CCI_TUNNEL_HDR);
	return n;
}

/*
 * The limit of a component reached along @path through one whose own is
 * @root_limit. What it accepts itself is not known without asking it, so
 * it is held to the minimum, and to what the path can carry.
 */
static inline uint16_t fmd_path_msg_limit(size_t root_limit,
					  const struct fmd_path *path)
{
	size_t overhead = fmd_path_overhead(path);
	size_t limit = root_limit > overhead ? root_limit - overhead : 0;

	return limit < FMD_CCI_MSG_MIN ? (uint16_t)limit : FMD_CCI_MSG_MIN;
}

_Static_assert(CXLMI_TUNNEL_MAX_HOPS == 8,
	       "fmd_path_tunnel() names every hop of a path");

/*
 * The libcxlmi tunnel along @path: CXLMI_NO_TUNNEL for a path of no hops,
 * else @buf, written with the tunnel. As with fmd_mld_ld_tunnel(), @buf
 * must outlive the returned pointer.
 */
static inline struct cxlmi_tunnel_info *
fmd_path_tunnel(const struct fmd_path *path, struct cxlmi_tunnel_info *buf)
{
	const struct fmd_hop *h = path->hop;

	if (!h[0].type)
		return CXLMI_NO_TUNNEL;
	DEFINE_CXLMI_TUNNEL(ti, { h[0].type, h[0].id }, { h[1].type, h[1].id },
			    { h[2].type, h[2].id }, { h[3].type, h[3].id },
			    { h[4].type, h[4].id }, { h[5].type, h[5].id },
			    { h[6].type, h[6].id }, { h[7].type, h[7].id });
	*buf = ti;
	return buf;
}

/*
 * The libcxlmi tunnel to the CCI of @sw, along its path: CXLMI_NO_TUNNEL
 * for a switch on an endpoint of its own, else @buf, as fmd_path_tunnel().
 */
static inline struct cxlmi_tunnel_info *
fmd_switch_tunnel(const struct fmd_switch *sw, struct cxlmi_tunnel_info *buf)
{
	return fmd_path_tunnel(&sw->path, buf);
}

/*
 * The path to the device on @port of a switch, in @path: the path to the
 * switch, then through the port, where the switch tunnels a command "to
 * the FM-owned LD of the MLD on the specified port" (Tunnel Management
 * Command, CXL r4.0 Section 7.6.7.3.1). Returns whether there is one: not
 * if it has more layers of tunnelling than a request may have
 * (fmd_path_ok()). Nothing is then sent to the device.
 */
static inline bool fmd_port_dev_path(const struct fmd_port *port,
				     struct fmd_path *path)
{
	const struct fmd_component *sw = port->base.parent;

	*path = FMD_PATH({ 0 });
	if (sw && sw->type == FMD_COMPONENT_SWITCH)
		*path = fmd_container_of(sw, const struct fmd_switch, base)->path;
	return !fmd_path_append(path, CXLMI_TUNNEL_HOP_PORT, port->port_number) &&
	       fmd_path_ok(path);
}

/*
 * The path to @mld's own CCI, in @path: no hops if it is attached
 * directly, fmd_port_dev_path() of the port it is on otherwise. It is
 * derived each time, so it follows the path of the switch. Returns
 * whether there is one, as fmd_port_dev_path().
 */
static inline bool fmd_mld_path(const struct fmd_mld *mld, struct fmd_path *path)
{
	const struct fmd_component *port = mld->base.parent;

	*path = FMD_PATH({ 0 });
	if (mld->switch_port < 0)
		return true;
	if (port && port->type == FMD_COMPONENT_PORT)
		return fmd_port_dev_path(fmd_container_of(port, const struct fmd_port,
							  base), path);
	/* not under a port yet: on a switch with an endpoint of its own */
	return !fmd_path_append(path, CXLMI_TUNNEL_HOP_PORT,
				(uint16_t)mld->switch_port);
}

/*
 * The libcxlmi tunnel to @mld's own CCI, along fmd_mld_path(), in *@ti:
 * CXLMI_NO_TUNNEL, or @buf, as fmd_path_tunnel() writes it. Returns
 * whether there is a path; *@ti is not to be used if not.
 */
static inline bool fmd_mld_tunnel(const struct fmd_mld *mld,
				  struct cxlmi_tunnel_info *buf,
				  struct cxlmi_tunnel_info **ti)
{
	struct fmd_path path;

	*ti = CXLMI_NO_TUNNEL;
	if (!fmd_mld_path(mld, &path))
		return false;
	*ti = fmd_path_tunnel(&path, buf);
	return true;
}

/*
 * The path to LD @ld_id of @mld, in @path: fmd_mld_path(), then to the LD,
 * one layer of tunnelling more. Returns whether there is one, as
 * fmd_port_dev_path(): an LD of an MLD on a switch that is reached through
 * a PBR fabric has none, being a third layer where "Components shall
 * terminate the processing of a request that includes more than two layers
 * of tunneling" (Fabric Crawl Out, Section 7.7.13.2).
 */
static inline bool fmd_mld_ld_path(const struct fmd_mld *mld, int ld_id,
				   struct fmd_path *path)
{
	return fmd_mld_path(mld, path) &&
	       !fmd_path_append(path, CXLMI_TUNNEL_HOP_LD, (uint16_t)ld_id) &&
	       fmd_path_ok(path);
}

/*
 * Whether commands can be sent to @ld: not to an LD of an MLD that has no
 * path (fmd_mld_ld_path()). Such an LD is known from what its MLD says of
 * it, Get LD Allocations (5401h) and the QoS commands, and no more.
 */
static inline bool fmd_ld_reachable(const struct fmd_ld *ld)
{
	const struct fmd_component *dev = ld->base.parent;
	struct fmd_path path;

	if (!dev || dev->type != FMD_COMPONENT_MLD)
		return true;
	return fmd_mld_ld_path(fmd_container_of(dev, const struct fmd_mld, base),
			       ld->ld_id, &path);
}

/*
 * The libcxlmi tunnel to LD @ld_id of @mld, along fmd_mld_ld_path(), in
 * *@ti: straight to the LD if the MLD is attached directly, through the
 * path to its switch and the switch port otherwise. Returns whether the
 * LD has a path. If not, nothing is to be sent: *@ti is then
 * CXLMI_NO_TUNNEL, which would send a command to the endpoint itself.
 *
 * The tunnel info is written to @buf, which the caller provides and which
 * must stay alive for as long as *@ti is used. Do not keep the pointer
 * that CXLMI_TUNNEL_MLD() and friends evaluate to instead: it points to a
 * compound literal that is gone at the end of the enclosing block.
 */
static inline bool fmd_mld_ld_tunnel(const struct fmd_mld *mld, int ld_id,
				     struct cxlmi_tunnel_info *buf,
				     struct cxlmi_tunnel_info **ti)
{
	struct fmd_path path;

	*ti = CXLMI_NO_TUNNEL;
	if (!fmd_mld_ld_path(mld, ld_id, &path))
		return false;
	*ti = fmd_path_tunnel(&path, buf);
	return true;
}


int fmd_discover(struct fmd_ctx *ctx);

/*
 * The bit of a supported_cmds mask (the commands a component's Command
 * Effects Log lists, FMD_CMD_* of mock.h) that stands for @opcode, or 0 if
 * cxl-fmd keeps none for it
 */
uint64_t fmd_cmd_bit(uint16_t opcode);

/*
 * Whether @opcode is one of the Memory Device commands that CXL r4.0 Table
 * 8-308 marks "O4" for MCTP: Set Partition Info, Set LSA, Clear Poison,
 * Scan Media, Sanitize, Secure Erase, Set Passphrase, Disable Passphrase,
 * Unlock, Freeze Security State, Passphrase Secure Erase, Security Send
 * and Set SLD QoS Control. Note 4: "Systems capable of management from
 * Mailbox registers and an MCTP-based CCI shall ensure that these commands
 * are not issued as MCTP messages while a device's mailboxes are
 * operational."
 */
bool fmd_mctp_restricted(uint16_t opcode);

/*
 * Whether cxl-fmd sends @opcode to memory device @dev (an SLD, an MLD for
 * one of its LDs, or a Multi-Headed device). Always for a command note 4
 * does not cover, and for any when the operator started cxl-fmd with
 * --allow-mctp-restricted. Otherwise only to an SLD attached directly
 * through the kernel's mailbox (fmd_endpoint_attach_ioctl()), which is
 * not MCTP: the FM cannot tell whether the device's mailboxes are
 * operational, and cxl-fmd takes every other route as MCTP (see the
 * definition).
 */
bool fmd_mctp_restricted_allowed(struct fmd_ctx *ctx,
				 const struct fmd_component *dev,
				 uint16_t opcode);

/*
 * Bring the topology up to date with what is there now: new endpoints, new
 * ports, devices that have appeared on ports, new VCSs. Adds and never
 * removes. Takes fabric_lock. Returns how many components were added.
 */
int fmd_rescan(struct fmd_ctx *ctx);

/*
 * Get Health Info (4200h) again of a memory device whose health discovery
 * read: an SLD on an endpoint of its own, each LD of an MLD, each pool LD
 * of a Multi-Headed device, or one LD. A read that fails leaves its
 * health_valid false, so that no Health is reported from what was read
 * before. Returns how many reads failed. fabric_lock held exclusively.
 */
int fmd_refresh_health(struct fmd_ctx *ctx, struct fmd_component *dev);

/*
 * Close @ep, which nothing in the topology is on, with what cxl-fmd keeps
 * of it: libcxlmi drops what is hung off an endpoint, and frees none of it.
 * Every endpoint cxl-fmd closes is closed so.
 */
void fmd_endpoint_close(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep);

/* What cxl-fmd keeps of every endpoint, freed: before cxlmi_free_ctx() */
void fmd_endpoints_free(struct fmd_ctx *ctx);

/*
 * Whether cxl-fmd may read and clear the event logs of a component reached
 * through @ep. "The Primary and Secondary Mailbox register's CCI instance
 * pairs shall share the context, but the MCTP CCI within a component shall
 * have a unique context" for events, "including reading contents, clearing
 * entries, and configuring interrupt settings" (CXL r4.0 Section 9.20.1).
 * The logs of an endpoint opened through the kernel's mailbox are the
 * host's: records cleared there would be taken from the kernel's driver.
 */
bool fmd_endpoint_owns_events(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep);

/*
 * Record @ep as opened through the kernel's mailbox, from /dev/cxl/@name,
 * a character device whose device is at @sysfs_dir in sysfs (NULL if not
 * found), and what it is, read from there (fmd_sysfs_identify()), with
 * what cxl-fmd keeps of @ep; one that is not discovered is said to be so.
 * Neither @name nor @sysfs_dir is kept. Returns 0, or -1 if out of memory,
 * with nothing recorded.
 */
int fmd_endpoint_attach_ioctl(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
			      const char *name, const char *sysfs_dir);

/*
 * What /dev/cxl/@name, whose device is at @sysfs_dir in sysfs (NULL if not
 * found), is, and for FMD_SYSFS_TYPE3, what Identify would say of it in
 * @id. Sends no command.
 */
enum fmd_sysfs_kind fmd_sysfs_identify(const char *name, const char *sysfs_dir,
				       struct cxlmi_cmd_identify_rsp *id);

/*
 * The sysfs directory of the character device @rdev under @root (NULL for
 * /sys): <root>/dev/char/MAJ:MIN resolved. Allocated; NULL if not found.
 */
char *fmd_sysfs_char_dir(const char *root, dev_t rdev);

/*
 * A number as sysfs prints it, in @s: decimal, or hexadecimal after 0x,
 * then a newline or nothing. Returns 0, or -1 if @s is not one.
 */
int fmd_sysfs_parse_u64(const char *s, uint64_t *v);

/* One switch: some of its ports, or all of it. fabric_lock held exclusively */
int fmd_switch_refresh_ports(struct fmd_ctx *ctx, struct fmd_switch *sw,
			     const uint8_t *port_ids, int nports);
int fmd_switch_rediscover(struct fmd_ctx *ctx, struct fmd_switch *sw);

/*
 * A device that a switch port no longer has (src/discovery.c). What became
 * of its Connections is what the vPPBs say once they are read again.
 * fabric_lock held exclusively.
 */
void fmd_switch_port_device_removed(struct fmd_ctx *ctx, struct fmd_switch *sw,
				    struct fmd_port *port, struct fmd_component *dev);

/*
 * The event logs of the switches (src/switch_events.c): read, acted on and
 * cleared. Takes fabric_lock.
 */
void fmd_switch_events_poll(struct fmd_ctx *ctx);

/*
 * The logs of the components on endpoint @ep alone, which sent an MCTP
 * Event Notification: a switch, or a memory device on an endpoint of its
 * own. NULL is every component, as fmd_switch_events_poll() and
 * fmd_dcd_poll_events() read. Return how many components were read, or -1.
 */
int fmd_switch_events_poll_ep(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep);
int fmd_dcd_poll_events_ep(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep);

/*
 * An Event Notification that came on @ep, saying logs @events have
 * records (src/events.c). NULL is from no endpoint: every log is read.
 */
void fmd_events_route(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
		      uint16_t events);

/*
 * The handler libcxlmi calls with each notification of an endpoint
 * fmd_event_interrupts_enable() enabled; @userdata is the fmd_ctx
 */
void fmd_on_notification(struct cxlmi_endpoint *ep,
			 const struct cxlmi_notification *n, void *userdata);

/* Whether @comp is the component on @ep that sends its notifications */
bool fmd_component_on_ep(struct fmd_component *comp, struct cxlmi_endpoint *ep);

/*
 * Event records kept for Redfish (src/event_log.c). All of it runs with
 * fabric_lock held: exclusively to change, shared to read.
 */
struct fmd_log_entry {
	int id;                              /* LogEntry Id: increasing */
	int log;                             /* 0 Informational to 3 Fatal,
						FMD_LOG_DYNAMIC_CAPACITY */
	time_t created;                      /* when it was read */
	struct cxlmi_event_record record;    /* as Get Event Records gave it */
	bool overflow;                       /* the log overflowed after it */
	uint16_t overflow_count;
	uint64_t first_overflow_ns;
	uint64_t last_overflow_ns;
};

struct fmd_log {
	struct fmd_log_entry *entries;       /* a ring of allocated entries */
	int allocated;                       /* grows up to capacity */
	int capacity;                        /* MaxNumberOfRecords */
	int first;
	int count;
	int last_id;
	bool overflow;                       /* a log reported Overflow */
};

struct fmd_overflow {
	bool set;
	int log;
	uint16_t count;
	uint64_t first_ns;
	uint64_t last_ns;
	/*
	 * The last record of the first page that said Overflow, or the last
	 * of it that was kept if the drain ended on that page: one stored
	 * before it, which carries it (fmd_log_overflowed()). Valid if
	 * @marked.
	 */
	bool marked;
	struct cxlmi_event_record before;
};

/*
 * What a drain does with each record it reads: 0 once the record is kept or
 * acted on and may be cleared, less than 0 if it could not be kept and must
 * stay in the device (fmd_event_log_drain()).
 */
typedef int (*fmd_event_record_fn)(struct fmd_ctx *ctx, struct fmd_component *comp,
				   int log, const struct cxlmi_event_record *rec,
				   void *arg);

int fmd_event_log_drain(struct fmd_ctx *ctx, struct fmd_component *comp,
			struct cxlmi_tunnel_info *ti, int which,
			fmd_event_record_fn act, void *arg,
			struct fmd_overflow *overflow);
int fmd_log_add(struct fmd_component *comp, int which,
		const struct cxlmi_event_record *rec);
void fmd_log_overflowed(struct fmd_component *comp, int which, uint16_t count,
			uint64_t first_ns, uint64_t last_ns,
			const struct cxlmi_event_record *before);
void fmd_log_clear(struct fmd_component *comp);
void fmd_log_free(struct fmd_component *comp);
bool fmd_device_logs_read(struct fmd_ctx *ctx, struct fmd_component *dev);
int fmd_device_record_keep(struct fmd_ctx *ctx, struct fmd_component *dev,
			   int which, const struct cxlmi_event_record *rec);
void fmd_device_events_enable(struct fmd_ctx *ctx, struct fmd_component *dev);

/*
 * Set the MCTP Event Interrupt Policy (0105h) of @ep to its bits and @want,
 * with libcxlmi listening for the notifications (cxlmi_notify_enable()), or
 * on Linux before 6.17 cxl-fmd's wildcard listeners (fmd_events_listen()):
 * 0, or the return code of the Get or Set that failed, or a negative errno.
 * *@unheard (if not NULL) says whether it failed because a wildcard
 * listener could not be opened, for a reason that may pass.
 */
int fmd_event_interrupts_enable(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
				uint16_t want, bool *unheard);

/*
 * Linux before 6.17: ask again the components not asked for want of a
 * wildcard listener that may open now (notify_unheard); for the re-scan
 */
void fmd_events_reask(struct fmd_ctx *ctx);

/* The log of a kept record that came from the Dynamic Capacity Event Log */
#define FMD_LOG_DYNAMIC_CAPACITY	4
/* Flags of Get Event Records, Table 8-232: Bit[0] Overflow */
/*
 * The room given to one Get Event Records (0100h), and so the most
 * handles of one Clear Event Records (0101h): cxl-fmd's choice
 */
#define FMD_EVENT_RECORDS_MAX		20

/*
 * The Event Interrupt Settings bits CXL r4.0 Table 8-236 defines;
 * Bits[14:5] are Reserved, and are not sent
 */
#define FMD_EVENT_NOTIFY_BITS						\
	(CXLMI_EVENT_NOTIFY_INFO | CXLMI_EVENT_NOTIFY_WARN |		\
	 CXLMI_EVENT_NOTIFY_FAIL | CXLMI_EVENT_NOTIFY_FATAL |		\
	 CXLMI_EVENT_NOTIFY_DCD | CXLMI_EVENT_NOTIFY_BG_OP)

#define FMD_EVENT_FLAG_OVERFLOW		(1 << 0)
/* The Host ID of a Dynamic Capacity Event Record, Bytes 32h-33h (Table 8-229) */
static inline int fmd_dc_event_host_id(const struct cxlmi_event_record *rec)
{
	return rec->data[2] | (rec->data[3] << 8);
}
/* Dynamic Capacity Event Types of the FM (Table 8-229) */
#define FMD_DC_EVENT_ADD_RESPONSE	0x04	/* Add Capacity Response */
#define FMD_DC_EVENT_RELEASED		0x05	/* Capacity Released */
/*
 * Whether a Dynamic Capacity Event Type is one of the FM's: Add Capacity
 * Response (04h) or Capacity Released (05h)
 */
static inline bool fmd_dc_event_is_fm(uint8_t type)
{
	return type == FMD_DC_EVENT_ADD_RESPONSE ||
	       type == FMD_DC_EVENT_RELEASED;
}
int fmd_dc_record_keep(struct fmd_component *dev,
		       const struct cxlmi_event_record *rec);
void fmd_dc_log_overflowed(struct fmd_component *dev, uint16_t count,
			   uint64_t first_ns, uint64_t last_ns);
int fmd_device_logs_poll(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep);
int fmd_event_record_kind_from_name(const char *name, uint8_t uuid[16]);

/*
 * Mock: keep a Virtual CXL Switch Event Record (Table 7-80), Binding
 * Change, of vPPB @vppb of VCS @vcs_id in log @which of a mock switch, as
 * its state now is.
 */
void fmd_mock_binding_record(struct fmd_switch *sw, int which, uint8_t vcs_id,
			     const struct fmd_vppb *vppb);

json_t *fmd_redfish_ld_log(struct fmd_ctx *ctx, const char *chassis_id,
			   const char *pcie_id, const char *ld_id,
			   const char *what, int id);
int fmd_redfish_ld_log_clear(struct fmd_ctx *ctx, const char *chassis_id,
			     const char *pcie_id, const char *ld_id);
json_t *fmd_redfish_switch_log(struct fmd_ctx *ctx, const char *chassis_id,
			       const char *log_id, const char *what, int id);
int fmd_redfish_switch_log_clear(struct fmd_ctx *ctx, const char *chassis_id,
				 const char *log_id);

/* Ask a switch to say when its logs have new records. fabric_lock held */
void fmd_switch_events_enable(struct fmd_ctx *ctx, struct fmd_switch *sw);

/*
 * A Binding Change of a vPPB, from a Virtual CXL Switch Event Record, with
 * its vPPB Binding Status, Port ID and LD ID (33h-35h, Table 7-80): the
 * end of the bind or unbind a task is following, if those fit it. Returns
 * false if no task is following that vPPB, the record does not fit the one
 * that is, or it is a successful one that shows what the vPPB read before
 * the command (or was not read then): it can be of an earlier one.
 * fabric_lock held.
 */
bool fmd_task_binding_changed(struct fmd_ctx *ctx, struct fmd_switch *sw,
			      uint8_t vcs_id, uint8_t vppb_id, bool failed,
			      uint8_t status, uint8_t port_id, uint8_t ld_id);

/*
 * VCS Bind/Unbind Operations (CXL r4.0 Section 7.6.7.2)
 *
 * These functions implement the FM-API Bind vPPB (5201h) and Unbind vPPB (5202h)
 * commands for dynamically managing port/LD to vPPB bindings.
 */

/*
 * The errno fmd_vppb_bind() and fmd_vppb_unbind() return for the switch's
 * return code @rc, not Success or Background Command Started: -EAGAIN for
 * Retry Required and Busy, -EOPNOTSUPP for Unsupported, -EPROTO for
 * Invalid Input, else -EIO
 */
int fmd_vppb_errno(uint16_t rc);

/**
 * fmd_vppb_bind - Bind a physical port (or MLD LD) to a vPPB
 * @ctx: FMD context
 * @sw: Target switch
 * @vcs_id: VCS identifier (0-based)
 * @vppb_id: vPPB identifier within the VCS
 * @port_id: Physical port number to bind
 * @ld_id: LD ID for MLD binding (use 0xFFFF for SLD/physical port binding)
 *
 * For SLD binding: port_id identifies the port, ld_id should be 0xFFFF
 * For MLD binding: port_id identifies the MLD port, ld_id identifies the LD
 *
 * The switch may initiate Managed Hot-Add if the host has already booted.
 * Upon completion, the switch generates a Virtual CXL Switch Event Record.
 * The VCSs are read first, and nothing is sent unless VCS @vcs_id was read
 * whole.
 *
 * Return: 0 once bound and read back, FMD_OP_STARTED, FMD_OP_UNCONFIRMED,
 * -ESTALE if the VCS could not be read, -E2BIG if it was not read whole,
 * -EREMOTEIO if no response could be read (whether the switch bound is not
 * known), another negative errno on failure (see src/discovery.c)
 */
int fmd_vppb_bind(struct fmd_ctx *ctx, struct fmd_switch *sw,
		  uint8_t vcs_id, uint8_t vppb_id,
		  uint8_t port_id, uint16_t ld_id);

/**
 * fmd_vppb_unbind - Unbind a vPPB from its physical port/LD
 * @ctx: FMD context
 * @sw: Target switch
 * @vcs_id: VCS identifier (0-based)
 * @vppb_id: vPPB identifier within the VCS
 * @port_id: the port the vPPB is to be found bound to
 * @ld_id: the LD-ID of that port it is to be found bound to, FMD_LD_NONE
 *	for the whole port
 * @option: Unbind option (Managed Hot-Remove, Surprise Hot-Remove, etc.)
 *
 * The switch initiates Hot-Remove based on the option specified.
 * Upon completion, the switch generates a Virtual CXL Switch Event Record.
 * The VCSs are read first, and nothing is sent unless the vPPB holds port
 * @port_id, LD @ld_id.
 *
 * Return: 0 on success, FMD_OP_STARTED, FMD_OP_UNCONFIRMED, -ESTALE if the
 * VCS could not be read, -ENOENT if the vPPB holds anything else,
 * -EREMOTEIO if no response could be read (whether the switch unbound is
 * not known), another negative errno on failure
 */
int fmd_vppb_unbind(struct fmd_ctx *ctx, struct fmd_switch *sw,
		    uint8_t vcs_id, uint8_t vppb_id, uint8_t port_id,
		    uint16_t ld_id, enum fmd_unbind_option option);

/**
 * fmd_vcs_refresh - Refresh VCS configuration from switch
 * @ctx: FMD context
 * @sw: Target switch
 *
 * Re-queries the switch for current VCS/vPPB state. Useful after bind/unbind
 * operations to update the local view of the switch configuration. A VCS
 * that could not be read keeps what was known of it, with stale set, and
 * one never read before is left out. At most FMD_MAX_VCS VCSs, and
 * FMD_MAX_VPPB vPPBs of each, are kept: a VCS with more vPPBs is kept with
 * the first FMD_MAX_VPPB and truncated set, and an active VCS past
 * FMD_MAX_VCS is left out and sets sw->vcs_incomplete.
 *
 * Return: 0 when every active VCS was read whole, -EIO when one or more
 * could not be read, else -E2BIG when one was truncated or left out,
 * another negative errno on failure. When the read could not be made at
 * all (-ENOMEM, or -EIO of a switch whose Identify Switch Device has never
 * answered), every VCS kept has stale set and sw->vcs_unread is set, as
 * for VCSs that could not be read.
 */
int fmd_vcs_refresh(struct fmd_ctx *ctx, struct fmd_switch *sw);

/*
 * What the last fmd_vcs_refresh() of @sw knows of VCS @vcs_id.
 *  FMD_VCS_FRESH: read whole.
 *  FMD_VCS_UNREAD: it could not be read; what is kept of it, if anything,
 *	is from before (a retry may read it).
 *  FMD_VCS_TRUNCATED: it has more vPPBs than are kept, or more VCSs are
 *	active than are kept and it is not among them (a retry reads the same).
 *  FMD_VCS_GONE: every active VCS was read, and it is not one.
 */
enum fmd_vcs_view {
	FMD_VCS_FRESH,
	FMD_VCS_UNREAD,
	FMD_VCS_TRUNCATED,
	FMD_VCS_GONE,
};
enum fmd_vcs_view fmd_vcs_check(const struct fmd_switch *sw, uint8_t vcs_id);
/* VCS @vcs_id was read whole by the last fmd_vcs_refresh() of @sw */
bool fmd_vcs_fresh(const struct fmd_switch *sw, uint8_t vcs_id);
/* every active VCS of @sw, and every vPPB of each, was read by the last one */
bool fmd_switch_complete(const struct fmd_switch *sw);

/*
 * Get device timestamp via CCI Get Timestamp (0300h)
 * For mock mode, returns current system time.
 * Returns nanoseconds since Unix epoch, or 0 on error and for an SLD on a
 * switch port, which cannot be asked.
 */
uint64_t fmd_get_device_timestamp(struct fmd_component *comp);

/*
 * Set device timestamp via CCI Set Timestamp (0301h)
 * For mock mode, accepts silently (no persistence).
 * Returns 0 on success, -EOPNOTSUPP for an SLD on a switch port, which
 * cannot be reached, -EIO when the command was not answered, or the
 * device's return code.
 */
int fmd_set_device_timestamp(struct fmd_component *comp, uint64_t timestamp_ns);

/*
 * Get security state via CCI Get Security State (4500h)
 * For mock mode, returns 0 (security disabled).
 * ld_id is used for MLD tunneling (ignored for SLD).
 */
uint32_t fmd_get_security_state(struct fmd_component *comp, int ld_id);

/*
 * Set LD allocation for an MLD via CCI Set LD Allocations (5402h)
 * For mock mode, updates local state only. Range 2 of the LD is kept as
 * the device reports it, and Range 1 takes the rest.
 * Returns 0 on success, -EINVAL if @size_bytes is not a multiple of the
 * Memory Granularity or is less than Range 2, other negative values on
 * error.
 */
int fmd_mld_set_ld_allocation(struct fmd_ctx *ctx, struct fmd_mld *mld,
			      uint8_t ld_id, uint64_t size_bytes);

/*
 * Allocations of the LDs of an MLD or Multi-Headed device @dev made or
 * changed by others than cxl-fmd: the specification has no notification
 * of them, so they are read again. On hardware (in a mock each does
 * nothing and returns 0):
 *
 * fmd_ld_alloc_refresh() sends Get LD Info (5400h) for the Memory Size,
 * kept if it does not answer, and Get LD Allocations (5401h) for every LD,
 * then fmd_ld_domain_sync(). From fmd_rescan().
 *
 * fmd_ld_alloc_refresh_ld() sends Get LD Allocations for @ld alone, then
 * fmd_ld_domain_sync(): before a chunk of @ld is made or deleted.
 *
 * Each returns 0, -EOPNOTSUPP if no LD Pool CCI of a Multi-Headed device
 * is known (nothing sent), or -EIO if the allocations could not be read,
 * in which case nothing is changed. fmd_ld_alloc_refresh() returns -EAGAIN
 * when a page after the first could not be read: the LDs read take what
 * the device says, and those not read are made alloc_unknown.
 */
int fmd_ld_alloc_refresh(struct fmd_ctx *ctx, struct fmd_component *dev);

/*
 * The QoS of @mld that discovery could not read for the moment (Get QoS
 * Control, Get QoS Allocated BW, Get QoS BW Limit: qos_control_unread of
 * struct fmd_mld, qos_allocated_bw_unread and qos_limit_bw_unread of its
 * LDs), read again; nothing is sent for what was read. From fmd_rescan().
 * fabric_lock held exclusively.
 */
void fmd_mld_qos_refresh(struct fmd_ctx *ctx, struct fmd_mld *mld);
int fmd_ld_alloc_refresh_ld(struct fmd_ctx *ctx, struct fmd_component *dev,
			    struct fmd_ld *ld);

/*
 * Set LD Allocations (5402h) for @ld of @dev to have @size_bytes, of the
 * Memory Granularity and Range 2 fmd_ld_alloc_refresh_ld() last read:
 * Range 2 is kept and Range 1 takes the rest. @ld is sized from the
 * response, which "reflect[s] the state of the LD allocations after the
 * command is processed" (CXL r4.0 Section 7.6.7.4.3), whatever it says:
 * the caller compares. The chunks are not changed. In a mock, @ld is given
 * @size_bytes and nothing is sent.
 *
 * A return code that says nothing was done (Invalid Input, Unsupported,
 * Retry Required, Invalid Payload Length, Unsupported Mailbox or CCI) is
 * -EIO, @ld unchanged. Any other outcome (another error, a response that
 * cannot be read or is for another LD) is read back with Get LD
 * Allocations: 0 if that answers, @ld sized from it; if it does not, @ld
 * is marked alloc_unknown, as fmd_ld_alloc_refresh_ld() reads it again
 * before anything else of @dev is changed, and -EREMOTEIO returned.
 *
 * Returns 0, -EINVAL if @size_bytes is not a whole number of granules or
 * is less than Range 2 (nothing sent), -EOPNOTSUPP if no LD Pool CCI is
 * known, -EIO, or -EREMOTEIO.
 */
int fmd_ld_alloc_set(struct fmd_ctx *ctx, struct fmd_component *dev,
		     struct fmd_ld *ld, uint64_t size_bytes);

/*
 * The route to the LD Pool CCI of @mhd, from its routes: *@ep, through *@ti
 * (@buf, written with the tunnel, or CXLMI_NO_TUNNEL). Returns 0, or
 * -EOPNOTSUPP if cxl-fmd knows of no route of @mhd to its LD Pool CCI.
 */
int fmd_mhd_pool_route(struct fmd_mhd *mhd, struct cxlmi_endpoint **ep,
		       struct cxlmi_tunnel_info **ti,
		       struct cxlmi_tunnel_info *buf);

/*
 * The Message Payload limit of the route fmd_mhd_pool_route() takes to the
 * LD Pool CCI of @mhd (fmd_route.msg_limit), or 0 if it is not known or
 * there is no such route.
 */
uint16_t fmd_mhd_pool_route_msg_limit(const struct fmd_mhd *mhd);

/*
 * Record a route to @mhd (struct fmd_route), along @path (NULL for none);
 * one known already is not
 */
void fmd_mhd_add_route(struct fmd_mhd *mhd, struct cxlmi_endpoint *ep,
		       const struct fmd_path *path, enum fmd_cci_role role,
		       int head, uint16_t msg_limit);

/*
 * Set LD allocation for an MHD via LD Pool CCI Set LD Allocations (5402h)
 * Uses pool LD index (not head-local LD-ID), on fmd_mhd_pool_route().
 * For mock mode, updates local state only. As fmd_mld_set_ld_allocation(),
 * and -EOPNOTSUPP, with nothing sent, if the route is not known.
 */
int fmd_mhd_set_ld_allocation(struct fmd_ctx *ctx, struct fmd_mhd *mhd,
			      uint8_t pool_ld_id, uint64_t size_bytes);

/*
 * What Set Partition Info is sent for a total volatile capacity of
 * @next_volatile, in *@volatile_capacity: 0, -EOPNOTSUPP if the device has
 * no Partition Alignment, or -EINVAL if it cannot be partitioned so. See
 * src/discovery.c.
 */
int fmd_partition_volatile(const struct cxlmi_cmd_memdev_identify_rsp *id,
			   uint64_t next_volatile, uint64_t *volatile_capacity);

/*
 * Set Partition Info (4101h). Capacities are in units of 256 MB, and
 * @next_volatile is the total volatile capacity wanted, Volatile Only
 * capacity included. @dev is the device, or the MLD of the LD, and @name
 * what the log calls it. See src/discovery.c.
 */
int fmd_memdev_set_partition(struct fmd_ctx *ctx, struct fmd_component *dev,
			     const char *name,
			     struct cxlmi_endpoint *ep,
			     struct cxlmi_tunnel_info *ti,
			     const struct cxlmi_cmd_memdev_identify_rsp *id,
			     struct cxlmi_cmd_memdev_get_partition_info_rsp *part,
			     uint64_t next_volatile, bool immediate);
uint64_t fmd_partition_next_volatile(const struct cxlmi_cmd_memdev_get_partition_info_rsp *part);

/*
 * Set the volatile/persistent partition of an SLD via Set Partition Info
 * (4101h). @volatile_bytes is the total volatile capacity wanted, Volatile
 * Only capacity included, a multiple of 256 MB.
 * For mock mode, updates local state only.
 * If immediate is true, change takes effect immediately; else at next reset.
 * Returns 0, -EINVAL if the device cannot be given that, -EOPNOTSUPP if it
 * cannot be partitioned or reached, -EREMOTEIO if the outcome is not known
 * (fmd_memdev_set_partition()), when @sld is made partition_unknown, other
 * negative values on error.
 */
int fmd_sld_set_partition(struct fmd_ctx *ctx, struct fmd_sld *sld,
			  uint64_t volatile_bytes, bool immediate);

/*
 * Read Get Partition Info (4100h) of @sld again if it has a staged chunk
 * (struct fmd_mem_chunk), if the partition last read or set has a change
 * pending (a Next Volatile or Next Persistent Capacity that is not 0), or
 * if it is partition_unknown; nothing is sent otherwise. With no change
 * pending, a staged chunk the Active Volatile Capacity has reached
 * becomes an ordinary one, and one it has not is removed. A change still
 * pending, or a read that fails, leaves them as they are. Called by
 * fmd_rescan(), and when the SLD's event logs have a record or overflowed
 * (a reset may have come). Returns 0, or -EIO if 4100h was not answered.
 */
int fmd_sld_partition_refresh(struct fmd_ctx *ctx, struct fmd_sld *sld);

/*
 * The DELETE of @chunk of @sld had Set Partition Info (4101h) leave
 * @next_vmem (units of 256 MB) staged. Each staged chunk waits for a Next
 * Volatile Capacity that included @chunk's: a staged chunk staged after
 * a staged @chunk, or any staged chunk if @chunk was active, has it
 * lowered by @chunk's size. Returns true if @chunk was active and is now
 * removing (struct fmd_mem_chunk), to be kept until the reset; false if
 * it was staged, and goes now. Caller holds fabric_lock.
 */
bool fmd_sld_chunk_deleted(struct fmd_ctx *ctx, struct fmd_sld *sld,
			   struct fmd_mem_chunk *chunk, uint64_t next_vmem);



/*
 * Dynamic Capacity Device (DCD) management (CXL r4.0 Section 7.6.7.6)
 *
 * See docs/DCD-FM-API.md for the FM-API to Redfish mapping. All functions
 * work on the Type 3 device component (SLD, MLD or MHD). For mock mode they
 * update local state only; for hardware they issue the FM-API command and
 * refresh the affected host's regions and extents from the device.
 */

/* Device-level accessor: NULL when the device is not a DCD */
struct fmd_dcd_info *fmd_memdev_dcd(struct fmd_component *dev);

/*
 * Resolve the FM-API Host ID for a CXLLogicalDevice index:
 *   SLD: 0, MLD: LD-ID, MHD: pool LD index (docs/DCD-FM-API.md,
 *   "Host ID Resolution").
 * Returns the host id, or -1 if the LD does not exist.
 */
int fmd_dc_host_id(struct fmd_component *dev, int ld_idx);

/*
 * Bytes of dynamic capacity the host of LD @ld_idx holds: the sum of its
 * extents. 0 for a device that is not a DCD; UINT64_MAX if it overflows.
 * Takes ctx->dcd_lock and the topology read lock.
 */
uint64_t fmd_dc_host_bytes(struct fmd_ctx *ctx, struct fmd_component *dev, int ld_idx);

/* floor(log2(v)); 0 for v <= 1 */
static inline int fmd_ilog2_u64(uint64_t v)
{
	int n = 0;

	while (v > 1) {
		v >>= 1;
		n++;
	}
	return n;
}

/*
 * Policy tables (CXL r4.0 Tables 7-72 and 7-73) keyed by the FMD_DC_POLICY_* /
 * FMD_DC_REL_POLICY_* wire values; names come from the generated
 * PCIeDevice.CXLDynamicCapacityPolicies enum.
 */
const char *fmd_dc_policy_name(bool release, int value);	/* NULL past the end */
uint16_t fmd_dc_policy_cap_bit(bool release, int value);	/* 5600h bit, 0 if invalid */
int fmd_dc_policy_from_str(bool release, const char *name);	/* -1 if unknown */

/* Free a device's fmd_dcd_info and what hangs off it */
void fmd_dcd_info_free(struct fmd_dcd_info *dcd);

/* Create and attach a host's view of a region / one host's extent */
struct fmd_dc_region *fmd_dc_region_add(struct fmd_ctx *ctx, struct fmd_component *owner,
					uint8_t region_id, uint16_t host_id);
struct fmd_dc_extent *fmd_dc_extent_add(struct fmd_ctx *ctx, struct fmd_component *dev,
					int host_id, uint64_t dpa, uint64_t len,
					const uint8_t tag[FMD_DC_TAG_LEN],
					uint16_t shared_seq, uint8_t region_id);

/*
 * A mock device's state changed: recount the available extents and tags of
 * every host (SLD keeps them on dcd, MLD/MHD on the LD) from its extents,
 * Section 9.13.3.3, and build its 5608h tag list from its extents and FM
 * references
 */
void fmd_dc_mock_changed(struct fmd_component *dev);

/* The 5608h entry of a tag, NULL when the list has none or is not known */
const struct fmd_dc_tag *fmd_dc_tag_find(struct fmd_component *dev,
					 const uint8_t tag[FMD_DC_TAG_LEN]);

/* Mock only: hold, or drop, an FM reference on a tag */
void fmd_dc_mock_ref_set(struct fmd_dcd_info *dcd, const uint8_t tag[FMD_DC_TAG_LEN],
			 bool on);

/* Whether a host's extents are those of its last 5603h (enum fmd_dc_sync) */
enum fmd_dc_sync fmd_dc_host_sync(struct fmd_component *dev, int host_id);

/*
 * When the last read of a host's region table (5601h) and of its extent
 * list (5603h) completed, 0 for never: the time of the service, when the
 * last page was answered (cxl-fmd's; see fmd_dc_host_read_times() in
 * src/dcd.c). The mock's are when it last set them.
 */
void fmd_dc_host_read_times(struct fmd_component *dev, int host_id,
			    time_t *regions, time_t *extents);

/* Component (SLD or LD) that owns the DC regions of a host */
struct fmd_component *fmd_dc_host_component(struct fmd_component *dev, int host_id);

/* Find a host's region by region number */
struct fmd_dc_region *fmd_dc_find_region(struct fmd_component *dev, int host_id,
					 uint8_t region_id);

/* Find the extent of a host that starts at a DPA of that host */
struct fmd_dc_extent *fmd_dc_find_extent(struct fmd_component *dev, int host_id,
					 uint64_t dpa);

/*
 * Hardware discovery: 5600h, then 5601h/5603h per host and 5608h. A 5600h
 * answered Unsupported (or Unsupported Mailbox or CCI) says the device is
 * no DCD; one that fails otherwise (enum fmd_probe) leaves it dcd_pending,
 * and returns -EAGAIN.
 */
int fmd_dcd_discover(struct fmd_ctx *ctx, struct fmd_component *dev);

/*
 * Get DCD Info again of the memory devices whose last one failed for the
 * moment (dcd_pending), each when its backoff says (struct fmd_retry);
 * one found to be a DCD has its DC event notification asked for. Called
 * by fmd_rescan(), fabric_lock held exclusively.
 */
void fmd_dcd_retry_pending(struct fmd_ctx *ctx);

/*
 * Dynamic Capacity tasks (src/dcd.c). A DynamicCapacityAdd,
 * DynamicCapacityRelease or MemoryExtent DELETE the device accepted is
 * followed by a task until what the host does is seen in its 5603h and
 * the tag list (5608h). Called with fabric_lock held exclusively and
 * ctx->dcd_lock, but fmd_dc_tasks_poll(), which takes dcd_lock.
 *
 * fmd_dc_task_prepare(): before the command of @task (its request filled
 * in), which is to @dev: 0, or -EALREADY when another task is following
 * that host and tag (or the host has an add of the tag it has not answered),
 * or -EAGAIN when the host could not be read for the baseline; then
 * nothing is to be sent. @msg says why.
 */
int fmd_dc_task_prepare(struct fmd_ctx *ctx, struct fmd_component *dev,
			struct fmd_task *task, const char **msg);
/*
 * The device accepted the command of @task, or (task->dc->unknown_send) no
 * response to it could be read; @stale: the read after it failed
 */
void fmd_dc_task_start(struct fmd_ctx *ctx, struct fmd_component *dev,
		       struct fmd_task *task, bool stale);
/*
 * The DC task @task was made again from the journal, and @dev is its
 * device as discovery read it: an add's baseline is brought in line with
 * that read, as a read with the task listed would have (dc_base_trim(),
 * dc_base_ref_seen()), and an add whose host is pending in that read is
 * marked as seen pending, in the journal too. The mark of a record is
 * dropped for a mock device, which is loaded again with no add offered.
 */
void fmd_dc_task_recovered(struct fmd_ctx *ctx, struct fmd_component *dev,
			   struct fmd_task *task);
/*
 * The add @task is ending, or is deleted while Running. If no answer of
 * its host was seen (no record that was or could only be its own, its
 * host not in the tag's Reference Bitmap; an add that ends on capacity
 * does not come here), its device, if it had
 * the add, may log an Add Capacity Response for it later: it is kept as
 * owed one. One held on the tag's Reference Bitmap (dc->ref_held), with no
 * record with capacity of its host and Tag read while it ran, is kept as
 * due that record (dc_cap_due) instead. ctx->dcd_lock held.
 */
void fmd_dc_add_unanswered(struct fmd_ctx *ctx, const struct fmd_task *task);
/* the records of @task's pre_handles, as they are now, in its journal record */
void fmd_journal_dc_pre_handles(struct fmd_ctx *ctx, const struct fmd_task *task);
/* from fmd_tasks_poll(): DC tasks whose device is gone, and the mock's hosts */
void fmd_dc_tasks_poll(struct fmd_ctx *ctx);
/* Mock: one turn of the event loop for the hosts of @dev (dcd_lock held) */
void fmd_dc_mock_tick(struct fmd_ctx *ctx, struct fmd_component *dev);

/*
 * Drain the Dynamic Capacity Event Log of every DCD and refresh the hosts
 * named in Add Capacity Response / Capacity Released records.
 */
int fmd_dcd_poll_events(struct fmd_ctx *ctx);

/*
 * Read again every host of every DCD whose state is STALE or DIRTY, or that
 * a Dynamic Capacity task follows, and a tag list that could not be read,
 * whoever owns the device's event log.
 * Return how many devices were read, or -1 if a read failed.
 */
int fmd_dcd_retry_stale(struct fmd_ctx *ctx);

/*
 * The timers of the event logs and of the re-scan, and the Event
 * Notifications of the endpoints libcxlmi listens to (src/events.c)
 */
int fmd_events_poll(struct fmd_ctx *ctx, int timeout_ms);
void fmd_events_free(struct fmd_ctx *ctx);

/*
 * Linux before 6.17: open cxl-fmd's wildcard listeners of MCTP types 08h
 * and 07h on every network: 0 if 08h is open, and 07h too with @fmapi
 * (the types an endpoint with FM-API may send notifications on), else -1
 * with the errno of a bind of those that failed
 */
int fmd_events_listen(struct fmd_ctx *ctx, bool fmapi);

/*
 * The AF_MCTP calls of the wildcard listeners of Linux before 6.17
 * (src/events.c), which tests replace: open a socket bound to MCTP message
 * type @type on every network and address, receive a message and its
 * sender, send a message to an address. Each fails with -1 and errno.
 */
struct sockaddr_mctp;
extern int (*fmd_mctp_listen)(uint8_t type);
extern ssize_t (*fmd_mctp_recv)(int sd, void *buf, size_t len,
				struct sockaddr_mctp *from);
extern ssize_t (*fmd_mctp_send)(int sd, const void *buf, size_t len,
				const struct sockaddr_mctp *to);

/* Refresh one host's regions and extents, and the tag list (hardware only) */
int fmd_dcd_refresh(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id);

/*
 * The four operations below are called with ctx->dcd_lock held. The regions
 * and extents they are given, and those the caller looked at to decide on
 * the call, are freed and rebuilt under that lock whenever a device is
 * refreshed, which the event thread does on its own: look them up, use them
 * and call in a single hold of the lock.
 */

/*
 * The four return, when the device refused the command: -EINVAL for
 * Invalid Input, Invalid Extent List or Invalid Physical Address, -ENOSPC
 * for Resources Exhausted, -EAGAIN for Retry Required or Busy; -EIO for
 * any other return code. -EREMOTEIO when the outcome is not known: no
 * response, or one libcxlmi could not read, which cannot be told from a
 * request that was not sent; the host (every host for 5602h, the tag list
 * for 5606h and 5607h) is then marked to be read again.
 *
 * FMD_DC_ACCEPTED_STALE (positive) when the device answered Success and
 * the read after it failed: the command was carried out (5604h "shall
 * complete when the device initiates the Add Capacity procedure", Section
 * 7.6.7.6.5; 5605h likewise, Section 7.6.7.6.6), and what cxl-fmd shows
 * is stale until fmd_dcd_retry_stale() reads it. It is not a failure, and
 * the command is not to be sent again.
 */
#define FMD_DC_ACCEPTED_STALE 1

/*
 * Set DC Region Configuration (5602h)
 * Returns 0, -EINVAL (unsupported value), -EBUSY (extents allocated, or the
 * device answered Unsupported), -EAGAIN, -EIO.
 */
int fmd_dc_set_region_config(struct fmd_ctx *ctx, struct fmd_component *dev,
			     struct fmd_dc_region *region, uint64_t block_size,
			     bool sanitize_on_release);

/*
 * Initiate Dynamic Capacity Add (5604h)
 * @policy: FMD_DC_POLICY_*; @extents/@ext_count used for Prescriptive.
 * Returns 0, -EINVAL, -ENOSPC (no room), -ENOENT (region/extent missing),
 * -EEXIST, -EBUSY, -EAGAIN, -EIO; -E2BIG, and nothing sent, for a
 * Prescriptive Extent List that does not fit in one request
 * (fmd_dc_extents_fit()).
 */
int fmd_dc_add(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id,
	       uint8_t policy, uint8_t region_id, uint64_t length,
	       const uint8_t tag[FMD_DC_TAG_LEN],
	       struct fmd_dc_extent **extents, int ext_count);

/*
 * Whether an Extent List of @n extents fits in one Initiate Dynamic Capacity
 * Add or Release (5604h, 5605h) request to @dev: 20h bytes, then 28h for
 * each extent (CXL r4.0 Tables 7-72, 7-73 and 8-230), within the limit
 * cxl-fmd keeps for the CCI the request is sent to, along its path
 * (fmd_cci_msg_limit(), fmd_route.msg_limit). That limit is the smaller of
 * the request and the response limits, so a list the device would take
 * may be refused (cxl-fmd's choice). The request is all or nothing, so a
 * longer list is not split. A mock device takes any.
 */
bool fmd_dc_extents_fit(struct fmd_component *dev, int n);

/*
 * Initiate Dynamic Capacity Release (5605h)
 * @policy: FMD_DC_REL_POLICY_*; @extents/@ext_count used for Prescriptive.
 * -E2BIG, and nothing sent, for a Prescriptive Extent List that does not
 * fit in one request (fmd_dc_extents_fit()).
 */
int fmd_dc_release(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id,
		   uint8_t policy, bool forced, bool sanitize, uint64_t length,
		   const uint8_t tag[FMD_DC_TAG_LEN],
		   struct fmd_dc_extent **extents, int ext_count);

/* Dynamic Capacity Add Reference (5606h) / Remove Reference (5607h) */
int fmd_dc_reference(struct fmd_ctx *ctx, struct fmd_component *dev,
		     const uint8_t tag[FMD_DC_TAG_LEN], bool add);

/* Tag helpers: 16-byte tag <-> UUID string (37 bytes incl. NUL) */
void fmd_dc_tag_to_str(const uint8_t tag[FMD_DC_TAG_LEN], char *buf, size_t len);
int fmd_dc_tag_from_str(const char *str, uint8_t tag[FMD_DC_TAG_LEN]);
/* An all-zero tag, or none (NULL): cxl-fmd's "no tag" */
bool fmd_dc_tag_is_zero(const uint8_t *tag);


int fmd_redfish_start(struct fmd_ctx *ctx);
void fmd_redfish_stop(struct fmd_ctx *ctx);

/*
 * The 501 body for the @n query parameters that start with $, @found
 * (src/redfish/server.c): NULL unless @found holds all @n and all of the
 * body could be made. @found is not consumed.
 */
json_t *fmd_redfish_unsupported_query_body(json_t *found, size_t n);

/*
 * Error responses (src/redfish/messages.c): the messages of the DMTF Base
 * registry, Base.1.24.0.json, that cxl-fmd uses.
 */
#define FMD_RF_REGISTRY "Base.1.24"

enum fmd_rf_msg {
	FMD_RF_GENERAL_ERROR,
	FMD_RF_SUCCESS,
	FMD_RF_INVALID_URI,			/* 1 arg: the URI */
	FMD_RF_OPERATION_NOT_ALLOWED,
	FMD_RF_PAYLOAD_TOO_LARGE,
	FMD_RF_MALFORMED_JSON,
	FMD_RF_INTERNAL_ERROR,
	FMD_RF_RESOURCE_IN_USE,
	FMD_RF_RESOURCE_EXHAUSTION,		/* 1 arg: the resource */
	FMD_RF_PROPERTY_MISSING,		/* 1 arg: the property */
	FMD_RF_PROPERTY_VALUE_ERROR,		/* 1 arg: the property */
	FMD_RF_ACTION_NOT_SUPPORTED,		/* 1 arg: the action */
	FMD_RF_RESOURCE_CANNOT_BE_DELETED,
	FMD_RF_QUERY_PARAMETER_UNSUPPORTED,	/* 1 arg: the parameter */
	FMD_RF_HEADER_INVALID,			/* 1 arg: the header, name and value */
	FMD_RF_MSG_COUNT
};

/* "Base.1.24.<key>" of @id */
void fmd_redfish_message_id(enum fmd_rf_msg id, char *buf, size_t len);
/*
 * One message object of @id, with its @nargs arguments (const char *,
 * as many as the registry's NumberOfArgs, or NULL is returned), the
 * registry's Resolution unless @resolution is given, and @related (a JSON
 * pointer) as RelatedProperties if given. NULL if out of memory.
 */
json_t *fmd_redfish_message(enum fmd_rf_msg id, const char *resolution,
			    const char *related, int nargs, ...);
/*
 * {"error": {"code": GeneralError, "message": @message,
 * "@Message.ExtendedInfo": [@info]}}. @info is consumed; NULL if it is
 * NULL or out of memory.
 */
json_t *fmd_redfish_error_body(const char *message, json_t *info);
/*
 * The body of a 200 for an action whose answer is a message: "An error
 * response, with a message that indicates success or any additional
 * relevant messages" (DSP0266 Table 11): the Success code, @message, and
 * Base Success in its ExtendedInfo. NULL if out of memory.
 */
json_t *fmd_redfish_success_body(const char *message);
/* the error body sent when one cannot be made */
extern const char fmd_redfish_error_fallback[];

/*
 * Status.Conditions (src/redfish/messages.c): the messages of cxl-fmd's
 * registry CxlHealth.1.0.0.json, one for each thing Get Health Info
 * (CXL r4.0 Table 8-315) reports that DSP0288 asks a Condition for, and
 * one for a PID binding on an ISL that is down.
 */
#define FMD_RF_HEALTH_REGISTRY "CxlHealth.1.0"

enum fmd_rf_cond {
	/* Health Status Bit[0] to Bit[3] */
	FMD_COND_MAINTENANCE_NEEDED,
	FMD_COND_PERFORMANCE_DEGRADED,
	FMD_COND_HW_REPLACEMENT_NEEDED,
	FMD_COND_CAPACITY_DEGRADED,
	/* Media Status 02h to 09h, in order, and a reserved one */
	FMD_COND_WRITE_PERSISTENCY_LOST,
	FMD_COND_ALL_DATA_LOST,
	FMD_COND_WRITE_LOSS_POWER_LOSS,
	FMD_COND_WRITE_LOSS_SHUTDOWN,
	FMD_COND_WRITE_LOSS_IMMINENT,
	FMD_COND_DATA_LOSS_POWER_LOSS,
	FMD_COND_DATA_LOSS_SHUTDOWN,
	FMD_COND_DATA_LOSS_IMMINENT,
	FMD_COND_MEDIA_RESERVED,		/* 1 arg: the value, "0Ah" */
	/* Additional Status Bit[4] and Bit[5] */
	FMD_COND_CORRECTED_VOLATILE,
	FMD_COND_CORRECTED_PERSISTENT,
	/* a PID binding on an ISL that is down; 1 arg: "port N of <switch>" */
	FMD_COND_PID_BINDING_ISL_DOWN,
	FMD_COND_COUNT
};

/* the MessageKey of @id, NULL if there is none */
const char *fmd_redfish_condition_key(enum fmd_rf_cond id);
/* one Resource.Condition of @id, @arg its argument if it has one */
json_t *fmd_redfish_condition(enum fmd_rf_cond id, const char *arg);

/* cxl-fmd's Resolutions, where the registry's would not say what to do */
#define FMD_RES_RETRY "Resubmit the request later: the device was busy, or " \
	"asked for the command to be sent again."
#define FMD_RES_CORRECT "Correct the request as the error's message says, " \
	"and resubmit it."
#define FMD_RES_FAILED "Read the resource to see what the device did before " \
	"the request is resubmitted: the device failed the command."
#define FMD_RES_INTERNAL "Read the resource to see its state before the " \
	"request is resubmitted: the service could not carry the request out."
#define FMD_RES_UNSUPPORTED "None: the device, or cxl-fmd's route to it, does " \
	"not support this."
#define FMD_RES_REFUSED "Read the switch's ports and Virtual CXL Switches, " \
	"and resubmit the request if it still applies: the switch refused the " \
	"command as Invalid Input."
#define FMD_RES_OUTCOME_UNKNOWN "Read the resource to learn whether the " \
	"request was carried out before it is resubmitted: cxl-fmd does not know."
#define FMD_RES_UNREAD "Resubmit the request: nothing was sent, as what " \
	"the switch holds could not be read just before the command."
#define FMD_RES_HEAD_UNKNOWN "Restart the service once the device answers: " \
	"it reads a Multi-Headed device's LD Map and heads once, when it " \
	"discovers the device."
#define FMD_RES_INCOMPLETE "This service reads at most 8 Virtual CXL " \
	"Switches of a switch and 32 vPPBs of each, and does not change a " \
	"binding it cannot see whole: manage this switch otherwise."

/*
 * The answer to a bind (@kind FMD_TASK_BIND: a POST of a Connection) or an
 * unbind (a DELETE of one) that failed with @err, as fmd_vppb_bind() and
 * fmd_vppb_unbind() return it (fmd_vppb_errno()), whether the switch
 * answered at once or a task followed it: the HTTP status, and the error
 * body in *@body (NULL if out of memory). Only -EIO, a return code of the
 * switch's, is answered as the device failing the command; -EREMOTEIO,
 * no response read, is "Outcome unknown", and an errno of cxl-fmd's own
 * (-ENOMEM) says the service could not carry it out.
 */
unsigned int fmd_redfish_vppb_failure(enum fmd_task_kind kind, int err,
				      json_t **body);


/* Service root and metadata */
json_t *fmd_redfish_odata(struct fmd_ctx *ctx);
char *fmd_redfish_metadata(struct fmd_ctx *ctx);
/* cxl-fmd's registries (src/redfish/files.c) */
json_t *fmd_redfish_registries(struct fmd_ctx *ctx);
json_t *fmd_redfish_registry(struct fmd_ctx *ctx, const char *id);
/* the bytes of registry file @file, *@len of them; NULL if there is none */
const char *fmd_redfish_registry_file(const char *file, size_t *len);
/* the bytes of cxl-fmd's schema file @file (Cxl_v1.xml); NULL if none */
const char *fmd_redfish_schema_file(const char *file, size_t *len);
json_t *fmd_redfish_service_root(struct fmd_ctx *ctx);

/* Collections */
json_t *fmd_redfish_systems_collection(struct fmd_ctx *ctx);
json_t *fmd_redfish_managers_collection(struct fmd_ctx *ctx);
json_t *fmd_redfish_sessions_collection(struct fmd_ctx *ctx);

/* Systems endpoints */
json_t *fmd_redfish_system(struct fmd_ctx *ctx, const char *system_id);
json_t *fmd_redfish_system_memory_domains(struct fmd_ctx *ctx, const char *system_id);
json_t *fmd_redfish_system_memory_domain(struct fmd_ctx *ctx, const char *system_id, const char *domain_id);
json_t *fmd_redfish_system_memory_chunks(struct fmd_ctx *ctx, const char *system_id, const char *domain_id);
json_t *fmd_redfish_system_memory_chunk(struct fmd_ctx *ctx, const char *system_id, const char *domain_id, const char *chunk_id);

/* Fabric endpoints */
json_t *fmd_redfish_fabrics_collection(struct fmd_ctx *ctx);
json_t *fmd_redfish_fabric(struct fmd_ctx *ctx, const char *fabric_id);
json_t *fmd_redfish_switches_collection(struct fmd_ctx *ctx, const char *fabric_id);
json_t *fmd_redfish_switch(struct fmd_ctx *ctx, const char *fabric_id, const char *switch_id);
json_t *fmd_redfish_ports_collection(struct fmd_ctx *ctx, const char *fabric_id, const char *switch_id);
json_t *fmd_redfish_port(struct fmd_ctx *ctx, const char *fabric_id, const char *switch_id, const char *port_id);
json_t *fmd_redfish_port_metrics(struct fmd_ctx *ctx, const char *fabric_id, const char *switch_id, const char *port_id);
json_t *fmd_redfish_vcs_collection(struct fmd_ctx *ctx, const char *fabric_id, const char *switch_id);
json_t *fmd_redfish_vcs(struct fmd_ctx *ctx, const char *fabric_id, const char *switch_id, const char *vcs_id);
json_t *fmd_redfish_vppb_collection(struct fmd_ctx *ctx, const char *fabric_id, const char *switch_id, const char *vcs_id);
json_t *fmd_redfish_vppb(struct fmd_ctx *ctx, const char *fabric_id, const char *switch_id, const char *vcs_id, const char *vppb_id);
json_t *fmd_redfish_endpoints_collection(struct fmd_ctx *ctx, const char *fabric_id);
json_t *fmd_redfish_endpoint(struct fmd_ctx *ctx, const char *fabric_id, const char *endpoint_id);
json_t *fmd_redfish_connections_collection(struct fmd_ctx *ctx, const char *fabric_id);
json_t *fmd_redfish_connection(struct fmd_ctx *ctx, const char *fabric_id, const char *connection_id);
json_t *fmd_redfish_zones_collection(struct fmd_ctx *ctx, const char *fabric_id);
json_t *fmd_redfish_zone(struct fmd_ctx *ctx, const char *fabric_id, const char *zone_id);

/* Chassis endpoints */
json_t *fmd_redfish_chassis_collection(struct fmd_ctx *ctx);
json_t *fmd_redfish_chassis(struct fmd_ctx *ctx, const char *id);
json_t *fmd_redfish_pcie_devices(struct fmd_ctx *ctx, const char *chassis_id);
json_t *fmd_redfish_pcie_device(struct fmd_ctx *ctx, const char *chassis_id, const char *dev_id);
json_t *fmd_redfish_cxl_logical_devices(struct fmd_ctx *ctx, const char *chassis_id, const char *pcie_id);
json_t *fmd_redfish_cxl_logical_device(struct fmd_ctx *ctx, const char *chassis_id, const char *pcie_id, const char *ld_id);
json_t *fmd_redfish_memory_collection(struct fmd_ctx *ctx, const char *chassis_id);
json_t *fmd_redfish_memory(struct fmd_ctx *ctx, const char *chassis_id, const char *mem_id);
json_t *fmd_redfish_memory_metrics(struct fmd_ctx *ctx, const char *chassis_id, const char *mem_id);
json_t *fmd_redfish_memory_domains(struct fmd_ctx *ctx, const char *chassis_id);
json_t *fmd_redfish_memory_domain(struct fmd_ctx *ctx, const char *chassis_id, const char *domain_id);
json_t *fmd_redfish_memory_chunks(struct fmd_ctx *ctx, const char *chassis_id, const char *domain_id);
json_t *fmd_redfish_memory_chunk(struct fmd_ctx *ctx, const char *chassis_id, const char *domain_id, const char *chunk_id);

/* POST/DELETE handlers for MemoryChunks provisioning */
int fmd_redfish_post_memory_chunk(struct fmd_ctx *ctx, const char *chassis_id,
				  const char *domain_id, const char *body,
				  size_t body_size, json_t **response);
int fmd_redfish_delete_memory_chunk(struct fmd_ctx *ctx, const char *chassis_id,
				    const char *domain_id, const char *chunk_id);

/*
 * POST/DELETE handlers for Connections. A POST of a Connection there is
 * already returns FMD_CONN_EXISTS, answered 200.
 */
#define FMD_CONN_EXISTS 2
int fmd_redfish_post_connection(struct fmd_ctx *ctx, const char *fabric_id,
				const char *body, size_t body_size,
				json_t **response);
bool fmd_redfish_connection_read(struct fmd_ctx *ctx, const char *connection_id);
int fmd_redfish_delete_connection(struct fmd_ctx *ctx, const char *fabric_id,
				  const char *connection_id, json_t **response);
int fmd_redfish_action_force_unbind(struct fmd_ctx *ctx, const char *fabric_id,
				    const char *connection_id, json_t **response);
/*
 * POST .../VPPBs/{vppb}/Actions/Oem/Cxl.BindPID (@bind) or Cxl.UnbindPID:
 * FMD_OP_STARTED with the task in *@response, or -ENOENT (no such vPPB),
 * -EPERM (the action is not offered on it), -EBADMSG (a body that is no
 * JSON object), -ENODATA (parameter *@prop missing), -EDOM (parameter
 * *@prop of a value that is not allowed), FMD_JOURNAL_UNAVAILABLE, or what
 * fmd_pid_task_start() returned (why in @why).
 */
int fmd_redfish_action_pid(struct fmd_ctx *ctx, bool bind,
			   const char *fabric_id, const char *switch_id,
			   const char *vcs_id, const char *vppb_id,
			   const char *body, size_t body_size,
			   json_t **response, const char **prop, char *why,
			   size_t len);
/* The ActionInfo of #Cxl.BindPID of a vPPB, NULL where it is not offered */
json_t *fmd_redfish_bind_pid_action_info(struct fmd_ctx *ctx,
					 const char *fabric_id,
					 const char *switch_id,
					 const char *vcs_id, const char *vppb_id);

/* Tasks: a bind or unbind in the background (src/tasks.c) */
json_t *fmd_redfish_task_service(struct fmd_ctx *ctx);
json_t *fmd_redfish_tasks(struct fmd_ctx *ctx);
json_t *fmd_redfish_task(struct fmd_ctx *ctx, const char *id);
int fmd_redfish_task_monitor(struct fmd_ctx *ctx, const char *id, json_t **response,
			     char *location, size_t len);
/*
 * DELETE of the monitor of Task @id: 204 once the task, one
 * fmd_task_cancellable() takes, is ended and gone; 404 if there is no such
 * task; 405 if it cannot be cancelled
 */
int fmd_redfish_task_monitor_delete(struct fmd_ctx *ctx, const char *id);

/* PATCH handlers */
int fmd_redfish_patch_pcie_device(struct fmd_ctx *ctx, const char *chassis_id,
				  const char *dev_id, const char *body, size_t body_size);
int fmd_redfish_patch_memory(struct fmd_ctx *ctx, const char *chassis_id,
			     const char *mem_id, const char *body, size_t body_size);

/*
 * A request refused because it would send a command fmd_mctp_restricted()
 * names where fmd_mctp_restricted_allowed() does not let it go: answered
 * 409, with nothing sent or changed.
 */
#define FMD_MCTP_RESTRICTED 3

/*
 * A request refused because it would send a command to a device, an LD or
 * a port that a binding exposes to a host, or may: answered with nothing
 * sent or changed. FMD_BOUND: a Connection has it, or a vPPB the switch
 * reads now is bound to it or Busy (409). FMD_BOUND_UNREAD: a VCS that
 * could bind it could not be read (503). FMD_BOUND_INCOMPLETE: not all
 * that could expose it is seen (409).
 */
#define FMD_BOUND 4
#define FMD_BOUND_UNREAD 5
#define FMD_BOUND_INCOMPLETE 6

/* POST action handlers */
int fmd_redfish_action_scan_media(struct fmd_ctx *ctx, const char *chassis_id,
				  const char *mem_id, const char *body, size_t body_size);
/*
 * The security actions (src/redfish/handlers.c). Each returns 0, a
 * negative errno (-ENOENT, -EINVAL, -EBUSY, -EAGAIN, -EOPNOTSUPP, -EIO)
 * with *msg saying why where there is more to say, or
 * FMD_MCTP_RESTRICTED.
 *
 * CXLLogicalDevice.{action}: SetPassphrase, DisablePassphrase, Unlock,
 * FreezeSecurityState or PassphraseSecureErase (DSP0288 1.4.0 Table 1).
 */
int fmd_redfish_ld_security_action(struct fmd_ctx *ctx, const char *chassis_id,
				   const char *dev_id, const char *ld_id,
				   const char *action, const char *body,
				   size_t body_size, const char **msg);
/* The deprecated aliases of them on Memory */
int fmd_redfish_action_set_passphrase(struct fmd_ctx *ctx, const char *chassis_id,
				      const char *mem_id, const char *body, size_t body_size,
				      const char **msg);
int fmd_redfish_action_set_master_passphrase(struct fmd_ctx *ctx, const char *chassis_id,
					     const char *mem_id, const char *body, size_t body_size,
					     const char **msg);
int fmd_redfish_action_disable_passphrase(struct fmd_ctx *ctx, const char *chassis_id,
					  const char *mem_id, const char *body, size_t body_size,
					  const char **msg);
int fmd_redfish_action_disable_master_passphrase(struct fmd_ctx *ctx, const char *chassis_id,
						 const char *mem_id, const char *body, size_t body_size,
						 const char **msg);
int fmd_redfish_action_freeze_security_state(struct fmd_ctx *ctx, const char *chassis_id,
					     const char *mem_id, const char **msg);
int fmd_redfish_action_secure_erase_unit(struct fmd_ctx *ctx, const char *chassis_id,
					 const char *mem_id, const char *body, size_t body_size,
					 const char **msg);
int fmd_redfish_action_reset_ppb(struct fmd_ctx *ctx, const char *switch_id,
				 const char *port_id);

/*
 * Dynamic Capacity handlers (src/redfish/dcd_handlers.c)
 *
 * Write handlers return 0 on success or a negative errno that server.c
 * maps to an HTTP status: -ENOENT 404, -EINVAL 400, -EBUSY/-ENOSPC/-EEXIST 409,
 * -EAGAIN 503, anything else 500. @msg receives a static error message when
 * non-NULL. FMD_DC_ACCEPTED_STALE is a success, 200 with @msg in the body.
 */
json_t *fmd_redfish_dc_capabilities(struct fmd_component *dev,
				    const char *chassis_id, const char *dev_id);
json_t *fmd_redfish_dc_pcie_actions(const char *chassis_id, const char *dev_id);
json_t *fmd_redfish_dc_tags_oem(struct fmd_ctx *ctx, struct fmd_component *dev,
				const char *chassis_id, const char *dev_id);
void fmd_redfish_dc_logical_device_props(struct fmd_component *dev,
					 int ld_idx, const char *chassis_id,
					 const char *dev_id, const char *ld_id,
					 json_t *result);
json_t *fmd_redfish_dc_memory_extents(struct fmd_ctx *ctx, const char *chassis_id,
				      const char *dev_id);
json_t *fmd_redfish_dc_memory_extent(struct fmd_ctx *ctx, const char *chassis_id,
				     const char *dev_id, const char *ext_id);
json_t *fmd_redfish_dc_memory_regions(struct fmd_ctx *ctx, const char *chassis_id,
				      const char *dev_id, const char *ld_id);
json_t *fmd_redfish_dc_memory_region(struct fmd_ctx *ctx, const char *chassis_id,
				     const char *dev_id, const char *ld_id,
				     const char *region_id);
int fmd_redfish_patch_dc_memory_region(struct fmd_ctx *ctx, const char *chassis_id,
				       const char *dev_id, const char *ld_id,
				       const char *region_id, const char *body,
				       size_t body_size, const char **msg);
/*
 * An add, a release, or a DELETE of an extent the device accepted returns
 * FMD_OP_STARTED with its Task in @task (NULL if out of memory): 202, and
 * the task follows the host. -EALREADY is 409: another task follows the
 * host and Tag.
 */
int fmd_redfish_delete_dc_memory_extent(struct fmd_ctx *ctx, const char *chassis_id,
					const char *dev_id, const char *ext_id,
					const char **msg, json_t **task);
int fmd_redfish_action_dc_add(struct fmd_ctx *ctx, const char *chassis_id,
			      const char *dev_id, const char *ld_id,
			      const char *body, size_t body_size, const char **msg,
			      json_t **task);
int fmd_redfish_action_dc_release(struct fmd_ctx *ctx, const char *chassis_id,
				  const char *dev_id, const char *ld_id,
				  const char *body, size_t body_size, const char **msg,
				  json_t **task);
/* The Oem/Cxl of a Dynamic Capacity Task, and the extents it added that remain */
json_t *fmd_redfish_dc_task_oem(const struct fmd_task *task);
json_t *fmd_redfish_dc_task_created(struct fmd_ctx *ctx, const struct fmd_task *task);
int fmd_redfish_action_dc_reference(struct fmd_ctx *ctx, const char *chassis_id,
				    const char *dev_id, const char *body,
				    size_t body_size, const char **msg);


enum rf_health fmd_map_health_status(uint8_t cci_health_status);
enum rf_state fmd_map_media_status(uint8_t cci_media_status);
uint8_t fmd_worse_media_status(uint8_t a, uint8_t b);

/*
 * The Get Health Info (4200h) of one or more devices or LDs, added up for
 * one Status: see fmd_rollup_status(). Zero it before the first add.
 */
struct fmd_status_rollup {
	uint8_t health_bits;		/* Health Status of each, OR-ed */
	uint8_t media;			/* the worst Media Status */
	uint16_t media_seen;		/* bit n: Media Status n (00h-09h) read */
	uint8_t media_reserved;		/* a reserved Media Status read, or 0 */
	uint8_t additional;		/* Additional Status Bits[5:4], OR-ed */
	unsigned int known;		/* how many were read */
	unsigned int unknown;		/* how many were not */
	bool unreachable;		/* it is an LD no command can be sent to */
};

void fmd_rollup_add(struct fmd_status_rollup *r,
		    const struct cxlmi_cmd_memdev_get_health_info_rsp *h, bool valid);
void fmd_rollup_add_ld(struct fmd_status_rollup *r, const struct fmd_ld *ld);
bool fmd_rollup_status(const struct fmd_status_rollup *r,
		       enum rf_health *health, enum rf_state *state);

#endif /* CXL_FMD_H */

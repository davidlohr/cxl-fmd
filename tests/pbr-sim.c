// SPDX-License-Identifier: LGPL-2.1
/*
 * A PBR fabric for the tests: see pbr-sim.h for what it models.
 *
 * Where the CXL specification (r4.0) leaves something open, the simulator
 * takes a choice of its own. Those are:
 *
 * - The "Unsupported Request" of Section 7.7.12.2 is the CCI return code
 *   Unsupported (0003h).
 * - A hop out a port that is not a PBR link (not a Fabric Port, one with
 *   no link, or one whose link is down) fails with Invalid Input, as a hop
 *   out "a nonexistent switch port" does (Section 7.7.13.2).
 * - What the CCI of a switch sends, a command it tunnels further or a
 *   reply, is routed by DRT 0: 5707h's Active Port Mask says which
 *   physical ports use a table, and nothing says which the CCI does.
 * - A reply is a message to the PID of the switch whose CCI sent the
 *   request (Section 7.7.11.6: the "SPID and DPID define the routing of the
 *   message"), so a hop by PID needs the DRTs to route that PID back. A
 *   hop out a port, sent with the DPID FFFh, is answered over the link it
 *   came in.
 * - A message that a switch on the way cannot route is dropped ("PBR
 *   switches drop unroutable transactions", Section 7.7.12.6.3), and the
 *   request then gets no reply. Only the switch that is asked to tunnel
 *   answers Invalid Input, for its own DRT.
 * - The limit of two layers is looked at before anything else of a
 *   request.
 * - Get PBR Link Partner Info for a port that has received no Link
 *   Partner Info VDM fails with Invalid Input.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "pbr-sim.h"

/* CXL-defined Command Return Codes, Table 8-208 */
#define RC_SUCCESS		0x0000
#define RC_INVALID_INPUT	0x0002
#define RC_UNSUPPORTED		0x0003
#define RC_INVALID_PAYLOAD_LEN	0x0016
#define RC_INVALID_LOG		0x0017

/* sim_walk() */
#define WALK_NO_ENTRY	(-1)
#define WALK_DROPPED	(-2)

/* the opcodes the simulator has */
static const uint16_t sim_opcodes[] = {
	0x0001,		/* Identify */
	0x0400,		/* Get Supported Logs */
	0x0401,		/* Get Log */
	0x0700,		/* Identify PBR Component */
	0x0701,		/* Claim Ownership */
	0x5700,		/* Identify PBR Switch */
	0x5701,		/* Fabric Crawl Out: as the hops of a tunnel */
	0x5702,		/* Get PBR Link Partner Info */
	0x5703,		/* Get PID Target List */
	0x5707,		/* Get Table Descriptors */
};
#define SIM_NOPCODES (sizeof(sim_opcodes) / sizeof(sim_opcodes[0]))

/*
 * Those of them a PBR device accepts "from an FM that is not registered
 * as the primary FM" (Section 7.7.12.2): the first five.
 */
#define SIM_NOPEN 5

/* Command Effects Log, Table 8-250 */
static const uint8_t cel_uuid[16] = {
	0x0d, 0xa9, 0xc0, 0xb5, 0xbf, 0x41, 0x4b, 0x78,
	0x8f, 0x79, 0x96, 0xb1, 0x62, 0x3b, 0x3f, 0x17
};

/* little-endian fields of a payload */

static void put16(uint8_t *p, uint16_t v)
{
	p[0] = v;
	p[1] = v >> 8;
}

static void put32(uint8_t *p, uint32_t v)
{
	for (int i = 0; i < 4; i++)
		p[i] = v >> (8 * i);
}

static void put64(uint8_t *p, uint64_t v)
{
	for (int i = 0; i < 8; i++)
		p[i] = v >> (8 * i);
}

static uint16_t get16(const uint8_t *p)
{
	return p[0] | p[1] << 8;
}

static uint32_t get32(const uint8_t *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static struct sim_switch *sim_sw(struct sim_fabric *sim, int sw)
{
	return sw >= 0 && sw < sim->nsw ? &sim->sw[sw] : NULL;
}

static const struct sim_port *find_port(const struct sim_switch *s, uint8_t num)
{
	for (int i = 0; i < s->nports; i++)
		if (s->port[i].num == num)
			return &s->port[i];
	return NULL;
}

/* whether a message sent out @p arrives at a switch */
static bool port_linked(const struct sim_port *p)
{
	return p && p->type == SIM_PORT_FABRIC && p->peer_sw >= 0 && p->up;
}

/* whether the FM that sends is the primary FM of @s */
static bool sim_is_primary(const struct sim_fabric *sim,
			   const struct sim_switch *s)
{
	return s->primary_pid != SIM_PID_NONE &&
	       !memcmp(s->primary_uuid, sim->fm_uuid, 16);
}

static bool sim_is_secondary(const struct sim_fabric *sim,
			     const struct sim_switch *s)
{
	return s->secondary_pid != SIM_PID_NONE &&
	       !memcmp(s->secondary_uuid, sim->fm_uuid, 16);
}

/* the first 16 bytes of the Identify Output Payload of @s, Table 8-216 */
static void identify_head(const struct sim_switch *s, uint8_t *pl)
{
	put16(pl + 0x00, s->vendor);		/* PCIe Vendor ID */
	put16(pl + 0x02, s->device);		/* PCIe Device ID */
	put16(pl + 0x04, s->subsys_vendor);	/* PCIe Subsystem Vendor ID */
	put16(pl + 0x06, s->subsys);		/* PCIe Subsystem ID */
	put64(pl + 0x08, s->serial);		/* Device Serial Number */
}

/*
 * Every Fabric Port whose link is up sends a Link Partner Info VDM
 * (Section 7.7.11.5.1): the far end then has what the sender has now. One
 * "is also sent whenever a payload field value is updated", so this is
 * called after every change. A port whose link is down keeps what it had.
 */
static void sim_vdms(struct sim_fabric *sim)
{
	for (int i = 0; i < sim->nsw; i++) {
		struct sim_switch *s = &sim->sw[i];

		for (int j = 0; j < s->nports; j++) {
			struct sim_port *p = &s->port[j];
			struct sim_link_partner *lp;
			struct sim_port *far;

			if (!port_linked(p))
				continue;
			far = sim_port(sim, p->peer_sw, p->peer_port);
			if (!far)
				continue;
			lp = &far->lp;
			memset(lp, 0, sizeof(*lp));
			lp->valid = true;
			lp->far_port = p->num;
			lp->pid = p->pid;
			identify_head(s, lp->id);
			/* "If this value has not been initialized, this value
			 * shall read all 0s" */
			if (s->primary_pid != SIM_PID_NONE)
				memcpy(lp->primary, s->primary_uuid, 16);
			if (s->secondary_pid != SIM_PID_NONE)
				memcpy(lp->secondary, s->secondary_uuid, 16);
		}
	}
}

int sim_walk(const struct sim_fabric *sim, int from, uint16_t dpid)
{
	int cur = from, drt = 0;

	if (from < 0 || from >= sim->nsw || dpid >= SIM_PID_NONE)
		return WALK_NO_ENTRY;

	/* a message that is not in a loop comes in each port once at most */
	for (int n = 0; n <= SIM_MAX_SWITCHES * SIM_MAX_PORTS; n++) {
		const struct sim_switch *s = &sim->sw[cur];
		const struct sim_drt_entry *e = &s->drt[drt][dpid];
		const struct sim_port *out, *in;

		/* its own PID, in a message that came in a port */
		if (n && s->pid == dpid)
			return cur;
		/* an RGT index is no route here: a switch has no RGT */
		if (e->type != SIM_DRT_PORT)
			return n ? WALK_DROPPED : WALK_NO_ENTRY;
		out = find_port(s, e->target);
		if (!port_linked(out))
			return WALK_DROPPED;
		cur = out->peer_sw;
		in = find_port(&sim->sw[cur], out->peer_port);
		if (!in)
			return WALK_DROPPED;
		drt = in->drt;
	}
	return WALK_DROPPED;
}

enum sim_reach sim_route(const struct sim_fabric *sim,
			 const struct fmd_path *path, int *swp)
{
	int at[CXLMI_TUNNEL_MAX_HOPS + 1] = { 0 };
	int len = fmd_path_len(path), i, sw = -1;
	enum sim_reach reach = SIM_REACHED;

	if (swp)
		*swp = -1;
	if (!sim->nsw)
		return SIM_HOP_UNKNOWN;
	if (len > SIM_MAX_LAYERS)
		return SIM_OVER_LIMIT;

	/* the request: at[i] is the switch that is asked to make hop i */
	for (i = 0; i < len; i++) {
		const struct sim_switch *s = &sim->sw[at[i]];
		const struct fmd_hop *hop = &path->hop[i];
		const struct sim_port *p;
		int next;

		/* Fabric Crawl Out is not one of the five commands */
		if (!sim_is_primary(sim, s)) {
			reach = SIM_GATED;
			break;
		}
		if (hop->type == CXLMI_TUNNEL_HOP_PBR_PORT) {
			p = hop->id <= 0xff ? find_port(s, hop->id) : NULL;
			if (!port_linked(p)) {
				reach = SIM_NO_PORT;
				break;
			}
			at[i + 1] = p->peer_sw;
		} else if (hop->type == CXLMI_TUNNEL_HOP_PBR_PID) {
			next = sim_walk(sim, at[i], hop->id);
			if (next == WALK_NO_ENTRY) {
				reach = SIM_NO_ENTRY;
				break;
			}
			if (next < 0)
				return SIM_DROPPED;
			at[i + 1] = next;
		} else {
			return SIM_HOP_UNKNOWN;
		}
	}
	if (reach == SIM_REACHED)
		sw = at[len];

	/*
	 * The reply, of the last switch or of the one that refused hop i,
	 * back through the switches that made the hops before
	 */
	for (int j = i - 1; j >= 0; j--) {
		const struct sim_switch *s = &sim->sw[at[j]];

		if (path->hop[j].type != CXLMI_TUNNEL_HOP_PBR_PID)
			continue;
		if (s->pid == SIM_PID_NONE ||
		    sim_walk(sim, at[j + 1], s->pid) != at[j]) {
			reach = SIM_NO_RETURN;
			break;
		}
	}
	if (swp)
		*swp = sw;
	return reach;
}

/*
 * Find the path whose tunnel is @ti, in @path. The tunnel is not read: the
 * tunnel of each path that is looked for is made and compared with it.
 *
 * A hop "of the fabric" is one out a port number that a switch of the
 * fabric has, or to a PID that something in the fabric has or a DRT entry
 * was set for; "any" hop is one out any port number or to any PID. The
 * paths looked for are, in this order: no hops; up to three hops of the
 * fabric; one of any; two, one of them of the fabric and the other any.
 * These are the paths a fabric manager that knows the fabric would send
 * along, with one mistake at the most, or one hop too many. A request
 * along any other path, one with a Tunnel Management Command hop for one,
 * is not matched.
 */
struct hopset {
	int n;
	struct fmd_hop hop[256 + SIM_DRT_ENTRIES];
};

static bool match_sets(const struct cxlmi_tunnel_info *ti,
		       const struct hopset *const *set, int depth,
		       struct fmd_path *path)
{
	int idx[3] = { 0 };

	for (int i = 0; i < depth; i++)
		if (!set[i]->n)
			return false;
	for (;;) {
		struct cxlmi_tunnel_info buf, *cand;
		int i;

		*path = FMD_PATH({ 0 });
		for (i = 0; i < depth; i++)
			path->hop[i] = set[i]->hop[idx[i]];
		cand = fmd_path_tunnel(path, &buf);
		if (cand && !memcmp(ti, cand, sizeof(*cand)))
			return true;
		for (i = depth - 1; i >= 0; i--) {
			if (++idx[i] < set[i]->n)
				break;
			idx[i] = 0;
		}
		if (i < 0)
			return false;
	}
}

static void hopset_add(struct hopset *set, uint8_t type, uint16_t id)
{
	for (int i = 0; i < set->n; i++)
		if (set->hop[i].type == type && set->hop[i].id == id)
			return;
	set->hop[set->n].type = type;
	set->hop[set->n].id = id;
	set->n++;
}

static void hopset_add_pid(struct hopset *set, uint16_t pid)
{
	if (pid < SIM_PID_NONE)
		hopset_add(set, CXLMI_TUNNEL_HOP_PBR_PID, pid);
}

static bool sim_match(const struct sim_fabric *sim,
		      const struct cxlmi_tunnel_info *ti,
		      struct fmd_path *path)
{
	static struct hopset any, known;
	const struct hopset *set[3];

	*path = FMD_PATH({ 0 });
	if (!ti)
		return true;

	if (!any.n) {
		for (int i = 0; i < 256; i++) {
			any.hop[any.n].type = CXLMI_TUNNEL_HOP_PBR_PORT;
			any.hop[any.n++].id = i;
		}
		for (int i = 0; i < SIM_DRT_ENTRIES; i++) {
			any.hop[any.n].type = CXLMI_TUNNEL_HOP_PBR_PID;
			any.hop[any.n++].id = i;
		}
	}
	known.n = 0;
	for (int i = 0; i < sim->nsw; i++) {
		const struct sim_switch *s = &sim->sw[i];

		hopset_add_pid(&known, s->pid);
		hopset_add_pid(&known, s->primary_pid);
		hopset_add_pid(&known, s->secondary_pid);
		for (int j = 0; j < s->nports; j++) {
			hopset_add(&known, CXLMI_TUNNEL_HOP_PBR_PORT,
				   s->port[j].num);
			hopset_add_pid(&known, s->port[j].pid);
		}
	}
	for (int i = 0; i < SIM_DRT_ENTRIES; i++)
		if (sim->routed[i / 64] & (1ULL << (i % 64)))
			hopset_add_pid(&known, i);

	set[0] = set[1] = set[2] = &known;
	for (int depth = 1; depth <= 3; depth++)
		if (match_sets(ti, set, depth, path))
			return true;
	set[0] = &any;
	if (match_sets(ti, set, 1, path) || match_sets(ti, set, 2, path))
		return true;
	set[0] = &known;
	set[1] = &any;
	return match_sets(ti, set, 2, path);
}

/* Identify (0001h): Table 8-216 */
static uint16_t cmd_identify(const struct sim_switch *s, uint8_t *out,
			     size_t *out_size)
{
	identify_head(s, out);
	out[0x10] = s->msg_size;	/* Maximum Supported Message Size */
	out[0x11] = 0x00;		/* Component Type: Switch */
	*out_size = 0x12;
	return RC_SUCCESS;
}

/* how many commands the CEL of a switch has for the FM that asks */
static size_t cel_entries(bool primary)
{
	return primary ? SIM_NOPCODES : SIM_NOPEN;
}

/*
 * Get Supported Logs (0400h): Tables 8-249 and 8-250. "A PBR device shall
 * only advertise support for the CEL" to an FM that is not its primary FM;
 * the simulator has no other log for its primary FM either.
 */
static uint16_t cmd_supported_logs(bool primary, uint8_t *out,
				   size_t *out_size)
{
	put16(out + 0x00, 1);		/* Number of Supported Log Entries */
	memcpy(out + 0x08, cel_uuid, 0x10);		/* Log Identifier */
	put32(out + 0x18, 4 * cel_entries(primary));	/* Log Size */
	*out_size = 0x08 + 0x14;
	return RC_SUCCESS;
}

/*
 * Get Log (0401h): Tables 8-251 and 8-252, of the CEL, whose entries are
 * an Opcode and a Command Effect of 2 bytes each (Table 8-254). None of
 * the commands here has an effect bit.
 */
static uint16_t cmd_get_log(bool primary, const uint8_t *in, size_t in_size,
			    uint8_t *out, size_t *out_size)
{
	size_t size = 4 * cel_entries(primary);
	uint8_t cel[4 * SIM_NOPCODES] = { 0 };
	uint32_t offset, length;

	if (in_size != 0x18)
		return RC_INVALID_PAYLOAD_LEN;
	if (memcmp(in + 0x00, cel_uuid, 0x10))		/* Log Identifier */
		return RC_INVALID_LOG;
	offset = get32(in + 0x10);			/* Offset */
	length = get32(in + 0x14);			/* Length */
	/* "if the Offset or Length fields attempt to access beyond the size
	 * of the log" */
	if (offset > size || length > size - offset)
		return RC_INVALID_INPUT;
	for (size_t i = 0; i < cel_entries(primary); i++)
		put16(cel + 4 * i, sim_opcodes[i]);
	memcpy(out, cel + offset, length);
	*out_size = length;
	return RC_SUCCESS;
}

/* the FMs of @s, as both 0700h and 0701h return them */
static void put_fms(const struct sim_switch *s, uint8_t *out)
{
	put16(out + 0x00, s->primary_pid);		/* Primary FM PID */
	memcpy(out + 0x02, s->primary_uuid, 0x10);	/* Primary FM UUID */
	put16(out + 0x12, s->secondary_pid);		/* Secondary FM PID */
	memcpy(out + 0x14, s->secondary_uuid, 0x10);	/* Secondary FM UUID */
}

/* Identify PBR Component (0700h): Table 8-303 */
static uint16_t cmd_identify_pbr(const struct sim_switch *s, uint8_t *out,
				 size_t *out_size)
{
	put16(out + 0x00, s->pid);	/* PID, FFFh if none is assigned */
	put_fms(s, out + 0x02);
	*out_size = 0x26;
	return RC_SUCCESS;
}

/*
 * Claim Ownership (0701h): Tables 8-304 and 8-305, and the Invalid Input
 * conditions of Section 8.2.10.8.2.
 */
static uint16_t cmd_claim(struct sim_fabric *sim, struct sim_switch *s,
			  const uint8_t *in, size_t in_size, uint8_t *out,
			  size_t *out_size)
{
	uint16_t fm_pid, pid;

	if (in_size != 0x15)
		return RC_INVALID_PAYLOAD_LEN;
	fm_pid = get16(in + 0x01) & 0x0fff;	/* FM PID, Bits[11:0] */
	pid = get16(in + 0x13) & 0x0fff;	/* Assigned PID, Bits[11:0] */

	switch (in[0x00]) {			/* Operation */
	case 0x00:	/* Register Primary FM and assign PID */
		/* "if a device already has a primary FM registered" */
		if (s->primary_pid != SIM_PID_NONE)
			return RC_INVALID_INPUT;
		/* "Attempting to register or assign a PID of FFFh" */
		if (fm_pid == SIM_PID_NONE || pid == SIM_PID_NONE)
			return RC_INVALID_INPUT;
		s->primary_pid = fm_pid;
		memcpy(s->primary_uuid, in + 0x03, 0x10);	/* UUID */
		s->pid = pid;
		break;
	case 0x01:	/* Register Secondary FM */
		/* "if a device already has a secondary FM registered or if
		 * the request was initiated by an FM other than the
		 * registered primary FM" */
		if (s->secondary_pid != SIM_PID_NONE ||
		    !sim_is_primary(sim, s) || fm_pid == SIM_PID_NONE)
			return RC_INVALID_INPUT;
		s->secondary_pid = fm_pid;
		memcpy(s->secondary_uuid, in + 0x03, 0x10);
		break;
	case 0x02:	/* Update PID */
		/* "valid only when received from the primary FM" */
		if (!sim_is_primary(sim, s) || pid == SIM_PID_NONE)
			return RC_INVALID_INPUT;
		s->pid = pid;
		break;
	case 0x03:	/* Promote Secondary FM */
		/* "valid only when received from the secondary FM" */
		if (!sim_is_secondary(sim, s))
			return RC_INVALID_INPUT;
		s->primary_pid = s->secondary_pid;
		memcpy(s->primary_uuid, s->secondary_uuid, 0x10);
		/* "leaves the secondary FM position unregistered" */
		s->secondary_pid = SIM_PID_NONE;
		memset(s->secondary_uuid, 0, 0x10);
		break;
	default:	/* "All other encodings are reserved" */
		return RC_INVALID_INPUT;
	}
	sim_vdms(sim);

	put_fms(s, out);
	*out_size = 0x24;
	return RC_SUCCESS;
}

/* Identify PBR Switch (5700h): Table 7-114 */
static uint16_t cmd_identify_switch(const struct sim_switch *s, uint8_t *out,
				    size_t *out_size)
{
	put64(out + 0x0, s->gae_map);	/* GAE Support Map */
	out[0x8] = s->ndrts;		/* Number of DRTs */
	out[0x9] = 0;			/* Number of RGTs */
	out[0xb] = s->modes;		/* dynamic routing modes supported */
	*out_size = 0xc;
	return RC_SUCCESS;
}

/* Get PBR Link Partner Info (5702h): Tables 7-117, 7-118 and 7-119 */
static uint16_t cmd_link_partners(const struct sim_switch *s,
				  const uint8_t *in, size_t in_size,
				  uint8_t *out, size_t *out_size)
{
	unsigned int n;

	if (in_size < 1 || in_size != 1 + (size_t)in[0x0])
		return RC_INVALID_PAYLOAD_LEN;
	n = in[0x0];				/* Number of Ports */
	for (unsigned int i = 0; i < n; i++) {
		const struct sim_port *p = find_port(s, in[0x1 + i]);
		uint8_t *b = out + 0x4 + i * 0x36;

		if (!p || p->type != SIM_PORT_FABRIC || !p->lp.valid)
			return RC_INVALID_INPUT;
		b[0x00] = p->num;		/* Port ID */
		b[0x01] = p->lp.far_port;	/* Far End Port ID */
		/* Bits[11:0] PID, Bits[15:12] Device Type: 0, a PBR switch */
		put16(b + 0x02, p->lp.pid & 0x0fff);
		memcpy(b + 0x04, p->lp.id, 0x10);	/* Link Partner ID */
		b[0x14] = 0;			/* Standard FC VC List */
		b[0x15] = 0;			/* UIO FC VC List */
		memcpy(b + 0x16, p->lp.primary, 0x10);	/* Primary FM UUID */
		memcpy(b + 0x26, p->lp.secondary, 0x10); /* Secondary FM UUID */
	}
	out[0x0] = n;				/* Number of Ports */
	*out_size = 0x4 + n * 0x36;
	return RC_SUCCESS;
}

/* Get PID Target List (5703h): Tables 7-120, 7-121 and 7-122 */
static uint16_t cmd_pid_targets(const struct sim_switch *s, const uint8_t *in,
				size_t in_size, uint8_t *out, size_t *out_size)
{
	unsigned int start, max, n = 0;

	if (in_size != 0x4)
		return RC_INVALID_PAYLOAD_LEN;
	start = get16(in + 0x0);		/* Start Index */
	max = get16(in + 0x2);			/* Number of Targets */
	for (unsigned int i = start; i < (unsigned int)s->nports && n < max;
	     i++, n++) {
		const struct sim_port *p = &s->port[i];
		uint8_t *t = out + 0x4 + n * 0x8;

		put16(t + 0x0, i);		/* Target ID */
		t[0x2] = p->type;		/* Target Type, Bits[2:0] */
		t[0x3] = 0;			/* Instance ID */
		/* VCS ID, "Valid only when Target Type is 1" */
		t[0x4] = p->type == SIM_PORT_HOST_EDGE ? p->vcs : 0;
		t[0x5] = p->num;		/* Physical Port ID */
		put16(t + 0x6, p->pid);		/* PID, "FFFh if unassigned" */
	}
	put16(out + 0x0, s->nports);		/* Total Number of Targets */
	put16(out + 0x2, n);			/* Number of Targets */
	*out_size = 0x4 + n * 0x8;
	return RC_SUCCESS;
}

/* Get Table Descriptors (5707h): Tables 7-128, 7-129 and 7-130 */
static uint16_t cmd_table_descs(const struct sim_switch *s, const uint8_t *in,
				size_t in_size, uint8_t *out, size_t *out_size)
{
	unsigned int start, max, n = 0;

	if (in_size != 0x4)
		return RC_INVALID_PAYLOAD_LEN;
	start = get16(in + 0x0);		/* Start Index */
	max = get16(in + 0x2);			/* Number of Descriptors */
	for (unsigned int i = start; i < s->ndrts && n < max; i++, n++) {
		uint8_t *d = out + 0x4 + n * 0x27;

		d[0x0] = 0;			/* Table Type: DRT */
		put16(d + 0x1, i);		/* Table Index */
		/* Active Port Mask: "Bit position corresponds to physical
		 * port number" */
		for (int j = 0; j < s->nports; j++)
			if (s->port[j].drt == i)
				d[0x3 + s->port[j].num / 8] |=
					1 << (s->port[j].num % 8);
	}
	put16(out + 0x0, start);		/* Start Index */
	put16(out + 0x2, n);			/* Number of Descriptors */
	*out_size = 0x4 + n * 0x27;
	return RC_SUCCESS;
}

/* carry out a command that passed the gate, at @s */
static uint16_t sim_command(struct sim_fabric *sim, struct sim_switch *s,
			    bool primary, uint16_t opcode, const uint8_t *in,
			    size_t in_size, size_t *out_size)
{
	uint8_t *out = sim->rsp;

	/* the commands with no input payload */
	if (in_size && (opcode == 0x0001 || opcode == 0x0400 ||
			opcode == 0x0700 || opcode == 0x5700))
		return RC_INVALID_PAYLOAD_LEN;

	switch (opcode) {
	case 0x0001:
		return cmd_identify(s, out, out_size);
	case 0x0400:
		return cmd_supported_logs(primary, out, out_size);
	case 0x0401:
		return cmd_get_log(primary, in, in_size, out, out_size);
	case 0x0700:
		return cmd_identify_pbr(s, out, out_size);
	case 0x0701:
		return cmd_claim(sim, s, in, in_size, out, out_size);
	case 0x5700:
		return cmd_identify_switch(s, out, out_size);
	case 0x5702:
		return cmd_link_partners(s, in, in_size, out, out_size);
	case 0x5703:
		return cmd_pid_targets(s, in, in_size, out, out_size);
	case 0x5707:
		return cmd_table_descs(s, in, in_size, out, out_size);
	}
	/* 5701h too: a Fabric Crawl Out of its own is not unwrapped */
	sim->unmodelled++;
	return RC_UNSUPPORTED;
}

/* the fault that is due for a request with @opcode at switch @sw, if any */
static struct sim_fault *sim_fault_due(struct sim_fabric *sim, int sw,
				       uint16_t opcode)
{
	struct sim_fault *due = NULL;

	for (int i = 0; i < SIM_MAX_FAULTS; i++) {
		struct sim_fault *f = &sim->fault[i];

		if (!f->set || f->opcode != opcode ||
		    (f->sw != SIM_ANY && f->sw != sw))
			continue;
		if (++f->seen == f->nth && !due)
			due = f;
	}
	if (due) {
		due->set = false;
		sim->faults++;
	}
	return due;
}

static void sim_reply(struct cxlmi_mock_rsp *rsp, struct sim_log_entry *log,
		      uint16_t rc, const uint8_t *payload, size_t size)
{
	rsp->action = CXLMI_MOCK_REPLY;
	rsp->rc = rc;
	/* a reply with another return code than Success has no payload */
	if (rc == RC_SUCCESS && size) {
		rsp->payload = payload;
		rsp->payload_size = size;
	}
	log->replied = true;
	log->rc = rc;
}

static void sim_no_reply(struct sim_fabric *sim, struct cxlmi_mock_rsp *rsp)
{
	rsp->action = CXLMI_MOCK_LOST;	/* errno ETIMEDOUT */
	sim->lost++;
}

/*
 * The request handler of the endpoint. The request is the command itself,
 * as libcxlmi's mock gives it: not wrapped in the Fabric Crawl Outs of its
 * tunnel, which is beside it.
 */
static void sim_handle(struct cxlmi_endpoint *ep,
		       const struct cxlmi_mock_req *req,
		       struct cxlmi_mock_rsp *rsp, void *priv)
{
	uint16_t opcode = req->command_set << 8 | req->command, rc;
	struct sim_log_entry scratch, *log = &scratch;
	struct sim_fabric *sim = priv;
	struct sim_fault *fault;
	struct sim_switch *s;
	enum sim_reach reach;
	size_t out_size = 0;
	bool primary;
	int sw;

	(void)ep;

	if (sim->nlog < SIM_LOG_MAX)
		log = &sim->log[sim->nlog];
	sim->nlog++;
	sim->handled++;
	memset(log, 0, sizeof(*log));
	log->seq = req->seq;
	log->opcode = opcode;
	log->sw = -1;
	log->payload_size = req->payload_size;
	if (req->payload)
		memcpy(log->payload, req->payload,
		       req->payload_size < SIM_LOG_PAYLOAD ?
		       req->payload_size : SIM_LOG_PAYLOAD);

	log->matched = sim_match(sim, req->ti, &log->path);
	if (!log->matched) {
		log->reach = SIM_HOP_UNKNOWN;
		sim->unmatched++;
		sim_reply(rsp, log, RC_UNSUPPORTED, NULL, 0);
		return;
	}

	reach = sim_route(sim, &log->path, &sw);
	log->reach = reach;
	log->sw = sw;
	switch (reach) {
	case SIM_REACHED:
		break;
	case SIM_NO_RETURN:
		if (sw >= 0)
			break;		/* carried out; the reply is lost */
		sim_no_reply(sim, rsp);
		return;
	case SIM_OVER_LIMIT:
		sim->over_limit++;
		sim_reply(rsp, log, RC_UNSUPPORTED, NULL, 0);
		return;
	case SIM_GATED:
		sim->gated++;
		sim_reply(rsp, log, RC_UNSUPPORTED, NULL, 0);
		return;
	case SIM_NO_PORT:
	case SIM_NO_ENTRY:
		sim->invalid++;
		sim_reply(rsp, log, RC_INVALID_INPUT, NULL, 0);
		return;
	case SIM_DROPPED:
		sim_no_reply(sim, rsp);
		return;
	default:
		sim->unmatched++;
		sim_reply(rsp, log, RC_UNSUPPORTED, NULL, 0);
		return;
	}

	/*
	 * At the switch. "A PBR device shall accept only the following
	 * commands from an FM that is not registered as the primary FM ...
	 * All other commands shall fail with Unsupported Request."
	 */
	s = &sim->sw[sw];
	primary = sim_is_primary(sim, s);
	if (!primary) {
		bool open = false;

		for (int i = 0; i < SIM_NOPEN; i++)
			open |= sim_opcodes[i] == opcode;
		if (!open) {
			s->refused++;
			if (reach == SIM_NO_RETURN)
				sim_no_reply(sim, rsp);
			else
				sim_reply(rsp, log, RC_UNSUPPORTED, NULL, 0);
			return;
		}
	}

	fault = sim_fault_due(sim, sw, opcode);
	if (fault && fault->action == SIM_FAULT_DROP) {
		sim_no_reply(sim, rsp);
		return;
	}
	if (fault && fault->action == SIM_FAULT_RC) {
		if (reach == SIM_NO_RETURN)
			sim_no_reply(sim, rsp);
		else
			sim_reply(rsp, log, fault->rc, NULL, 0);
		return;
	}

	s->requests++;
	memset(sim->rsp, 0, sizeof(sim->rsp));
	rc = sim_command(sim, s, primary, opcode, req->payload,
			 req->payload_size, &out_size);
	if (reach == SIM_NO_RETURN || fault)
		sim_no_reply(sim, rsp);
	else
		sim_reply(rsp, log, rc, sim->rsp, out_size);
}

struct sim_fabric *sim_new(struct cxlmi_endpoint *ep,
			   const uint8_t fm_uuid[16])
{
	struct sim_fabric *sim = calloc(1, sizeof(*sim));

	if (!sim)
		return NULL;
	sim->ep = ep;
	memcpy(sim->fm_uuid, fm_uuid, sizeof(sim->fm_uuid));
	if (cxlmi_mock_set_handler(ep, sim_handle, sim)) {
		free(sim);
		return NULL;
	}
	return sim;
}

void sim_free(struct sim_fabric *sim)
{
	if (!sim)
		return;
	cxlmi_mock_set_handler(sim->ep, NULL, NULL);
	free(sim);
}

void sim_set_fm(struct sim_fabric *sim, const uint8_t fm_uuid[16])
{
	memcpy(sim->fm_uuid, fm_uuid, sizeof(sim->fm_uuid));
}

int sim_add_switch(struct sim_fabric *sim, uint64_t serial)
{
	struct sim_switch *s;

	if (sim->nsw == SIM_MAX_SWITCHES)
		return -1;
	s = &sim->sw[sim->nsw];
	memset(s, 0, sizeof(*s));
	s->vendor = 0x8086;
	s->device = 0x0d93;
	s->serial = serial;
	s->msg_size = 10;	/* 1024 bytes, the most there is */
	s->pid = SIM_PID_NONE;
	s->primary_pid = SIM_PID_NONE;
	s->secondary_pid = SIM_PID_NONE;
	s->ndrts = 1;		/* "This value shall be greater than 0" */
	return sim->nsw++;
}

struct sim_port *sim_add_port(struct sim_fabric *sim, int sw, uint8_t num,
			      enum sim_port_type type)
{
	struct sim_switch *s = sim_sw(sim, sw);
	struct sim_port *p;

	if (!s || s->nports == SIM_MAX_PORTS || find_port(s, num))
		return NULL;
	p = &s->port[s->nports++];
	memset(p, 0, sizeof(*p));
	p->num = num;
	p->type = type;
	p->pid = SIM_PID_NONE;
	p->peer_sw = -1;
	return p;
}

struct sim_port *sim_port(struct sim_fabric *sim, int sw, uint8_t num)
{
	struct sim_switch *s = sim_sw(sim, sw);

	if (!s)
		return NULL;
	for (int i = 0; i < s->nports; i++)
		if (s->port[i].num == num)
			return &s->port[i];
	return NULL;
}

int sim_link(struct sim_fabric *sim, int a, uint8_t pa, int b, uint8_t pb)
{
	struct sim_port *p = sim_port(sim, a, pa), *q = sim_port(sim, b, pb);

	if (!p || !q || p == q || p->type != SIM_PORT_FABRIC ||
	    q->type != SIM_PORT_FABRIC || p->peer_sw >= 0 || q->peer_sw >= 0)
		return -1;
	p->peer_sw = b;
	p->peer_port = pb;
	q->peer_sw = a;
	q->peer_port = pa;
	p->up = q->up = true;
	sim_vdms(sim);
	return 0;
}

void sim_link_set(struct sim_fabric *sim, int sw, uint8_t num, bool up)
{
	struct sim_port *p = sim_port(sim, sw, num), *q;

	if (!p || p->peer_sw < 0)
		return;
	q = sim_port(sim, p->peer_sw, p->peer_port);
	p->up = up;
	if (q)
		q->up = up;
	sim_vdms(sim);
}

void sim_own(struct sim_fabric *sim, int sw, uint16_t pid, uint16_t fm_pid,
	     const uint8_t *fm_uuid)
{
	struct sim_switch *s = sim_sw(sim, sw);

	if (!s)
		return;
	s->pid = pid & 0x0fff;
	s->primary_pid = fm_pid & 0x0fff;
	memset(s->primary_uuid, 0, sizeof(s->primary_uuid));
	if (s->primary_pid != SIM_PID_NONE && fm_uuid)
		memcpy(s->primary_uuid, fm_uuid, sizeof(s->primary_uuid));
	sim_vdms(sim);
}

void sim_port_pid(struct sim_fabric *sim, int sw, uint8_t num, uint16_t pid)
{
	struct sim_port *p = sim_port(sim, sw, num);

	if (!p)
		return;
	p->pid = pid & 0x0fff;
	sim_vdms(sim);
}

int sim_set_drts(struct sim_fabric *sim, int sw, int ndrts)
{
	struct sim_switch *s = sim_sw(sim, sw);

	if (!s || ndrts < 1 || ndrts > SIM_MAX_DRTS)
		return -1;
	for (int i = 0; i < s->nports; i++)
		if (s->port[i].drt >= ndrts)
			return -1;
	s->ndrts = ndrts;
	return 0;
}

int sim_port_drt(struct sim_fabric *sim, int sw, uint8_t num, int drt)
{
	struct sim_switch *s = sim_sw(sim, sw);
	struct sim_port *p = sim_port(sim, sw, num);

	if (!s || !p || drt < 0 || drt >= s->ndrts)
		return -1;
	p->drt = drt;
	return 0;
}

int sim_drt_set(struct sim_fabric *sim, int sw, int drt, uint16_t dpid,
		uint8_t type, uint8_t target)
{
	struct sim_switch *s = sim_sw(sim, sw);

	if (!s || drt < 0 || drt >= s->ndrts || dpid >= SIM_DRT_ENTRIES ||
	    type > SIM_DRT_RGT)
		return -1;
	s->drt[drt][dpid].type = type;
	s->drt[drt][dpid].target = target;
	/* a PID that was routed once stays one that is looked for */
	sim->routed[dpid / 64] |= 1ULL << (dpid % 64);
	return 0;
}

int sim_fault(struct sim_fabric *sim, int sw, uint16_t opcode,
	      unsigned int nth, enum sim_fault_action action, uint16_t rc)
{
	for (int i = 0; i < SIM_MAX_FAULTS; i++) {
		struct sim_fault *f = &sim->fault[i];

		if (f->set)
			continue;
		f->set = true;
		f->sw = sw;
		f->opcode = opcode;
		f->nth = nth ? nth : 1;
		f->seen = 0;
		f->action = action;
		f->rc = rc;
		return 0;
	}
	return -1;
}

const struct sim_log_entry *sim_last(const struct sim_fabric *sim)
{
	if (!sim->nlog || sim->nlog > SIM_LOG_MAX)
		return NULL;
	return &sim->log[sim->nlog - 1];
}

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
 * - Get DRT and Set DRT of a table the switch has not, or of entries past
 *   the 4096 a table has, fail with Invalid Input, and so does a Set DRT
 *   with an entry of the reserved Entry Type 11b: none of its entries is
 *   written then. The reserved bits of an entry are not looked at, a
 *   Routing Target is not checked to be a port the switch has, and the
 *   Associated RGT Index of a switch with no RGT is 0.
 * - An RGT has SIM_RGT_ENTRIES entries: no command says how many. Get RGT
 *   and Set RGT of an RGT the switch has not, or of entries past those,
 *   fail with Invalid Input, and so does a Set RGT with an entry whose
 *   Highest Primary Entry is above its Highest Valid Entry, or whose
 *   Dynamic Routing Mode is reserved (011b to 101b: 100b is not listed in
 *   Table 7-137 either) or one Identify PBR Switch does not say is
 *   supported: none of its entries is written then. The Mix Setting and
 *   the Egress Ports are not checked. A switch with no RGT answers both
 *   Unsupported, as one does Set RGT if its CEL leaves it out.
 * - A message that a DRT entry sends to an RGT entry goes out Egress
 *   Port[0], as one that "require[s] static routing" does (Section
 *   7.7.6.3): which of the others a dynamic one would take is not
 *   modelled. An RGT index past the entries of the RGT is no route.
 * - A switch takes a request whose Message Payload is no longer than its
 *   Maximum Supported Message Size (Identify), and answers Invalid Payload
 *   Length for a longer one, as Table 8-216 has it; so does a switch that
 *   is asked to tunnel one, the Fabric Crawl Out being a request to it:
 *   6 bytes (Table 7-115) and the 12 of a CCI message header a hop. Its
 *   Response Message Limit is what a test gives it (rsp_size), as its
 *   Maximum Supported Message Size is (msg_size), and neither is read or
 *   set by a command (0003h and 0004h are not modelled): "the component
 *   shall limit the output payload size of commands with variably sized
 *   outputs" to it (Section 8.2.10.1.3), and nothing says how for a
 *   command that is asked for a number of entries. Here a response that
 *   would be longer, at the switch that answers or with the 4 bytes of
 *   Table 7-116 and a CCI message header at one that tunnelled the
 *   request, is Invalid Input in its place. Such requests are counted
 *   (over_size). A switch is made with 2^10 bytes for both, the most
 *   there is; an FM that does not know better holds to 2^8, the least,
 *   and a test of how it does gives the switches that.
 * - With fm_route set, a reply along a hop by PID needs the PID of the FM
 *   routed back to the first switch as well, by the switch that answers.
 *   Nothing in the text has a reply go by that PID: it is for a test of
 *   the entries an FM writes for its own PID, which nothing else here
 *   would miss.
 * - A switch has the four event logs 00h to 03h and no Dynamic Capacity
 *   Event Log: Get Event Records and Clear Event Records of any other fail
 *   with Invalid Input. A log holds SIM_MAX_EVENTS records and a Get Event
 *   Records returns SIM_EVENTS_PAGE of them at most, whatever would fit.
 *   The handles of each log of each switch count up from 1, so two
 *   switches give the same handles. A Clear Event Records with no handle
 *   and without Clear All Events, or with a reserved flag, fails with
 *   Invalid Input. A record has no timestamp (0).
 * - Configure PID Assignment is carried out whole or not at all: if one
 *   entry of its PID Assignment List is refused, none is assigned or
 *   cleared. Besides the two conditions the specification gives for
 *   Invalid Input (a target that is invalid, which here is a Target ID the
 *   switch has not or another Instance ID than 0, and a PID that another
 *   target of the switch has), a reserved Operation, the PID FFFh in an
 *   Assign PID, and one PID for two targets of the same list are refused
 *   with it. Two Fabric Ports are not let share a PID either, though "a
 *   fabric port may be assigned one PID that can be shared among multiple
 *   fabric ports" (Section 7.7.13.4): the text of the command has no such
 *   exception. A PID is not compared with the PID of the switch itself.
 *   Assigning a target the PID it has succeeds. A Clear PID does not look
 *   at the PID of an entry. Reserved bits are not looked at. A test can
 *   give a switch targets that are not ports (sim_add_target()): a second
 *   PID of a port, or one of a reserved type. They are listed after the
 *   ports and take any PID but FFFh, with no check of who else has it.
 * - A switch has the VCSs a test gives it. Identify Switch Device counts
 *   them as its Number of VCSs, and a vPPB as bound when its Binding
 *   Status is 02h, 03h or 04h. Get Virtual CXL Switch Info gives a VCS
 *   "min(vPPB List Limit, Number of vPPBs)" entries (Table 7-34) whatever
 *   Start vPPB is, those past the last vPPB as zeros. vPPB 0 of a
 *   Downstream ES VCS, its vUSP, reads Bound PID (04h) with the PID the VCS
 *   is bound to, and Unbound while it is bound to none: Table 7-34 has
 *   the Bound PID as the "PID of the bound vPPB, as defined in Section
 *   7.7.12.3", and nothing says what the vUSP reads.
 * - Get PID Binding (5705h) of a VCS the switch has not, or that is not
 *   enabled, fails with Invalid Input. Of a Downstream ES VCS, one whose
 *   USP ID is a Fabric Port, it gives what the VCS is bound to whatever
 *   Target vPPB is. Table 7-125 has that field "Reserved when the binding
 *   target is a Host ES VCS", where Table 7-127 of Configure PID Binding
 *   has it "Reserved when the binding target is a Downstream ES VCS": a
 *   Downstream ES VCS is bound whole, by its vUSP, so the latter is how it
 *   is read here. Of any other VCS it gives the Bound PID of the vPPB that
 *   Target vPPB names, FFFh if that is bound to no PID, with no latency or
 *   bandwidth ("Valid only when the binding target is a Downstream ES
 *   VCS"), and Invalid Input for a vPPB the VCS has not. It is answered at
 *   once: its Command Effect, Background Operation, is not modelled, and a
 *   test has it answered otherwise with a fault.
 * - Configure PID Binding (5706h) of a VCS the switch has not, or that is
 *   not enabled, or with a reserved Operation, fails with Invalid Input.
 *   Of a Downstream ES VCS it binds the VCS whole, whatever Target vPPB is
 *   (as Get PID Binding reads it), with the latency and bandwidth of the
 *   request; of another VCS it binds the vPPB Target vPPB names (Bound PID,
 *   04h). A Bind of what is bound already, an Unbind of what is not bound
 *   to the PID of the request, a Bind to the PID FFFh, and one of vPPB 0
 *   of a VCS that is not a Downstream ES VCS (its vUSP) fail with Invalid
 *   Input: the text gives no rule for any of them. Unbind clears the
 *   latency and bandwidth. With pid_bg set the switch runs it in the
 *   background, one at a time (Busy for another meanwhile); the checks
 *   are then made when it is carried out, and a refusal is the Return
 *   Code Background Operation Status gives. Background Operation Status
 *   reports the last command that ran so, and none (all zero) before the
 *   first.
 * - Bind vPPB (5201h) is carried out at once and answered Success, not in
 *   the background ("All binding operations are executed as background
 *   commands", Section 7.6.7.2.2, and Success is one of its return codes).
 *   It binds a vPPB other than vPPB 0 of an enabled VCS that is unbound to
 *   a Downstream Edge Port no vPPB of the switch is bound to (Binding
 *   Status 02h, or 03h with an LD ID other than FFFFh); anything else is
 *   Invalid Input, as is a VCS the switch has not. No event record is
 *   made.
 * - A reset of a switch (sim_reset()) leaves it as one that no FM has
 *   managed: no PID, no primary or secondary FM, no PID on any target, no
 *   valid entry in any DRT and no VCS bound to a PID, which is what an FM
 *   sets of it (Sections 7.7.12.2 and 7.7.12.3). Its ports, links, VCSs
 *   and the vPPBs that are bound to a port are as they were, and so are
 *   its event logs. The text says nothing of what a reset keeps.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pbr-sim.h"

/* CXL-defined Command Return Codes, Table 8-208 */
#define RC_SUCCESS		0x0000
#define RC_BACKGROUND		0x0001
#define RC_INVALID_INPUT	0x0002
#define RC_UNSUPPORTED		0x0003
#define RC_BUSY			0x0006
#define RC_INVALID_HANDLE	0x000e
#define RC_INVALID_PAYLOAD_LEN	0x0016
#define RC_INVALID_LOG		0x0017

/* sim_walk() */
#define WALK_NO_ENTRY	(-1)
#define WALK_DROPPED	(-2)

/*
 * What a hop adds to a Message Payload: the request is the Management
 * Command of a Fabric Crawl Out, at 6h of its payload (Table 7-115), and
 * the response its Response Message, at 4h (Table 7-116), each with the 12
 * bytes of a CCI message header (Figure 7-19)
 */
#define SIM_HOP_REQUEST		(0x6 + 12)
#define SIM_HOP_RESPONSE	(0x4 + 12)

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
	0x5704,		/* Configure PID Assignment */
	0x5705,		/* Get PID Binding */
	0x5707,		/* Get Table Descriptors */
	0x5100,		/* Identify Switch Device */
	0x5101,		/* Get Physical Port State */
	0x5200,		/* Get Virtual CXL Switch Info */
	0x5708,		/* Get DRT */
	0x5709,		/* Set DRT */
	0x0100,		/* Get Event Records */
	0x0101,		/* Clear Event Records */
	0x5706,		/* Configure PID Binding */
	0x0002,		/* Background Operation Status */
	0x5201,		/* Bind vPPB */
	0x570a,		/* Get RGT: of a switch with RGTs */
	0x570b,		/* Set RGT: of one with RGTs, but for no_set_rgt */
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

static uint64_t get64(const uint8_t *p)
{
	return get32(p) | (uint64_t)get32(p + 4) << 32;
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
			lp->dev_type = s->dev_type;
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

/*
 * The ports switch @s sends a message out by entry @e of DRT @drt, into
 * @ports (room for SIM_RGT_PORTS): how many, 0 for none. Those of an RGT
 * entry are its valid Egress Ports, Egress Port[0] first.
 */
static int entry_ports(const struct sim_switch *s, int drt,
		       const struct sim_drt_entry *e, uint8_t *ports)
{
	const struct sim_rgt_entry *r;
	int n;

	if (e->type == SIM_DRT_PORT) {
		ports[0] = e->target;
		return 1;
	}
	if (e->type != SIM_DRT_RGT || !s->nrgts ||
	    e->target >= SIM_RGT_ENTRIES)
		return 0;
	r = &s->rgt[s->drt_rgt[drt]][e->target];
	n = (r->valid & 0x7) + 1;
	memcpy(ports, r->port, n);
	return n;
}

/*
 * The port switch @s sends a message out by entry @e of DRT @drt: the only
 * one, or Egress Port[0] of an RGT entry. -1 for none.
 */
static int entry_port(const struct sim_switch *s, int drt,
		      const struct sim_drt_entry *e)
{
	uint8_t ports[SIM_RGT_PORTS];

	return entry_ports(s, drt, e, ports) ? ports[0] : -1;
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
		int port;

		/* its own PID, in a message that came in a port */
		if (n && s->pid == dpid)
			return cur;
		port = entry_port(s, drt, e);
		if (port < 0)
			return n ? WALK_DROPPED : WALK_NO_ENTRY;
		out = find_port(s, port);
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

static bool walk_to_fm(const struct sim_fabric *sim, int from);

/*
 * sim_route(), with the switches on the way in @at: at[i] is the one that
 * is asked to make hop i, and the last is the one the request reaches
 */
static enum sim_reach route_hops(const struct sim_fabric *sim,
				 const struct fmd_path *path, int *at, int *swp)
{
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
		    sim_walk(sim, at[j + 1], s->pid) != at[j] ||
		    (sim->fm_route && !walk_to_fm(sim, at[j + 1]))) {
			reach = SIM_NO_RETURN;
			break;
		}
	}
	if (swp)
		*swp = sw;
	return reach;
}

enum sim_reach sim_route(const struct sim_fabric *sim,
			 const struct fmd_path *path, int *swp)
{
	int at[CXLMI_TUNNEL_MAX_HOPS + 1] = { 0 };

	return route_hops(sim, path, at, swp);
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

/* whether the CEL of @s lists @opcode, for its primary FM */
static bool cel_lists(const struct sim_switch *s, uint16_t opcode)
{
	if (opcode == 0x570a || opcode == 0x570b)
		return s->nrgts && !(opcode == 0x570b && s->no_set_rgt);
	return true;
}

/*
 * The commands the CEL of switch @s has for the FM that asks, into
 * @opcodes (room for SIM_NOPCODES) if that is not NULL: how many
 */
static size_t cel_entries(const struct sim_switch *s, bool primary,
			  uint16_t *opcodes)
{
	size_t n = 0;

	for (size_t i = 0; i < (primary ? SIM_NOPCODES : SIM_NOPEN); i++) {
		if (!cel_lists(s, sim_opcodes[i]))
			continue;
		if (opcodes)
			opcodes[n] = sim_opcodes[i];
		n++;
	}
	return n;
}

/*
 * Get Supported Logs (0400h): Tables 8-249 and 8-250. "A PBR device shall
 * only advertise support for the CEL" to an FM that is not its primary FM;
 * the simulator has no other log for its primary FM either.
 */
static uint16_t cmd_supported_logs(const struct sim_switch *s, bool primary,
				   uint8_t *out, size_t *out_size)
{
	put16(out + 0x00, 1);		/* Number of Supported Log Entries */
	memcpy(out + 0x08, cel_uuid, 0x10);		/* Log Identifier */
	/* Log Size */
	put32(out + 0x18, 4 * cel_entries(s, primary, NULL));
	*out_size = 0x08 + 0x14;
	return RC_SUCCESS;
}

/*
 * Get Log (0401h): Tables 8-251 and 8-252, of the CEL, whose entries are
 * an Opcode and a Command Effect of 2 bytes each (Table 8-254). No command
 * is given an effect bit here.
 */
static uint16_t cmd_get_log(const struct sim_switch *s, bool primary,
			    const uint8_t *in, size_t in_size, uint8_t *out,
			    size_t *out_size)
{
	uint16_t opcodes[SIM_NOPCODES];
	size_t n = cel_entries(s, primary, opcodes), size = 4 * n;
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
	for (size_t i = 0; i < n; i++)
		put16(cel + 4 * i, opcodes[i]);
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
	out[0x9] = s->nrgts;		/* Number of RGTs */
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
		/* Bits[11:0] PID, Bits[15:12] Device Type */
		put16(b + 0x02, (p->lp.pid & 0x0fff) |
				(p->lp.dev_type & 0xf) << 12);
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
	/* the targets that are not ports, after them */
	for (unsigned int i = start > (unsigned int)s->nports ?
			      start - (unsigned int)s->nports : 0;
	     start + n >= (unsigned int)s->nports &&
	     i < (unsigned int)s->ntargets && n < max; i++, n++) {
		const struct sim_target *x = &s->target[i];
		uint8_t *t = out + 0x4 + n * 0x8;

		put16(t + 0x0, x->id);
		t[0x2] = x->type & 0x7;
		t[0x3] = x->instance;
		t[0x4] = 0;
		t[0x5] = x->port;
		put16(t + 0x6, x->pid);
	}
	/* Total Number of Targets */
	put16(out + 0x0, (unsigned int)(s->nports + s->ntargets));
	put16(out + 0x2, n);			/* Number of Targets */
	*out_size = 0x4 + n * 0x8;
	return RC_SUCCESS;
}

/*
 * Configure PID Assignment (5704h): Tables 7-123 and 7-124. It has no
 * output payload. "This command does not update the corresponding DRT
 * entries for assigned or cleared PIDs": no table is touched. It "shall
 * return Invalid Input" if a "specified target is invalid" or a "PID has
 * already been assigned to another target within the switch".
 */
/* The target that is not a port with the Target ID @id and @instance */
static struct sim_target *sim_target_find(struct sim_switch *s, unsigned int id,
					  unsigned int instance)
{
	for (int i = 0; i < s->ntargets; i++)
		if (s->target[i].id == id && s->target[i].instance == instance)
			return &s->target[i];
	return NULL;
}

static uint16_t cmd_pid_assign(struct sim_fabric *sim, struct sim_switch *s,
			       const uint8_t *in, size_t in_size)
{
	unsigned int op, n;

	if (in_size < 0x4)
		return RC_INVALID_PAYLOAD_LEN;
	op = in[0x0] & 0x7;			/* Operation, Bits[2:0] */
	n = get16(in + 0x2);			/* Number of Targets */
	if (in_size != 0x4 + 5 * (size_t)n)
		return RC_INVALID_PAYLOAD_LEN;
	if (op > 1)				/* "reserved" */
		return RC_INVALID_INPUT;
	for (unsigned int i = 0; i < n; i++) {
		const uint8_t *e = in + 0x4 + 5 * i;
		unsigned int pid = get16(e + 0x0) & 0x0fff;	/* PID */
		unsigned int target = get16(e + 0x2);		/* Target ID */

		/*
		 * Instance ID: a port is one target, with one PID. A
		 * target that is not a port is named by both (sim_add_target()).
		 */
		if (sim_target_find(s, target, e[0x4])) {
			if (!op && pid == SIM_PID_NONE)
				return RC_INVALID_INPUT;
			continue;
		}
		if (target >= (unsigned int)s->nports || e[0x4])
			return RC_INVALID_INPUT;
		if (op)
			continue;
		if (pid == SIM_PID_NONE)
			return RC_INVALID_INPUT;
		for (unsigned int j = 0; j < (unsigned int)s->nports; j++)
			if (j != target && s->port[j].pid == pid)
				return RC_INVALID_INPUT;
		for (unsigned int k = 0; k < i; k++) {
			const uint8_t *o = in + 0x4 + 5 * k;

			if (get16(o + 0x2) != target &&
			    (get16(o + 0x0) & 0x0fff) == pid)
				return RC_INVALID_INPUT;
		}
	}
	for (unsigned int i = 0; i < n; i++) {
		const uint8_t *e = in + 0x4 + 5 * i;
		struct sim_target *x = sim_target_find(s, get16(e + 0x2), e[0x4]);
		uint16_t pid = op ? SIM_PID_NONE : get16(e + 0x0) & 0x0fff;

		if (x)
			x->pid = pid;
		else
			s->port[get16(e + 0x2)].pid = pid;
	}
	s->pid_assigns++;
	/* the far end of a link is sent the PID its port has now */
	sim_vdms(sim);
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
	/* then the RGTs, Table Type 01b: a port uses that of its DRT */
	for (unsigned int i = start > s->ndrts ? start - s->ndrts : 0;
	     i < s->nrgts && n < max; i++, n++) {
		uint8_t *d = out + 0x4 + n * 0x27;

		d[0x0] = 1;			/* Table Type: RGT */
		put16(d + 0x1, i);		/* Table Index */
		for (int j = 0; j < s->nports; j++)
			if (s->drt_rgt[s->port[j].drt] == i)
				d[0x3 + s->port[j].num / 8] |=
					1 << (s->port[j].num % 8);
	}
	put16(out + 0x0, start);		/* Start Index */
	put16(out + 0x2, n);			/* Number of Descriptors */
	*out_size = 0x4 + n * 0x27;
	return RC_SUCCESS;
}

/* VCS @id of @s, NULL if it has none */
static const struct sim_vcs *find_vcs(const struct sim_switch *s, uint8_t id)
{
	for (int i = 0; i < s->nvcs; i++) {
		if (s->vcs[i].id == id)
			return &s->vcs[i];
	}
	return NULL;
}

/* its USP ID is a Fabric Port: "fabric physical Port ID of a Downstream ES
 * VCS" (Table 7-34) */
static bool vcs_ds_es(const struct sim_switch *s, const struct sim_vcs *v)
{
	const struct sim_port *p = find_port(s, v->usp);

	return p && p->type == SIM_PORT_FABRIC;
}

/* vPPB @i of @v as it reads: see the top of this file for the vUSP */
static struct sim_vppb vcs_vppb(const struct sim_switch *s,
				const struct sim_vcs *v, int i)
{
	struct sim_vppb b = v->vppb[i];

	if (!i && vcs_ds_es(s, v)) {
		memset(&b, 0, sizeof(b));
		if (v->bound_pid != SIM_PID_NONE) {
			b.status = 0x04;
			b.pid = v->bound_pid;
		}
	}
	return b;
}

/*
 * Identify Switch Device (5100h): Table 7-18. A switch has the ports it
 * was given, all of them enabled, and the VCSs it was given.
 */
static uint16_t cmd_identify_sw(const struct sim_switch *s, uint8_t *out,
				size_t *out_size)
{
	unsigned int vppbs = 0, bound = 0;

	out[0x00] = 0;			/* Ingress Port ID */
	out[0x02] = s->nports;		/* Number of Physical Ports */
	out[0x03] = s->nvcs;		/* Number of VCSs */
	/* Active Port Bitmask: "the least significant bit corresponding to
	 * Port 0" */
	for (int i = 0; i < s->nports; i++)
		out[0x04 + s->port[i].num / 8] |= 1 << (s->port[i].num % 8);
	/* Active VCS Bitmask: "whether a VCS is enabled (1) or disabled (0)" */
	for (int i = 0; i < s->nvcs; i++) {
		const struct sim_vcs *v = &s->vcs[i];

		if (v->enabled)
			out[0x24 + v->id / 8] |= 1 << (v->id % 8);
		vppbs += (unsigned int)v->nvppbs;
		for (int k = 0; k < v->nvppbs; k++)
			bound += vcs_vppb(s, v, k).status >= 0x02;
	}
	put16(out + 0x44, vppbs);	/* Total Number of vPPBs */
	put16(out + 0x46, bound);	/* Number of Bound vPPBs */
	/* Number of HDM Decoders at 48h: none */
	*out_size = 0x49;
	return RC_SUCCESS;
}

/*
 * Get Physical Port State (5101h): Tables 7-19, 7-20 and 7-21. A Fabric
 * Port is in the state 5h, with a PBR component on it and its link in L0
 * while its link is up; a Host Edge Port is a USP (4h) and a Downstream
 * Edge Port a DSP (3h), neither with anything on it.
 */
static uint16_t cmd_port_state(const struct sim_switch *s, const uint8_t *in,
			       size_t in_size, uint8_t *out, size_t *out_size)
{
	unsigned int n;

	if (in_size < 1 || in_size != 1 + (size_t)in[0x0])
		return RC_INVALID_PAYLOAD_LEN;
	n = in[0x0];				/* Number of Ports */
	for (unsigned int i = 0; i < n; i++) {
		const struct sim_port *p = find_port(s, in[0x1 + i]);
		uint8_t *b = out + 0x4 + i * 0x10;
		bool up = port_linked(p);

		b[0x0] = in[0x1 + i];		/* Port ID */
		if (!p) {
			/* "Fh = Invalid Port_ID; all subsequent field values
			 * are undefined" */
			b[0x1] = 0xf;
			continue;
		}
		/* Bits[3:0]: Current Port Configuration State */
		b[0x1] = p->type == SIM_PORT_FABRIC ? 0x5 :
			 p->type == SIM_PORT_HOST_EDGE ? 0x4 : 0x3;
		b[0x2] = 0;			/* Connected Device Mode */
		/* Connected Device Type: "06h = PBR component" */
		b[0x4] = up ? 0x06 : 0x00;
		/* Supported CXL Modes: Bit[2] 256B Flit, Bit[4] PBR Capable */
		b[0x5] = p->type == SIM_PORT_FABRIC ? 0x14 : 0x04;
		b[0x6] = 0x10;			/* Maximum Link Width: x16 */
		b[0x7] = up ? 0x10 : 0;		/* Negotiated Link Width */
		b[0x8] = 0x3f;			/* Supported Link Speeds Vector */
		b[0x9] = 6;			/* Max Link Speed */
		b[0xa] = up ? 6 : 0;		/* Current Link Speed */
		b[0xb] = up ? 0x04 : 0x00;	/* LTSSM State: L0, or Detect */
		b[0xc] = 0;			/* First Negotiated Lane Number */
		/* Link State Flags, Bit[2]: Port Presence Pin State */
		put16(b + 0xd, up ? 1 << 2 : 0);
		b[0xf] = 0;			/* Supported LD Count */
	}
	out[0x0] = n;				/* Number of Ports */
	*out_size = 0x4 + n * 0x10;
	return RC_SUCCESS;
}

/*
 * Get Virtual CXL Switch Info (5200h): Tables 7-32, 7-33 and 7-34. A VCS
 * the switch has not is "FFh = Invalid VCS ID; all subsequent field values
 * are invalid": a block of the four bytes before the vPPB list, with no
 * vPPB. One it has is followed by "min(vPPB List Limit, Number of vPPBs)"
 * entries of 4 bytes, from vPPB[Start vPPB] on.
 */
static uint16_t cmd_vcs_info(const struct sim_switch *s, const uint8_t *in,
			     size_t in_size, uint8_t *out, size_t *out_size)
{
	unsigned int n, start, limit;
	uint8_t *b = out + 0x4;

	if (in_size < 3 || in_size != 3 + (size_t)in[0x2])
		return RC_INVALID_PAYLOAD_LEN;
	/* vPPB List Limit and Number of VCSs "shall have a minimum value of
	 * 1" */
	if (!in[0x1] || !in[0x2])
		return RC_INVALID_INPUT;
	start = in[0x0];			/* Start vPPB */
	limit = in[0x1];			/* vPPB List Limit */
	n = in[0x2];				/* Number of VCSs */
	for (unsigned int i = 0; i < n; i++) {
		const struct sim_vcs *v = find_vcs(s, in[0x3 + i]);
		unsigned int count;

		b[0x0] = in[0x3 + i];		/* Virtual CXL Switch ID */
		if (!v) {
			b[0x1] = 0xff;		/* VCS State */
			b[0x2] = 0;		/* USP ID */
			b[0x3] = 0;		/* Number of vPPBs */
			b += 0x4;
			continue;
		}
		b[0x1] = v->enabled ? 0x01 : 0x00;
		b[0x2] = v->usp;
		b[0x3] = v->nvppbs;
		b += 0x4;
		count = limit < (unsigned int)v->nvppbs ?
			limit : (unsigned int)v->nvppbs;
		for (unsigned int k = 0; k < count; k++, b += 0x4) {
			struct sim_vppb x;

			memset(b, 0, 0x4);
			if (start + k >= (unsigned int)v->nvppbs)
				continue;
			x = vcs_vppb(s, v, (int)(start + k));
			b[0x0] = x.status;	/* Binding Status */
			if (x.status == 0x04) {
				/* Bits[11:0]: Bound PID */
				put16(b + 0x1, x.pid & 0x0fff);
			} else {
				/* Bound Port ID, "Valid only when Binding
				 * Status is 02h or 03h"; Bound LD ID, valid
				 * for 03h, "otherwise, the value is FFh" */
				b[0x1] = x.status >= 0x02 ? x.port : 0;
				b[0x2] = x.status == 0x03 ? x.ld : 0xff;
			}
		}
	}
	out[0x0] = n;				/* Number of VCSs */
	*out_size = (size_t)(b - out);
	return RC_SUCCESS;
}

/*
 * Get PID Binding (5705h): Tables 7-125 and 7-126. What a Downstream ES
 * VCS is bound to, or a vPPB of another VCS: see the top of this file.
 */
static uint16_t cmd_pid_binding(struct sim_switch *s, const uint8_t *in,
				size_t in_size, uint8_t *out, size_t *out_size)
{
	const struct sim_vcs *v;

	if (in_size != 0x2)
		return RC_INVALID_PAYLOAD_LEN;
	v = find_vcs(s, in[0x0]);		/* Target VCS */
	if (!v || !v->enabled)
		return RC_INVALID_INPUT;
	if (vcs_ds_es(s, v)) {
		/* PID of the remote binding target, "FFFh if unbound" */
		put16(out + 0x00, v->bound_pid & 0x0fff);
		if (v->bound_pid != SIM_PID_NONE) {
			/* Latency Entry Base Unit, Latency Entry */
			put64(out + 0x04, v->lat_base);
			put16(out + 0x0c, v->lat);
			/* BW Entry Base Unit, BW Entry */
			put64(out + 0x0e, v->bw_base);
			put16(out + 0x16, v->bw);
		}
	} else {
		struct sim_vppb x;

		if (in[0x1] >= v->nvppbs)	/* Target vPPB */
			return RC_INVALID_INPUT;
		x = v->vppb[in[0x1]];
		put16(out + 0x00, x.status == 0x04 ? x.pid & 0x0fff :
						     SIM_PID_NONE);
	}
	s->binding_reads++;
	*out_size = 0x18;
	return RC_SUCCESS;
}

/* What a Configure PID Binding @in (Table 7-127), checked, does to @s */
static uint16_t pid_binding_apply(struct sim_switch *s, const uint8_t *in)
{
	uint8_t op = in[0x0] & 0x7;		/* Bits[2:0] Operation */
	uint16_t pid = get16(in + 0x4) & 0x0fff;	/* PID, Bits[11:0] */
	struct sim_vcs *v = (struct sim_vcs *)find_vcs(s, in[0x1]);
	struct sim_vppb *x;

	if (op > 1 || !v || !v->enabled)
		return RC_INVALID_INPUT;
	if (vcs_ds_es(s, v)) {
		/* Target vPPB: "Reserved when the binding target is a
		 * Downstream ES VCS" */
		if (op == 0) {
			if (v->bound_pid != SIM_PID_NONE || pid == SIM_PID_NONE)
				return RC_INVALID_INPUT;
			v->bound_pid = pid;
			v->lat_base = get64(in + 0x08);	/* Latency Entry Base Unit */
			v->lat = get16(in + 0x10);	/* Latency Entry */
			v->bw_base = get64(in + 0x12);	/* BW Entry Base Unit */
			v->bw = get16(in + 0x1a);	/* BW Entry */
		} else {
			if (v->bound_pid != pid)
				return RC_INVALID_INPUT;
			v->bound_pid = SIM_PID_NONE;
			v->lat_base = v->lat = v->bw_base = v->bw = 0;
		}
	} else {
		if (in[0x2] == 0 || in[0x2] >= v->nvppbs)	/* Target vPPB */
			return RC_INVALID_INPUT;
		x = &v->vppb[in[0x2]];
		if (op == 0) {
			if (x->status != 0x00 || pid == SIM_PID_NONE)
				return RC_INVALID_INPUT;
			x->status = 0x04;
			x->pid = pid;
		} else {
			if (x->status != 0x04 || x->pid != pid)
				return RC_INVALID_INPUT;
			x->status = 0x00;
			x->pid = 0;
		}
	}
	s->pid_binds++;
	return RC_SUCCESS;
}

/* Configure PID Binding (5706h): Table 7-127. It has no output payload. */
static uint16_t cmd_configure_pid_binding(struct sim_switch *s,
					  const uint8_t *in, size_t in_size)
{
	if (in_size != 0x1c)
		return RC_INVALID_PAYLOAD_LEN;
	if (s->bg.running)
		return RC_BUSY;
	if (!s->pid_bg)
		return pid_binding_apply(s, in);
	s->bg.running = true;
	s->bg.polls = 0;
	s->bg.opcode = 0x5706;
	s->bg.rc = 0;
	memcpy(s->bg.req, in, sizeof(s->bg.req));
	return RC_BACKGROUND;
}

/*
 * Bind vPPB (5201h): Table 7-35. It has no output payload. See the top of
 * this file for what is refused.
 */
static uint16_t cmd_bind_vppb(struct sim_switch *s, const uint8_t *in,
			      size_t in_size)
{
	const struct sim_port *p;
	struct sim_vppb *x;
	struct sim_vcs *v;
	uint16_t ld;

	if (in_size != 0x6)
		return RC_INVALID_PAYLOAD_LEN;
	v = (struct sim_vcs *)find_vcs(s, in[0x0]);
	ld = get16(in + 0x4);			/* LD ID */
	/* Virtual CXL Switch ID, vPPB ID */
	if (!v || !v->enabled || in[0x1] == 0 || in[0x1] >= v->nvppbs)
		return RC_INVALID_INPUT;
	x = &v->vppb[in[0x1]];
	/* Physical Port ID: a Downstream Edge Port, unused */
	p = find_port(s, in[0x2]);
	if (!p || p->type != SIM_PORT_DS_EDGE || x->status != 0x00)
		return RC_INVALID_INPUT;
	for (int i = 0; i < s->nvcs; i++)
		for (int k = 0; k < s->vcs[i].nvppbs; k++)
			if ((s->vcs[i].vppb[k].status == 0x02 ||
			     s->vcs[i].vppb[k].status == 0x03) &&
			    s->vcs[i].vppb[k].port == in[0x2])
				return RC_INVALID_INPUT;
	/* "Must be FFFFh for other EP types" than an MLD */
	x->status = ld == 0xffff ? 0x02 : 0x03;
	x->port = in[0x2];
	x->ld = ld == 0xffff ? 0 : (uint8_t)ld;
	s->vppb_binds++;
	return RC_SUCCESS;
}

/* Background Operation Status (0002h): Table 8-217 */
static uint16_t cmd_bg_status(struct sim_switch *s, uint8_t *out,
			      size_t *out_size)
{
	if (s->bg.running && ++s->bg.polls >= 2) {
		s->bg.rc = pid_binding_apply(s, s->bg.req);
		s->bg.running = false;
	}
	memset(out, 0, 8);
	/* Bit[0] Background Operation, Bits[7:1] Percentage Complete */
	out[0x0] = s->bg.running ? (50 << 1) | 1 :
		   s->bg.opcode ? 100 << 1 : 0;
	put16(out + 0x2, s->bg.opcode);		/* Command Opcode */
	put16(out + 0x4, s->bg.rc);		/* Return Code */
	*out_size = 8;
	return RC_SUCCESS;
}

/* Get DRT (5708h): Tables 7-131, 7-132 and 7-133 */
static uint16_t cmd_get_drt(const struct sim_switch *s, const uint8_t *in,
			    size_t in_size, uint8_t *out, size_t *out_size)
{
	unsigned int drt, n, start;

	if (in_size != 0x6)
		return RC_INVALID_PAYLOAD_LEN;
	drt = in[0x0];				/* DRT Index */
	n = get16(in + 0x2);			/* Number of Entries */
	start = get16(in + 0x4);		/* Start Entry */
	if (drt >= s->ndrts || start + n > SIM_DRT_ENTRIES)
		return RC_INVALID_INPUT;
	out[0x0] = drt;				/* DRT Index */
	put16(out + 0x2, n);			/* Number of Entries */
	put16(out + 0x4, start);		/* Start Entry */
	out[0x6] = s->nrgts ? s->drt_rgt[drt] : 0; /* Associated RGT Index */
	for (unsigned int i = 0; i < n; i++) {
		const struct sim_drt_entry *e = &s->drt[drt][start + i];

		out[0x8 + 2 * i] = e->type & 0x3;	/* Entry Type, Bits[1:0] */
		out[0x9 + 2 * i] = e->target;		/* Routing Target */
	}
	*out_size = 0x8 + 2 * n;
	return RC_SUCCESS;
}

/* Set DRT (5709h): Tables 7-134 and 7-133. It has no output payload. */
static uint16_t cmd_set_drt(struct sim_fabric *sim, struct sim_switch *s,
			    const uint8_t *in, size_t in_size)
{
	unsigned int drt, n, start;

	if (in_size < 0x6)
		return RC_INVALID_PAYLOAD_LEN;
	drt = in[0x0];				/* DRT Index */
	n = get16(in + 0x2);			/* Number of Entries */
	start = get16(in + 0x4);		/* Start Entry */
	if (in_size != 0x6 + 2 * (size_t)n)
		return RC_INVALID_PAYLOAD_LEN;
	if (drt >= s->ndrts || start + n > SIM_DRT_ENTRIES)
		return RC_INVALID_INPUT;
	for (unsigned int i = 0; i < n; i++)
		if ((in[0x6 + 2 * i] & 0x3) == 0x3)	/* "11b = Reserved" */
			return RC_INVALID_INPUT;
	for (unsigned int i = 0; i < n; i++) {
		unsigned int dpid = start + i;

		s->drt[drt][dpid].type = in[0x6 + 2 * i] & 0x3;
		s->drt[drt][dpid].target = in[0x7 + 2 * i];
		sim->routed[dpid / 64] |= 1ULL << (dpid % 64);
	}
	s->drt_writes++;
	return RC_SUCCESS;
}

/* Get RGT (570Ah): Tables 7-135, 7-136 and 7-137 */
static uint16_t cmd_get_rgt(const struct sim_switch *s, const uint8_t *in,
			    size_t in_size, uint8_t *out, size_t *out_size)
{
	unsigned int rgt, n, start;

	if (!s->nrgts)
		return RC_UNSUPPORTED;
	if (in_size != 0x6)
		return RC_INVALID_PAYLOAD_LEN;
	rgt = in[0x0];				/* RGT Index */
	n = get16(in + 0x2);			/* Number of Entries */
	start = get16(in + 0x4);		/* Start Entry */
	if (rgt >= s->nrgts || start + n > SIM_RGT_ENTRIES)
		return RC_INVALID_INPUT;
	out[0x0] = rgt;				/* RGT Index */
	put16(out + 0x2, n);			/* Number of Entries */
	put16(out + 0x4, start);		/* Start Entry */
	for (unsigned int i = 0; i < n; i++) {
		const struct sim_rgt_entry *e = &s->rgt[rgt][start + i];
		uint8_t *o = out + 0x6 + 0xc * i;

		memcpy(o, e->port, SIM_RGT_PORTS);	/* Egress Port[0-7] */
		o[0x8] = e->valid;
		o[0x9] = e->mode;
	}
	*out_size = 0x6 + 0xc * n;
	return RC_SUCCESS;
}

/*
 * Whether @s takes the Dynamic Routing Mode @mode (Table 7-137): one of
 * the three architected ones, or a vendor-specific one, that Identify
 * PBR Switch says it supports (Table 7-114, byte Bh: Bit[0] to Bit[2],
 * and the values 6 and 7 by Bits[6] and [7])
 */
static bool rgt_mode_ok(const struct sim_switch *s, unsigned int mode)
{
	if (mode >= 3 && mode <= 5)
		return false;
	return s->modes & (1u << mode);
}

/* Set RGT (570Bh): Tables 7-138 and 7-137. It has no output payload. */
static uint16_t cmd_set_rgt(struct sim_switch *s, const uint8_t *in,
			    size_t in_size)
{
	unsigned int rgt, n, start;

	if (!s->nrgts || s->no_set_rgt)
		return RC_UNSUPPORTED;
	if (in_size < 0x6)
		return RC_INVALID_PAYLOAD_LEN;
	rgt = in[0x0];				/* RGT Index */
	n = get16(in + 0x2);			/* Number of Entries */
	start = get16(in + 0x4);		/* Start Entry */
	if (in_size != 0x6 + 0xc * (size_t)n)
		return RC_INVALID_PAYLOAD_LEN;
	if (rgt >= s->nrgts || start + n > SIM_RGT_ENTRIES)
		return RC_INVALID_INPUT;
	for (unsigned int i = 0; i < n; i++) {
		const uint8_t *e = in + 0x6 + 0xc * i;

		/* Highest Primary Entry, Bits[5:3], over Highest Valid */
		if (((e[0x8] >> 3) & 0x7) > (e[0x8] & 0x7) ||
		    !rgt_mode_ok(s, e[0x9] & 0x7))
			return RC_INVALID_INPUT;
	}
	for (unsigned int i = 0; i < n; i++) {
		const uint8_t *e = in + 0x6 + 0xc * i;
		struct sim_rgt_entry *r = &s->rgt[rgt][start + i];

		memcpy(r->port, e, SIM_RGT_PORTS);
		r->valid = e[0x8];
		r->mode = e[0x9];
	}
	s->rgt_writes++;
	return RC_SUCCESS;
}

/*
 * Get Event Records (0100h): Tables 8-231 and 8-232, with each record in
 * the Common Event Record Format (Table 8-221), 80h bytes. The records
 * stay in the log until they are cleared: the same ones are returned
 * again, the oldest first.
 */
static uint16_t cmd_get_events(struct sim_switch *s, const uint8_t *in,
			       size_t in_size, uint8_t *out, size_t *out_size)
{
	const struct sim_event_log *l;
	int n;

	if (in_size != 0x1)
		return RC_INVALID_PAYLOAD_LEN;
	if (in[0x0] >= SIM_EVENT_LOGS)		/* Event Log */
		return RC_INVALID_INPUT;
	l = &s->elog[in[0x0]];
	n = l->n < SIM_EVENTS_PAGE ? l->n : SIM_EVENTS_PAGE;
	/* Flags: Bit[0] Overflow, Bit[1] More Event Records */
	out[0x00] = (l->overflow ? 0x01 : 0x00) | (l->n > n ? 0x02 : 0x00);
	if (l->overflow) {
		put16(out + 0x02, l->lost);	/* Overflow Error Count */
		/* First and Last Overflow Event Timestamp at 04h and 0Ch:
		 * "If the device does not have a valid timestamp, return 0" */
	}
	put16(out + 0x14, n);			/* Event Record Count */
	for (int i = 0; i < n; i++)		/* Event Records */
		memcpy(out + 0x20 + i * 0x80, l->ev[i].rec, 0x80);
	*out_size = 0x20 + n * 0x80;
	s->event_reads++;
	return RC_SUCCESS;
}

/*
 * Clear Event Records (0101h): Table 8-233, with no output payload.
 * "Events shall be cleared in temporal order. ... If the device detects an
 * older event record that will not be cleared when Clear Event Records is
 * executed, the device shall return the Invalid Handle return code and
 * shall not clear any of the specified event records": the handles have to
 * be those of the oldest records, in their order. Overflow "shall remain
 * set until the host has consumed one or more events and returned the
 * event handles to the device or cleared all the events".
 */
static uint16_t cmd_clear_events(struct sim_switch *s, const uint8_t *in,
				 size_t in_size)
{
	struct sim_event_log *l;
	unsigned int n;

	if (in_size < 0x6)
		return RC_INVALID_PAYLOAD_LEN;
	n = in[0x2];			/* Number of Event Record Handles */
	if (in_size != 0x6 + 2 * (size_t)n)
		return RC_INVALID_PAYLOAD_LEN;
	if (in[0x0] >= SIM_EVENT_LOGS)		/* Event Log */
		return RC_INVALID_INPUT;
	l = &s->elog[in[0x0]];
	if (in[0x1] & ~0x01)			/* Clear Event Flags */
		return RC_INVALID_INPUT;
	if (in[0x1] & 0x01) {
		/* "Clear All Events is only allowed when the Event Log has
		 * overflowed; otherwise, the device shall return Invalid
		 * Input", and "If Clear All Events is set, this shall be 0" */
		if (!l->overflow || n)
			return RC_INVALID_INPUT;
		n = l->n;
	} else {
		if (!n)
			return RC_INVALID_INPUT;
		if (n > (unsigned int)l->n)
			return RC_INVALID_HANDLE;
		/* "A value of 0 shall be treated by the device as an invalid
		 * handle": no record has it */
		for (unsigned int i = 0; i < n; i++)
			if (get16(in + 0x6 + 2 * i) != l->ev[i].handle)
				return RC_INVALID_HANDLE;
	}
	memmove(&l->ev[0], &l->ev[n], (l->n - n) * sizeof(l->ev[0]));
	l->n -= n;
	l->overflow = false;
	l->lost = 0;
	s->event_clears++;
	s->events_cleared += n;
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
			opcode == 0x0700 || opcode == 0x5700 ||
			opcode == 0x5100 || opcode == 0x0002))
		return RC_INVALID_PAYLOAD_LEN;

	switch (opcode) {
	case 0x0001:
		return cmd_identify(s, out, out_size);
	case 0x0400:
		return cmd_supported_logs(s, primary, out, out_size);
	case 0x0401:
		return cmd_get_log(s, primary, in, in_size, out, out_size);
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
	case 0x5704:
		return cmd_pid_assign(sim, s, in, in_size);
	case 0x5707:
		return cmd_table_descs(s, in, in_size, out, out_size);
	case 0x5100:
		return cmd_identify_sw(s, out, out_size);
	case 0x5101:
		return cmd_port_state(s, in, in_size, out, out_size);
	case 0x5200:
		return cmd_vcs_info(s, in, in_size, out, out_size);
	case 0x5705:
		return cmd_pid_binding(s, in, in_size, out, out_size);
	case 0x5706:
		return cmd_configure_pid_binding(s, in, in_size);
	case 0x5201:
		return cmd_bind_vppb(s, in, in_size);
	case 0x0002:
		return cmd_bg_status(s, out, out_size);
	case 0x5708:
		return cmd_get_drt(s, in, in_size, out, out_size);
	case 0x5709:
		return cmd_set_drt(sim, s, in, in_size);
	case 0x570a:
		return cmd_get_rgt(s, in, in_size, out, out_size);
	case 0x570b:
		return cmd_set_rgt(s, in, in_size);
	case 0x0100:
		return cmd_get_events(s, in, in_size, out, out_size);
	case 0x0101:
		return cmd_clear_events(s, in, in_size);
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
	int at[CXLMI_TUNNEL_MAX_HOPS + 1] = { 0 };
	struct sim_fabric *sim = priv;
	struct sim_fault *fault;
	struct sim_switch *s;
	enum sim_reach reach;
	size_t out_size = 0;
	bool primary;
	int sw, len;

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

	reach = route_hops(sim, &log->path, at, &sw);
	len = fmd_path_len(&log->path);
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
	 * "The component shall return a response message with the 'Invalid
	 * Payload Length' return code for all received request messages with
	 * Message Payload Length that exceeds the maximum size advertised"
	 * (Table 8-216): the first switch that has it so, the request being
	 * the payload of a Fabric Crawl Out for each hop still to be made
	 */
	for (int j = 0; j <= len; j++) {
		size_t size = req->payload_size +
			      (size_t)(len - j) * SIM_HOP_REQUEST;

		if (size <= (size_t)1 << sim->sw[at[j]].msg_size)
			continue;
		sim->over_size++;
		if (reach == SIM_NO_RETURN)
			sim_no_reply(sim, rsp);
		else
			sim_reply(rsp, log, RC_INVALID_PAYLOAD_LEN, NULL, 0);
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
	if (fault && fault->action == SIM_FAULT_AS) {
		/* at another switch, which answers it as its own */
		if (fault->rc >= sim->nsw) {
			sim_no_reply(sim, rsp);
			return;
		}
		s = &sim->sw[fault->rc];
		primary = sim_is_primary(sim, s);
		for (int i = 0; !primary && i < SIM_NOPEN; i++)
			primary |= sim_opcodes[i] == opcode;
		if (!primary) {
			s->refused++;
			sim_reply(rsp, log, RC_UNSUPPORTED, NULL, 0);
			return;
		}
		primary = sim_is_primary(sim, s);
		fault = NULL;
	}

	s->requests++;
	memset(sim->rsp, 0, sizeof(sim->rsp));
	rc = sim_command(sim, s, primary, opcode, req->payload,
			 req->payload_size, &out_size);
	/* a response that is over the limit of a switch that is to send it */
	for (int j = len; rc == RC_SUCCESS && j >= 0; j--) {
		size_t size = out_size + (size_t)(len - j) * SIM_HOP_RESPONSE;

		if (size <= (size_t)1 << sim->sw[at[j]].rsp_size)
			continue;
		sim->over_size++;
		rc = RC_INVALID_INPUT;
		out_size = 0;
	}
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

uint16_t sim_raw(struct sim_fabric *sim, int sw, uint16_t opcode,
		 const uint8_t *in, size_t in_size, size_t *out_size)
{
	size_t size = 0;
	uint16_t rc;

	if (sw < 0 || sw >= sim->nsw)
		return RC_INVALID_INPUT;
	memset(sim->rsp, 0, sizeof(sim->rsp));
	rc = sim_command(sim, &sim->sw[sw], true, opcode, in, in_size, &size);
	if (out_size)
		*out_size = rc == RC_SUCCESS ? size : 0;
	return rc;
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
	s->rsp_size = 10;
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

void sim_unlink(struct sim_fabric *sim, int sw, uint8_t num)
{
	struct sim_port *p = sim_port(sim, sw, num), *q;

	if (!p || p->peer_sw < 0)
		return;
	q = sim_port(sim, p->peer_sw, p->peer_port);
	p->peer_sw = -1;
	p->up = false;
	if (q) {
		q->peer_sw = -1;
		q->up = false;
	}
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

void sim_reset(struct sim_fabric *sim, int sw)
{
	struct sim_switch *s = sim_sw(sim, sw);

	if (!s)
		return;
	s->pid = SIM_PID_NONE;
	s->primary_pid = SIM_PID_NONE;
	memset(s->primary_uuid, 0, sizeof(s->primary_uuid));
	s->secondary_pid = SIM_PID_NONE;
	memset(s->secondary_uuid, 0, sizeof(s->secondary_uuid));
	for (int i = 0; i < s->nports; i++)
		s->port[i].pid = SIM_PID_NONE;
	for (int i = 0; i < s->ntargets; i++)
		s->target[i].pid = SIM_PID_NONE;
	memset(s->drt, 0, sizeof(s->drt));
	for (int i = 0; i < s->nvcs; i++) {
		struct sim_vcs *v = &s->vcs[i];

		v->bound_pid = SIM_PID_NONE;
		v->lat_base = v->bw_base = 0;
		v->lat = v->bw = 0;
		for (int k = 0; k < v->nvppbs; k++) {
			if (v->vppb[k].status == 0x04)
				memset(&v->vppb[k], 0, sizeof(v->vppb[k]));
		}
	}
	memset(&s->bg, 0, sizeof(s->bg));
	sim_vdms(sim);
}

struct sim_target *sim_add_target(struct sim_fabric *sim, int sw, uint16_t id,
				  uint8_t type, uint8_t instance, uint8_t port)
{
	struct sim_switch *s;
	struct sim_target *x;

	if (sw < 0 || sw >= sim->nsw)
		return NULL;
	s = &sim->sw[sw];
	if (s->ntargets >= SIM_MAX_TARGETS)
		return NULL;
	x = &s->target[s->ntargets++];
	*x = (struct sim_target) {
		.id = id, .type = type, .instance = instance, .port = port,
		.pid = SIM_PID_NONE,
	};
	return x;
}

struct sim_vcs *sim_add_vcs(struct sim_fabric *sim, int sw, uint8_t id,
			    uint8_t usp, int nvppbs)
{
	struct sim_switch *s = sim_sw(sim, sw);
	struct sim_port *p = sim_port(sim, sw, usp);
	struct sim_vcs *v;

	if (!s || !p || s->nvcs == SIM_MAX_VCS || find_vcs(s, id) ||
	    nvppbs < 1 || nvppbs > SIM_MAX_VPPBS)
		return NULL;
	v = &s->vcs[s->nvcs++];
	memset(v, 0, sizeof(*v));
	v->id = id;
	v->enabled = true;
	v->usp = usp;
	v->nvppbs = nvppbs;
	v->bound_pid = SIM_PID_NONE;
	if (p->type != SIM_PORT_FABRIC) {
		/* "the USP vPPB, then the DSP vPPBs" (Section 7.1.4) */
		v->vppb[0].status = 0x02;
		v->vppb[0].port = usp;
	}
	if (p->type == SIM_PORT_HOST_EDGE)
		p->vcs = id;
	return v;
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

int sim_set_rgts(struct sim_fabric *sim, int sw, int nrgts)
{
	struct sim_switch *s = sim_sw(sim, sw);

	if (!s || nrgts < 0 || nrgts > SIM_MAX_RGTS)
		return -1;
	s->nrgts = nrgts;
	memset(s->rgt, 0, sizeof(s->rgt));
	for (int d = 0; d < SIM_MAX_DRTS; d++)
		s->drt_rgt[d] = nrgts ? d % nrgts : 0;
	if (nrgts && !(s->modes & 0x7))
		s->modes |= 0x1;
	return 0;
}

int sim_drt_rgt(struct sim_fabric *sim, int sw, int drt, int rgt)
{
	struct sim_switch *s = sim_sw(sim, sw);

	if (!s || drt < 0 || drt >= s->ndrts || rgt < 0 || rgt >= s->nrgts)
		return -1;
	s->drt_rgt[drt] = rgt;
	return 0;
}

int sim_rgt_set(struct sim_fabric *sim, int sw, int rgt, int index,
		const uint8_t *ports, int n, uint8_t mode)
{
	struct sim_switch *s = sim_sw(sim, sw);
	struct sim_rgt_entry *e;

	if (!s || rgt < 0 || rgt >= s->nrgts || index < 0 ||
	    index >= SIM_RGT_ENTRIES || n < 1 || n > SIM_RGT_PORTS)
		return -1;
	e = &s->rgt[rgt][index];
	memset(e, 0, sizeof(*e));
	memcpy(e->port, ports, n);
	e->valid = (n - 1) | (n - 1) << 3;
	e->mode = mode & 0x7;
	return 0;
}

int sim_rgt_ports(const struct sim_fabric *sim, int sw, int rgt, int index,
		  uint8_t *ports)
{
	const struct sim_rgt_entry *e;
	int n;

	if (sw < 0 || sw >= sim->nsw || rgt < 0 || rgt >= sim->sw[sw].nrgts ||
	    index < 0 || index >= SIM_RGT_ENTRIES)
		return -1;
	e = &sim->sw[sw].rgt[rgt][index];
	n = (e->valid & 0x7) + 1;
	memcpy(ports, e->port, n);
	return n;
}

uint16_t sim_event(struct sim_fabric *sim, int sw, int log,
		   const uint8_t uuid[16], const uint8_t *data, size_t len)
{
	struct sim_switch *s = sim_sw(sim, sw);
	struct sim_event_log *l;
	struct sim_event *e;

	if (!s || log < 0 || log >= SIM_EVENT_LOGS || len > 0x50)
		return 0;
	l = &s->elog[log];
	if (l->n == SIM_MAX_EVENTS) {
		/* "the device shall retain all event records ... that
		 * occurred before the overflow event" */
		l->overflow = true;
		if (l->lost < 0xffff)
			l->lost++;
		return 0;
	}
	e = &l->ev[l->n++];
	memset(e, 0, sizeof(*e));
	e->handle = ++l->handles;
	memcpy(e->rec + 0x00, uuid, 0x10);	/* Event Record Identifier */
	e->rec[0x10] = 0x80;			/* Event Record Length */
	/* Event Record Flags, Bits[1:0]: Event Record Severity, which is
	 * what the four logs are of */
	e->rec[0x11] = log;
	put16(e->rec + 0x14, e->handle);	/* Event Record Handle */
	if (len)
		memcpy(e->rec + 0x30, data, len);
	return e->handle;
}

int sim_events(const struct sim_fabric *sim, int sw, int log)
{
	if (sw < 0 || sw >= sim->nsw || log < 0 || log >= SIM_EVENT_LOGS)
		return -1;
	return sim->sw[sw].elog[log].n;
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

/*
 * Whether a message from the CCI of switch @from to the PID of the FM, the
 * primary FM of the first switch, gets to the first switch, which the FM
 * is on: as sim_walk() goes
 */
static bool walk_to_fm(const struct sim_fabric *sim, int from)
{
	uint16_t dpid = sim->sw[0].primary_pid;
	int cur = from, drt = 0;

	if (dpid >= SIM_PID_NONE)
		return false;
	for (int n = 0; n <= SIM_MAX_SWITCHES * SIM_MAX_PORTS; n++) {
		const struct sim_switch *s = &sim->sw[cur];
		const struct sim_drt_entry *e = &s->drt[drt][dpid];
		const struct sim_port *out, *in;
		int port;

		if (!cur)
			return true;
		port = entry_port(s, drt, e);
		if (port < 0)
			return false;
		out = find_port(s, port);
		if (!port_linked(out))
			return false;
		cur = out->peer_sw;
		in = find_port(&sim->sw[cur], out->peer_port);
		if (!in)
			return false;
		drt = in->drt;
	}
	return false;
}

/*
 * Whether the forwarding dependencies of the DRTs form a closed loop
 * (Section 7.7.5.1). A channel is a link in one direction, by the port
 * that sends; it depends on another if a switch sends a message with some
 * DPID out the first, and the switch at its far end, which does not take
 * that message, sends it on out the second, by the DRT of the port it came
 * in. A switch takes what is for its PID, and for the PID of the Fabric
 * Port it came in by. An entry that is an RGT index sends it out each
 * valid Egress Port of the RGT entry. The first of a loop is in @sw and
 * @port.
 */
static bool drt_cycle(const struct sim_fabric *sim, int *sw, uint8_t *port)
{
	enum { NCH = SIM_MAX_SWITCHES * SIM_MAX_PORTS };
	static uint8_t dep[NCH][NCH], state[NCH];
	static int stack[NCH], next[NCH];
	uint16_t fm_pid = sim->nsw ? sim->sw[0].primary_pid : SIM_PID_NONE;

	memset(dep, 0, sizeof(dep));
	memset(state, 0, sizeof(state));
	for (int y = 0; y < sim->nsw; y++) {
		const struct sim_switch *s = &sim->sw[y];

		for (int d = 0; d < s->ndrts; d++) {
			for (int pid = 0; pid < SIM_PID_NONE; pid++) {
				uint8_t yp[SIM_RGT_PORTS], xp[SIM_RGT_PORTS];
				int ny, nx;

				if (s->pid == pid)
					continue;
				ny = entry_ports(s, d, &s->drt[d][pid], yp);
				for (int i = 0; i < ny; i++) {
					const struct sim_port *out, *in, *on;
					const struct sim_switch *x;

					out = find_port(s, yp[i]);
					if (!port_linked(out))
						continue;
					x = &sim->sw[out->peer_sw];
					in = find_port(x, out->peer_port);
					/*
					 * taken there: its own PID, the FM's,
					 * or that of the Fabric Port it comes
					 * in by ("received by an FPort that is
					 * bound to" the vUSP or vDSP it is
					 * for, Section 7.7.6.4)
					 */
					if (!in || x->pid == pid ||
					    in->pid == pid ||
					    (!out->peer_sw && pid == fm_pid))
						continue;
					nx = entry_ports(x, in->drt,
							 &x->drt[in->drt][pid],
							 xp);
					for (int k = 0; k < nx; k++) {
						on = find_port(x, xp[k]);
						if (!port_linked(on))
							continue;
						dep[y * SIM_MAX_PORTS +
						    (out - s->port)]
						   [out->peer_sw *
						    SIM_MAX_PORTS +
						    (on - x->port)] = 1;
					}
				}
			}
		}
	}
	/* depth first: a channel that is reached while it is being left */
	for (int c = 0; c < NCH; c++) {
		int top = 0;

		if (state[c])
			continue;
		stack[0] = c;
		next[c] = 0;
		state[c] = 1;
		while (top >= 0) {
			int a = stack[top], b = next[a]++;

			if (b == NCH) {
				state[a] = 2;
				top--;
				continue;
			}
			if (!dep[a][b] || state[b] == 2)
				continue;
			if (state[b] == 1) {
				*sw = a / SIM_MAX_PORTS;
				*port = sim->sw[*sw].port[a % SIM_MAX_PORTS].num;
				return true;
			}
			state[b] = 1;
			next[b] = 0;
			stack[++top] = b;
		}
	}
	return false;
}

/* one more thing that does not hold: the first is kept in @why */
static int broken(int n, char *why, size_t len, const char *fmt, ...)
	__attribute__((format(printf, 4, 5)));
static int broken(int n, char *why, size_t len, const char *fmt, ...)
{
	va_list ap;

	if (!n && why && len) {
		va_start(ap, fmt);
		vsnprintf(why, len, fmt, ap);
		va_end(ap);
	}
	return n + 1;
}

/*
 * One thing of the FM's that has a PID: a switch (@port NULL) or a port of
 * one
 */
struct pid_owner {
	int sw;
	const struct sim_port *port;
	uint16_t pid;
};

/*
 * Whether @a and @b may both have the PID they have: only Fabric Ports of
 * one switch may ("A fabric port may be assigned one PID that can be
 * shared among multiple fabric ports", Section 7.7.13.4)
 */
static bool pid_shared_ok(const struct pid_owner *a, const struct pid_owner *b)
{
	return a->pid != b->pid ||
	       (a->sw == b->sw && a->port && b->port &&
		a->port->type == SIM_PORT_FABRIC &&
		b->port->type == SIM_PORT_FABRIC);
}

/*
 * How many pairs among the switches of the FM and their ports, and the FM
 * itself, have one PID and may not; the first of them in @a and @b
 */
static int pid_duplicates(const struct sim_fabric *sim, struct pid_owner *a,
			  struct pid_owner *b)
{
	static struct pid_owner own[1 + SIM_MAX_SWITCHES * (SIM_MAX_PORTS + 1)];
	int n = 0, dup = 0;

	if (sim->nsw && sim_is_primary(sim, &sim->sw[0]) &&
	    sim->sw[0].primary_pid != SIM_PID_NONE)
		own[n++] = (struct pid_owner) { -1, NULL,
						sim->sw[0].primary_pid };
	for (int i = 0; i < sim->nsw; i++) {
		const struct sim_switch *s = &sim->sw[i];

		if (!sim_is_primary(sim, s))
			continue;
		if (s->pid != SIM_PID_NONE)
			own[n++] = (struct pid_owner) { i, NULL, s->pid };
		for (int k = 0; k < s->nports; k++)
			if (s->port[k].pid != SIM_PID_NONE)
				own[n++] = (struct pid_owner) { i, &s->port[k],
								s->port[k].pid };
	}
	for (int i = 0; i < n; i++) {
		for (int k = i + 1; k < n; k++) {
			if (pid_shared_ok(&own[i], &own[k]))
				continue;
			if (!dup++) {
				*a = own[i];
				*b = own[k];
			}
		}
	}
	return dup;
}

/* what @o is, for a message */
static const char *pid_owner_name(const struct pid_owner *o, char *buf,
				  size_t len)
{
	if (o->sw < 0)
		snprintf(buf, len, "the FM");
	else if (o->port)
		snprintf(buf, len, "port %u of switch %d", o->port->num, o->sw);
	else
		snprintf(buf, len, "switch %d", o->sw);
	return buf;
}

/*
 * Where a message from the CCI of switch @from to the PID of port @p of
 * switch @sw ends: @sw if it gets to the port. For an edge port that is
 * when its switch sends it out that port. For a Fabric Port it is when it
 * comes in by a port of the switch that has the PID ("received by an FPort
 * that is bound to" what it is for, Section 7.7.6.4). WALK_NO_ENTRY if
 * @from has no valid entry for it; WALK_DROPPED if it is lost on the way,
 * or the switch of an edge port sends it out another.
 */
static int port_walk(const struct sim_fabric *sim, int from, int sw,
		     const struct sim_port *p)
{
	bool fport = p->type == SIM_PORT_FABRIC;
	const struct sim_port *in = NULL;
	int cur = from, drt = 0;

	for (int n = 0; n <= SIM_MAX_SWITCHES * SIM_MAX_PORTS; n++) {
		const struct sim_switch *s = &sim->sw[cur];
		const struct sim_drt_entry *e = &s->drt[drt][p->pid];
		const struct sim_port *out;
		int port;

		if (fport && cur == sw && in && in->type == SIM_PORT_FABRIC &&
		    in->pid == p->pid)
			return sw;
		port = entry_port(s, drt, e);
		if (port < 0)
			return n ? WALK_DROPPED : WALK_NO_ENTRY;
		if (!fport && cur == sw)
			return port == p->num ? sw : WALK_DROPPED;
		out = find_port(s, port);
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

int sim_check_routed(const struct sim_fabric *sim, char *why, size_t len)
{
	int n = 0;

	if (why && len)
		why[0] = '\0';
	for (int i = 0; i < sim->nsw; i++) {
		const struct sim_switch *s = &sim->sw[i];

		if (!sim_is_primary(sim, s))
			continue;
		if (i && (s->pid == SIM_PID_NONE || sim_walk(sim, 0, s->pid) != i))
			n = broken(n, why, len, "the PID of switch %d is not "
				   "routed to it from the first switch", i);
		for (int k = 0; k < s->nports; k++) {
			const struct sim_port *p = &s->port[k];
			int from = 0;

			if (p->pid == SIM_PID_NONE)
				continue;
			/* a Fabric Port's: from the far end of its link */
			if (p->type == SIM_PORT_FABRIC) {
				if (!port_linked(p) ||
				    !sim_is_primary(sim, &sim->sw[p->peer_sw]))
					continue;
				from = p->peer_sw;
			}
			if (port_walk(sim, from, i, p) != i)
				n = broken(n, why, len, "the PID %03xh of port "
					   "%u of switch %d is not routed to "
					   "it from switch %d", p->pid, p->num,
					   i, from);
		}
	}
	return n;
}

int sim_check_invariants(const struct sim_fabric *sim, char *why, size_t len)
{
	struct pid_owner a = { 0 }, b = { 0 };
	char na[32], nb[32];
	unsigned int kept = sim->nlog < SIM_LOG_MAX ? sim->nlog : SIM_LOG_MAX;
	uint8_t port = 0;
	int n = 0, sw = 0;

	if (why && len)
		why[0] = '\0';
	if (sim->unmatched)
		n = broken(n, why, len, "%u request(s) along a path that was "
			   "not looked for", sim->unmatched);
	if (sim->gated)
		n = broken(n, why, len, "%u request(s) through a switch that "
			   "is not the FM's", sim->gated);
	for (int i = 0; i < sim->nsw; i++)
		if (sim->sw[i].refused)
			n = broken(n, why, len, "switch %d refused %u "
				   "command(s) of an FM that is not its primary",
				   i, sim->sw[i].refused);
	/* a hop by PID that the DRTs did not carry there and back */
	for (unsigned int i = 0; i < kept; i++) {
		const struct sim_log_entry *e = &sim->log[i];
		bool by_pid = false;

		for (int h = 0; h < fmd_path_len(&e->path); h++)
			by_pid |= e->path.hop[h].type == CXLMI_TUNNEL_HOP_PBR_PID;
		if (by_pid && (e->reach == SIM_NO_ENTRY ||
			       e->reach == SIM_DROPPED ||
			       e->reach == SIM_NO_RETURN))
			n = broken(n, why, len, "request %u (%04xh) to a PID "
				   "that was not routed there and back", i,
				   e->opcode);
	}
	if (drt_cycle(sim, &sw, &port))
		n = broken(n, why, len, "the forwarding dependencies form a "
			   "closed loop, through port %u of switch %d", port, sw);
	/*
	 * an RGT entry of several ports that a DRT entry of the FM's names:
	 * each is a link, to spread over
	 */
	for (int i = 0; i < sim->nsw; i++) {
		const struct sim_switch *s = &sim->sw[i];

		if (!sim_is_primary(sim, s) || !s->nrgts)
			continue;
		for (int d = 0; d < s->ndrts; d++) {
			for (int pid = 0; pid < SIM_PID_NONE; pid++) {
				const struct sim_drt_entry *e = &s->drt[d][pid];
				uint8_t ports[SIM_RGT_PORTS];
				int k = entry_ports(s, d, e, ports);

				if (e->type != SIM_DRT_RGT || k < 2)
					continue;
				for (int j = 0; j < k; j++) {
					if (port_linked(find_port(s, ports[j])))
						continue;
					n = broken(n, why, len, "Egress Port "
						   "%u of entry %u of RGT %u of "
						   "switch %d, for %03xh, is no "
						   "link", ports[j], e->target,
						   s->drt_rgt[d], i, pid);
					break;
				}
			}
		}
	}
	/* one PID for two of the FM's: once, however many pairs there are */
	if (pid_duplicates(sim, &a, &b))
		n = broken(n, why, len, "the PID %03xh is that of %s and of %s",
			   a.pid, pid_owner_name(&a, na, sizeof(na)),
			   pid_owner_name(&b, nb, sizeof(nb)));
	/* a switch that is routed to is routed back from */
	for (int i = 1; i < sim->nsw; i++) {
		const struct sim_switch *s = &sim->sw[i];

		if (!sim_is_primary(sim, s) || s->pid == SIM_PID_NONE ||
		    sim_walk(sim, 0, s->pid) != i)
			continue;
		if (sim_walk(sim, i, sim->sw[0].pid) != 0)
			n = broken(n, why, len, "switch %d does not route the "
				   "PID of the first switch back to it", i);
		if (!walk_to_fm(sim, i))
			n = broken(n, why, len, "switch %d does not route the "
				   "PID of the FM back to the first switch", i);
	}
	/* a PID of a port that is routed from the first switch gets there */
	for (int i = 0; i < sim->nsw; i++) {
		const struct sim_switch *s = &sim->sw[i];

		if (!sim_is_primary(sim, s) ||
		    (i && (s->pid == SIM_PID_NONE ||
			   sim_walk(sim, 0, s->pid) != i)))
			continue;
		for (int k = 0; k < s->nports; k++) {
			const struct sim_port *p = &s->port[k];

			bool dup = false;

			/* that of a switch too: said above, and routed there */
			for (int x = 0; x < sim->nsw; x++)
				dup |= sim->sw[x].pid == p->pid;
			if (p->pid != SIM_PID_NONE && !dup &&
			    port_walk(sim, 0, i, p) == WALK_DROPPED)
				n = broken(n, why, len, "the PID %03xh of port "
					   "%u of switch %d is routed from the "
					   "first switch and does not get to "
					   "the port", p->pid, p->num, i);
		}
	}
	return n;
}

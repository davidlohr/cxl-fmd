// SPDX-License-Identifier: BSD-3-Clause
/*
 * PID bindings: a vDSP of a Host ES bound to a Downstream ES VCS with
 * Configure PID Binding (5706h, CXL r4.0 Section 7.7.13.7, Table 7-127)
 *
 * "The Configure PID Binding command (5706h) is used to bind Downstream ES
 * VCS vUSPs to Host ES vDSPs in a two-step operation. First, a binding
 * command is sent to the Downstream ES, assigning the PID of the Host edge
 * port to a Downstream ES VCS ... latency and BW values are configured
 * with this binding so that CDAT information can be generated in the
 * Downstream ES. A binding command is also sent to the Host ES, assigning
 * the PID of the desired Downstream ES FPort and associating the binding
 * with a specified vDSP" (Section 7.7.12.3). So a bind is two commands, one
 * to each switch, in that order:
 *  1. to the Downstream ES: Bind, Target VCS its VCS, Target vPPB 0 (it is
 *     "Reserved when the binding target is a Downstream ES VCS"), the PID
 *     of the Host Edge Port, and the latency and bandwidth of the path;
 *  2. to the Host ES: Bind, Target VCS and Target vPPB the vDSP, the PID
 *     of the Fabric Port of the Downstream ES, and 0 for the latency and
 *     bandwidth, "Reserved when the binding target is a Host ES VCS".
 * An unbind goes the other way about, as the FM's tasks after an ISL Down
 * list them, "Unbinding any affected VHs' vDSP" before "Unbinding any
 * affected VHs' vUSP" (Section 7.7.11.4.1). Each command names the PID it
 * unbinds.
 *
 * The bind rule (cxl-fmd's, so that the binding is one that cxl-fmd reads
 * back as it is meant, fmd_pbr_resolve_binding()):
 *  - both switches are PBR switches this FM is the primary FM of, not
 *    incomplete, reached, and their PID targets (5703h) are read; they are
 *    two switches;
 *  - the vPPB is a vDSP (not vPPB 0) of an enabled VCS that is no
 *    Downstream ES VCS, and is unbound; for an unbind it is bound to a PID
 *    and leads to one Downstream ES VCS bound to its VCS alone;
 *  - the VCS of the Downstream ES is a Downstream ES VCS (its USP ID is a
 *    Fabric Port, fmd_vcs_ds_es()) whose binding was read and is unbound,
 *    or is bound to the very PID this bind gives it and leads to no vDSP
 *    (half a binding: the first step of one whose second did not happen);
 *  - the Host PID is that of the Host Edge Port target of the vDSP's VCS
 *    (its USP, with its VCS ID), and the Downstream ES PID that of the
 *    Fabric Port that is the USP of the Downstream ES VCS; both assigned;
 *  - both are routed (fmd_route_compute()), and the Downstream ES sends
 *    the Host PID out a port that has the Downstream ES PID: traffic both
 *    ways takes the one pair of Fabric Ports, as Section 7.7.6.5 has it
 *    ("always transmitted by the same Host ES FPort and received by the
 *    same Downstream ES FPort");
 *  - no other Downstream ES VCS on a Fabric Port with that PID is bound to
 *    the Host PID, and no other vPPB of the vDSP's VCS is bound to the
 *    Downstream ES PID: "If multiple vDSP bindings use the same PID for the
 *    Downstream ES, different PIDs for the USP can distinguish their
 *    bindings" (Section 7.7.6.5), and the same PIDs could not.
 *
 * Configure PID Binding has the Command Effect Background Operation: a
 * step answered Background Command Started is followed with Background
 * Operation Status (0002h) along the switch's path (fmd_tasks_poll()).
 * Each step has a record of the journal before it is sent, under the
 * task's Id. If the second step fails, the first is undone (the inverse
 * command to the same switch) and the task ends Exception. A step with no
 * response may have started in the background all the same: it is
 * followed with 0002h too, and judged on what the switch reads (5705h of
 * the Downstream ES VCS, 5200h of the Host ES) only once 0002h shows no
 * operation under way. The task ends once both switches, read again, show
 * the binding (or its absence).
 *
 * Nothing is sent to, or read of, a switch that is no longer a PBR switch
 * this FM reaches (owner, incomplete, unreachable): nor is anything known
 * of what a step did whose switch does not answer 0002h. The task then
 * ends with the outcome Unknown, nothing undone, and the record of its
 * last step is left open, for the next start to end on what the switches
 * read (fmd_journal_recover()).
 *
 * A bind that finishes half a binding (the Downstream ES VCS reads the
 * Host PID already) sends the Host ES step alone; if that fails, nothing
 * is undone, as the Downstream ES half was there before the task.
 *
 * The latency and bandwidth the Downstream ES is given are those asked
 * for, or, for either not asked for, computed for the path of the Host
 * PID from the Downstream ES to the Host ES (fmd_route_compute()), as the
 * entries and base units of an ACPI HMAT System Locality Latency and
 * Bandwidth Information Structure take them, in picoseconds and MB/s
 * (cxl-fmd's reading of them):
 *  - latency: the number of ISLs times --pbr-isl-latency-ns;
 *  - bandwidth: the least of the ISLs', each its negotiated link width
 *    (5101h) times the rate of its current link speed (PCIe encoding,
 *    1h 2.5 GT/s to 6h 64.0 GT/s) over 8 bits a byte, with nothing taken
 *    off for encoding (cxl-fmd's choice).
 * Each base unit is the least power of 10 times 1000 ps, or 1 MB/s, whose
 * entry fits 16 bits.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cxl-fmd.h"

/* Bits[2:0] of byte 0 of Table 7-127 */
#define PID_OP_BIND	0
#define PID_OP_UNBIND	1

/* the outcome of a step that had no response, and the read does not show */
#define STEP_NOT_DONE	(-1)
/* ... and that could not be read, or a switch that is no longer reached */
#define STEP_UNKNOWN	(-2)

/* answers in a row of 0002h that could not be read before a step is lost */
#define PID_POLL_TRIES 5

bool fmd_pid_managed(const struct fmd_ctx *ctx)
{
	return ctx->config.pbr_manage && ctx->journal;
}

static bool pid_bind_task(const struct fmd_task *task)
{
	return task->kind == FMD_TASK_PID_BIND;
}

/* a PBR switch of this FM's that is reached: commands may be sent to it */
static bool pid_switch_reached(const struct fmd_switch *sw)
{
	return sw && sw->pbr.owner == FMD_PBR_SELF && !sw->pbr.incomplete &&
	       !sw->pbr.unreachable;
}

/* ... whose PID targets are read too: one a binding may be made on */
static bool pid_switch_ok(const struct fmd_switch *sw)
{
	return pid_switch_reached(sw) && sw->pbr.targets_valid;
}

/*
 * The PID of the target of @type on port @port of @sw (with VCS ID @vcs_id
 * if that is not negative), Instance ID 0; FMD_PID_NONE if none
 */
static uint16_t target_pid(const struct fmd_switch *sw, uint8_t type,
			   uint8_t port, int vcs_id)
{
	for (int i = 0; i < sw->pbr.ntargets; i++) {
		const struct fmd_pid_target *t = &sw->pbr.targets[i];

		/* VCS ID: "Valid only when Target Type is 1" (Table 7-122) */
		if (t->type == type && t->port == port && t->instance == 0 &&
		    (vcs_id < 0 || t->vcs_id == vcs_id))
			return t->pid;
	}
	return FMD_PID_NONE;
}

/* whether a Fabric Port target of @sw on port @port has the PID @pid */
static bool fport_has(const struct fmd_switch *sw, uint8_t port, uint16_t pid)
{
	for (int i = 0; i < sw->pbr.ntargets; i++) {
		const struct fmd_pid_target *t = &sw->pbr.targets[i];

		if (t->type == FMD_PID_TARGET_FABRIC && t->port == port &&
		    t->pid == pid)
			return true;
	}
	return false;
}

bool fmd_pid_task_holds(const struct fmd_ctx *ctx, const char *switch_id,
			uint8_t vcs_id, int vppb_id)
{
	const struct fmd_task *task;

	for (task = ctx->tasks; task; task = task->next) {
		if (!fmd_task_is_pid(task) || task->state != FMD_TASK_RUNNING)
			continue;
		if (!strcmp(task->switch_id, switch_id) &&
		    task->vcs_id == vcs_id &&
		    (vppb_id < 0 || task->vppb_id == vppb_id))
			return true;
		if (vppb_id < 0 && !strcmp(task->pid->des_id, switch_id) &&
		    task->pid->ds_vcs == vcs_id)
			return true;
	}
	return false;
}

/*
 * Whether binding @vppb_id of @vcs (Host PID @host_pid) to @w of @des (Downstream
 * ES PID @ds_pid) would make a binding of either side that nothing read
 * tells from this one: see the top of this file
 */
static bool pid_ambiguous(const struct fmd_ctx *ctx, const struct fmd_vcs *vcs,
			  uint8_t vppb_id, const struct fmd_switch *des,
			  const struct fmd_vcs *w, uint16_t host_pid,
			  uint16_t ds_pid, char *why, size_t len)
{
	struct fmd_component *comp;

	for (int i = 0; i < vcs->num_vppbs; i++) {
		const struct fmd_vppb *x = &vcs->vppbs[i];

		if (x->vppb_id != vppb_id &&
		    x->binding_status == FMD_VPPB_BOUND_PBR &&
		    x->bound_pbr_id == ds_pid) {
			snprintf(why, len, "vPPB %d of VCS %d is bound to the "
				 "PID %03xh already, which it would share",
				 x->vppb_id, vcs->vcs_id, ds_pid);
			return true;
		}
	}
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		const struct fmd_switch *d = fmd_to_switch(comp);

		for (int i = 0; i < d->num_vcs; i++) {
			const struct fmd_vcs *o = &d->vcs[i];

			if ((d == des && o == w) || !fmd_vcs_ds_es(d, o) ||
			    !o->pid_binding.read ||
			    o->pid_binding.pid != host_pid ||
			    !fport_has(d, o->upstream_port_id, ds_pid))
				continue;
			snprintf(why, len, "VCS %d of %s is bound to the PID "
				 "%03xh on a Fabric Port with the PID %03xh "
				 "already: the two could not be told apart",
				 o->vcs_id, d->base.id, host_pid, ds_pid);
			return true;
		}
	}
	return false;
}

/*
 * @value as an HMAT entry and its base unit: the least @base times a power
 * of 10 whose entry fits 16 bits, the entry rounded up (@up) or down
 */
static void hmat_entry(uint64_t value, uint64_t base, bool up,
		       uint64_t *base_out, uint16_t *entry)
{
	uint64_t e;

	for (;;) {
		e = value / base + (up && value % base ? 1 : 0);
		if (e <= UINT16_MAX)
			break;
		base *= 10;
	}
	*base_out = base;
	*entry = (uint16_t)e;
}

/*
 * The bandwidth of the link of @port in MB/s, 0 if it is not known: its
 * negotiated width times the rate of its current speed, "Value encoding
 * matches the Current Link Speed field in the PCIe Link Status 2 register"
 * (Table 7-21): 1h 2.5 GT/s, 2h 5.0, 3h 8.0, 4h 16.0, 5h 32.0, 6h 64.0
 */
static uint64_t link_mbps(const struct fmd_port *port)
{
	static const unsigned int mts[] = { 0, 2500, 5000, 8000, 16000,
					    32000, 64000 };

	if (!port || port->current_link_speed >= sizeof(mts) / sizeof(mts[0]))
		return 0;
	return (uint64_t)port->negotiated_link_width *
	       mts[port->current_link_speed] / 8;
}

/*
 * The latency and bandwidth of @p that were not asked for, computed for
 * the path the Host PID takes from @des to @hes in @set: see the top of
 * this file. 0, or -EINVAL with @why.
 */
static int pid_hmat(struct fmd_ctx *ctx, const struct fmd_route_set *set,
		    const struct fmd_switch *hes, const struct fmd_switch *des,
		    struct fmd_pid_task *p, char *why, size_t len)
{
	const struct fmd_switch *s = des;
	uint64_t bw = UINT64_MAX;
	unsigned int isls = 0;

	if (!p->hmat.lat_unset && !p->hmat.bw_unset)
		return 0;
	while (s != hes) {
		const struct fmd_pid_route *r = fmd_route_find(set, s,
							       p->host_pid);
		struct fmd_port *out = r ? fmd_switch_find_port(
					(struct fmd_switch *)s, r->port) : NULL;
		struct fmd_port *peer = out ? fmd_port_peer(&ctx->topology,
							    out) : NULL;
		uint64_t mbps;

		if (!peer || !peer->base.parent ||
		    peer->base.parent->type != FMD_COMPONENT_SWITCH ||
		    ++isls > FMD_PID_MASK) {
			snprintf(why, len, "the path of the Host PID %03xh from "
				 "%s to %s is not known: give the latency and "
				 "the bandwidth", p->host_pid, des->base.id,
				 hes->base.id);
			return -EINVAL;
		}
		mbps = link_mbps(out) ?: link_mbps(peer);
		if (!mbps && p->hmat.bw_unset) {
			snprintf(why, len, "the width and speed of the link out "
				 "port %d of %s are not read: give "
				 "BWEntryBaseUnit and BWEntry", out->port_number,
				 s->base.id);
			return -EINVAL;
		}
		if (mbps < bw)
			bw = mbps;
		s = fmd_to_switch(peer->base.parent);
	}
	if (p->hmat.lat_unset) {
		if (!ctx->config.pbr_isl_latency_ns) {
			snprintf(why, len, "no latency was given, and there is "
				 "no --pbr-isl-latency-ns to compute it with: "
				 "give LatencyEntryBaseUnit and LatencyEntry");
			return -EINVAL;
		}
		/* picoseconds, in a base unit of 1 ns or more */
		hmat_entry((uint64_t)isls * ctx->config.pbr_isl_latency_ns *
			   1000, 1000, true, &p->hmat.lat_base, &p->hmat.lat);
	}
	if (p->hmat.bw_unset)
		hmat_entry(bw, 1, false, &p->hmat.bw_base, &p->hmat.bw);
	p->hmat.lat_unset = p->hmat.bw_unset = false;
	return 0;
}

/*
 * The bind rule (see the top of this file), into @p; 0, -ENOENT or -EINVAL
 * with @why
 */
static int pid_bind_rule(struct fmd_ctx *ctx, struct fmd_switch *hes,
			 struct fmd_vcs *vcs, struct fmd_vppb *vppb,
			 struct fmd_switch *des, struct fmd_vcs *w,
			 struct fmd_pid_task *p, char *why, size_t len)
{
	struct fmd_route_set set = { 0 };
	const struct fmd_pid_route *r;
	const struct fmd_switch *h;
	const struct fmd_switch *isl_sw;
	int isl_port;
	int ret = 0;

	if (des == hes) {
		snprintf(why, len, "the Downstream ES VCS is on the switch of "
			 "the vPPB: it is bound to a vPPB of another switch");
		return -EINVAL;
	}
	if (!pid_switch_ok(des)) {
		snprintf(why, len, "%s is not a PBR switch of this FM's whose "
			 "PID targets are read", des->base.id);
		return -EINVAL;
	}
	if (!fmd_vcs_ds_es(des, w)) {
		snprintf(why, len, "VCS %d of %s is no Downstream ES VCS: its "
			 "USP ID is not a Fabric Port", w->vcs_id, des->base.id);
		return -EINVAL;
	}
	if (vppb->binding_status != FMD_VPPB_UNBOUND) {
		snprintf(why, len, "vPPB %d of VCS %d is not unbound",
			 vppb->vppb_id, vcs->vcs_id);
		return -EINVAL;
	}

	p->host_pid = target_pid(hes, FMD_PID_TARGET_HOST_EDGE,
				 vcs->upstream_port_id, vcs->vcs_id);
	p->ds_pid = target_pid(des, FMD_PID_TARGET_FABRIC, w->upstream_port_id,
			       -1);
	if (p->host_pid == FMD_PID_NONE || p->ds_pid == FMD_PID_NONE) {
		snprintf(why, len, "%s has no PID assigned: the Host Edge Port "
			 "%d of VCS %d of %s has %03xh, the Fabric Port %d of %s "
			 "%03xh", p->host_pid == FMD_PID_NONE ? "the Host Edge "
			 "Port" : "the Fabric Port", vcs->upstream_port_id,
			 vcs->vcs_id, hes->base.id, p->host_pid,
			 w->upstream_port_id, des->base.id, p->ds_pid);
		return -EINVAL;
	}
	if (!w->pid_binding.read) {
		snprintf(why, len, "what VCS %d of %s is bound to is not read "
			 "(Get PID Binding)", w->vcs_id, des->base.id);
		return -EINVAL;
	}
	if (w->pid_binding.pid != FMD_PID_NONE &&
	    (w->pid_binding.pid != p->host_pid ||
	     fmd_vcs_host_es(ctx, des, w, &h))) {
		snprintf(why, len, "VCS %d of %s is bound to the PID %03xh",
			 w->vcs_id, des->base.id, w->pid_binding.pid);
		return -EINVAL;
	}
	/* half a binding: its first step is not sent again */
	p->half = w->pid_binding.pid == p->host_pid;
	if (pid_ambiguous(ctx, vcs, vppb->vppb_id, des, w, p->host_pid,
			  p->ds_pid, why, len))
		return -EINVAL;

	/*
	 * Not while an ISL is down: the routes computed go round it, and are
	 * not written while it is (fmd_pbr_isl_held()), so the switches still
	 * route the PIDs over the dead link. "The FM manages any required
	 * topology changes associated with an ISL Link Down event, including
	 * clearing the PID binding" (CXL r4.0 Section 7.7.12.6.3), not making
	 * one. Nor while one that is up again is being taken back into the
	 * routes (port->isl.taking): they are then neither those without it
	 * nor those with it. A bind is only made managed (fmd_pid_managed()),
	 * so one that is down holds until it is resolved, not until it is up.
	 */
	if (fmd_pbr_isl_held(ctx, &isl_sw, &isl_port)) {
		const struct fmd_port *ip = fmd_switch_find_port(isl_sw,
								 isl_port);

		/* down again while it was being taken back: down */
		if (ip && ip->isl.taking &&
		    !fmd_port_isl_down(&ctx->topology, ip))
			snprintf(why, len, "the Inter-Switch Link out port %d "
				 "of %s is up again and being taken back into "
				 "the routes, and no PID binding is made until "
				 "it is", isl_port, isl_sw->base.id);
		else
			snprintf(why, len, "the Inter-Switch Link out port %d "
				 "of %s is down, and no PID binding is made "
				 "until it is resolved", isl_port,
				 isl_sw->base.id);
		return -EAGAIN;
	}

	/* routed, through the one pair of Fabric Ports */
	if (fmd_route_compute(&ctx->topology, ctx->config.fm_pid, &set))
		return -ENOMEM;
	r = fmd_route_find(&set, des, p->host_pid);
	if (!r || !fmd_route_find(&set, hes, p->ds_pid)) {
		snprintf(why, len, "the PIDs %03xh and %03xh are not routed "
			 "between %s and %s", p->host_pid, p->ds_pid,
			 hes->base.id, des->base.id);
		ret = -EINVAL;
	} else if (!fport_has(des, r->port, p->ds_pid)) {
		snprintf(why, len, "%s sends the Host PID %03xh out port %d, "
			 "which has not the PID %03xh of the Fabric Port %d: "
			 "the binding is through the Fabric Port its routes "
			 "take", des->base.id, p->host_pid, r->port, p->ds_pid,
			 w->upstream_port_id);
		ret = -EINVAL;
	} else {
		ret = pid_hmat(ctx, &set, hes, des, p, why, len);
	}
	fmd_route_set_free(&set);
	return ret;
}

/* The unbind of @vppb: what it leads to, into @p; 0 or -EINVAL with @why */
static int pid_unbind_rule(struct fmd_ctx *ctx, struct fmd_switch *hes,
			   struct fmd_vcs *vcs, struct fmd_vppb *vppb,
			   struct fmd_switch **des, struct fmd_vcs **w,
			   struct fmd_pid_task *p, char *why, size_t len)
{
	const struct fmd_switch *d = NULL, *h = NULL;
	const struct fmd_vcs *to;

	if (vppb->binding_status != FMD_VPPB_BOUND_PBR) {
		snprintf(why, len, "vPPB %d of VCS %d is not bound to a PID",
			 vppb->vppb_id, vcs->vcs_id);
		return -EINVAL;
	}
	to = fmd_pbr_resolve_binding(ctx, hes, vcs, vppb, &d);
	if (!to || fmd_vcs_host_es(ctx, d, to, &h) != vcs || h != hes) {
		snprintf(why, len, "the Downstream ES VCS vPPB %d of VCS %d is "
			 "bound to is not known: nothing read leads to one VCS "
			 "bound to this VCS alone", vppb->vppb_id, vcs->vcs_id);
		return -EINVAL;
	}
	*des = (struct fmd_switch *)d;
	*w = (struct fmd_vcs *)to;
	if (!pid_switch_ok(*des)) {
		snprintf(why, len, "%s is not a PBR switch of this FM's whose "
			 "PID targets are read", d->base.id);
		return -EINVAL;
	}
	p->ds_pid = vppb->bound_pbr_id;
	p->host_pid = to->pid_binding.pid;
	return 0;
}

/*
 * Fill @req with the 5706h of @step of @task; the switch it goes to, and in
 * @to_ds whether that is the Downstream ES (if @to_ds is not NULL)
 */
static struct fmd_switch *step_req(struct fmd_ctx *ctx,
				   const struct fmd_task *task,
				   enum fmd_pid_step step,
				   struct cxlmi_cmd_fmapi_configure_pid_binding_req *req,
				   bool *to_ds)
{
	const struct fmd_pid_task *p = task->pid;
	bool bind = pid_bind_task(task);
	/* the Downstream ES: the first step of a bind, the second of an
	 * unbind, and the undo of the first of an unbind is to the Host ES */
	bool ds = bind ? step != FMD_PID_STEP_SECOND :
			 step == FMD_PID_STEP_SECOND;
	/* the undo is the other operation */
	bool op_bind = step == FMD_PID_STEP_UNDO ? !bind : bind;

	if (to_ds)
		*to_ds = ds;
	memset(req, 0, sizeof(*req));
	req->operation = op_bind ? PID_OP_BIND : PID_OP_UNBIND;
	if (ds) {
		req->target_vcs = p->ds_vcs;
		/* Target vPPB: "Reserved when the binding target is a
		 * Downstream ES VCS" */
		req->target_vppb = 0;
		req->pid = p->host_pid;
		if (op_bind) {
			req->latency_entry_base_unit = p->hmat.lat_base;
			req->latency_entry = p->hmat.lat;
			req->bw_entry_base_unit = p->hmat.bw_base;
			req->bw_entry = p->hmat.bw;
		}
		return fmd_topology_find_switch(&ctx->topology, p->des_id);
	}
	/* the latency and bandwidth: "Reserved when the binding target is a
	 * Host ES VCS", sent as 0 */
	req->target_vcs = task->vcs_id;
	req->target_vppb = task->vppb_id;
	req->pid = p->ds_pid;
	return fmd_topology_find_switch(&ctx->topology, task->switch_id);
}

static const char *step_name(const struct fmd_task *task, enum fmd_pid_step step)
{
	bool bind = pid_bind_task(task);

	switch (step) {
	case FMD_PID_STEP_FIRST:
		return bind ? "the bind of the Downstream ES VCS" :
			      "the unbind of the vDSP";
	case FMD_PID_STEP_SECOND:
		return bind ? "the bind of the vDSP" :
			      "the unbind of the Downstream ES VCS";
	case FMD_PID_STEP_UNDO:
		break;
	}
	return bind ? "the unbind of the Downstream ES VCS, which undoes the "
		      "first step" :
		      "the bind of the vDSP again, which undoes the first step";
}

/*
 * Whether what @step of @task does is what the switch it went to reads now:
 * 1 it is, 0 it is not, -1 the switch could not be read, or is no longer
 * reached (nothing is sent to it then). The Downstream ES VCS is read with
 * Get PID Binding (5705h), the Host ES with Get Virtual CXL Switch Info
 * (5200h).
 */
static int step_holds(struct fmd_ctx *ctx, struct fmd_task *task,
		      enum fmd_pid_step step)
{
	struct cxlmi_cmd_fmapi_configure_pid_binding_req req;
	struct fmd_switch *sw;
	struct fmd_vppb *vppb;
	struct fmd_vcs *vcs;
	bool bind, ds;

	sw = step_req(ctx, task, step, &req, &ds);
	bind = req.operation == PID_OP_BIND;
	if (!pid_switch_reached(sw))
		return -1;
	if (ds) {
		vcs = fmd_switch_find_vcs(sw, task->pid->ds_vcs);
		if (!vcs || fmd_pbr_binding_read(ctx, sw, vcs))
			return -1;
		return vcs->pid_binding.pid ==
		       (bind ? task->pid->host_pid : FMD_PID_NONE);
	}
	if (sw->base.ep)
		fmd_vcs_refresh(ctx, sw);
	vcs = fmd_switch_find_vcs(sw, task->vcs_id);
	if (!vcs || vcs->stale)
		return -1;
	vppb = fmd_vcs_find_vppb(vcs, task->vppb_id);
	if (!vppb)
		return 0;
	if (bind)
		return vppb->binding_status == FMD_VPPB_BOUND_PBR &&
		       vppb->bound_pbr_id == task->pid->ds_pid;
	return vppb->binding_status == FMD_VPPB_UNBOUND;
}

/*
 * Send the 5706h of the step of @task that is under way, to a switch the
 * caller found reached (step_switch(), pid_switch_ok()): what the switch
 * answered (sent again once on Retry Required), -1 for no response read
 */
static int step_send(struct fmd_ctx *ctx, struct fmd_task *task)
{
	struct cxlmi_cmd_fmapi_configure_pid_binding_req req;
	struct fmd_switch *sw = step_req(ctx, task, task->pid->step, &req, NULL);
	struct cxlmi_tunnel_info tbuf, *ti;
	int rc;

	fmd_info(ctx, "Task %s: Configure PID Binding to %s: %s of VCS %d, "
		 "vPPB %d, PID %03xh (%s)", task->id, sw->base.id,
		 req.operation == PID_OP_BIND ? "Bind" : "Unbind",
		 req.target_vcs, req.target_vppb, req.pid,
		 step_name(task, task->pid->step));
	if (!sw->base.ep) {
		bool acted;

		/*
		 * an operation nothing asked about is over by now, and the
		 * task that lost it sees that, as at a read of the VCSs
		 */
		fmd_mock_bg_settle(ctx, sw);
		fmd_tasks_reconcile(ctx, sw, 0);
		/* a fault of the file, taken as the same from a switch */
		rc = fmd_mock_fault(ctx, sw->base.id, 0x5706, &acted);
		if (rc == CXLMI_RET_RETRY)
			rc = fmd_mock_fault(ctx, sw->base.id, 0x5706, &acted);
		if (rc && !acted)
			return rc < 0 ? -1 : rc;
		if (!rc)
			return fmd_mock_pid_binding(sw, &req);
		/* carried out, and the response lost */
		fmd_mock_pid_binding(sw, &req);
		return -1;
	}
	ti = fmd_switch_tunnel(sw, &tbuf);
	rc = cxlmi_cmd_fmapi_configure_pid_binding(sw->base.ep, ti, &req);
	/* "An optional single retry may resolve the issue" (Table 8-208) */
	if (rc == CXLMI_RET_RETRY)
		rc = cxlmi_cmd_fmapi_configure_pid_binding(sw->base.ep, ti, &req);
	/*
	 * -1: no response; cxl-fmd's mark, whatever negative errno libcxlmi
	 * returned
	 */
	return rc < 0 ? -1 : rc;
}

/*
 * The outcome of a step that had no response, once 0002h shows no
 * operation under way: what the switch reads says
 */
static int step_unanswered(struct fmd_ctx *ctx, struct fmd_task *task)
{
	switch (step_holds(ctx, task, task->pid->step)) {
	case 1:
		return CXLMI_RET_SUCCESS;
	case 0:
		return STEP_NOT_DONE;
	default:
		return STEP_UNKNOWN;
	}
}

/* the switch the step of @task under way goes to, if it is reached */
static struct fmd_switch *step_switch(struct fmd_ctx *ctx,
				      const struct fmd_task *task)
{
	struct cxlmi_cmd_fmapi_configure_pid_binding_req req;
	struct fmd_switch *sw = step_req(ctx, task, task->pid->step, &req, NULL);

	return pid_switch_reached(sw) ? sw : NULL;
}

static const char *outcome_text(int rc, char *buf, size_t len)
{
	if (rc == STEP_NOT_DONE)
		return "no response, and the switch does not read it done";
	if (rc == STEP_UNKNOWN)
		return "no response, and the switch could not be read";
	snprintf(buf, len, "%s", cxlmi_cmd_retcode_tostr((uint16_t)rc));
	return buf;
}

/*
 * @task is over. One whose outcome is not known (STEP_UNKNOWN) keeps the
 * record of its last step open, for the next start to end on what the
 * switches read.
 */
static void pid_end(struct fmd_ctx *ctx, struct fmd_task *task, bool ok,
		    int rc, const char *msg)
{
	enum fmd_task_outcome outcome = FMD_TASK_OBSERVED;

	task->pid->waiting = false;
	task->pid->lost = false;
	if (rc == STEP_UNKNOWN) {
		fmd_task_end_unknown(ctx, task, msg);
		return;
	}
	if (rc > 0) {
		outcome = FMD_TASK_RC;
		task->rc = (uint16_t)rc;
	}
	fmd_task_end(ctx, task, ok, outcome, msg);
}

static const char *read_text(int holds)
{
	return holds < 0 ? "could not be read" :
	       holds ? "reads it" : "does not read it";
}

/* Both steps are done: the task ends on what both switches read */
static void pid_verify(struct fmd_ctx *ctx, struct fmd_task *task)
{
	int first = step_holds(ctx, task, FMD_PID_STEP_FIRST);
	int second = step_holds(ctx, task, FMD_PID_STEP_SECOND);
	bool bind = pid_bind_task(task);
	char msg[sizeof(task->message)];
	int ds, vdsp;

	/* the one step it does: on its switch alone */
	if (task->pid->only) {
		bool to_ds = task->pid->step == FMD_PID_STEP_SECOND;
		int holds = to_ds ? second : first;

		if (holds == 1 && to_ds)
			snprintf(msg, sizeof(msg), "VCS %d of %s is unbound "
				 "from the PID %03xh; the vDSP is not unbound by "
				 "this task", task->pid->ds_vcs,
				 task->pid->des_id, task->pid->host_pid);
		else if (holds == 1)
			snprintf(msg, sizeof(msg), "vPPB %d of VCS %d is "
				 "unbound from the PID %03xh; the Downstream ES "
				 "VCS is not unbound by this task",
				 task->vppb_id, task->vcs_id,
				 task->pid->ds_pid);
		else
			snprintf(msg, sizeof(msg), "The Configure PID Binding "
				 "command was answered Success, and the %s %s",
				 to_ds ? "Downstream ES VCS" : "vDSP",
				 read_text(holds));
		pid_end(ctx, task, holds == 1, holds == 1 ? CXLMI_RET_SUCCESS :
			holds < 0 ? STEP_UNKNOWN : STEP_NOT_DONE, msg);
		return;
	}
	if (first == 1 && second == 1) {
		snprintf(msg, sizeof(msg), bind ?
			 "vPPB %d of VCS %d is bound to the PID %03xh, and VCS "
			 "%d of %s to the PID %03xh" :
			 "vPPB %d of VCS %d is unbound from the PID %03xh, and "
			 "VCS %d of %s from the PID %03xh", task->vppb_id,
			 task->vcs_id, task->pid->ds_pid, task->pid->ds_vcs,
			 task->pid->des_id, task->pid->host_pid);
		pid_end(ctx, task, true, CXLMI_RET_SUCCESS, msg);
		return;
	}
	ds = bind ? first : second;
	vdsp = bind ? second : first;
	snprintf(msg, sizeof(msg), "Both Configure PID Binding commands were "
		 "answered Success, and the switches do not read the %s: the "
		 "Downstream ES VCS %s, the vDSP %s",
		 bind ? "binding" : "unbinding", read_text(ds),
		 read_text(vdsp));
	pid_end(ctx, task, false, first < 0 || second < 0 ? STEP_UNKNOWN :
		STEP_NOT_DONE, msg);
}

/*
 * The step of @task that is under way is over, with @rc (a return code, or
 * STEP_NOT_DONE, STEP_UNKNOWN): the next one is sent, as long as each is
 * answered at once, until one runs in the background or the task ends.
 */
static void pid_next(struct fmd_ctx *ctx, struct fmd_task *task, int rc)
{
	struct fmd_pid_task *p = task->pid;
	char msg[512], buf[64];

	for (;;) {
		switch (p->step) {
		case FMD_PID_STEP_FIRST:
			if (rc != CXLMI_RET_SUCCESS) {
				snprintf(msg, sizeof(msg), "Configure PID "
					 "Binding, %s, failed: %s; nothing "
					 "else was sent",
					 step_name(task, p->step),
					 outcome_text(rc, buf, sizeof(buf)));
				pid_end(ctx, task, false, rc, msg);
				return;
			}
			/* the vDSP alone: the task is over */
			if (p->only) {
				pid_verify(ctx, task);
				return;
			}
			p->step = FMD_PID_STEP_SECOND;
			task->percent = 50;
			break;
		case FMD_PID_STEP_SECOND:
			if (rc == CXLMI_RET_SUCCESS) {
				pid_verify(ctx, task);
				return;
			}
			if (rc == STEP_UNKNOWN) {
				snprintf(msg, sizeof(msg), "Configure PID "
					 "Binding, %s: %s; the first step is "
					 "left done", step_name(task, p->step),
					 outcome_text(rc, buf, sizeof(buf)));
				pid_end(ctx, task, false, rc, msg);
				return;
			}
			/* the Downstream ES VCS alone: nothing to undo */
			if (p->only) {
				snprintf(msg, sizeof(msg), "Configure PID "
					 "Binding, %s, failed: %s; nothing "
					 "else was sent",
					 step_name(task, p->step),
					 outcome_text(rc, buf, sizeof(buf)));
				pid_end(ctx, task, false, rc > 0 ? rc :
					STEP_NOT_DONE, msg);
				return;
			}
			/* half a binding that was there: not the task's */
			if (p->half) {
				snprintf(msg, sizeof(msg), "Configure PID "
					 "Binding, %s, failed: %s; VCS %d of %s "
					 "was bound to the PID %03xh before the "
					 "task, and is left so",
					 step_name(task, p->step),
					 outcome_text(rc, buf, sizeof(buf)),
					 p->ds_vcs, p->des_id, p->host_pid);
				pid_end(ctx, task, false, rc > 0 ? rc :
					STEP_NOT_DONE, msg);
				return;
			}
			p->step2_rc = rc > 0 ? (uint16_t)rc : 0;
			snprintf(p->step2_why, sizeof(p->step2_why), "%s",
				 outcome_text(rc, buf, sizeof(buf)));
			p->step = FMD_PID_STEP_UNDO;
			break;
		case FMD_PID_STEP_UNDO:
			if (rc == CXLMI_RET_SUCCESS)
				snprintf(msg, sizeof(msg), "Configure PID "
					 "Binding, %s, failed: %s; the first "
					 "step was undone",
					 step_name(task, FMD_PID_STEP_SECOND),
					 p->step2_why);
			else
				snprintf(msg, sizeof(msg), "Configure PID "
					 "Binding, %s, failed: %s; undoing the "
					 "first step failed too (%s): VCS %d "
					 "of %s and vPPB %d of VCS %d of %s "
					 "are left half bound",
					 step_name(task, FMD_PID_STEP_SECOND),
					 p->step2_why,
					 outcome_text(rc, buf, sizeof(buf)),
					 p->ds_vcs, p->des_id, task->vppb_id,
					 task->vcs_id, task->switch_id);
			/* how the second step failed is what is reported,
			 * unless what the undo did is not known */
			pid_end(ctx, task, false, rc == STEP_UNKNOWN ? rc :
				p->step2_rc ? p->step2_rc : STEP_NOT_DONE, msg);
			return;
		}

		/*
		 * The next step, to a switch that is still reached (else
		 * what the task did is not known, and the record of the
		 * last step stays open): its record first
		 */
		if (!step_switch(ctx, task)) {
			snprintf(msg, sizeof(msg), "Configure PID Binding, %s, "
				 "was not sent: its switch is no longer a PBR "
				 "switch this FM reaches; what was done is not "
				 "known", step_name(task, p->step));
			pid_end(ctx, task, false, STEP_UNKNOWN, msg);
			return;
		}
		if (fmd_journal_pid(ctx, task)) {
			snprintf(msg, sizeof(msg), "The journal's record of %s "
				 "could not be written: it was not sent, and "
				 "the first step is left done",
				 step_name(task, p->step));
			pid_end(ctx, task, false, STEP_NOT_DONE, msg);
			return;
		}
		rc = step_send(ctx, task);
		/* no response: followed with 0002h, as one under way is */
		if (rc == CXLMI_RET_BACKGROUND || rc == -1) {
			p->waiting = true;
			p->lost = rc == -1;
			task->failed_polls = 0;
			return;
		}
	}
}

/* -errno for a first step refused with @rc */
static int pid_refused(int rc)
{
	switch (rc) {
	case CXLMI_RET_RETRY:
	case CXLMI_RET_BUSY:
		return -EAGAIN;
	case CXLMI_RET_UNSUPPORTED:
		return -EOPNOTSUPP;
	case CXLMI_RET_INPUT:
		return -EPROTO;
	default:
		return -EIO;
	}
}

/*
 * @task, made, goes: its first step is recorded and sent, and it is listed
 * unless that was refused at once (then it is discarded). What
 * fmd_pid_task_start() returns.
 */
static int pid_task_go(struct fmd_ctx *ctx, struct fmd_task *task, char *why,
		       size_t len)
{
	int rc;

	fmd_op_id(ctx, task->id, sizeof(task->id));
	if (fmd_journal_pid(ctx, task)) {
		fmd_task_discard(task);
		return FMD_JOURNAL_UNAVAILABLE;
	}
	rc = step_send(ctx, task);
	if (rc != CXLMI_RET_SUCCESS && rc != CXLMI_RET_BACKGROUND && rc != -1) {
		/* refused at once: nothing is under way */
		fmd_journal_end(ctx, task->id, "Failed");
		snprintf(why, len, "Configure PID Binding, %s, was refused: %s",
			 step_name(task, task->pid->step),
			 cxlmi_cmd_retcode_tostr((uint16_t)rc));
		fmd_task_discard(task);
		return pid_refused(rc);
	}

	fmd_task_list(ctx, task);
	fmd_info(ctx, "Task %s: %s of vPPB %d of VCS %d of %s and VCS %d of %s "
		 "(Host PID %03xh, Downstream ES PID %03xh) started", task->id,
		 pid_bind_task(task) ? "PID bind" : "PID unbind", task->vppb_id,
		 task->vcs_id, task->switch_id, task->pid->ds_vcs,
		 task->pid->des_id, task->pid->host_pid, task->pid->ds_pid);
	if (rc == CXLMI_RET_SUCCESS) {
		pid_next(ctx, task, CXLMI_RET_SUCCESS);
	} else {
		/* in the background, or no response: followed with 0002h */
		task->pid->waiting = true;
		task->pid->lost = rc == -1;
	}
	return FMD_OP_STARTED;
}

int fmd_pid_task_start(struct fmd_ctx *ctx, bool bind, struct fmd_switch *hes,
		       uint8_t vcs_id, uint8_t vppb_id, struct fmd_switch *des,
		       uint8_t ds_vcs, const struct fmd_pid_hmat *hmat,
		       struct fmd_task **out, char *why, size_t len)
{
	struct fmd_vcs *vcs, *w = NULL;
	struct fmd_pid_task plan = { 0 };
	struct fmd_vppb *vppb;
	struct fmd_task *task;
	int rc;

	*out = NULL;
	why[0] = '\0';
	if (!fmd_pid_managed(ctx))
		return -EPERM;
	/* what is not asked for is computed (pid_hmat()) */
	if (bind)
		plan.hmat = hmat ? *hmat : (struct fmd_pid_hmat) {
			.lat_unset = true, .bw_unset = true,
		};
	vcs = fmd_switch_find_vcs(hes, vcs_id);
	vppb = vcs ? fmd_vcs_find_vppb(vcs, vppb_id) : NULL;
	if (!vppb)
		return -ENOENT;
	if (bind) {
		w = des ? fmd_switch_find_vcs(des, ds_vcs) : NULL;
		if (!w) {
			snprintf(why, len, "no VCS %d of %s", ds_vcs,
				 des ? des->base.id : "a switch not found");
			return -ENOENT;
		}
	}
	if (!pid_switch_ok(hes)) {
		snprintf(why, len, "%s is not a PBR switch of this FM's whose "
			 "PID targets are read", hes->base.id);
		return -EINVAL;
	}
	if (vcs->state != VCS_ENABLED || fmd_vcs_ds_es(hes, vcs) || !vppb_id) {
		snprintf(why, len, "vPPB %d of VCS %d is no vDSP of an enabled "
			 "Host ES VCS", vppb_id, vcs_id);
		return -EINVAL;
	}
	/* what the switches were read as: under the topology read lock, as
	 * the Redfish handlers resolve bindings */
	fmd_topology_rdlock(&ctx->topology);
	rc = bind ? pid_bind_rule(ctx, hes, vcs, vppb, des, w, &plan, why, len) :
		    pid_unbind_rule(ctx, hes, vcs, vppb, &des, &w, &plan, why,
				    len);
	fmd_topology_rdunlock(&ctx->topology);
	if (rc)
		return rc;
	if (fmd_pid_task_holds(ctx, hes->base.id, vcs_id, vppb_id) ||
	    fmd_pid_task_holds(ctx, des->base.id, w->vcs_id, -1)) {
		snprintf(why, len, "a PID binding task of the vPPB or of the "
			 "Downstream ES VCS is under way");
		return -EBUSY;
	}

	task = fmd_task_calloc(1, sizeof(*task));
	if (task)
		task->pid = fmd_task_calloc(1, sizeof(*task->pid));
	if (!task || !task->pid) {
		free(task);
		return -ENOMEM;
	}
	task->kind = bind ? FMD_TASK_PID_BIND : FMD_TASK_PID_UNBIND;
	task->state = FMD_TASK_RUNNING;
	snprintf(task->switch_id, sizeof(task->switch_id), "%s", hes->base.id);
	task->vcs_id = vcs_id;
	task->vppb_id = vppb_id;
	task->ld_id = FMD_LD_NONE;
	*task->pid = plan;
	snprintf(task->pid->des_id, sizeof(task->pid->des_id), "%s",
		 des->base.id);
	task->pid->ds_vcs = w->vcs_id;
	/* half a binding: the Host ES step alone */
	task->pid->step = task->pid->half ? FMD_PID_STEP_SECOND :
					    FMD_PID_STEP_FIRST;
	task->percent = task->pid->half ? 50 : 0;
	rc = pid_task_go(ctx, task, why, len);
	if (rc == FMD_OP_STARTED)
		*out = task;
	return rc;
}

void fmd_pid_task_poll(struct fmd_ctx *ctx, struct fmd_task *task)
{
	struct cxlmi_cmd_fmapi_configure_pid_binding_req req;
	struct fmd_pid_task *p = task->pid;
	struct fmd_switch *sw;
	int status, percent = 0;
	uint16_t rc = 0;

	if (!p->waiting)
		return;
	sw = step_req(ctx, task, p->step, &req, NULL);
	if (!sw) {
		pid_end(ctx, task, false, STEP_UNKNOWN, "The switch of the "
			"step under way is gone: what it did is not known");
		return;
	}
	/* one no longer reached is asked nothing */
	status = !pid_switch_reached(sw) ? -EIO :
		 fmd_switch_bg_status(ctx, sw, 0x5706, &percent, &rc);
	if (status < 0) {
		char msg[256];

		if (++task->failed_polls < PID_POLL_TRIES)
			return;
		/* it may still be carrying the step out: nothing is read,
		 * and nothing undone */
		snprintf(msg, sizeof(msg), "Configure PID Binding, %s: %s does "
			 "not answer Background Operation Status, or is no "
			 "longer reached: what it did is not known",
			 step_name(task, p->step), sw->base.id);
		pid_end(ctx, task, false, STEP_UNKNOWN, msg);
		return;
	}
	task->failed_polls = 0;
	if (status > 0) {
		task->percent = (p->step == FMD_PID_STEP_FIRST ? 0 : 50) +
				percent / 2;
		return;
	}
	p->waiting = false;
	/*
	 * A step that had no response: nothing is under way, so what the
	 * switch reads is what it did. The Return Code is not looked at: it
	 * may be of another command.
	 */
	if (p->lost) {
		p->lost = false;
		pid_next(ctx, task, step_unanswered(ctx, task));
		return;
	}
	/*
	 * Return Code is that of "the last command executed in the
	 * background": with Success, the switch is read to see that it was
	 * this one (another may have run since)
	 */
	if (rc == CXLMI_RET_SUCCESS && step_holds(ctx, task, p->step) == 0)
		pid_next(ctx, task, STEP_NOT_DONE);
	else
		pid_next(ctx, task, rc);
}

/*
 * ISL Down: the PID bindings an ISL that went down was on
 * (ctx->pbr.isl_users, listed by fmd_pbr_sync() before any route was
 * written round it) are unbound, once the routes go round it. "FM tasks
 * for the resolution of an ISL Down event involves the following:
 * Unbinding any affected VHs' vDSP; Unbinding any affected VHs' vUSP"
 * (CXL r4.0 Section 7.7.11.4.1), and "The FM manages any required
 * topology changes associated with an ISL Link Down event, including
 * clearing the PID binding between the Upstream ES and Downstream ES VCSs,
 * which is presented to the host as a hot-remove of the Downstream ES VCS"
 * (Section 7.7.12.6.3). Each binding is unbound by a task of its own, as
 * #Cxl.UnbindPID unbinds one: the vDSP first, then the Downstream ES VCS,
 * each step journaled, from what was listed, not from what the vDSP reads
 * now. A half whose switch is not reached (the fabric is cut in two) is
 * not sent anything: the other half is unbound alone (cxl-fmd's choice,
 * so that what is reached does not keep a binding that leads nowhere), and
 * the half that is left is, once its switch is reached again.
 */

/* whether the vDSP of @u reads bound to its PID, as @hes was last read */
static bool isl_vdsp_bound(struct fmd_switch *hes, const struct fmd_isl_user *u)
{
	struct fmd_vcs *vcs = fmd_switch_find_vcs(hes, u->vcs);
	struct fmd_vppb *vppb = vcs ? fmd_vcs_find_vppb(vcs, u->vppb) : NULL;

	return vppb && vppb->binding_status == FMD_VPPB_BOUND_PBR &&
	       vppb->bound_pbr_id == u->ds_pid;
}

/*
 * ... of the Downstream ES VCS of @u, as @des was last read (one whose
 * binding was not read is taken as bound)
 */
static bool isl_vusp_bound(struct fmd_switch *des, const struct fmd_isl_user *u)
{
	struct fmd_vcs *vcs = fmd_switch_find_vcs(des, u->ds_vcs);

	return vcs && (!vcs->pid_binding.read ||
		       vcs->pid_binding.pid == u->host_pid);
}

/* The halves of @u that read unbound, or whose switch is gone, are done */
static bool isl_user_done(struct fmd_ctx *ctx, struct fmd_isl_user *u)
{
	struct fmd_switch *hes = fmd_topology_find_switch(&ctx->topology, u->hes);
	struct fmd_switch *des = fmd_topology_find_switch(&ctx->topology, u->des);

	if (!u->vdsp_done && (!hes || (pid_switch_ok(hes) &&
				       !isl_vdsp_bound(hes, u))))
		u->vdsp_done = true;
	if (!u->vusp_done && (!des || (pid_switch_ok(des) &&
				       !isl_vusp_bound(des, u))))
		u->vusp_done = true;
	return u->vdsp_done && u->vusp_done;
}

/*
 * The task that unbinds what of @u is left, of a switch that is reached:
 * the vDSP (@first), then the Downstream ES VCS (@second), or either alone
 */
static int isl_unbind_start(struct fmd_ctx *ctx, const struct fmd_isl_user *u,
			    bool first, bool second, char *why, size_t len)
{
	struct fmd_task *task;

	task = fmd_task_calloc(1, sizeof(*task));
	if (task)
		task->pid = fmd_task_calloc(1, sizeof(*task->pid));
	if (!task || !task->pid) {
		free(task);
		return -ENOMEM;
	}
	task->kind = FMD_TASK_PID_UNBIND;
	task->state = FMD_TASK_RUNNING;
	snprintf(task->switch_id, sizeof(task->switch_id), "%s", u->hes);
	task->vcs_id = u->vcs;
	task->vppb_id = u->vppb;
	task->ld_id = FMD_LD_NONE;
	snprintf(task->pid->des_id, sizeof(task->pid->des_id), "%s", u->des);
	task->pid->ds_vcs = u->ds_vcs;
	task->pid->host_pid = u->host_pid;
	task->pid->ds_pid = u->ds_pid;
	task->pid->step = first ? FMD_PID_STEP_FIRST : FMD_PID_STEP_SECOND;
	task->pid->only = !(first && second);
	task->percent = first ? 0 : 50;
	return pid_task_go(ctx, task, why, len);
}

int fmd_pid_isl_unbind(struct fmd_ctx *ctx)
{
	int left = 0;

	if (!fmd_pid_managed(ctx))
		return 0;
	for (int i = 0; i < ctx->pbr.nisl_users;) {
		struct fmd_isl_user *u = &ctx->pbr.isl_users[i];
		struct fmd_switch *hes, *des;
		bool first, second;
		char why[256];
		int rc;

		if (isl_user_done(ctx, u)) {
			fmd_info(ctx, "%s: the PID binding of vPPB %d of VCS %d "
				 "and VCS %d of %s, which was on the "
				 "Inter-Switch Link that went down out %s, is "
				 "unbound", u->hes, u->vppb, u->vcs, u->ds_vcs,
				 u->des, u->where);
			memmove(u, u + 1, (size_t)(ctx->pbr.nisl_users - i - 1) *
			       sizeof(*u));
			ctx->pbr.nisl_users--;
			continue;
		}
		i++;
		/* one under way: it goes on (fmd_tasks_poll()) */
		if (fmd_pid_task_holds(ctx, u->hes, u->vcs, u->vppb) ||
		    fmd_pid_task_holds(ctx, u->des, u->ds_vcs, -1)) {
			left++;
			continue;
		}
		hes = fmd_topology_find_switch(&ctx->topology, u->hes);
		des = fmd_topology_find_switch(&ctx->topology, u->des);
		first = !u->vdsp_done && pid_switch_ok(hes);
		second = !u->vusp_done && pid_switch_ok(des);
		/* nothing is sent to a switch that is not reached */
		if (!first && !second)
			continue;
		if (!fmd_retry_due(&u->retry)) {
			left += u->retry.failures < FMD_RETRY_MAX;
			continue;
		}
		rc = isl_unbind_start(ctx, u, first, second, why, sizeof(why));
		/* done at once: the next pass drops it, which reads it so */
		if (rc == FMD_OP_STARTED && isl_user_done(ctx, u))
			continue;
		left++;
		if (rc != FMD_OP_STARTED)
			fmd_warn(ctx, "%s: the PID binding of vPPB %d of VCS %d, "
				 "on the Inter-Switch Link that went down out "
				 "%s, was not unbound: %s (%d)", u->hes, u->vppb,
				 u->vcs, u->where, why[0] ? why : "-", rc);
		if (fmd_retry_failed(&u->retry))
			fmd_warn(ctx, "%s: the PID binding of vPPB %d of VCS %d "
				 "is not tried again: unbind it with "
				 "#Cxl.UnbindPID", u->hes, u->vppb, u->vcs);
	}
	return left;
}

/*
 * Mock
 */

void fmd_mock_pid_apply(struct fmd_switch *sw,
			const struct cxlmi_cmd_fmapi_configure_pid_binding_req *req)
{
	struct fmd_vcs *vcs = fmd_switch_find_vcs(sw, req->target_vcs);
	bool bind = (req->operation & 0x7) == PID_OP_BIND;
	struct fmd_vppb *vppb;

	if (!vcs)
		return;
	if (fmd_vcs_ds_es(sw, vcs)) {
		vcs->pid_binding = (struct fmd_pid_binding) {
			.read = true,
			.pid = bind ? req->pid & FMD_PID_MASK : FMD_PID_NONE,
		};
		if (bind) {
			vcs->pid_binding.lat_base = req->latency_entry_base_unit;
			vcs->pid_binding.lat = req->latency_entry;
			vcs->pid_binding.bw_base = req->bw_entry_base_unit;
			vcs->pid_binding.bw = req->bw_entry;
		}
		return;
	}
	vppb = fmd_vcs_find_vppb(vcs, req->target_vppb);
	if (!vppb)
		return;
	vppb->binding_status = bind ? FMD_VPPB_BOUND_PBR : FMD_VPPB_UNBOUND;
	vppb->bound_pbr_id = bind ? req->pid & FMD_PID_MASK : 0;
	vppb->bound_port_id = 0;
	vppb->bound_ld_id = FMD_VPPB_NO_LD;
}

/*
 * Whether the mock switch @sw takes @req, as the PBR simulator does
 * (pid_binding_apply() in tests/pbr-sim.c): the operation is Bind or
 * Unbind, of an enabled VCS. A Downstream ES VCS is bound to a PID other
 * than FFFh only when it is unbound, and unbound only from the PID it is
 * bound to. Of another VCS, the vPPB is a vDSP (not vPPB 0, the vUSP):
 * bound only when it is unbound, and unbound only when it is bound to that
 * PID (not to a port or an LD). Table 7-127 lists Invalid Input among the
 * return codes, and says nothing of which requests it is for: these are
 * the mock's choice, the simulator's.
 */
static bool mock_pid_valid(const struct fmd_switch *sw,
			   const struct cxlmi_cmd_fmapi_configure_pid_binding_req *req)
{
	uint8_t op = req->operation & 0x7;
	uint16_t pid = req->pid & FMD_PID_MASK;
	struct fmd_vcs *vcs = fmd_switch_find_vcs((struct fmd_switch *)sw,
						  req->target_vcs);
	const struct fmd_vppb *vppb;

	if (op > PID_OP_UNBIND || !vcs || vcs->state != VCS_ENABLED)
		return false;
	if (fmd_vcs_ds_es(sw, vcs)) {
		bool bound = vcs->pid_binding.read &&
			     vcs->pid_binding.pid != FMD_PID_NONE;

		if (op == PID_OP_BIND)
			return !bound && pid != FMD_PID_NONE;
		return bound && vcs->pid_binding.pid == pid;
	}
	vppb = req->target_vppb ? fmd_vcs_find_vppb(vcs, req->target_vppb) :
				  NULL;
	if (!vppb)
		return false;
	if (op == PID_OP_BIND)
		return vppb->binding_status == FMD_VPPB_UNBOUND &&
		       pid != FMD_PID_NONE;
	return vppb->binding_status == FMD_VPPB_BOUND_PBR &&
	       vppb->bound_pbr_id == pid;
}

bool fmd_pid_task_asks(struct fmd_ctx *ctx, const struct fmd_task *task,
		       const struct fmd_switch *sw)
{
	struct cxlmi_cmd_fmapi_configure_pid_binding_req req;

	return task->pid->waiting &&
	       step_req(ctx, task, task->pid->step, &req, NULL) == sw;
}

/*
 * The mock switch's answer: Busy while it runs another command in the
 * background, Invalid Input for what it would not take (mock_pid_valid()),
 * a fault due, then Success at once, or Background Command Started with
 * "bind_time_ms"
 */
int fmd_mock_pid_binding(struct fmd_switch *sw,
			 const struct cxlmi_cmd_fmapi_configure_pid_binding_req *req)
{
	uint8_t op = req->operation & 0x7;
	uint16_t rc = CXLMI_RET_SUCCESS;
	bool busy = sw->mock_pid_done_ms != 0;

	for (int v = 0; v < sw->num_vcs && !busy; v++)
		for (int i = 0; i < sw->vcs[v].num_vppbs; i++)
			busy |= sw->vcs[v].vppbs[i].mock_done_ms != 0;
	if (busy)
		return CXLMI_RET_BUSY;
	if (!mock_pid_valid(sw, req))
		return CXLMI_RET_INPUT;

	sw->mock_pid_ops[op]++;
	for (int i = 0; i < sw->mock_npid_faults; i++) {
		if (sw->mock_pid_fault[i].op == op &&
		    sw->mock_pid_fault[i].nth == sw->mock_pid_ops[op])
			rc = sw->mock_pid_fault[i].rc;
	}
	/* at once, as a switch that does not start a background operation */
	if (rc == CXLMI_RET_BUSY || rc == CXLMI_RET_UNSUPPORTED ||
	    !sw->mock_bind_time_ms) {
		if (rc == CXLMI_RET_SUCCESS)
			fmd_mock_pid_apply(sw, req);
		return rc;
	}
	sw->mock_pid_req = *req;
	sw->mock_pid_done_ms = fmd_mono_ms() + sw->mock_bind_time_ms;
	sw->mock_bg_opcode = 0x5706;
	sw->mock_bg_rc = rc;
	return CXLMI_RET_BACKGROUND;
}

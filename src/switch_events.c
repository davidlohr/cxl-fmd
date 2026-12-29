// SPDX-License-Identifier: BSD-3-Clause
/*
 * The event logs of a switch
 *
 * A switch tells the FM what has happened on it with event records in its
 * logs (CXL r4.0 Section 7.6.8), read with Get Event Records (0100h) and
 * returned to it with Clear Event Records (0101h):
 *
 *  - A Physical Switch Event Record (Table 7-79) for a port whose link
 *    state or slot status has changed. For a device plugged into a port,
 *    or pulled out of an unbound one, "The switch notifies the FM by
 *    generating Physical Switch Event Records" (Section 7.6.6.7), and "FM
 *    issues the Get Physical Port State command for the physical port that
 *    has linked up to discover the connected device type". Each port a
 *    record names is read again.
 *  - A Virtual CXL Switch Event Record (Table 7-80) for a vPPB, among other
 *    things when its binding has changed. "Successful bind and unbind
 *    operations generate events to the Informational Event Log. Failed bind
 *    and unbind operations generate events to the Warning Event Log." A
 *    Binding Change ends the task following that vPPB, if one is and the
 *    record's binding fields (33h-35h) fit it; any other has the VCSs
 *    read again. Nothing else in these records is acted on.
 *
 * Not every removal gives a Physical Switch Event Record. Of a surprise
 * removal, "The switch notifies the FM ... by generating Virtual CXL Switch
 * Event Records for the change in link status and Presence Detect, as
 * applicable" (Section 7.6.6.8), and of an SLD or PCIe device on a bound
 * port, "the FM can be notified but is not involved" (Section 7.6.6.7).
 * Such a removal is found when the ports are read again: after a log
 * overflowed, or on the --rescan timer.
 *
 * A switch behind another, in a PBR fabric, is reached through the endpoint
 * of the first one along a path (fmd_switch.path), and every command here
 * goes along it: the logs are those of the switch the path leads to, and a
 * record's handle is of one log of one switch. Such a switch is asked for
 * no MCTP Event Notification (fmd_switch_events_enable()), and one from
 * the endpoint is of the first switch (fmd_component_on_ep()), so its logs
 * are read when the --event-poll timer is due, at the start, and after a
 * re-scan that found something new. How a PBR switch with no MCTP endpoint
 * of its own notifies the FM is not relied on (cxl-fmd's choice).
 *
 * A record that is read is cleared: "event records shall be cleared from the
 * device for the device to recycle those entries for a future event". A
 * switch whose logs are never read fills them and loses what comes after.
 * But for one that could not be kept, for want of memory: it stays in the
 * switch with those after it, to be read again (fmd_event_log_drain()).
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cxl-fmd.h"

/* Get Event Records, Tables 8-231 and 8-232 */
#define EVENT_LOG_INFO		0
#define EVENT_LOG_WARNING	1
#define EVENT_LOG_FATAL		3

/* Event Record Identifiers, Table 8-221 */
static const uint8_t physical_switch_uuid[0x10] = CXLMI_EVENT_UUID_PHYSICAL_SWITCH;
static const uint8_t virtual_switch_uuid[0x10] = CXLMI_EVENT_UUID_VIRTUAL_SWITCH;

/* what the logs of one switch said */
struct switch_events {
	uint8_t ports[32];	/* bit n: port n has changed */
	int nports;
	bool everything;	/* a log overflowed: records were lost */
	bool bindings;		/* a Binding Change no task follows */
};

/*
 * One record. The fields after the common part start at 30h, which is
 * data[0] of struct cxlmi_event_record.
 */
static void handle_record(struct fmd_ctx *ctx, struct fmd_switch *sw, int log,
			  struct cxlmi_event_record *rec,
			  struct switch_events *ev)
{
	if (!memcmp(rec->uuid, physical_switch_uuid, sizeof(physical_switch_uuid))) {
		/* Table 7-79: 30h Physical Port ID, 31h Event Type */
		uint8_t port = rec->data[0];

		fmd_dbg(ctx, "%s: physical switch event %d on port %d",
			sw->base.id, rec->data[1], port);
		if (!(ev->ports[port / 8] & (1 << (port % 8)))) {
			ev->ports[port / 8] |= 1 << (port % 8);
			ev->nports++;
		}
		return;
	}

	if (!memcmp(rec->uuid, virtual_switch_uuid, sizeof(virtual_switch_uuid))) {
		/* Table 7-80: 30h VCS ID, 31h vPPB ID, 32h Event Type */
		uint8_t vcs_id = rec->data[0], vppb_id = rec->data[1];

		fmd_dbg(ctx, "%s: virtual switch event %d on vPPB %d of VCS %d, "
			"binding status %d", sw->base.id, rec->data[2], vppb_id,
			vcs_id, rec->data[3]);
		/*
		 * 00h = Binding Change; a failed one is in the Warning log.
		 * One that no task follows, or whose binding fields (33h-35h)
		 * do not fit the task that does, is a bind or unbind cxl-fmd
		 * did not ask for, or not the one it is waiting for: by
		 * another FM, through another CCI, by the switch, or an
		 * earlier one of the same vPPB. Its VCS is read again rather
		 * than taking those fields as they are (cxl-fmd's choice).
		 */
		if (rec->data[2] == 0x00 &&
		    !fmd_task_binding_changed(ctx, sw, vcs_id, vppb_id,
					      log == EVENT_LOG_WARNING,
					      rec->data[3], rec->data[4],
					      rec->data[5])) {
			fmd_info(ctx, "%s: vPPB %d of VCS %d changed binding, "
				 "and no task of cxl-fmd's was waiting for it",
				 sw->base.id, vppb_id, vcs_id);
			ev->bindings = true;
		}
		return;
	}

	fmd_dbg(ctx, "%s: event record of a kind that is not acted on", sw->base.id);
}

/*
 * Each record of a switch's log: kept, and acted on. One that could not be
 * kept is not acted on either: it is left in the switch (-1), and is both
 * when it is read again.
 */
static int switch_record(struct fmd_ctx *ctx, struct fmd_component *comp,
			 int which, const struct cxlmi_event_record *rec,
			 void *arg)
{
	struct fmd_switch *sw = fmd_to_switch(comp);

	/* whatever it is: it is not in the switch any more once cleared */
	if (fmd_log_add(comp, which, rec))
		return -1;
	handle_record(ctx, sw, which, (struct cxlmi_event_record *)rec, arg);
	return 0;
}

/* Read one log of a switch to its end, clearing what is read */
static int drain_log(struct fmd_ctx *ctx, struct fmd_switch *sw, int log,
		     struct switch_events *ev)
{
	struct cxlmi_tunnel_info tbuf;
	struct fmd_overflow o;
	int rc;

	rc = fmd_event_log_drain(ctx, &sw->base, fmd_switch_tunnel(sw, &tbuf),
				 log, switch_record, ev, &o);
	if (o.set) {
		ev->everything = true;
		fmd_log_overflowed(&sw->base, log, o.count, o.first_ns, o.last_ns,
				   o.marked ? &o.before : NULL);
	}
	return rc;
}

/* The logs of one switch, and what follows from them */
static void switch_events(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	struct switch_events ev = { 0 };
	uint8_t ids[256];
	int n = 0;

	/* Informational, Warning, Failure, Fatal: a switch has no fifth */
	for (int log = EVENT_LOG_INFO; log <= EVENT_LOG_FATAL; log++) {
		int rc = drain_log(ctx, sw, log, &ev);

		/* a log the switch cannot be asked for is none of ours */
		if (rc)
			fmd_dbg(ctx, "%s: event log %d not read", sw->base.id, log);
		/*
		 * No answer at all, along a path: the path may lead there
		 * no more, which the next re-scan finds
		 * (fmd_pbr_path_check()). Its other logs would each be
		 * waited for as long, with every request held off the
		 * fabric meanwhile: they are left for the next time
		 * (cxl-fmd's choice).
		 */
		if (rc < 0 && fmd_path_len(&sw->path)) {
			fmd_dbg(ctx, "%s: no answer along its path: its other "
				"event logs are not asked for now", sw->base.id);
			break;
		}
	}

	/* records were lost: what they said is only in the switch itself */
	if (ev.everything) {
		fmd_warn(ctx, "%s: an event log overflowed, reading the switch again",
			 sw->base.id);
		fmd_switch_rediscover(ctx, sw);
		return;
	}

	if (!ev.nports) {
		/*
		 * Every VCS: there is no 5200h for one VCS that is cheaper
		 * to keep apart, and another may have changed as well.
		 */
		if (ev.bindings)
			fmd_vcs_refresh(ctx, sw);
		return;
	}
	for (int id = 0; id < 256; id++) {
		if (ev.ports[id / 8] & (1 << (id % 8)))
			ids[n++] = id;
	}
	fmd_info(ctx, "%s: %d port(s) changed, reading them again", sw->base.id, n);
	fmd_switch_refresh_ports(ctx, sw, ids, n);
}

void fmd_switch_events_poll(struct fmd_ctx *ctx)
{
	fmd_switch_events_poll_ep(ctx, NULL);
}

int fmd_switch_events_poll_ep(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep)
{
	struct fmd_component *comp;
	struct fmd_switch **switches;
	int n = 0, devices;

	if (!ctx || !ctx->cxlmi)
		return -1;

	pthread_rwlock_wrlock(&ctx->fabric_lock);

	/* the list first: reading a port again can add to the topology */
	switches = calloc(ctx->topology.root->switch_count ?
			  ctx->topology.root->switch_count : 1, sizeof(*switches));
	if (!switches) {
		pthread_rwlock_unlock(&ctx->fabric_lock);
		return -1;
	}
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		/*
		 * a log that is the host's is not drained, nor is one of a
		 * PBR switch whose primary FM cxl-fmd is not: Get Event
		 * Records is not a command it accepts from another. Nor
		 * one of a switch that is not where its path leads
		 * (fmd_pbr_path_check()): what answers there is another
		 * component, and Clear Event Records would take its
		 * records, not this one's.
		 */
		if (likely(comp->ep) && fmd_endpoint_owns_events(ctx, comp->ep) &&
		    fmd_component_on_ep(comp, ep) &&
		    !fmd_pbr_observe_only(fmd_to_switch(comp)) &&
		    !fmd_to_switch(comp)->pbr.unreachable &&
		    n < ctx->topology.root->switch_count)
			switches[n++] = fmd_to_switch(comp);
	}

	/*
	 * Out a port, the switch is whatever the port has on it now: the
	 * last re-scan saw to it that it was this one, and the link may have
	 * another on it since. What is there is asked who it is before a log
	 * is read and cleared, so that no record of another switch is taken
	 * for this one's (fmd_pbr_path_answers()).
	 */
	for (int i = 0; i < n; i++) {
		/*
		 * nor one an Inter-Switch Link that went down leaves out of
		 * reach, which a log read before this one may have said
		 * (fmd_pbr_isl_down())
		 */
		if (switches[i]->pbr.unreachable)
			continue;
		if (fmd_pbr_path_answers(ctx, switches[i]))
			switch_events(ctx, switches[i]);
	}
	free(switches);

	/* and the logs of the memory devices, which are kept the same way */
	devices = fmd_device_logs_poll(ctx, ep);

	pthread_rwlock_unlock(&ctx->fabric_lock);
	return n + devices;
}

/*
 * Ask a switch to send an Event Notification when one of its four logs has
 * a new record, and when a background operation completes (Set MCTP Event
 * Interrupt Policy, 0105h). A switch that will not is still read on the
 * timer, and so is one whose logs are the host's: those are not asked for.
 * Nor is a switch reached along a path: the endpoint is another switch's,
 * and the notifications it sends are of that one's logs. Nor is a PBR
 * switch that is only observed: 0105h is not a command it accepts.
 */
void fmd_switch_events_enable(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	uint16_t want = CXLMI_EVENT_NOTIFY_INFO | CXLMI_EVENT_NOTIFY_WARN |
			CXLMI_EVENT_NOTIFY_FAIL | CXLMI_EVENT_NOTIFY_FATAL |
			CXLMI_EVENT_NOTIFY_BG_OP;
	int rc;

	sw->base.notify_unheard = false;
	if (unlikely(!sw->base.ep) || !fmd_endpoint_owns_events(ctx, sw->base.ep) ||
	    fmd_path_len(&sw->path) || fmd_pbr_observe_only(sw))
		return;

	rc = fmd_event_interrupts_enable(ctx, sw->base.ep, want,
					 &sw->base.notify_unheard);
	if (rc)
		fmd_dbg(ctx, "%s: no MCTP event notifications (%d%s%s)",
			sw->base.id, rc, rc < 0 ? ": " : "",
			rc < 0 ? strerror(-rc) : "");
}

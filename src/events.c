// SPDX-License-Identifier: GPL-2.0-only
/*
 * MCTP Event Notification (CXL r4.0 Section 8.2.10.2.8) receive path.
 *
 * A component sends its Event Notifications to the requester of its last Set
 * MCTP Event Interrupt Policy (Section 8.2.10.2.7). libcxlmi listens for them
 * on each endpoint cxl-fmd has asked (cxlmi_notify_enable(), from
 * fmd_event_interrupts_enable()), with a socket bound to that endpoint alone,
 * acknowledges each, and hands it to fmd_on_notification() from
 * cxlmi_notify_process(), which the main loop calls when the endpoint's fd
 * is readable.
 */

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "cxl-fmd.h"

/* Event Notification, Table 8-215 */
#define CCI_OPCODE_EVENT_NOTIFICATION	0x0106

void fmd_on_notification(struct cxlmi_endpoint *ep,
			 const struct cxlmi_notification *n, void *userdata)
{
	/* a field that ends beyond @n->size is not there */
	if (n->size < offsetof(struct cxlmi_notification, events) +
		      sizeof(n->events) ||
	    n->opcode != CCI_OPCODE_EVENT_NOTIFICATION)
		return;

	fmd_events_route(userdata, ep, n->events);
}

/*
 * An Event Notification says only which logs have records; the endpoint it
 * came on says who sent it: the logs read are those of the component on
 * that endpoint. One whose endpoint has no component whose logs are read
 * has every log read, as all of them are when the timer is due. One whose
 * component was read and failed does not: the others did not send it.
 */
void fmd_events_route(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
		      uint16_t events)
{
	unsigned int net = 0;
	uint8_t eid = 0;
	int read = 0;

	if (ep && cxlmi_endpoint_get_mctp_addr(ep, &net, &eid) == 0)
		fmd_dbg(ctx, "event notification from network %u EID %u: logs "
			"0x%04x", net, eid, events);
	else
		fmd_dbg(ctx, "event notification: logs 0x%04x", events);

	if (events & CXLMI_EVENT_NOTIFY_DCD) {
		read = ep ? fmd_dcd_poll_events_ep(ctx, ep) : 0;
		if (!read)
			fmd_dcd_poll_events(ctx);
	}

	/*
	 * One of the other four logs: a switch records there a port whose
	 * link or presence has changed, and a vPPB whose binding has. Read
	 * them now. Bit[15], a background operation that has completed, needs
	 * nothing here: the tasks are looked at on every turn of the loop.
	 */
	if (events & (CXLMI_EVENT_NOTIFY_INFO | CXLMI_EVENT_NOTIFY_WARN |
		      CXLMI_EVENT_NOTIFY_FAIL | CXLMI_EVENT_NOTIFY_FATAL)) {
		read = ep ? fmd_switch_events_poll_ep(ctx, ep) : 0;
		if (!read)
			fmd_switch_events_poll(ctx);
	}
}

/*
 * Drain the DC event log when the poll interval has elapsed. Notifications
 * only shorten the wait; the timer is what works on every transport. A DC
 * host whose state is stale is read again on the same tick, whether or not
 * the drain found anything, until it converges (fmd_dcd_retry_stale()).
 */
static void poll_dc_events_if_due(struct fmd_ctx *ctx, int64_t now)
{
	int64_t interval = (int64_t)ctx->config.event_poll_sec * 1000;

	if (!interval || unlikely(fmd_is_mock(ctx)))
		return;

	if (!ctx->next_dc_poll_ms) {
		ctx->next_dc_poll_ms = now + interval;
		return;
	}

	if (now < ctx->next_dc_poll_ms)
		return;

	fmd_dcd_poll_events(ctx);
	fmd_dcd_retry_stale(ctx);
	/* and the logs of the switches, on the same timer */
	fmd_switch_events_poll(ctx);
	ctx->next_dc_poll_ms = fmd_mono_ms() + interval;
}

/*
 * Look for new devices when the re-scan interval has elapsed, or when a
 * notification asked for it sooner.
 */
static void rescan_if_due(struct fmd_ctx *ctx, int64_t now)
{
	int64_t interval = (int64_t)ctx->config.rescan_sec * 1000;

	if (!interval || unlikely(fmd_is_mock(ctx)))
		return;

	if (!ctx->next_rescan_ms) {
		ctx->next_rescan_ms = now + interval;
		return;
	}

	if (now < ctx->next_rescan_ms)
		return;

	/*
	 * A device found now may have records in its logs already: those send
	 * no notification until they have been emptied, so read them.
	 */
	if (fmd_rescan(ctx) > 0) {
		fmd_dcd_poll_events(ctx);
		fmd_switch_events_poll(ctx);
	}
	ctx->next_rescan_ms = fmd_mono_ms() + interval;
}

/*
 * The fds of the endpoints libcxlmi listens to, in ctx->notify_fds, and the
 * endpoints in ctx->notify_eps: made again on every call, after a re-scan,
 * which is where an endpoint is opened or closed. Return how many.
 */
static size_t notify_fds(struct fmd_ctx *ctx)
{
	struct cxlmi_endpoint *ep;
	size_t n = 0;

	cxlmi_for_each_endpoint(ctx->cxlmi, ep) {
		int fd = cxlmi_notify_get_fd(ep);

		if (fd < 0)
			continue;
		if (n == ctx->notify_cap) {
			size_t cap = ctx->notify_cap ? 2 * ctx->notify_cap : 8;
			struct pollfd *fds;
			struct cxlmi_endpoint **eps;

			fds = realloc(ctx->notify_fds, cap * sizeof(*fds));
			if (!fds)
				break;
			ctx->notify_fds = fds;
			eps = realloc(ctx->notify_eps, cap * sizeof(*eps));
			if (!eps)
				break;
			ctx->notify_eps = eps;
			ctx->notify_cap = cap;
		}
		ctx->notify_fds[n] = (struct pollfd) { .fd = fd, .events = POLLIN };
		ctx->notify_eps[n++] = ep;
	}
	return n;
}

void fmd_events_free(struct fmd_ctx *ctx)
{
	free(ctx->notify_fds);
	free(ctx->notify_eps);
	ctx->notify_fds = NULL;
	ctx->notify_eps = NULL;
	ctx->notify_cap = 0;
}

int fmd_events_poll(struct fmd_ctx *ctx, int timeout_ms)
{
	int64_t now = fmd_mono_ms();
	size_t n;
	int rc;

	poll_dc_events_if_due(ctx, now);
	rescan_if_due(ctx, now);
	now = fmd_mono_ms();
	if (ctx->next_dc_poll_ms && ctx->next_dc_poll_ms - now < timeout_ms)
		timeout_ms = (int)(ctx->next_dc_poll_ms - now);
	if (ctx->next_rescan_ms && ctx->next_rescan_ms - now < timeout_ms)
		timeout_ms = (int)(ctx->next_rescan_ms - now);
	if (timeout_ms < 0)
		timeout_ms = 0;

	n = ctx->cxlmi ? notify_fds(ctx) : 0;
	if (n == 0) {
		usleep(timeout_ms * 1000);
		return 0;
	}

	rc = poll(ctx->notify_fds, n, timeout_ms);
	if (rc <= 0)
		return rc < 0 && errno != EINTR ? -errno : 0;

	/*
	 * Not under fabric_lock: the reads a notification starts take it
	 * themselves (fmd_dcd_poll_events_ep(), fmd_switch_events_poll_ep()).
	 * Endpoints are enabled on this thread only (discovery and re-scans),
	 * so no enable runs while one of them is processed.
	 */
	for (size_t i = 0; i < n; i++) {
		if (!(ctx->notify_fds[i].revents & POLLIN))
			continue;
		if (cxlmi_notify_process(ctx->notify_eps[i], ctx) < 0)
			fmd_dbg(ctx, "event notifications: %s", strerror(errno));
	}

	return 0;
}

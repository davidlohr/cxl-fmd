// SPDX-License-Identifier: GPL-2.0-only
/*
 * MCTP Event Notification (CXL r4.0 Section 8.2.10.2.8) receive path.
 *
 * Devices send Event Notification requests to the EID that enabled them with
 * Set MCTP Event Interrupt Policy. AF_MCTP only delivers inbound requests to a
 * socket bound to the message type, so the daemon binds one listener for MCTP
 * message type 08h, the CXL CCI type a memory device is opened with, and one
 * for type 07h (CXL FM-API), the type a switch CCI is opened with.
 */

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <linux/mctp.h>

#include "cxl-fmd.h"

#define MCTP_TYPE_CXL_FMAPI	0x7
#define MCTP_TYPE_CXL_CCI	0x8

#define CCI_CATEGORY_REQ	0
#define CCI_CATEGORY_RSP	1
#define CCI_CMDSET_EVENTS	0x01
#define CCI_CMD_EVENT_NOTIFY	0x06

/* Event Interrupt Settings bit 4: Dynamic Capacity Event Log */
#define CCI_EVENT_DC_LOG	(1 << 4)
#define CCI_EVENT_LOGS		0x000f	/* Informational to Fatal */

static int bind_listener(struct fmd_ctx *ctx, uint8_t type)
{
	struct sockaddr_mctp addr = {
		.smctp_family = AF_MCTP,
		.smctp_network = MCTP_NET_ANY,
		.smctp_addr.s_addr = MCTP_ADDR_ANY,
		.smctp_type = type,
		.smctp_tag = MCTP_TAG_OWNER,
	};
	int sd;

	sd = socket(AF_MCTP, SOCK_DGRAM, 0);
	if (sd < 0) {
		fmd_dbg(ctx, "AF_MCTP socket: %s", strerror(errno));
		return -errno;
	}

	if (bind(sd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		int rc = -errno;

		if (rc == -EADDRINUSE)
			fmd_warn(ctx, "MCTP type 0x%02x already bound by another process; "
				 "event notifications disabled", type);
		else
			fmd_warn(ctx, "bind MCTP type 0x%02x: %s", type, strerror(-rc));
		close(sd);
		return rc;
	}

	return sd;
}

int fmd_events_init(struct fmd_ctx *ctx)
{
	ctx->notify_sd[0] = bind_listener(ctx, MCTP_TYPE_CXL_CCI);
	ctx->notify_sd[1] = bind_listener(ctx, MCTP_TYPE_CXL_FMAPI);

	if (ctx->notify_sd[0] < 0 && ctx->notify_sd[1] < 0)
		return -1;

	fmd_info(ctx, "Listening for MCTP event notifications");
	return 0;
}

void fmd_events_cleanup(struct fmd_ctx *ctx)
{
	for (size_t i = 0; i < ARRAY_SIZE(ctx->notify_sd); i++) {
		if (ctx->notify_sd[i] >= 0)
			close(ctx->notify_sd[i]);
		ctx->notify_sd[i] = -1;
	}
}

/*
 * The address an acknowledgement of a request from @from goes to. A request
 * is received with MCTP_TAG_OWNER set in smctp_tag, its Tag Owner bit, and
 * the kernel sends a message addressed with it set as a new request, with a
 * tag of its own; with it clear, as a response with the tag given: sockets
 * "may only respond (with TO=0) to requests they have received" (Linux
 * Documentation/networking/mctp.rst). The device's tag is kept.
 */
void fmd_events_ack_addr(const struct sockaddr_mctp *from, struct sockaddr_mctp *to)
{
	*to = *from;
	to->smctp_tag = from->smctp_tag & MCTP_TAG_MASK;
}

static void handle_notification(struct fmd_ctx *ctx, int sd)
{
	uint8_t buf[sizeof(struct cxlmi_cci_msg) +
		    sizeof(struct cxlmi_cmd_event_notification_req)];
	struct cxlmi_cci_msg *msg = (struct cxlmi_cci_msg *)buf;
	struct cxlmi_cmd_event_notification_req *pl;
	struct sockaddr_mctp from, to;
	socklen_t fromlen = sizeof(from);
	struct cxlmi_cci_msg rsp;
	uint16_t events;
	ssize_t len;

	len = recvfrom(sd, buf, sizeof(buf), MSG_TRUNC,
		       (struct sockaddr *)&from, &fromlen);
	if (len < (ssize_t)sizeof(*msg))
		return;

	if (msg->category != CCI_CATEGORY_REQ ||
	    msg->command_set != CCI_CMDSET_EVENTS ||
	    msg->command != CCI_CMD_EVENT_NOTIFY) {
		fmd_dbg(ctx, "ignoring unsolicited CCI message %02x%02x from EID %u",
			msg->command_set, msg->command, from.smctp_addr.s_addr);
		return;
	}

	/*
	 * "The recipient of this message may optionally acknowledge a
	 * notification by returning a response" (Section 8.2.10.2.8), and
	 * Section 8.2.10.2.7 speaks of "the retransmission of Event
	 * Notification requests that have not been acknowledged": acknowledge
	 * it, as a response to that request.
	 */
	rsp = (struct cxlmi_cci_msg) {
		.category = CCI_CATEGORY_RSP,
		.tag = msg->tag,
		.command = msg->command,
		.command_set = msg->command_set,
	};
	fmd_events_ack_addr(&from, &to);
	if (sendto(sd, &rsp, sizeof(rsp), 0, (struct sockaddr *)&to,
		   sizeof(to)) < 0)
		fmd_warn(ctx, "event notification ack: %s", strerror(errno));

	if (len < (ssize_t)sizeof(buf))
		return;

	pl = (struct cxlmi_cmd_event_notification_req *)msg->payload;
	memcpy(&events, &pl->event, sizeof(events));
	events = le16toh(events);

	fmd_events_route(ctx, from.smctp_network, from.smctp_addr.s_addr, events);
}

/*
 * The endpoint at @net:@eid, if cxl-fmd has one there. One opened on
 * MCTP_NET_ANY reports network 0, and its messages come from whichever
 * network the kernel chose: 0 matches any.
 */
static struct cxlmi_endpoint *endpoint_at(struct fmd_ctx *ctx, unsigned int net,
					  uint8_t eid)
{
	struct cxlmi_endpoint *ep;

	cxlmi_for_each_endpoint(ctx->cxlmi, ep) {
		unsigned int n;
		uint8_t e;

		if (cxlmi_endpoint_get_mctp_addr(ep, &n, &e) == 0 &&
		    (n == net || n == MCTP_NET_ANY) && e == eid)
			return ep;
	}
	return NULL;
}

/*
 * An Event Notification carries nothing that names its sender but the
 * MCTP address it came from: the logs read are those of the component on
 * that endpoint. A notification from an address that is no endpoint of
 * cxl-fmd's, or from one with no component whose logs are read, has every
 * log read, as all of them are when the timer is due. One whose component
 * was read and failed does not: the others did not send it.
 */
void fmd_events_route(struct fmd_ctx *ctx, unsigned int net, uint8_t eid,
		      uint16_t events)
{
	struct cxlmi_endpoint *ep = endpoint_at(ctx, net, eid);
	int read = 0;

	fmd_dbg(ctx, "event notification from network %u EID %u: logs 0x%04x%s",
		net, eid, events, ep ? "" : ", from no endpoint of ours");

	if (events & CCI_EVENT_DC_LOG) {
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
	if (events & CCI_EVENT_LOGS) {
		read = ep ? fmd_switch_events_poll_ep(ctx, ep) : 0;
		if (!read)
			fmd_switch_events_poll(ctx);
	}
}

static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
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
	ctx->next_dc_poll_ms = now_ms() + interval;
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
	ctx->next_rescan_ms = now_ms() + interval;
}

int fmd_events_poll(struct fmd_ctx *ctx, int timeout_ms)
{
	struct pollfd fds[2];
	int64_t now = now_ms();
	int n = 0, rc;

	poll_dc_events_if_due(ctx, now);
	rescan_if_due(ctx, now);
	now = now_ms();
	if (ctx->next_dc_poll_ms && ctx->next_dc_poll_ms - now < timeout_ms)
		timeout_ms = (int)(ctx->next_dc_poll_ms - now);
	if (ctx->next_rescan_ms && ctx->next_rescan_ms - now < timeout_ms)
		timeout_ms = (int)(ctx->next_rescan_ms - now);
	if (timeout_ms < 0)
		timeout_ms = 0;

	for (size_t i = 0; i < ARRAY_SIZE(ctx->notify_sd); i++) {
		if (ctx->notify_sd[i] < 0)
			continue;
		fds[n].fd = ctx->notify_sd[i];
		fds[n].events = POLLIN;
		n++;
	}

	if (n == 0) {
		usleep(timeout_ms * 1000);
		return 0;
	}

	rc = poll(fds, n, timeout_ms);
	if (rc <= 0)
		return rc < 0 && errno != EINTR ? -errno : 0;

	for (int i = 0; i < n; i++) {
		if (fds[i].revents & POLLIN)
			handle_notification(ctx, fds[i].fd);
	}

	return 0;
}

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
 *
 * Linux before 6.17 has no connect() on AF_MCTP, so cannot bind a socket to
 * one endpoint, and cxlmi_notify_enable() fails with EOPNOTSUPP. cxl-fmd
 * then listens as it did before libcxlmi could: with sockets of its own
 * bound to every network and address, one for MCTP message type 08h (CXL
 * CCI), the type a memory device is opened with, one for 07h (CXL FM-API),
 * the type a switch CCI is opened with, as AF_MCTP delivers a request only
 * to a socket bound to its type (fmd_events_listen()). It acknowledges each
 * notification itself, and tells its sender by the address it came from
 * (handle_notification()); what it routes goes the way of libcxlmi's,
 * through fmd_on_notification(). Such a kernel lets a later bind of the
 * same type take them, silently: the newest binder wins.
 */

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <linux/mctp.h>

#include "cxl-fmd.h"

/* Event Notification, Table 8-215 */
#define CCI_OPCODE_EVENT_NOTIFICATION	0x0106

#define MCTP_TYPE_CXL_FMAPI	0x7
#define MCTP_TYPE_CXL_CCI	0x8

#define CCI_CATEGORY_REQ	0
#define CCI_CATEGORY_RSP	1

static int mctp_listen(uint8_t type)
{
	struct sockaddr_mctp addr = {
		.smctp_family = AF_MCTP,
		.smctp_network = MCTP_NET_ANY,
		.smctp_addr.s_addr = MCTP_ADDR_ANY,
		.smctp_type = type,
		.smctp_tag = MCTP_TAG_OWNER,
	};
	int sd, err;

	sd = socket(AF_MCTP, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (sd < 0)
		return -1;
	if (bind(sd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		err = errno;
		close(sd);
		errno = err;
		return -1;
	}
	return sd;
}

static ssize_t mctp_recv(int sd, void *buf, size_t len,
			 struct sockaddr_mctp *from)
{
	socklen_t fromlen = sizeof(*from);

	return recvfrom(sd, buf, len, MSG_TRUNC | MSG_DONTWAIT,
			(struct sockaddr *)from, &fromlen);
}

static ssize_t mctp_send(int sd, const void *buf, size_t len,
			 const struct sockaddr_mctp *to)
{
	return sendto(sd, buf, len, 0, (const struct sockaddr *)to, sizeof(*to));
}

int (*fmd_mctp_listen)(uint8_t type) = mctp_listen;
ssize_t (*fmd_mctp_recv)(int sd, void *buf, size_t len,
			 struct sockaddr_mctp *from) = mctp_recv;
ssize_t (*fmd_mctp_send)(int sd, const void *buf, size_t len,
			 const struct sockaddr_mctp *to) = mctp_send;

/*
 * Bind wildcard listener @i, of MCTP type @type, into ctx->notify_sd[@i],
 * or keep why it could not be in ctx->notify_wildcard_err[@i]. A failure
 * is warned of when it is not the last one of that listener; no
 * CAP_NET_BIND_SERVICE (EACCES) is not: the caller says so, once.
 */
static void bind_listener(struct fmd_ctx *ctx, size_t i, uint8_t type)
{
	int sd = fmd_mctp_listen(type), err;

	if (sd >= 0) {
		ctx->notify_sd[i] = sd;
		ctx->notify_wildcard_err[i] = 0;
		return;
	}
	err = errno;
	if (err != EACCES && err != ctx->notify_wildcard_err[i])
		fmd_warn(ctx, "bind MCTP type 0x%02x: %s", type, strerror(err));
	ctx->notify_wildcard_err[i] = err;
}

/*
 * A listener that is not open is bound by the next call, unless it could
 * not be for want of CAP_NET_BIND_SERVICE, which the process does not
 * gain: no descriptor or no memory left can be for the moment. Both are
 * tried; what is needed open is 08h, and 07h too with @fmapi, as libcxlmi
 * opens its listener of one endpoint. When one of them is not, errno is
 * EACCES if one of them was refused it, as that alone may be why.
 */
int fmd_events_listen(struct fmd_ctx *ctx, bool fmapi)
{
	static const uint8_t type[] = { MCTP_TYPE_CXL_CCI, MCTP_TYPE_CXL_FMAPI };
	size_t needed = fmapi ? 2 : 1;
	int err = 0;

	for (size_t i = 0; i < ARRAY_SIZE(ctx->notify_sd); i++) {
		if (ctx->notify_sd[i] < 0 && ctx->notify_wildcard_err[i] != EACCES)
			bind_listener(ctx, i, type[i]);
		if (i >= needed || ctx->notify_sd[i] >= 0)
			continue;
		if (!err || ctx->notify_wildcard_err[i] == EACCES)
			err = ctx->notify_wildcard_err[i];
	}
	if (err) {
		errno = err;
		return -1;
	}
	return 0;
}

/*
 * The address an acknowledgement of a request from @from goes to. A request
 * is received with MCTP_TAG_OWNER set in smctp_tag, its Tag Owner bit, and
 * the kernel sends a message addressed with it set as a new request, with a
 * tag of its own; with it clear, as a response with the tag given: sockets
 * "may only respond (with TO=0) to requests they have received" (Linux
 * Documentation/networking/mctp.rst). The device's tag is kept.
 */
static void ack_addr(const struct sockaddr_mctp *from, struct sockaddr_mctp *to)
{
	*to = *from;
	to->smctp_tag = from->smctp_tag & MCTP_TAG_MASK;
}

/*
 * The endpoint at @net:@eid, if cxl-fmd has one there. One opened on
 * MCTP_NET_ANY reports network 0, and its messages come from whichever
 * network the kernel chose: 0 matches any network, but only where no
 * endpoint is on @net itself.
 */
static struct cxlmi_endpoint *endpoint_at(struct fmd_ctx *ctx, unsigned int net,
					  uint8_t eid)
{
	struct cxlmi_endpoint *ep, *any = NULL;

	if (!ctx->cxlmi)
		return NULL;
	cxlmi_for_each_endpoint(ctx->cxlmi, ep) {
		unsigned int n;
		uint8_t e;

		if (cxlmi_endpoint_get_mctp_addr(ep, &n, &e) || e != eid)
			continue;
		if (n == net)
			return ep;
		if (n == MCTP_NET_ANY && !any)
			any = ep;
	}
	return any;
}

/* Message Payload Length[20:0] of @msg (Table 7-16) */
static uint32_t cci_pl_length(const struct cxlmi_cci_msg *msg)
{
	return msg->pl_length[0] | msg->pl_length[1] << 8 |
	       (uint32_t)(msg->pl_length[2] & 0x1f) << 16;
}

/*
 * A request on a wildcard listener. A well-formed Event Notification, as
 * libcxlmi takes one (Message Category Request, Bits[7:4] of its byte
 * reserved and ignored, opcode 0106h, a Message Payload Length that is the
 * payload received and holds the 2-byte Event, Table 7-16 and Table
 * 8-237), is acknowledged, and handed to fmd_on_notification() as libcxlmi
 * hands one, with the endpoint at the address it came from: NULL, every
 * log read, if that is none of cxl-fmd's endpoints. Anything else is
 * dropped, with no answer.
 */
static void handle_notification(struct fmd_ctx *ctx, int sd)
{
	uint8_t buf[sizeof(struct cxlmi_cci_msg) +
		    sizeof(struct cxlmi_cmd_event_notification_req)];
	struct cxlmi_cci_msg *msg = (struct cxlmi_cci_msg *)buf;
	struct cxlmi_cmd_event_notification_req *pl;
	struct cxlmi_notification n = { .size = sizeof(n) };
	struct sockaddr_mctp from, to;
	struct cxlmi_cci_msg rsp;
	uint16_t events, opcode;
	uint32_t pl_len;
	ssize_t len;

	/* MSG_TRUNC: the length of the message, if longer than buf */
	len = fmd_mctp_recv(sd, buf, sizeof(buf), &from);
	if (len < (ssize_t)sizeof(*msg))
		return;

	opcode = msg->command_set << 8 | msg->command;
	pl_len = cci_pl_length(msg);
	if ((msg->category & 0xf) != CCI_CATEGORY_REQ ||
	    opcode != CCI_OPCODE_EVENT_NOTIFICATION ||
	    pl_len != (size_t)len - sizeof(*msg) || pl_len < sizeof(*pl)) {
		fmd_dbg(ctx, "ignoring CCI message category %u opcode %04xh, "
			"payload %u of %zd bytes, from network %u EID %u",
			msg->category & 0xf, opcode, pl_len,
			len - (ssize_t)sizeof(*msg), from.smctp_network,
			from.smctp_addr.s_addr);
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
	ack_addr(&from, &to);
	if (fmd_mctp_send(sd, &rsp, sizeof(rsp), &to) < 0)
		fmd_warn(ctx, "event notification ack: %s", strerror(errno));

	pl = (struct cxlmi_cmd_event_notification_req *)msg->payload;
	memcpy(&events, &pl->event, sizeof(events));
	n.opcode = CCI_OPCODE_EVENT_NOTIFICATION;
	n.events = le16toh(events);
	n.mctp_type = from.smctp_type;
	n.payload = pl;
	n.payload_len = sizeof(*pl);

	fmd_on_notification(endpoint_at(ctx, from.smctp_network,
					from.smctp_addr.s_addr), &n, ctx);
}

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

/* Add @fd, of @ep, to ctx->notify_fds: false if there is no memory */
static bool notify_fd_add(struct fmd_ctx *ctx, size_t *n, int fd,
			  struct cxlmi_endpoint *ep)
{
	if (*n == ctx->notify_cap) {
		size_t cap = ctx->notify_cap ? 2 * ctx->notify_cap : 8;
		struct pollfd *fds;
		struct cxlmi_endpoint **eps;

		fds = realloc(ctx->notify_fds, cap * sizeof(*fds));
		if (!fds)
			return false;
		ctx->notify_fds = fds;
		eps = realloc(ctx->notify_eps, cap * sizeof(*eps));
		if (!eps)
			return false;
		ctx->notify_eps = eps;
		ctx->notify_cap = cap;
	}
	ctx->notify_fds[*n] = (struct pollfd) { .fd = fd, .events = POLLIN };
	ctx->notify_eps[(*n)++] = ep;
	return true;
}

/*
 * The fds of the endpoints libcxlmi listens to, in ctx->notify_fds, and the
 * endpoints in ctx->notify_eps: made again on every call, after a re-scan,
 * which is where an endpoint is opened or closed. cxl-fmd's wildcard
 * listeners, if open (Linux before 6.17), come first, with no endpoint:
 * who sent what they receive is known only from it. Return how many.
 */
static size_t notify_fds(struct fmd_ctx *ctx)
{
	struct cxlmi_endpoint *ep;
	size_t n = 0;

	for (size_t i = 0; i < ARRAY_SIZE(ctx->notify_sd); i++) {
		if (ctx->notify_sd[i] >= 0 &&
		    !notify_fd_add(ctx, &n, ctx->notify_sd[i], NULL))
			return n;
	}
	if (!ctx->cxlmi)
		return n;
	cxlmi_for_each_endpoint(ctx->cxlmi, ep) {
		int fd = cxlmi_notify_get_fd(ep);

		if (fd >= 0 && !notify_fd_add(ctx, &n, fd, ep))
			break;
	}
	return n;
}

void fmd_events_free(struct fmd_ctx *ctx)
{
	for (size_t i = 0; i < ARRAY_SIZE(ctx->notify_sd); i++) {
		if (ctx->notify_sd[i] >= 0)
			close(ctx->notify_sd[i]);
		ctx->notify_sd[i] = -1;
	}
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

	n = notify_fds(ctx);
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
		if (!ctx->notify_eps[i])
			handle_notification(ctx, ctx->notify_fds[i].fd);
		else if ((rc = cxlmi_notify_process(ctx->notify_eps[i],
						     ctx)) < 0)
			fmd_dbg(ctx, "event notifications: %s", strerror(-rc));
	}

	return 0;
}

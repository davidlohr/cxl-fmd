// SPDX-License-Identifier: BSD-3-Clause
/*
 * CXL event records, as Redfish log entries
 *
 * A component's event records are read with Get Event Records (0100h) and
 * then cleared, so that it can record more: what cxl-fmd has read is the
 * only copy there is. It keeps them here, per component, and serves them as
 * LogEntry resources: "A LogEntry resource is used to capture CXL event
 * records. The CXLEntryType property shall contain the specific CXL entry
 * type, and the EntryType property shall contain CXL. Overflow information
 * is captured in properties of the LogEntry prior to the overflow
 * condition." (DMTF DSP0288, Table 1, Comment 1)
 *
 * Where they are is cxl-fmd's mapping. DSP0288 puts the records of a memory
 * device in the LogService of its Memory resource (Table 1, Comment 2), but
 * the schema allows that LogService, DeviceLog, only under
 * /redfish/v1/Systems/{id}/Memory/{id}, and cxl-fmd's Memory resources are
 * under Chassis. It does allow one under each CXLLogicalDevice, and so:
 *
 *  - The records of a memory device are in the DeviceLog of the CXL logical
 *    device they are about: LD 0 of an SLD, the LD an MLD's record names,
 *    or every LD of it for a record about the whole device. Its
 *    MaxNumberOfRecords is what DSP0288 says it is for a Memory resource,
 *    the sum of the sizes of the four logs.
 *  - The records of a switch are in a LogService of its Chassis. The
 *    Switch resource has LogServices, and the schema allows no URI for
 *    them; the Chassis is where it allows one.
 *
 * The Dynamic Capacity Event Log's records that are the FM's, Add Capacity
 * Response and Capacity Released, are in the DeviceLog of the logical device
 * whose host they are about: their Host ID is, "for an LD-FAM device, the
 * LD-ID of the host interface that triggered the generation of the event"
 * (Table 8-229). Their CXLEntryType is DynamicCapacity. They count towards
 * the same MaxNumberOfRecords as the other four logs, which is what DSP0288
 * says it is: there is not a fifth size in it.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cxl-fmd.h"
#include "redfish/handlers_internal.h"

/*
 * Pages read in one drain: 32 to 224 records at 1 to 7 a page (Response
 * Message Limit 256 to 1024 bytes, Table 8-218). A log with more is read
 * on by the next drain, on the --event-poll timer; until it is empty its
 * Event Notification is not re-armed.
 */
#define EVENT_MAX_PAGES		32

/* how far back a record read again is looked for: see fmd_log_add() */
#define FMD_LOG_SAME_SCAN	256

/* records kept for a log whose size no command reports */
#define FMD_LOG_DEFAULT_SIZE	256

/* Common Event Record Format, Table 8-221: Event Record Flags Bit[7] */
#define EVENT_RECORD_LD_ID_VALID	(1 << 7)

/*
 * The name fmd_event_record_kind_from_name() takes for each kind of record
 * that CXL r4.0 defines, and its Event Record Identifier (Table 8-221)
 */
static const struct {
	uint8_t uuid[16];
	const char *key;
} record_kinds[] = {
	[CXLMI_EVENT_RECORD_GENERAL_MEDIA] = { CXLMI_EVENT_UUID_GENERAL_MEDIA,
	    "general_media" },
	[CXLMI_EVENT_RECORD_DRAM] = { CXLMI_EVENT_UUID_DRAM, "dram" },
	[CXLMI_EVENT_RECORD_MEMORY_MODULE] = { CXLMI_EVENT_UUID_MEMORY_MODULE,
	    "memory_module" },
	[CXLMI_EVENT_RECORD_MEMORY_SPARING] = { CXLMI_EVENT_UUID_MEMORY_SPARING,
	    "memory_sparing" },
	[CXLMI_EVENT_RECORD_PHYSICAL_SWITCH] = { CXLMI_EVENT_UUID_PHYSICAL_SWITCH,
	    "physical_switch" },
	[CXLMI_EVENT_RECORD_VIRTUAL_SWITCH] = { CXLMI_EVENT_UUID_VIRTUAL_SWITCH,
	    "virtual_switch" },
	[CXLMI_EVENT_RECORD_MLD_PORT] = { CXLMI_EVENT_UUID_MLD_PORT, "mld_port" },
	[CXLMI_EVENT_RECORD_DYNAMIC_CAPACITY] = {
	    CXLMI_EVENT_UUID_DYNAMIC_CAPACITY, "dynamic_capacity" },
};

int fmd_event_record_kind_from_name(const char *name, uint8_t uuid[16])
{
	for (size_t i = 0; i < ARRAY_SIZE(record_kinds); i++) {
		if (record_kinds[i].key && !strcmp(name, record_kinds[i].key)) {
			memcpy(uuid, record_kinds[i].uuid, 16);
			return 0;
		}
	}
	return -1;
}

/*
 * ============================================================================
 * The records kept
 * ============================================================================
 */

/*
 * How many records the log service of @comp keeps. For a memory device it
 * is what DSP0288 says MaxNumberOfRecords is, the sum of the sizes of its
 * four logs in Identify Memory Device (Table 8-309). Where those are not
 * known, and for a switch, no command reports a size.
 */
static int log_capacity(struct fmd_component *comp)
{
	const struct cxlmi_cmd_memdev_identify_rsp *id = NULL;
	int sum;

	if (comp->type == FMD_COMPONENT_SLD)
		id = &fmd_to_sld(comp)->memdev;
	else if (comp->type == FMD_COMPONENT_LD)
		id = &fmd_to_ld(comp)->memdev;
	if (!id)
		return FMD_LOG_DEFAULT_SIZE;

	sum = id->info_event_log_size + id->warning_event_log_size +
	      id->failure_event_log_size + id->fatal_event_log_size;
	return sum ? sum : FMD_LOG_DEFAULT_SIZE;
}

/*
 * The log of a component, made when it first has a record. Its capacity is
 * what the device says; the memory for it grows with the records kept, as
 * four 16-bit log sizes could ask for a quarter of a million of them.
 */
static struct fmd_log *log_of(struct fmd_component *comp)
{
	if (!comp->log) {
		struct fmd_log *log = calloc(1, sizeof(*log));

		if (!log)
			return NULL;
		log->capacity = log_capacity(comp);
		comp->log = log;
	}
	return comp->log;
}

/* The @i-th oldest record kept */
static struct fmd_log_entry *log_at(struct fmd_log *log, int i)
{
	return &log->entries[(log->first + i) % log->allocated];
}

/*
 * Room for one more record, up to the capacity: 0, or 1 if the log is at
 * its capacity, or -1 if there was no memory for it. The two are not the
 * same: only a full log gives up its oldest record.
 */
static int log_grow(struct fmd_log *log)
{
	struct fmd_log_entry *entries;
	int allocated;

	if (log->count < log->allocated)
		return 0;
	if (log->allocated >= log->capacity)
		return 1;

	allocated = log->allocated ? log->allocated * 2 : 16;
	if (allocated > log->capacity)
		allocated = log->capacity;
	entries = calloc(allocated, sizeof(*entries));
	if (!entries)
		return -1;

	/* oldest first, from 0 */
	for (int i = 0; i < log->count; i++)
		entries[i] = *log_at(log, i);
	free(log->entries);
	log->entries = entries;
	log->allocated = allocated;
	log->first = 0;
	return 0;
}

/*
 * Keep @rec: 0 if it is kept, or was already, or -1 if it is not, for want
 * of memory. The log is then as it was: no record kept earlier is given up
 * for one that could not be. The caller that read @rec from a device must
 * not clear it there.
 */
int fmd_log_add(struct fmd_component *comp, int which,
		const struct cxlmi_event_record *rec)
{
	struct fmd_log *log = log_of(comp);
	struct fmd_log_entry *entry;
	int rc;

	if (!log)
		return -1;

	/*
	 * A record read again because its Clear Event Records failed is the
	 * same record: same handle, timestamp and contents. It is kept once.
	 */
	for (int i = log->count - 1, n = 0; i >= 0 && n < FMD_LOG_SAME_SCAN; i--, n++) {
		struct fmd_log_entry *e = log_at(log, i);

		if (e->log == which && !memcmp(&e->record, rec, sizeof(*rec)))
			return 0;
	}

	rc = log_grow(log);
	if (rc < 0)
		return -1;
	/* full: the oldest goes, as the service says it does */
	if (rc) {
		log->first = (log->first + 1) % log->allocated;
		log->count--;
	}
	entry = log_at(log, log->count++);
	memset(entry, 0, sizeof(*entry));
	entry->id = ++log->last_id;
	entry->log = which;
	entry->created = time(NULL);
	entry->record = *rec;
	return 0;
}

/*
 * A log that reported Overflow. "When an event log overflows, the device
 * shall retain all event records, in the specific event log, that occurred
 * before the overflow event" (Section 8.2.10.2.2), and Overflow is set
 * "when errors occur that the device cannot log without overwriting an
 * existing log event" and "shall remain set until the host has consumed one
 * or more events and returned the event handles to the device or cleared
 * all the events using the Clear Event Records command" (Table 8-232). So
 * the records of the first page that says Overflow were all stored before
 * it: none is stored in a full log, and none of it has been cleared yet.
 * The last of them, @before, carries it: "Overflow information is captured in properties of the
 * LogEntry prior to the overflow condition" (DSP0288, Table 1, Comment 1).
 *
 * Records stored before the overflow may follow on later pages: the one
 * tagged is then not the last of those, but one of them. A component that
 * did not keep @before, an LD of an MLD that the record was not about, has
 * no record tagged; its log service says Overflow all the same.
 *
 * With @before NULL, the newest record kept of that log carries it: where
 * nothing says which record came before the overflow, as for the Dynamic
 * Capacity Event Log, whose drain is in src/dcd.c, and a mock topology's.
 */
void fmd_log_overflowed(struct fmd_component *comp, int which, uint16_t count,
			uint64_t first_ns, uint64_t last_ns,
			const struct cxlmi_event_record *before)
{
	struct fmd_log *log = log_of(comp);

	if (!log)
		return;
	log->overflow = true;

	for (int i = log->count - 1; i >= 0; i--) {
		struct fmd_log_entry *entry = log_at(log, i);

		if (entry->log != which ||
		    (before && memcmp(&entry->record, before, sizeof(*before))))
			continue;
		entry->overflow = true;
		entry->overflow_count = count;
		entry->first_overflow_ns = first_ns;
		entry->last_overflow_ns = last_ns;
		return;
	}
}

void fmd_log_clear(struct fmd_component *comp)
{
	if (comp->log) {
		comp->log->first = 0;
		comp->log->count = 0;
		comp->log->overflow = false;
	}
}

void fmd_log_free(struct fmd_component *comp)
{
	if (comp->log) {
		free(comp->log->entries);
		free(comp->log);
		comp->log = NULL;
	}
}

/*
 * ============================================================================
 * Reading a log
 * ============================================================================
 */

/*
 * Read one event log of a component to its end, clearing what is read.
 * @act is called for each record before it is cleared: the record exists
 * nowhere else afterwards. If the log reported Overflow, @overflow says so.
 *
 * A record that @act could not keep (it returns less than 0) is not
 * cleared, and neither is any after it: "Events shall be cleared in
 * temporal order", and for "an older event record that will not be cleared"
 * the device "shall not clear any of the specified event records" (Section
 * 8.2.10.2.3). The records of the page before it are cleared, and the drain
 * ends there with what @act returned. What was left is in the device still,
 * and is read again by the next drain.
 */
int fmd_event_log_drain(struct fmd_ctx *ctx, struct fmd_component *comp,
			struct cxlmi_tunnel_info *ti, int which,
			fmd_event_record_fn act, void *arg,
			struct fmd_overflow *overflow)
{
	struct cxlmi_cmd_get_event_records_req req = { .event_log = which };
	struct cxlmi_cmd_get_event_records_rsp *rsp;
	struct cxlmi_cmd_clear_event_records_req *clr;
	int rc = 0, kept = 0, n;
	bool fresh;

	memset(overflow, 0, sizeof(*overflow));
	overflow->log = which;

	rsp = calloc(1, sizeof(*rsp) +
		     FMD_EVENT_RECORDS_MAX * sizeof(rsp->records[0]));
	clr = calloc(1, sizeof(*clr) +
		     FMD_EVENT_RECORDS_MAX * sizeof(clr->handles[0]));
	if (!rsp || !clr) {
		free(rsp);
		free(clr);
		return -1;
	}

	for (int page = 0; page < EVENT_MAX_PAGES; page++) {
		rc = cxlmi_cmd_get_event_records(comp->ep, ti, &req, rsp,
						 FMD_EVENT_RECORDS_MAX);
		if (rc)
			break;
		if (rsp->flags & FMD_EVENT_FLAG_OVERFLOW) {
			overflow->set = true;
			overflow->count = rsp->overflow_err_count;
			overflow->first_ns = rsp->first_overflow_timestamp;
			overflow->last_ns = rsp->last_overflow_timestamp;
		}
		if (!rsp->record_count)
			break;
		FMD_CCI_LIST_CLAMP(rsp->record_count,
				   FMD_EVENT_RECORDS_MAX);

		/* see fmd_log_overflowed() */
		fresh = (rsp->flags & FMD_EVENT_FLAG_OVERFLOW) && !overflow->marked;
		if (fresh) {
			overflow->marked = true;
			overflow->before = rsp->records[rsp->record_count - 1];
		}

		for (n = 0; n < rsp->record_count; n++) {
			kept = act(ctx, comp, which, &rsp->records[n], arg);
			if (kept < 0)
				break;
			clr->handles[n] = rsp->records[n].handle;
		}
		if (kept < 0)
			fmd_warn(ctx, "%s: an event record of log %d could not be "
				 "kept: left in the device", comp->id, which);
		/*
		 * The page was cut short: the last of its records that was
		 * kept carries the overflow, as the device does not say
		 * Overflow again once that one is cleared
		 */
		if (fresh && kept < 0 && n)
			overflow->before = rsp->records[n - 1];

		/* only what was kept, if anything was */
		if (n) {
			clr->event_log = which;
			clr->clear_flags = 0;
			clr->nr_recs = n;
			rc = cxlmi_cmd_clear_event_records(comp->ep, ti, clr);
			if (rc) {
				fmd_warn(ctx, "%s: clear event records of log %d "
					 "failed: %d", comp->id, which, rc);
				break;
			}
		}
		if (kept < 0) {
			rc = kept;
			break;
		}

		/*
		 * Read again even when the page did not say there were More
		 * Event Records: a log's Event Notification is sent when it goes
		 * from empty to not, and "After clearing log entries, the Get
		 * Event Records command should be used to confirm that all
		 * entries have been cleared from the log to ensure that the
		 * notification trigger has been re-armed" (Section 8.2.10.2.8).
		 */
	}

	free(rsp);
	free(clr);
	return rc;
}

/*
 * ============================================================================
 * The logs of memory devices
 * ============================================================================
 *
 * Read only where cxl-fmd takes them to be the FM's: on a component's own
 * MCTP CCI, or on the FM-owned LD of an MLD behind a switch port. "FMs
 * shall use the Tunnel Management Command to pass requests to the FM-owned
 * LD" (Section 7.6.3.1), and the FMLD's "Error messages generated by this
 * function must only be routed to the FM" (Section 2.4); that its event
 * logs are the FM's to read and clear is cxl-fmd's inference. Not through
 * the kernel's mailbox, whose logs are the host's
 * (fmd_endpoint_owns_events()), and not for an LD reached through a tunnel,
 * whose logs are its host's.
 *
 * The logs of a Multi-Headed device are not read: a known gap. A record of
 * an MH-MLD with its LD-ID Valid Flag set names an LD-ID "from 0 to n-1
 * relative to that head" (Section 2.5.1), and the specification gives no
 * map from it to the LD of the pool. Records with that flag clear are
 * about the whole device, or with the Head ID Valid Flag set about the
 * whole head (Table 8-221), and could be placed; cxl-fmd does not read
 * them either.
 */

/*
 * Keep a record of @dev where it belongs: 0, also for one that belongs
 * nowhere, or -1 if a log that it belongs in could not keep it
 * (fmd_log_add()). It must then stay in the device; the LDs that did keep
 * it keep it once, when it is read again.
 */
int fmd_device_record_keep(struct fmd_ctx *ctx, struct fmd_component *dev,
			   int which, const struct cxlmi_event_record *rec)
{
	struct fmd_component *child;
	int rc = 0;

	if (dev->type == FMD_COMPONENT_SLD)
		return fmd_log_add(dev, which, rec);

	/*
	 * An MLD: "If set to 1, the LD-ID field in this record is valid";
	 * cleared, "the event is applicable to the entire device", and so
	 * to every LD (Table 8-221).
	 */
	if (rec->flags[0] & EVENT_RECORD_LD_ID_VALID) {
		struct fmd_ld *ld = fmd_device_find_ld(dev, rec->ld_id);

		if (ld)
			return fmd_log_add(&ld->base, which, rec);
		fmd_warn(ctx, "%s: event record for LD %d, which it does not "
			 "have: not kept", dev->id, rec->ld_id);
		return 0;
	}
	fmd_for_each_child_type(dev, child, FMD_COMPONENT_LD) {
		if (fmd_log_add(child, which, rec))
			rc = -1;
	}
	return rc;
}

/* a record of a log kept, and counted; one not kept is counted when it is */
static int device_record_count(struct fmd_ctx *ctx, struct fmd_component *dev,
			       int which, const struct cxlmi_event_record *rec,
			       void *arg)
{
	if (fmd_device_record_keep(ctx, dev, which, rec))
		return -1;
	(*(int *)arg)++;
	return 0;
}

/*
 * Log @which of @dev overflowed: records were lost, to the device and so to
 * every LD. An SLD is its own LD 0; any other device, an MLD as its callers
 * pass, has each of its LDs given the overflow.
 */
static void device_log_overflowed(struct fmd_component *dev, int which,
				  uint16_t count, uint64_t first_ns, uint64_t last_ns,
				  const struct cxlmi_event_record *before)
{
	struct fmd_component *child;

	if (dev->type == FMD_COMPONENT_SLD) {
		fmd_log_overflowed(dev, which, count, first_ns, last_ns, before);
		return;
	}
	fmd_for_each_child_type(dev, child, FMD_COMPONENT_LD)
		fmd_log_overflowed(child, which, count, first_ns, last_ns, before);
}

/*
 * The four logs of @dev. A record in the Warning, Failure or Fatal Event
 * Log, or an overflow of one, has its health read again: a change of
 * Health Status or Media Status adds an event to one of them (Table 8-315,
 * see fmd_refresh_health()). Which record says so is not looked at; that
 * any of them is enough is cxl-fmd's choice.
 *
 * A record in any of the logs of an SLD, or an overflow, also has its
 * partition looked at again (fmd_sld_partition_refresh(), one Get
 * Partition Info, only for an SLD with a staged chunk or a change of
 * partition pending): the reset a staged partition waits for may have
 * come. No event record is defined to say
 * that a memory device was reset; that any record may mean so is
 * cxl-fmd's choice.
 */
static void device_logs(struct fmd_ctx *ctx, struct fmd_component *dev)
{
	struct cxlmi_tunnel_info tbuf, *ti = CXLMI_NO_TUNNEL;
	bool health = false, any = false;

	/* along the path to an MLD on a switch port; no logs read without one */
	if (dev->type == FMD_COMPONENT_MLD &&
	    !fmd_mld_tunnel(fmd_to_mld(dev), &tbuf, &ti))
		return;

	/* Informational, Warning, Failure, Fatal */
	for (int which = 0; which <= 3; which++) {
		struct fmd_overflow o;
		int records = 0;

		fmd_event_log_drain(ctx, dev, ti, which, device_record_count,
				    &records, &o);
		if (which >= 1 && (records || o.set))
			health = true;
		if (records || o.set)
			any = true;
		if (o.set)
			device_log_overflowed(dev, which, o.count, o.first_ns,
					      o.last_ns, o.marked ? &o.before : NULL);
	}

	if (health)
		fmd_refresh_health(ctx, dev);
	if (any && dev->type == FMD_COMPONENT_SLD)
		fmd_sld_partition_refresh(ctx, fmd_to_sld(dev));
}

bool fmd_device_logs_read(struct fmd_ctx *ctx, struct fmd_component *dev)
{
	if (unlikely(!dev->ep) || !fmd_endpoint_owns_events(ctx, dev->ep))
		return false;
	/*
	 * An SLD on a switch port: the endpoint is the switch's, and an SLD
	 * port is not a target of the Tunnel Management Command.
	 */
	if (dev->type == FMD_COMPONENT_SLD)
		return !(dev->parent && dev->parent->type == FMD_COMPONENT_PORT);
	if (dev->type != FMD_COMPONENT_MLD)
		return false;

	/*
	 * An MLD whose LDs could not be read: its records would be cleared
	 * from it with nothing to keep them on, and they are the only copy.
	 */
	return fmd_first_child_type(dev, FMD_COMPONENT_LD) != NULL;
}

/* When the event logs are read with no notification */
static const char *timer_said(const struct fmd_ctx *ctx)
{
	return ctx->config.event_poll_sec ? "on the --event-poll timer" :
	       "at the start and after a re-scan that finds something "
	       "(--event-poll 0)";
}

/*
 * Why no notification of @ep is received, when it is one that holds for
 * other endpoints too: said once
 */
static void notify_failed(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
			       int err)
{
	unsigned int net;
	uint8_t eid;

	switch (err) {
	case EACCES:
		if (ctx->notify_denied)
			break;
		ctx->notify_denied = true;
		fmd_warn(ctx, "no MCTP event notifications: binding an AF_MCTP "
			 "socket needs CAP_NET_BIND_SERVICE; the event logs are "
			 "read %s", timer_said(ctx));
		break;
	case EADDRINUSE:
		if (ctx->notify_in_use ||
		    cxlmi_endpoint_get_mctp_addr(ep, &net, &eid))
			break;
		ctx->notify_in_use = true;
		/* in this process or another: libcxlmi cannot tell */
		fmd_warn(ctx, "network %u EID %u: another socket listens for its "
			 "MCTP event notifications, and cxl-fmd gets none; its "
			 "event logs are read %s (said for the first such "
			 "endpoint only)", net, eid, timer_said(ctx));
		break;
	default:
		break;
	}
}

/*
 * Whether @ep, whose cxlmi_notify_enable() failed with @err, is on a kernel
 * whose AF_MCTP cannot listen to one endpoint, Linux before 6.17: an
 * endpoint reached over MCTP, as an ioctl one fails with EOPNOTSUPP too.
 * Decided once, by the first: said then, at info level.
 *
 * Told by whether @ep has an MCTP address, which only an MCTP endpoint has
 * of the two, not by cxlmi_endpoint_get_transport(): a libcxlmi mock is of
 * neither transport, and the tests' mocks stand for an MCTP endpoint when
 * given an address, and for an ioctl one when not.
 */
static bool notify_wildcard(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
			    int err)
{
	unsigned int net;
	uint8_t eid;

	if (err != EOPNOTSUPP || cxlmi_endpoint_get_mctp_addr(ep, &net, &eid))
		return false;
	ctx->notify_wildcard = true;
	fmd_info(ctx, "Linux before 6.17 cannot listen to one MCTP endpoint: "
		 "listening for MCTP event notifications with a wildcard socket "
		 "of cxl-fmd's, on every network");
	return true;
}

/*
 * Linux before 6.17: whether cxl-fmd's own listeners of the types @ep may
 * send notifications on are open (fmd_events_listen()): the types
 * libcxlmi would listen on (fmd_event_interrupts_enable()), 08h, and 07h
 * too for an endpoint with FM-API. 0, or a negative errno, with
 * *@unheard set when it is a failure that may pass: one for want of
 * CAP_NET_BIND_SERVICE does not.
 */
static int wildcard_listen(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
			   bool *unheard)
{
	int err;

	if (fmd_events_listen(ctx, cxlmi_endpoint_has_fmapi(ep)) == 0)
		return 0;
	err = errno ? errno : EIO;
	notify_failed(ctx, ep, err);
	if (unheard)
		*unheard = err != EACCES;
	return -err;
}

/*
 * Linux before 6.17: cxl-fmd's own listeners take the notifications,
 * opened before the 0105h is sent, which cxl-fmd sends itself, with
 * @events. With one of those @ep needs not open there is no 0105h: the
 * component could send to no one.
 */
static int wildcard_enable(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
			   uint16_t events, bool *unheard)
{
	struct cxlmi_cmd_set_mctp_event_interrupt_policy_req pol = {
		.event_interrupt_settings = events,
	};
	int rc = wildcard_listen(ctx, ep, unheard);

	if (rc)
		return rc;
	return cxlmi_cmd_set_mctp_event_interrupt_policy(ep, CXLMI_NO_TUNNEL,
							 &pol, NULL);
}

int fmd_event_interrupts_enable(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
				uint16_t want, bool *unheard)
{
	struct cxlmi_notify_config cfg = {
		.size = sizeof(cfg),
		.handler = fmd_on_notification,
	};
	uint16_t cur = 0;
	int rc;

	if (unheard)
		*unheard = false;
	/* no Get either, for a component that could be sent no Set */
	if (ctx->notify_wildcard) {
		rc = wildcard_listen(ctx, ep, unheard);
		if (rc)
			return rc;
	}
	rc = cxlmi_notify_get_enabled(ep, &cur);
	if (rc)
		return rc;
	/*
	 * Set even when the bits are set already: "The receiver may capture
	 * the address of the requesting component ... The subsequent enabled
	 * events shall be sent to that address" (Section 8.2.10.2.7). Bits
	 * another requester set send it, not cxl-fmd, its notifications.
	 *
	 * "message reserved bits should be cleared to 0 by the sender"
	 * (Reserved, Table 1-1)
	 *
	 * libcxlmi listens to the endpoint before it sends the Set, so that
	 * no notification comes before there is a socket to take it; on
	 * Linux before 6.17 cxl-fmd's wildcard listeners are open before
	 * cxl-fmd sends it.
	 */
	cfg.events = (cur | want) & FMD_EVENT_NOTIFY_BITS;
	if (ctx->notify_wildcard)
		return wildcard_enable(ctx, ep, cfg.events, unheard);
	/*
	 * Which MCTP message type a component sends Event Notification on is
	 * the DMTF bindings' to say, and the CXL text does not: on an
	 * endpoint with FM-API, such as a switch's, it is listened for on 07h
	 * (CXL FM-API) as well as on 08h (CXL CCI), the type 0105h is sent
	 * on. Whether an endpoint has FM-API is known from when it is opened,
	 * so every enable of it asks for the same types, as a second must.
	 */
	if (cxlmi_endpoint_has_fmapi(ep))
		cfg.flags |= CXLMI_NOTIFY_FMAPI_TYPE;
	rc = cxlmi_notify_enable(ep, &cfg);
	if (rc < 0) {
		if (notify_wildcard(ctx, ep, -rc))
			return wildcard_enable(ctx, ep, cfg.events, unheard);
		notify_failed(ctx, ep, -rc);
	}
	return rc;
}

/*
 * Ask a memory device for an MCTP Event Notification when one of the logs
 * cxl-fmd reads goes from empty to not (Set MCTP Event Interrupt Policy,
 * Table 8-236): Bits[3:0] for the four logs it keeps, Bit[4] for the
 * Dynamic Capacity Event Log of a DCD. The bits already set stay set.
 *
 * Only a device on an MCTP endpoint of its own. One reached through the
 * tunnel of an HBR switch has no defined way to send the FM a notification,
 * as the requester it would answer is the switch. Through a PBR switch the
 * FM's PID "is used to direct transactions to the FM, such as Event
 * Notifications generated by components owned by the FM" (Section 7.7.6.5),
 * and the 4.0 text says neither which MCTP EID nor which message type they
 * come from, so cxl-fmd does not ask for them. The logs of both are read on
 * the timer.
 */
void fmd_device_events_enable(struct fmd_ctx *ctx, struct fmd_component *dev)
{
	uint16_t want = 0;
	int rc;

	dev->notify_unheard = false;
	if (unlikely(!dev->ep) || !fmd_endpoint_owns_events(ctx, dev->ep) ||
	    (dev->parent && dev->parent->type == FMD_COMPONENT_PORT))
		return;

	if (fmd_device_logs_read(ctx, dev))
		want |= CXLMI_EVENT_NOTIFY_INFO | CXLMI_EVENT_NOTIFY_WARN |
			CXLMI_EVENT_NOTIFY_FAIL | CXLMI_EVENT_NOTIFY_FATAL;
	if (fmd_memdev_dcd(dev))
		want |= CXLMI_EVENT_NOTIFY_DCD;
	if (!want)
		return;

	rc = fmd_event_interrupts_enable(ctx, dev->ep, want,
					 &dev->notify_unheard);
	if (rc)
		fmd_dbg(ctx, "%s: no MCTP event notifications (%d%s%s)", dev->id,
			rc, rc < 0 ? ": " : "", rc < 0 ? strerror(-rc) : "");
	else
		fmd_dbg(ctx, "%s: MCTP event notifications for logs %#x", dev->id,
			want);
}

/*
 * Linux before 6.17: a component not asked for notifications because a
 * wildcard listener it needs could not be opened, for a reason that may
 * pass, is asked again, by each re-scan until it is. While that listener
 * still cannot be opened it is sent nothing (fmd_event_interrupts_enable()).
 */
void fmd_events_reask(struct fmd_ctx *ctx)
{
	static const enum fmd_component_type types[] = {
		FMD_COMPONENT_SWITCH, FMD_COMPONENT_SLD, FMD_COMPONENT_MLD,
		FMD_COMPONENT_MHD,
	};
	struct fmd_component *comp;

	if (!ctx->notify_wildcard)
		return;
	for (size_t i = 0; i < ARRAY_SIZE(types); i++) {
		fmd_for_each_type(&ctx->topology, comp, types[i]) {
			if (!comp->notify_unheard)
				continue;
			if (comp->type == FMD_COMPONENT_SWITCH)
				fmd_switch_events_enable(ctx, fmd_to_switch(comp));
			else
				fmd_device_events_enable(ctx, comp);
		}
	}
}

/*
 * A record of the Dynamic Capacity Event Log of @dev, before it is cleared.
 * The two that are the FM's, Add Capacity Response (04h) and Capacity
 * Released (05h), are kept in the log of the LD whose host they name. The
 * others are not kept: they "shall only be reported to the host" (Table
 * 8-229). A Multi-Headed device's are not kept either, though its Dynamic
 * Capacity Event Log is drained to refresh its hosts (src/dcd.c): they are
 * cleared from it and lost, a known gap.
 *
 * 0, also for a record that is not kept by this rule, or -1 if one that is
 * to be kept could not be (fmd_log_add()): it must not be cleared.
 */
int fmd_dc_record_keep(struct fmd_component *dev,
		       const struct cxlmi_event_record *rec)
{
	struct fmd_component *comp;
	uint8_t type = rec->data[0];

	if (cxlmi_event_record_uuid_to_type(rec->uuid) !=
	    CXLMI_EVENT_RECORD_DYNAMIC_CAPACITY ||
	    !fmd_dc_event_is_fm(type) || dev->type == FMD_COMPONENT_MHD)
		return 0;

	comp = fmd_dc_host_component(dev, fmd_dc_event_host_id(rec));
	if (!comp)
		return 0;
	return fmd_log_add(comp, FMD_LOG_DYNAMIC_CAPACITY, rec);
}

/* The Dynamic Capacity Event Log of @dev overflowed: every host's LD */
void fmd_dc_log_overflowed(struct fmd_component *dev, uint16_t count,
			   uint64_t first_ns, uint64_t last_ns)
{
	if (dev->type != FMD_COMPONENT_SLD && dev->type != FMD_COMPONENT_MLD)
		return;
	device_log_overflowed(dev, FMD_LOG_DYNAMIC_CAPACITY, count, first_ns,
			      last_ns, NULL);
}

/*
 * A component is on @ep, and the one whose notifications come from it, if
 * it is reached through @ep and not through a tunnel: a device behind a
 * switch is reached through the switch's endpoint, and does not notify,
 * and neither does a switch reached along a path from another's.
 * Every component is on NULL.
 */
bool fmd_component_on_ep(struct fmd_component *comp, struct cxlmi_endpoint *ep)
{
	if (!ep)
		return true;
	if (comp->ep != ep)
		return false;
	if (comp->type == FMD_COMPONENT_MLD)
		return fmd_to_mld(comp)->switch_port < 0;
	if (comp->type == FMD_COMPONENT_SWITCH)
		return !fmd_path_len(&fmd_to_switch(comp)->path);
	return !(comp->parent && comp->parent->type == FMD_COMPONENT_PORT);
}

int fmd_device_logs_poll(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep)
{
	static const enum fmd_component_type types[] = {
		FMD_COMPONENT_SLD, FMD_COMPONENT_MLD,
	};
	struct fmd_component *comp, **devs;
	int n = 0, max = ctx->topology.root->device_count;

	devs = calloc(max ? max : 1, sizeof(*devs));
	if (!devs)
		return 0;
	for (size_t t = 0; t < ARRAY_SIZE(types); t++) {
		fmd_for_each_type(&ctx->topology, comp, types[t]) {
			if (fmd_device_logs_read(ctx, comp) &&
			    fmd_component_on_ep(comp, ep) && n < max)
				devs[n++] = comp;
		}
	}
	for (int i = 0; i < n; i++)
		device_logs(ctx, devs[i]);
	free(devs);
	return n;
}

/*
 * ============================================================================
 * Redfish
 * ============================================================================
 */

/* A CXL timestamp: unsigned nanoseconds since midnight, 01-Jan-1970 UTC */
static void cxl_time(uint64_t ns, char *buf, size_t len)
{
	rf_date_time((time_t)(ns / 1000000000ULL), buf, len);
}

static const char *const entry_types[] = {
	"Informational", "Warning", "Failure", "Fatal", "DynamicCapacity",
};

/*
 * Severity of the Redfish entry, by the log the record was in. This is
 * cxl-fmd's mapping: nothing gives one. Informational is OK, Warning is
 * Warning, and Failure and Fatal are Critical. Every Dynamic Capacity
 * record "shall set the Event Record Severity field ... to Informational
 * Event" (Section 8.2.10.2.1.6): OK.
 */
static const char *const severities[] = {
	"OK", "Warning", "Critical", "Critical", "OK",
};

/* What a record says, for the kinds whose fields are acted on */
static void entry_message(const struct fmd_log_entry *entry, char *buf, size_t len)
{
	const struct cxlmi_event_record *rec = &entry->record;
	static const char *const vcs_events[] = {
		"binding change", "secondary bus reset",
		"link control register updated", "slot control register updated",
	};
	static const char *const mld_events[] = {
		"correctable error message received",
		"non-fatal error message received",
		"fatal error message received",
	};
	enum cxlmi_event_record_type kind = cxlmi_event_record_uuid_to_type(rec->uuid);

	switch (kind) {
	case CXLMI_EVENT_RECORD_PHYSICAL_SWITCH:	/* Table 7-79 */
		snprintf(buf, len, "Physical port %d: %s", rec->data[0],
			 rec->data[1] == 0 ? "link state change" :
			 rec->data[1] == 1 ? "slot status register updated" :
			 "event of a reserved type");
		return;
	case CXLMI_EVENT_RECORD_VIRTUAL_SWITCH:	/* Table 7-80 */
		snprintf(buf, len, "vPPB %d of VCS %d: %s", rec->data[1],
			 rec->data[0], rec->data[2] < 4 ? vcs_events[rec->data[2]] :
			 "event of a reserved type");
		return;
	case CXLMI_EVENT_RECORD_MLD_PORT:	/* Table 7-81 */
		snprintf(buf, len, "MLD port %d: %s", rec->data[1],
			 rec->data[0] < 3 ? mld_events[rec->data[0]] :
			 "event of a reserved type");
		return;
	case CXLMI_EVENT_RECORD_DYNAMIC_CAPACITY:	/* Table 8-229: 30h Type, 32h Host ID */
		snprintf(buf, len, "Host %d: %s", fmd_dc_event_host_id(rec),
			 rec->data[0] == FMD_DC_EVENT_ADD_RESPONSE ?
				"Add Capacity Response" :
			 rec->data[0] == FMD_DC_EVENT_RELEASED ?
				"Capacity Released" :
			 "Dynamic Capacity event of a type for the host");
		return;
	case CXLMI_EVENT_RECORD_UNKNOWN:
		snprintf(buf, len, "Event record "
			 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
			 rec->uuid[0], rec->uuid[1], rec->uuid[2], rec->uuid[3],
			 rec->uuid[4], rec->uuid[5], rec->uuid[6], rec->uuid[7],
			 rec->uuid[8], rec->uuid[9], rec->uuid[10], rec->uuid[11],
			 rec->uuid[12], rec->uuid[13], rec->uuid[14], rec->uuid[15]);
		return;
	default:
		snprintf(buf, len, "%s", cxlmi_event_record_type_tostr(kind));
		return;
	}
}

static json_t *log_service(struct fmd_component *comp, const char *base,
			   const char *id, bool enabled)
{
	struct fmd_log *log = comp->log;
	char now[32];

	rf_date_time(time(NULL), now, sizeof(now));

	return json_pack("{s:s, s:s, s:s, s:s, s:b, s:s, s:i, s:s, s:b, s:s, s:o,"
			 " s:{s:s}, s:{s:{s:s}}}",
		"@odata.id", base,
		"@odata.type", "#LogService.v1_9_0.LogService",
		"Id", id,
		"Name", "CXL Event Log",
		"ServiceEnabled", enabled,
		"LogEntryType", "CXL",
		"MaxNumberOfRecords", log ? log->capacity : log_capacity(comp),
		"OverWritePolicy", "WrapsWhenFull",
		"Overflow", log ? log->overflow : 0,
		"DateTime", now,
		"Status", rf_status(enabled ? "Enabled" : "Disabled", "OK"),
		"Entries", "@odata.id", rf_uri(0, "%s/Entries", base),
		"Actions", "#LogService.ClearLog", "target",
			rf_uri(1, "%s/Actions/LogService.ClearLog", base));
}

static json_t *log_entry(struct fmd_component *comp, const char *base, int id,
			 const char *origin)
{
	struct fmd_log *log = comp->log;
	struct fmd_log_entry *entry = NULL;
	char created[32], msg[160], ts[32], uri[512];
	json_t *result;

	for (int i = 0; log && i < log->count && !entry; i++) {
		if (log_at(log, i)->id == id)
			entry = log_at(log, i);
	}
	if (!entry)
		return NULL;

	snprintf(uri, sizeof(uri), "%s/Entries/%d", base, id);
	rf_date_time(entry->created, created, sizeof(created));
	entry_message(entry, msg, sizeof(msg));

	result = json_pack("{s:s, s:s, s:s, s:s, s:s, s:s, s:s, s:s, s:s}",
		"@odata.id", uri,
		"@odata.type", "#LogEntry.v1_22_0.LogEntry",
		"Id", uri + strlen(base) + strlen("/Entries/"),
		"Name", "CXL Event Record",
		"EntryType", "CXL",
		"CXLEntryType", entry_types[entry->log],
		"Severity", severities[entry->log],
		"Created", created,
		"Message", msg);

	/*
	 * Event Record Timestamp: "If the device does not have a valid
	 * timestamp, return all 0s" (Table 8-221)
	 */
	if (entry->record.timestamp) {
		cxl_time(entry->record.timestamp, ts, sizeof(ts));
		json_object_set_new(result, "EventTimestamp", json_string(ts));
	}

	if (origin)
		json_object_set_new(result, "Links",
			json_pack("{s:{s:s}}", "OriginOfCondition", "@odata.id", origin));

	/*
	 * The record before the log overflowed carries it. Of Overflow Error
	 * Count, "A value of 0 indicates the device does not have a count of
	 * errors that occurred after the overflow was established" (Table
	 * 8-232), while OverflowErrorCount "shall contain the count of
	 * overflow errors that occurred after this log entry" (LogEntry
	 * v1.14.0): a 0 would say there were none. It is left out then, and
	 * each timestamp is given where the device has one.
	 */
	if (entry->overflow) {
		if (entry->overflow_count)
			json_object_set_new(result, "OverflowErrorCount",
					    json_integer(entry->overflow_count));
		if (entry->first_overflow_ns) {
			cxl_time(entry->first_overflow_ns, ts, sizeof(ts));
			json_object_set_new(result, "FirstOverflowTimestamp",
					    json_string(ts));
		}
		if (entry->last_overflow_ns) {
			cxl_time(entry->last_overflow_ns, ts, sizeof(ts));
			json_object_set_new(result, "LastOverflowTimestamp",
					    json_string(ts));
		}
	}

	return result;
}

/* the CXL logical device a DeviceLog is of, and whether its logs are read */
static struct fmd_component *ld_component(struct fmd_ctx *ctx, const char *chassis_id,
					  const char *pcie_id, const char *ld_id,
					  bool *enabled)
{
	struct fmd_component *dev = fmd_topology_find(&ctx->topology, chassis_id);
	int ld_idx = parse_ld_id(ld_id);
	struct fmd_ld *ld;

	if (!dev || !fmd_is_memdev(dev) || strcmp(chassis_id, pcie_id) || ld_idx < 0)
		return NULL;

	/* in a mock topology records are given; on hardware they are read */
	*enabled = unlikely(!dev->ep) || fmd_device_logs_read(ctx, dev);

	/* an SLD is its own LD 0 */
	if (dev->type == FMD_COMPONENT_SLD)
		return ld_idx == 0 ? dev : NULL;

	ld = fmd_device_find_ld(dev, ld_idx);
	if (!ld)
		return NULL;
	/* a pool LD of a Multi-Headed device: its logs are not read */
	if (dev->type == FMD_COMPONENT_MHD)
		*enabled = false;
	return &ld->base;
}

/* where a switch record points: the port, or the vPPB */
static const char *switch_origin(struct fmd_switch *sw, const struct fmd_log_entry *e,
				 char *buf, size_t len)
{
	const struct cxlmi_event_record *rec = &e->record;
	struct fmd_port *p;
	enum cxlmi_event_record_type kind = cxlmi_event_record_uuid_to_type(rec->uuid);
	int port = kind == CXLMI_EVENT_RECORD_PHYSICAL_SWITCH ? rec->data[0] :
		   kind == CXLMI_EVENT_RECORD_MLD_PORT ? rec->data[1] : -1;

	if (kind == CXLMI_EVENT_RECORD_VIRTUAL_SWITCH) {
		struct fmd_vcs *vcs = fmd_switch_find_vcs(sw, rec->data[0]);

		if (!vcs || !fmd_vcs_find_vppb(vcs, rec->data[1]))
			return NULL;
		snprintf(buf, len, "/redfish/v1/Fabrics/CXL/Switches/%s/VCSs/%d/VPPBs/%d",
			 sw->base.id, rec->data[0], rec->data[1]);
		return buf;
	}
	if (port < 0)
		return NULL;
	p = fmd_switch_find_port(sw, port);
	if (!p)
		return NULL;
	snprintf(buf, len, "/redfish/v1/Fabrics/CXL/Switches/%s/Ports/%s",
		 sw->base.id, p->base.id);
	return buf;
}

/*
 * The entries of a log, expanded: LogEntryCollection has its Members
 * auto-expanded (OData.AutoExpand).
 */
static json_t *log_entries(struct fmd_component *comp, const char *base,
			   const char *(*origin)(struct fmd_component *,
						 const struct fmd_log_entry *,
						 char *, size_t),
			   const char *fixed_origin)
{
	struct fmd_log *log = comp->log;
	json_t *members = json_array();
	char buf[512];

	for (int i = 0; log && i < log->count; i++) {
		struct fmd_log_entry *e = log_at(log, i);

		json_array_append_new(members, log_entry(comp, base, e->id,
			origin ? origin(comp, e, buf, sizeof(buf)) : fixed_origin));
	}

	return json_pack("{s:s, s:s, s:s, s:I, s:o}",
		"@odata.id", rf_uri(0, "%s/Entries", base),
		"@odata.type", "#LogEntryCollection.LogEntryCollection",
		"Name", "CXL Event Log Entries",
		"Members@odata.count", (json_int_t)json_array_size(members),
		"Members", members);
}

json_t *fmd_redfish_ld_log(struct fmd_ctx *ctx, const char *chassis_id,
			   const char *pcie_id, const char *ld_id,
			   const char *what, int id)
{
	char base[600], origin[512];
	bool enabled = false;
	struct fmd_component *comp = ld_component(ctx, chassis_id, pcie_id, ld_id,
						  &enabled);

	if (!comp)
		return NULL;
	snprintf(origin, sizeof(origin),
		 "/redfish/v1/Chassis/%s/PCIeDevices/%s/CXLLogicalDevices/%s",
		 chassis_id, pcie_id, ld_id);
	snprintf(base, sizeof(base), "%s/DeviceLog", origin);

	if (!strcmp(what, "service"))
		return log_service(comp, base, "DeviceLog", enabled);
	if (!strcmp(what, "entries"))
		return log_entries(comp, base, NULL, origin);
	return log_entry(comp, base, id, origin);
}

int fmd_redfish_ld_log_clear(struct fmd_ctx *ctx, const char *chassis_id,
			     const char *pcie_id, const char *ld_id)
{
	bool enabled;
	struct fmd_component *comp = ld_component(ctx, chassis_id, pcie_id, ld_id,
						  &enabled);

	if (!comp)
		return -1;
	fmd_log_clear(comp);
	return 0;
}

#define SWITCH_LOG_ID "EventLog"

static const char *switch_entry_origin(struct fmd_component *comp,
				       const struct fmd_log_entry *e,
				       char *buf, size_t len)
{
	return switch_origin(fmd_to_switch(comp), e, buf, len);
}

/* The log services of a switch's Chassis */
json_t *fmd_redfish_switch_log(struct fmd_ctx *ctx, const char *chassis_id,
			       const char *log_id, const char *what, int id)
{
	struct fmd_switch *sw = fmd_topology_find_switch(&ctx->topology, chassis_id);
	char base[512], origin[512];
	struct rf_collection coll;
	bool enabled;

	if (!sw)
		return NULL;
	enabled = unlikely(!sw->base.ep) ||
		  fmd_endpoint_owns_events(ctx, sw->base.ep);

	if (!strcmp(what, "services")) {
		rf_collection_init(&coll,
			rf_uri(0, "/redfish/v1/Chassis/%s/LogServices", chassis_id),
			"#LogServiceCollection.LogServiceCollection", "Log Services");
		rf_collection_add(&coll, "/redfish/v1/Chassis/%s/LogServices/%s",
				  chassis_id, SWITCH_LOG_ID);
		return rf_collection_finish(&coll);
	}

	if (!log_id || strcmp(log_id, SWITCH_LOG_ID))
		return NULL;
	snprintf(base, sizeof(base), "/redfish/v1/Chassis/%s/LogServices/%s",
		 chassis_id, SWITCH_LOG_ID);

	if (!strcmp(what, "service"))
		return log_service(&sw->base, base, SWITCH_LOG_ID, enabled);
	if (!strcmp(what, "entries"))
		return log_entries(&sw->base, base, switch_entry_origin, NULL);

	for (int i = 0; sw->base.log && i < sw->base.log->count; i++) {
		struct fmd_log_entry *e = log_at(sw->base.log, i);

		if (e->id == id)
			return log_entry(&sw->base, base, id,
					 switch_origin(sw, e, origin, sizeof(origin)));
	}
	return NULL;
}

int fmd_redfish_switch_log_clear(struct fmd_ctx *ctx, const char *chassis_id,
				 const char *log_id)
{
	struct fmd_switch *sw = fmd_topology_find_switch(&ctx->topology, chassis_id);

	if (!sw || strcmp(log_id, SWITCH_LOG_ID))
		return -1;
	fmd_log_clear(&sw->base);
	return 0;
}

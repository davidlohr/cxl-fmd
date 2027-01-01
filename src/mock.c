/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * CXL Fabric Manager Daemon - Mock Topology Implementation
 *
 * Parses JSON topology files and creates simulated CXL devices
 * for testing without real hardware.
 *
 * Builds the topology tree directly using fmd_switch, fmd_port,
 * fmd_sld, fmd_mld, fmd_ld components.
 */

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <time.h>

#include "cxl-fmd.h"
#include "mock.h"


/*
 * A topology file is read strictly. A value that is there and cannot be
 * used as what it is meant to be is an error, not a reason to fall back on
 * a default: a serial number one digit too long used to load as all ones.
 * Errors are counted while the file is read, and the load fails if there
 * were any. The file is read by one thread, at start-up.
 */
static struct fmd_ctx *load_ctx;
static int load_errors;

static void load_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void load_error(const char *fmt, ...)
{
	char msg[256];
	va_list ap;

	va_start(ap, fmt);
	(void)vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);

	fmd_err(load_ctx, "mock topology: %s", msg);
	load_errors++;
}

/*
 * Add @comp under @parent (NULL: the root). A second component with its Id
 * is a load error, as validate.c would find it, and @comp is freed (by
 * fmd_topology_add()): the caller is not to use it after false.
 */
static bool mock_add(struct fmd_ctx *ctx, struct fmd_component *comp,
		     struct fmd_component *parent)
{
	char id[FMD_MAX_ID_LEN];
	int rc;

	snprintf(id, sizeof(id), "%s", comp->id);
	rc = fmd_topology_add(&ctx->topology, comp, parent);
	if (!rc)
		return true;
	if (rc == -EEXIST)
		load_error("two components with ID %s", id);
	else
		load_error("%s could not be added: %d", id, rc);
	return false;
}

/* a number, given as one or as a string in any base strtoull() takes */
static bool json_number(json_t *val, const char *what, bool is_signed,
			uint64_t max, uint64_t *out)
{
	*out = 0;

	if (json_is_integer(val)) {
		json_int_t n = json_integer_value(val);

		if (n < 0 && !is_signed) {
			load_error("%s: %lld is negative", what, (long long)n);
			return false;
		}
		*out = (uint64_t)n;
	} else if (json_is_string(val)) {
		const char *str = json_string_value(val);
		char *end;

		errno = 0;
		if (is_signed)
			*out = (uint64_t)strtoll(str, &end, 0);
		else
			*out = strtoull(str, &end, 0);
		if (errno || end == str || *end != '\0' ||
		    (!is_signed && strchr(str, '-'))) {
			load_error("%s: \"%s\" is not a number that fits", what, str);
			*out = 0;
			return false;
		}
	} else {
		load_error("%s: not a number", what);
		return false;
	}

	if (!is_signed && *out > max) {
		load_error("%s: %#llx is more than %#llx", what,
			   (unsigned long long)*out, (unsigned long long)max);
		*out = 0;
		return false;
	}
	return true;
}

/*
 * A 16-bit value: a JSON integer, or a string strtoull() reads (decimal,
 * 0x hex or octal); 0 if not given
 */
static uint16_t parse_hex16(json_t *val)
{
	uint64_t n;

	if (!val)
		return 0;	/* not given */
	json_number(val, "16-bit value", false, UINT16_MAX, &n);
	return (uint16_t)n;
}

/*
 * A 64-bit value: a JSON integer, or a string strtoull() reads (decimal,
 * 0x hex or octal); 0 if not given
 */
static uint64_t parse_hex64(json_t *val)
{
	uint64_t n;

	if (!val)
		return 0;	/* not given */
	json_number(val, "64-bit value", false, UINT64_MAX, &n);
	return n;
}

/* Helper: get integer with default */
static int64_t json_int_or(json_t *obj, const char *key, int64_t def)
{
	json_t *val = json_object_get(obj, key);
	uint64_t n;

	if (!val)
		return def;
	if (!json_number(val, key, true, 0, &n))
		return def;
	return (int64_t)n;
}

/* Helper: get unsigned integer with default */
static uint64_t json_uint_or(json_t *obj, const char *key, uint64_t def)
{
	json_t *val = json_object_get(obj, key);
	uint64_t n;

	if (!val)
		return def;
	if (!json_number(val, key, false, UINT64_MAX, &n))
		return def;
	return n;
}

/*
 * A temperature in degrees Celsius, as Get Health Info reports Device
 * Temperature: "represented as a 2's complement value. Returns 7FFFh if not
 * implemented" (CXL r4.0 Table 8-315), so a 16-bit signed value, 32767 for
 * none. One past it cannot be reported, and is not truncated.
 */
static int16_t json_temperature_or(json_t *obj, const char *key, int16_t def)
{
	int64_t t = json_int_or(obj, key, def);

	if (t < INT16_MIN || t > INT16_MAX) {
		load_error("%s: %lld is not from %d to %d", key, (long long)t,
			   INT16_MIN, INT16_MAX);
		return def;
	}
	return (int16_t)t;
}

/*
 * A capacity given in MB, in the 256 MB units Identify Memory Device reports
 * capacities in (Table 8-309). One that is not a whole number of them cannot
 * be reported, and is not rounded.
 */
static uint64_t json_capacity_units(json_t *obj, const char *key, uint64_t def_mb)
{
	uint64_t mb = json_uint_or(obj, key, def_mb);

	if (mb % 256)
		load_error("%s: %llu MB is not a multiple of 256 MB", key,
			   (unsigned long long)mb);
	return mb / 256;
}

/* Helper: get string with default */
static const char *json_str_or(json_t *obj, const char *key, const char *def)
{
	json_t *val = json_object_get(obj, key);

	if (!val)
		return def;
	if (!json_is_string(val)) {
		load_error("%s: not a string", key);
		return def;
	}
	return json_string_value(val);
}

/*
 * The event records of a component, as Get Event Records would have
 * returned them (Common Event Record Format, Table 8-221):
 *
 *   "event_records": [ { "log": "warning", "kind": "physical_switch",
 *                        "timestamp_ns": 1700000000000000000,
 *                        "ld_id": 1, "data": "0400" } ],
 *   "event_log_overflow": { "warning": { "count": 3, "first_ns": ...,
 *                                        "last_ns": ... } }
 *
 * "kind" names a record format, or "uuid" gives its Event Record
 * Identifier. "data" is the bytes from 30h on, in hex. "ld_id" sets the
 * LD-ID Valid Flag and the LD-ID, for an MLD. They are kept as records read
 * from the component are.
 */
static const char *const log_names[] = {
	"informational", "warning", "failure", "fatal", "dynamic_capacity",
};

static int log_from_name(const char *name)
{
	for (int i = 0; i < (int)ARRAY_SIZE(log_names); i++) {
		if (!strcmp(name, log_names[i]))
			return i;
	}
	return -1;
}

static int parse_uuid(const char *str, uint8_t uuid[16])
{
	int n = 0;

	for (const char *p = str; *p && n < 32; p++) {
		if (*p == '-')
			continue;
		if (!isxdigit((unsigned char)p[0]))
			return -1;
		uuid[n / 2] = (uint8_t)((uuid[n / 2] << 4) |
			(isdigit((unsigned char)*p) ? *p - '0' : (tolower(*p) - 'a' + 10)));
		n++;
	}
	return n == 32 ? 0 : -1;
}

/*
 * A record of the Dynamic Capacity Event Log (Table 8-229), as one kept:
 * an Add Capacity Response (04h) or Capacity Released (05h) whose Host ID
 * (32h) is the LD-ID of one of the device's LDs. Returns 0 if it is, and
 * loads it with the severity every one has.
 *
 * A record of a Multi-Headed DCD is refused. That is a limit of cxl-fmd's
 * mocks, not of the specification, which defines the record "for an LD-FAM
 * DCD" (Section 8.2.10.2.1.6): which LD-ID its Host ID carries on such a
 * device is unsettled (see docs/DCD-FM-API.md).
 */
static int parse_dc_record(struct fmd_component *comp, size_t idx,
			   json_t *item, struct cxlmi_event_record *rec)
{
	static const uint8_t dc_uuid[16] = CXLMI_EVENT_UUID_DYNAMIC_CAPACITY;
	int host = fmd_dc_event_host_id(rec);

	if (!fmd_memdev_dcd(comp) || comp->type == FMD_COMPONENT_MHD) {
		load_error("%s: event record %zu: a dynamic_capacity record of a "
			   "device that is not a DCD, or is multi-headed", comp->id, idx);
		return -1;
	}
	if (memcmp(rec->uuid, dc_uuid, sizeof(dc_uuid))) {
		load_error("%s: event record %zu: a dynamic_capacity record is a "
			   "dynamic_capacity kind", comp->id, idx);
		return -1;
	}
	if (!fmd_dc_event_is_fm(rec->data[0])) {
		load_error("%s: event record %zu: type %02xh is the host's: only "
			   "04h and 05h are reported to the FM", comp->id, idx,
			   rec->data[0]);
		return -1;
	}
	if (json_object_get(item, "ld_id")) {
		load_error("%s: event record %zu: a dynamic_capacity record names "
			   "its host in its data, Host ID at 32h", comp->id, idx);
		return -1;
	}
	if (!fmd_dc_host_component(comp, host)) {
		load_error("%s: event record %zu: host %d is none of its LDs",
			   comp->id, idx, host);
		return -1;
	}
	/* "shall set the Event Record Severity field ... to Informational" */
	rec->flags[0] = 0;
	return 0;
}

static void parse_event_records(struct fmd_ctx *ctx, json_t *jobj,
				struct fmd_component *comp)
{
	json_t *arr = json_object_get(jobj, "event_records");
	json_t *over = json_object_get(jobj, "event_log_overflow");
	const char *key;
	json_t *item;
	size_t idx;

	if (arr && !json_is_array(arr)) {
		load_error("%s: event_records is not a list", comp->id);
		return;
	}
	json_array_foreach(arr, idx, item) {
		struct cxlmi_event_record rec = { 0 };
		const char *log = json_str_or(item, "log", NULL);
		const char *kind = json_str_or(item, "kind", NULL);
		const char *uuid = json_str_or(item, "uuid", NULL);
		const char *data = json_str_or(item, "data", "");
		int which = log ? log_from_name(log) : -1;
		size_t len = strlen(data);

		if (which < 0) {
			load_error("%s: event record %zu: log is not informational, "
				   "warning, failure, fatal or dynamic_capacity",
				   comp->id, idx);
			continue;
		}
		if (kind ? fmd_event_record_kind_from_name(kind, rec.uuid) < 0 :
		    !uuid || parse_uuid(uuid, rec.uuid) < 0) {
			load_error("%s: event record %zu: no known kind, or uuid",
				   comp->id, idx);
			continue;
		}
		if (len % 2 || len / 2 > sizeof(rec.data)) {
			load_error("%s: event record %zu: data is not up to %zu bytes "
				   "of hex", comp->id, idx, sizeof(rec.data));
			continue;
		}
		for (size_t i = 0; i < len / 2; i++) {
			unsigned int byte;

			if (sscanf(data + 2 * i, "%2x", &byte) != 1 ||
			    !isxdigit((unsigned char)data[2 * i + 1])) {
				load_error("%s: event record %zu: data is not hex",
					   comp->id, idx);
				break;
			}
			rec.data[i] = (uint8_t)byte;
		}

		rec.length = 0x80;
		rec.flags[0] = (uint8_t)which;	/* Event Record Severity */
		rec.handle = (uint16_t)(idx + 1);
		rec.timestamp = json_uint_or(item, "timestamp_ns", 0);
		if (json_object_get(item, "ld_id")) {
			if (comp->type != FMD_COMPONENT_MLD) {
				load_error("%s: event record %zu: ld_id is for an MLD",
					   comp->id, idx);
				continue;
			}
			rec.flags[0] |= 1 << 7;	/* LD-ID Valid Flag */
			rec.ld_id = (uint16_t)json_uint_or(item, "ld_id", 0);
			if (!fmd_topology_find_ld(&ctx->topology, comp->id, rec.ld_id)) {
				load_error("%s: event record %zu: no LD %d", comp->id,
					   idx, rec.ld_id);
				continue;
			}
		}

		if (which == FMD_LOG_DYNAMIC_CAPACITY) {
			if (!parse_dc_record(comp, idx, item, &rec))
				fmd_dc_record_keep(comp, &rec);
			continue;
		}
		if (comp->type == FMD_COMPONENT_SWITCH)
			fmd_log_add(comp, which, &rec);
		else
			fmd_device_record_keep(ctx, comp, which, &rec);
	}

	if (over && !json_is_object(over)) {
		load_error("%s: event_log_overflow is not an object", comp->id);
		return;
	}
	json_object_foreach(over, key, item) {
		int which = log_from_name(key);
		struct fmd_component *child;

		if (which < 0) {
			load_error("%s: event_log_overflow: %s is not a log", comp->id, key);
			continue;
		}
		uint16_t count = (uint16_t)json_uint_or(item, "count", 0);
		uint64_t first = json_uint_or(item, "first_ns", 0);
		uint64_t last = json_uint_or(item, "last_ns", 0);

		if (which == FMD_LOG_DYNAMIC_CAPACITY) {
			if (!fmd_memdev_dcd(comp))
				load_error("%s: event_log_overflow: dynamic_capacity "
					   "of a device that is not a DCD", comp->id);
			else
				fmd_dc_log_overflowed(comp, count, first, last);
			continue;
		}
		if (comp->type != FMD_COMPONENT_MLD) {
			fmd_log_overflowed(comp, which, count, first, last, NULL);
			continue;
		}
		fmd_for_each_child_type(comp, child, FMD_COMPONENT_LD)
			fmd_log_overflowed(child, which, count, first, last, NULL);
	}
}

/*
 * "unplug": the devices to pull out of their switch ports, in order, one
 * each time the daemon is sent SIGUSR1. Each is an SLD or an MLD on a
 * switch port, named once.
 */
static void parse_unplug(struct fmd_ctx *ctx, struct fmd_mock_fabric *fabric,
			 json_t *list)
{
	json_t *item;
	size_t idx;

	if (!list)
		return;
	if (!json_is_array(list)) {
		load_error("unplug is not a list of device IDs");
		return;
	}
	fabric->unplug = calloc(json_array_size(list) ? json_array_size(list) : 1,
				sizeof(*fabric->unplug));
	if (!fabric->unplug) {
		load_error("unplug: out of memory");
		return;
	}

	json_array_foreach(list, idx, item) {
		const char *id = json_string_value(item);
		struct fmd_component *dev = id ? fmd_topology_find(&ctx->topology, id) : NULL;

		if (!id) {
			load_error("unplug %zu: not a device ID", idx);
			continue;
		}
		if (!dev || (dev->type != FMD_COMPONENT_SLD &&
			     dev->type != FMD_COMPONENT_MLD)) {
			load_error("unplug %zu: %s is not an SLD or an MLD", idx, id);
			continue;
		}
		if (!dev->parent || dev->parent->type != FMD_COMPONENT_PORT) {
			load_error("unplug %zu: %s is not on a switch port: only a "
				   "switch reports a device that is pulled out", idx, id);
			continue;
		}
		for (int i = 0; i < fabric->unplug_count; i++) {
			if (!strcmp(fabric->unplug[i], id)) {
				load_error("unplug %zu: %s is pulled out twice", idx, id);
				id = NULL;
				break;
			}
		}
		if (id)
			snprintf(fabric->unplug[fabric->unplug_count++],
				 FMD_MAX_ID_LEN, "%s", id);
	}
}

/*
 * "external": binds and unbinds made by someone other than cxl-fmd, one
 * each time the daemon is sent SIGUSR2, in order:
 *
 *   "external": [ { "switch": "switch_0", "vcs": 0, "vppb": 3,
 *                   "action": "bind", "port": 4, "ld": 1,
 *                   "emit_event": true } ]
 *
 * "action" is "bind" or "unbind"; a bind names "port", and "ld" for an MLD
 * port only, as Bind vPPB does (Table 7-35). "emit_event" (default true)
 * keeps a Binding Change in the switch's Informational log and acts on it
 * as on one read from a switch; false changes the table and nothing else,
 * the case where no record reaches this FM. "on_read" (default false): the
 * entry waits for no signal, and is made when it is the next of the list
 * and cxl-fmd next reads the switch's VCSs (fmd_vcs_refresh(): for a
 * request, or for a task that follows a bind or unbind), with no record:
 * a change the switch has made that cxl-fmd has not seen, as on hardware
 * between two reads (a mock's table is otherwise what cxl-fmd last read).
 */
static void parse_external(struct fmd_ctx *ctx, struct fmd_mock_fabric *fabric,
			   json_t *list)
{
	json_t *item;
	size_t idx;

	if (!list)
		return;
	if (!json_is_array(list)) {
		load_error("external is not a list");
		return;
	}
	fabric->external = calloc(json_array_size(list) ? json_array_size(list) : 1,
				  sizeof(*fabric->external));
	if (!fabric->external) {
		load_error("external: out of memory");
		return;
	}

	json_array_foreach(list, idx, item) {
		struct fmd_mock_external *e = &fabric->external[fabric->external_count];
		const char *sw_id = json_str_or(item, "switch", NULL);
		const char *action = json_str_or(item, "action", NULL);
		struct fmd_switch *sw = sw_id ?
			fmd_topology_find_switch(&ctx->topology, sw_id) : NULL;
		struct fmd_vcs *vcs;
		struct fmd_port *port;
		json_t *jemit, *jread;

		if (!json_is_object(item) || !sw) {
			load_error("external %zu: no switch %s", idx,
				   sw_id ? sw_id : "named");
			continue;
		}
		e->vcs_id = (uint8_t)json_int_or(item, "vcs", 0);
		e->vppb_id = (uint8_t)json_int_or(item, "vppb", 0);
		vcs = fmd_switch_find_vcs(sw, e->vcs_id);
		if (!vcs || !fmd_vcs_find_vppb(vcs, e->vppb_id)) {
			load_error("external %zu: %s has no vPPB %d in VCS %d", idx,
				   sw_id, e->vppb_id, e->vcs_id);
			continue;
		}
		/* vPPB 0 is the USP's */
		if (e->vppb_id == 0) {
			load_error("external %zu: vPPB 0 is the upstream port's", idx);
			continue;
		}
		if (!action || (strcmp(action, "bind") && strcmp(action, "unbind"))) {
			load_error("external %zu: action is not bind or unbind", idx);
			continue;
		}
		e->bind = !strcmp(action, "bind");
		e->port_id = 0;
		e->ld_id = 0xFFFF;
		if (e->bind) {
			if (!json_object_get(item, "port")) {
				load_error("external %zu: a bind names a port", idx);
				continue;
			}
			e->port_id = (uint8_t)json_int_or(item, "port", 0);
			port = fmd_topology_find_port(&ctx->topology, sw_id, e->port_id);
			if (!port) {
				load_error("external %zu: %s has no port %d", idx,
					   sw_id, e->port_id);
				continue;
			}
			/* LD ID: the LD-ID of an MLD port, FFFFh otherwise */
			if (json_object_get(item, "ld"))
				e->ld_id = (uint16_t)json_int_or(item, "ld", 0);
			if ((port->conn_dev_type == FMD_CONN_MLD) != (e->ld_id != 0xFFFF)) {
				load_error("external %zu: port %d %s, and ld is the "
					   "LD-ID of an MLD port only (Table 7-35)",
					   idx, e->port_id,
					   port->conn_dev_type == FMD_CONN_MLD ?
					   "has an MLD" : "has no MLD");
				continue;
			}
		}
		jemit = json_object_get(item, "emit_event");
		if (jemit && !json_is_boolean(jemit)) {
			load_error("external %zu: emit_event is not true or false", idx);
			continue;
		}
		e->emit_event = !jemit || json_is_true(jemit);
		jread = json_object_get(item, "on_read");
		if (jread && !json_is_boolean(jread)) {
			load_error("external %zu: on_read is not true or false", idx);
			continue;
		}
		e->on_read = json_is_true(jread);
		if (e->on_read)
			e->emit_event = false;
		snprintf(e->switch_id, sizeof(e->switch_id), "%s", sw_id);
		fabric->external_count++;
	}
}

/*
 * Parse supported commands from CEL array
 */
static uint64_t parse_cel_commands(json_t *jcel)
{
	uint64_t cmds = 0;
	size_t idx;
	json_t *jcmd;

	if (!jcel || !json_is_array(jcel))
		return 0;

	json_array_foreach(jcel, idx, jcmd) {
		if (!json_is_string(jcmd))
			continue;
		const char *cmd = json_string_value(jcmd);

		if (strcmp(cmd, "identify") == 0)
			cmds |= FMD_CMD_IDENTIFY;
		else if (strcmp(cmd, "bg_op_status") == 0)
			cmds |= FMD_CMD_BG_OP_STATUS;
		else if (strcmp(cmd, "get_supported_logs") == 0)
			cmds |= FMD_CMD_GET_SUPPORTED_LOGS;
		else if (strcmp(cmd, "get_log") == 0)
			cmds |= FMD_CMD_GET_LOG;
		else if (strcmp(cmd, "memdev_identify") == 0)
			cmds |= FMD_CMD_MEMDEV_IDENTIFY;
		else if (strcmp(cmd, "memdev_capacity") == 0)
			cmds |= FMD_CMD_MEMDEV_CAPACITY;
		else if (strcmp(cmd, "get_partition_info") == 0)
			cmds |= FMD_CMD_GET_PARTITION_INFO;
		else if (strcmp(cmd, "set_partition_info") == 0)
			cmds |= FMD_CMD_SET_PARTITION_INFO;
		else if (strcmp(cmd, "get_security_state") == 0)
			cmds |= FMD_CMD_GET_SECURITY_STATE;
		else if (strcmp(cmd, "set_passphrase") == 0)
			cmds |= FMD_CMD_SET_PASSPHRASE;
		else if (strcmp(cmd, "disable_passphrase") == 0)
			cmds |= FMD_CMD_DISABLE_PASSPHRASE;
		else if (strcmp(cmd, "unlock") == 0)
			cmds |= FMD_CMD_UNLOCK;
		else if (strcmp(cmd, "freeze_security_state") == 0)
			cmds |= FMD_CMD_FREEZE_SECURITY_STATE;
		else if (strcmp(cmd, "passphrase_secure_erase") == 0)
			cmds |= FMD_CMD_PASSPHRASE_SECURE_ERASE;
		else if (strcmp(cmd, "get_health_info") == 0)
			cmds |= FMD_CMD_GET_HEALTH_INFO;
		else if (strcmp(cmd, "get_alert_config") == 0)
			cmds |= FMD_CMD_GET_ALERT_CONFIG;
		else if (strcmp(cmd, "set_alert_config") == 0)
			cmds |= FMD_CMD_SET_ALERT_CONFIG;
		else if (strcmp(cmd, "get_shutdown_state") == 0)
			cmds |= FMD_CMD_GET_SHUTDOWN_STATE;
		else if (strcmp(cmd, "set_shutdown_state") == 0)
			cmds |= FMD_CMD_SET_SHUTDOWN_STATE;
		else if (strcmp(cmd, "get_poison_list") == 0)
			cmds |= FMD_CMD_GET_POISON_LIST;
		else if (strcmp(cmd, "inject_poison") == 0)
			cmds |= FMD_CMD_INJECT_POISON;
		else if (strcmp(cmd, "clear_poison") == 0)
			cmds |= FMD_CMD_CLEAR_POISON;
	}

	return cmds;
}

/*
 * The commands a memory device answers: those @jdev's cel_commands list,
 * else the ones every mock memory device has
 */
static uint64_t parse_supported_cmds(json_t *jdev)
{
	json_t *jcel = json_object_get(jdev, "cel_commands");

	if (jcel && json_is_array(jcel))
		return parse_cel_commands(jcel);
	return FMD_CMD_DEFAULT_MEMDEV;
}

/* Identify (0001h): the Vendor ID, Device ID and Serial Number @j gives */
static void parse_identify(json_t *j, struct cxlmi_cmd_identify_rsp *id)
{
	id->vendor_id = parse_hex16(json_object_get(j, "vendor_id"));
	id->device_id = parse_hex16(json_object_get(j, "device_id"));
	id->serial_num = parse_hex64(json_object_get(j, "serial_number"));
}


static struct fmd_sld *parse_sld(json_t *jdev, const char *dev_id)
{
	struct fmd_sld *sld;
	json_t *obj;

	sld = fmd_sld_create(dev_id);
	if (!sld)
		return NULL;
	sld->health_valid = true;	/* a mock answers Get Health Info */

	/* Identify info */
	parse_identify(jdev, &sld->identify);
	sld->identify.component_type = CXL_COMPONENT_TYPE3;

	/* SLDs don't store any access info - uses fabric's ep, no tunneling */

	/* Identify Memory Device section (CCI 0x4000) */
	obj = json_object_get(jdev, "identify_memory_device");
	if (obj) {
		const char *fw = json_str_or(obj, "fw_revision", "0.0.0");
		(void)snprintf(sld->memdev.fw_revision,
			       sizeof(sld->memdev.fw_revision), "%s", fw);

		/* Capacities in MB from JSON, stored in 256MB units (CCI format) */
		sld->memdev.total_capacity =
			json_capacity_units(obj, "total_capacity_mb", 0);
		sld->memdev.volatile_capacity =
			json_capacity_units(obj, "volatile_capacity_mb", 0);
		sld->memdev.persistent_capacity =
			json_capacity_units(obj, "persistent_capacity_mb", 0);
		sld->memdev.partition_align =
			json_capacity_units(obj, "partition_align_mb", 256);
		sld->memdev.lsa_size =
			(uint32_t)json_int_or(obj, "lsa_size", 0);
		/* the sizes of its four event logs (Table 8-309) */
		sld->memdev.info_event_log_size =
			(uint16_t)json_uint_or(obj, "info_event_log_size", 0);
		sld->memdev.warning_event_log_size =
			(uint16_t)json_uint_or(obj, "warning_event_log_size", 0);
		sld->memdev.failure_event_log_size =
			(uint16_t)json_uint_or(obj, "failure_event_log_size", 0);
		sld->memdev.fatal_event_log_size =
			(uint16_t)json_uint_or(obj, "fatal_event_log_size", 0);
	}

	/* Compute memory sizes */
	sld->memory_size = CXL_TO_BYTES(sld->memdev.total_capacity);
	sld->volatile_size = CXL_TO_BYTES(sld->memdev.volatile_capacity);
	sld->persistent_size = CXL_TO_BYTES(sld->memdev.persistent_capacity);

	/* Partition Info section (CCI 0x4100) - values in 256MB units */
	obj = json_object_get(jdev, "partition_info");
	if (obj) {
		sld->partition.active_vmem =
			json_capacity_units(obj, "active_volatile_mb", 0);
		sld->partition.active_pmem =
			json_capacity_units(obj, "active_persistent_mb", 0);
		sld->partition.next_vmem =
			json_capacity_units(obj, "next_volatile_mb", 0);
		sld->partition.next_pmem =
			json_capacity_units(obj, "next_persistent_mb", 0);
	} else {
		/* Default: all capacity is active */
		sld->partition.active_pmem = sld->memdev.persistent_capacity;
		sld->partition.active_vmem = sld->memdev.volatile_capacity;
		sld->partition.next_pmem = sld->memdev.persistent_capacity;
		sld->partition.next_vmem = sld->memdev.volatile_capacity;
	}

	/* Health Info section (CCI 0x4200) */
	obj = json_object_get(jdev, "health_info");
	if (obj) {
		sld->health.health_status =
			(uint8_t)json_int_or(obj, "health_status", 0);
		sld->health.media_status =
			(uint8_t)json_int_or(obj, "media_status", 0);
		sld->health.additional_status =
			(uint8_t)json_int_or(obj, "additional_status", 0);
		sld->health.life_used =
			(uint8_t)json_int_or(obj, "life_used", 0);
		sld->health.device_temperature =
			json_temperature_or(obj, "temperature", 25);
		sld->health.dirty_shutdown_count =
			(uint32_t)json_int_or(obj, "dirty_shutdown_count", 0);
	}

	/* Supported Commands (CEL) */
	sld->supported_cmds = parse_supported_cmds(jdev);

	return sld;
}


static struct fmd_mld *parse_mld(json_t *jdev, const char *dev_id)
{
	struct fmd_mld *mld;
	json_t *obj;

	mld = fmd_mld_create(dev_id);
	if (!mld)
		return NULL;

	/* Identify info */
	parse_identify(jdev, &mld->identify);
	mld->identify.component_type = CXL_COMPONENT_TYPE3;

	/* LD count and allocation granularity (from Get LD Info 5400h) */
	mld->ld_count = (uint8_t)json_int_or(jdev, "ld_count", 1);
	mld->max_ld_count = (uint8_t)json_int_or(jdev, "max_ld_count", mld->ld_count);
	mld->memory_granularity = (uint8_t)json_int_or(jdev, "memory_granularity", 1);
	mld->qos_telemetry_capability = (uint8_t)json_int_or(jdev, "qos_telemetry_capability", 0);

	/*
	 * The device's Memory Size (Get LD Info, 5400h), which its domain
	 * is: identify_memory_device.total_capacity_mb. Without it the
	 * domain is as large as the LDs' allocations.
	 */
	obj = json_object_get(jdev, "identify_memory_device");
	mld->pool_capacity = obj ? json_uint_or(obj, "total_capacity_mb", 0) * FMD_MIB : 0;
	mld->pool_capacity_valid = mld->pool_capacity != 0;

	/* Supported Commands (CEL) */
	mld->supported_cmds = parse_supported_cmds(jdev);

	/* QoS Control (5403h) */
	obj = json_object_get(jdev, "qos_control");
	if (obj) {
		mld->qos_control.enabled = json_is_true(json_object_get(obj, "enabled"));
		mld->qos_control.temp_throughput_reduction_enabled =
			json_is_true(json_object_get(obj, "temp_throughput_reduction_enabled"));
		mld->qos_control.egress_moderate_pct =
			(uint8_t)json_int_or(obj, "egress_moderate_pct", 10);
		mld->qos_control.egress_severe_pct =
			(uint8_t)json_int_or(obj, "egress_severe_pct", 25);
		mld->qos_control.backpressure_sample_interval =
			(uint8_t)json_int_or(obj, "backpressure_sample_interval", 0);
		mld->qos_control.reqcmp_basis =
			(uint16_t)json_int_or(obj, "reqcmp_basis", 0);
		mld->qos_control.completion_collection_interval =
			(uint16_t)json_int_or(obj, "completion_collection_interval", 0);
	}

	/* QoS Status (5405h) */
	obj = json_object_get(jdev, "qos_status");
	if (obj) {
		mld->qos_status.backpressure_avg_valid = true;
		mld->qos_status.backpressure_avg_pct =
			(uint8_t)json_int_or(obj, "backpressure_avg_pct", 0);
	}

	return mld;
}

/*
 * An LD of an MLD, or of an MHD's pool: its LD number is @num_key of @jld
 * ("ld_id", or "pool_index"), else @ld_idx
 */
static struct fmd_ld *parse_ld(json_t *jld, const char *dev_id, int ld_idx,
			       const char *num_key,
			       uint8_t default_health, uint8_t default_media)
{
	char ld_id_str[128];
	struct fmd_ld *ld;
	json_t *obj;
	uint8_t ld_num;
	uint64_t total_mb;
	uint64_t volatile_mb;
	uint64_t persistent_mb;
	uint64_t align_mb;
	int alloc_pct;
	int limit_pct;
	int alloc_cxl;
	int limit_cxl;

	(void)snprintf(ld_id_str, sizeof(ld_id_str), "%.50s_ld%d", dev_id, ld_idx);

	ld_num = (uint8_t)json_int_or(jld, num_key, ld_idx);
	ld = fmd_ld_create(ld_id_str, ld_num);
	if (!ld)
		return NULL;
	ld->health_valid = true;	/* a mock answers Get Health Info */

	/* Memory size (total, volatile, persistent) */
	ld->memory_size = json_uint_or(jld, "memory_size_mb", 0) * 1024ULL * 1024;

	/* Per-LD memdev identify info (volatile/persistent split) */
	total_mb = json_uint_or(jld, "memory_size_mb", 0);
	volatile_mb = json_uint_or(jld, "volatile_capacity_mb", 0);
	persistent_mb = json_uint_or(jld, "persistent_capacity_mb", 0);

	align_mb = json_uint_or(jld, "partition_align_mb", 0);

	/*
	 * If no split specified, default all to persistent: unless the LD
	 * has a Partition Alignment, and what is neither is partitionable
	 */
	if (volatile_mb == 0 && persistent_mb == 0 && !align_mb)
		persistent_mb = total_mb;

	ld->memdev.total_capacity = total_mb / 256;      /* CCI uses 256MB units */
	ld->memdev.volatile_capacity = volatile_mb / 256;
	ld->memdev.persistent_capacity = persistent_mb / 256;
	ld->memdev.partition_align = align_mb / 256;

	/*
	 * QoS - JSON specifies percentages (0-100), convert to CXL format.
	 * QoS Allocation Fraction is "fraction multiplied by 256",
	 * e.g. 80% = 0.80 * 256 = 204.8. Add 50 before dividing by 100 to round.
	 */
	alloc_pct = (int)json_int_or(jld, "qos_allocated_bw", 100);
	limit_pct = (int)json_int_or(jld, "qos_limit_bw", 100);
	alloc_cxl = (alloc_pct * 256 + 50) / 100;
	limit_cxl = (limit_pct * 256 + 50) / 100;
	ld->qos_allocated_bw = (uint8_t)(alloc_cxl > 255 ? 255 : alloc_cxl);
	ld->qos_limit_bw = (uint8_t)(limit_cxl > 255 ? 255 : limit_cxl);

	/* Per-LD health */
	obj = json_object_get(jld, "health_info");
	if (obj) {
		ld->health.health_status = (uint8_t)json_int_or(obj, "health_status", 0);
		ld->health.media_status = (uint8_t)json_int_or(obj, "media_status", 0);
		ld->health.additional_status =
			(uint8_t)json_int_or(obj, "additional_status", 0);
	} else {
		ld->health.health_status = default_health;
		ld->health.media_status = default_media;
	}

	return ld;
}


/*
 * Parse a head from JSON (child of MHD)
 */
static struct fmd_head *parse_head(json_t *jhead,
				   const char *mhd_id, int head_idx)
{
	char head_id_str[FMD_MAX_ID_LEN];
	struct fmd_head *head;
	uint8_t head_num;
	const char *pres;
	const char *attached;
	json_t *jlds;

	(void)snprintf(head_id_str, sizeof(head_id_str), "%.50s_head%d", mhd_id, head_idx);

	head_num = (uint8_t)json_int_or(jhead, "head_id", head_idx);
	head = fmd_head_create(head_id_str, head_num);
	if (!head)
		return NULL;

	/* Parse presentation type (SLD or MLD) */
	pres = json_str_or(jhead, "presentation", "SLD");
	if (strcmp(pres, "MLD") == 0)
		head->presentation = FMD_HEAD_MLD;
	else if (strcmp(pres, "SLD") == 0)
		head->presentation = FMD_HEAD_SLD;
	else
		load_error("%s: presentation \"%s\" is not SLD or MLD",
			   head_id_str, pres);

	/* Head state - default to enabled */
	head->state = FMD_HEAD_ENABLED;

	/* Link properties */
	head->max_link_width = (uint8_t)json_int_or(jhead, "max_link_width", 16);
	head->negotiated_link_width = (uint8_t)json_int_or(jhead, "negotiated_link_width", 16);

	/* Attached host info */
	attached = json_str_or(jhead, "attached_host", NULL);
	if (attached)
		snprintf(head->attached_host_id, sizeof(head->attached_host_id), "%s", attached);

	/* Count LDs assigned to this head from the lds array */
	jlds = json_object_get(jhead, "lds");
	if (jlds && json_is_array(jlds))
		head->ld_count = (uint8_t)json_array_size(jlds);
	else
		head->ld_count = 0;

	return head;
}

/*
 * Parse MHD (Multi-Headed Device) from JSON
 */
static struct fmd_mhd *parse_mhd(json_t *jdev, const char *dev_id)
{
	struct fmd_mhd *mhd;
	json_t *obj;

	mhd = fmd_mhd_create(dev_id);
	if (!mhd)
		return NULL;
	/* a topology file maps each head's LDs, all of them (parse_head()) */
	mhd->ld_map_complete = true;

	/* Identify info */
	parse_identify(jdev, &mhd->identify);
	mhd->identify.component_type = CXL_COMPONENT_TYPE3;

	/* MHD configuration */
	mhd->num_heads = (uint8_t)json_int_or(jdev, "num_heads", 2);
	mhd->memory_granularity = (uint8_t)json_int_or(jdev, "memory_granularity", 1);
	mhd->qos_telemetry_capability = (uint8_t)json_int_or(jdev, "qos_telemetry_capability", 0);

	/*
	 * pool_capacity_mb: the Memory Size the LD Pool CCI answers Get LD
	 * Info (5400h) with, which the domain is. Without it the domain is
	 * as large as the pool LDs' allocations, as for a device that does
	 * not answer.
	 */
	mhd->pool_capacity = json_uint_or(jdev, "pool_capacity_mb", 0) * FMD_MIB;
	mhd->pool_capacity_valid = mhd->pool_capacity != 0;

	/* Supported Commands (CEL) */
	mhd->supported_cmds = parse_supported_cmds(jdev);

	/* QoS Control */
	obj = json_object_get(jdev, "qos_control");
	if (obj) {
		mhd->qos_control.enabled = json_is_true(json_object_get(obj, "enabled"));
		mhd->qos_control.temp_throughput_reduction_enabled =
			json_is_true(json_object_get(obj, "temp_throughput_reduction_enabled"));
		mhd->qos_control.egress_moderate_pct =
			(uint8_t)json_int_or(obj, "egress_moderate_pct", 10);
		mhd->qos_control.egress_severe_pct =
			(uint8_t)json_int_or(obj, "egress_severe_pct", 25);
	}

	/* QoS Status */
	obj = json_object_get(jdev, "qos_status");
	if (obj) {
		mhd->qos_status.backpressure_avg_valid = true;
		mhd->qos_status.backpressure_avg_pct =
			(uint8_t)json_int_or(obj, "backpressure_avg_pct", 0);
	}

	return mhd;
}

/*
 * Update LD binding based on head's lds array
 */
static void update_ld_bindings_for_head(struct fmd_mhd *mhd, struct fmd_head *head,
					json_t *jlds_array)
{
	size_t idx;
	json_t *jld_idx;
	uint8_t visible_id = 0;

	if (!jlds_array || !json_is_array(jlds_array))
		return;

	json_array_foreach(jlds_array, idx, jld_idx) {
		int pool_index = (int)json_integer_value(jld_idx);
		struct fmd_ld *ld = fmd_device_find_ld(&mhd->base, pool_index);

		/* Bind the LD with this pool index to the head */
		if (ld) {
			ld->binding_point_id = head->head_id;
			ld->visible_ld_id = visible_id++;
		}
	}
}

/*
 * ============================================================================
 * Dynamic Capacity ("dcd" object on a Type 3 device)
 * ============================================================================
 *
 * Mirrors the FM-API DCD Management responses:
 *   - top level            -> Get DCD Info (5600h)
 *   - "regions"[]          -> Get Host DC Region Configuration (5601h)
 *   - "extents"[]          -> Get DC Region Extent Lists (5603h) + List Tags (5608h)
 * See docs/mock-topology.md "Dynamic Capacity".
 */

/* Policy names (Redfish spelling) into a 5600h capability mask; @def if absent */
static uint16_t parse_policies(json_t *arr, bool release, uint16_t def)
{
	uint16_t mask = 0;
	size_t idx;
	json_t *v;

	if (!arr || !json_is_array(arr))
		return def;

	json_array_foreach(arr, idx, v) {
		int p = fmd_dc_policy_from_str(release, json_string_value(v));

		if (p >= 0)
			mask |= fmd_dc_policy_cap_bit(release, p);
	}
	return mask;
}

/* Host @v of the file goes in @set, if it is one of the @num_hosts hosts */
static void host_set_add(const char *what, json_t *v, int num_hosts,
			 bool set[FMD_DC_MAX_HOST_ID + 1])
{
	json_int_t h = json_is_integer(v) ? json_integer_value(v) : -1;

	if (h < 0 || h >= num_hosts)
		load_error("%s: host %" JSON_INTEGER_FORMAT " is not one of "
			   "the %d hosts", what, h, num_hosts);
	else
		set[h] = true;
}

/*
 * "hosts": [..] or "host_id": N into @set, one byte per Host ID below
 * @num_hosts; with neither, the hosts below @def_count. A Host ID past
 * @num_hosts is a load error.
 */
static void parse_host_set(const char *what, json_t *obj, int num_hosts,
			   int def_count, bool set[FMD_DC_MAX_HOST_ID + 1])
{
	json_t *jhosts = json_object_get(obj, "hosts");
	json_t *jhost = json_object_get(obj, "host_id");
	size_t idx;
	json_t *v;

	memset(set, 0, (FMD_DC_MAX_HOST_ID + 1) * sizeof(set[0]));
	if (jhosts && json_is_array(jhosts)) {
		json_array_foreach(jhosts, idx, v)
			host_set_add(what, v, num_hosts, set);
		return;
	}
	if (jhost) {
		host_set_add(what, jhost, num_hosts, set);
		return;
	}
	for (int h = 0; h < def_count && h < num_hosts; h++)
		set[h] = true;
}

/*
 * A region's Region Base for each host in @hosts: "base_mb", or the host's
 * entry in "host_base_mb": { "1": 40960 }. "The DCD controls which DPA
 * range it assigns to each region for each host" (Section 9.13.3); that a
 * base may differ from host to host while the Region Length, Decode Length
 * and Block Size do not is the mock's choice.
 */
static void parse_host_bases(const char *what, json_t *obj,
			     const bool hosts[FMD_DC_MAX_HOST_ID + 1], uint64_t def,
			     uint64_t base[FMD_DC_MAX_HOST_ID + 1])
{
	const char *key;
	json_t *v;

	for (int h = 0; h <= FMD_DC_MAX_HOST_ID; h++)
		base[h] = def;
	if (!obj)
		return;
	if (!json_is_object(obj)) {
		load_error("%s: host_base_mb is not an object", what);
		return;
	}
	json_object_foreach(obj, key, v) {
		char *end;
		long h = strtol(key, &end, 10);
		uint64_t mb;

		if (end == key || *end || h < 0 || h > FMD_DC_MAX_HOST_ID || !hosts[h]) {
			load_error("%s: host_base_mb: \"%s\" is not a host of the region",
				   what, key);
			continue;
		}
		if (json_number(v, "host_base_mb", false, UINT64_MAX / FMD_MIB, &mb))
			base[h] = mb * FMD_MIB;
	}
}

/*
 * The region of the file's "regions" whose base to base + length holds
 * @dpa, for capacity @len there; -1, with the error logged, if @len is 0
 * or no region holds it
 */
static int extent_region(const char *what,
			 const uint64_t region_base[FMD_MAX_DC_REGIONS],
			 const uint64_t region_len[FMD_MAX_DC_REGIONS],
			 uint64_t dpa, uint64_t len)
{
	int rid = -1;

	for (int r = 0; r < FMD_MAX_DC_REGIONS; r++) {
		if (region_len[r] && dpa >= region_base[r] &&
		    dpa < region_base[r] + region_len[r]) {
			rid = r;
			break;
		}
	}
	if (len == 0 || rid < 0) {
		load_error("%s: %" PRIu64 " MB is empty or is outside region "
			   "base to base + length of every region",
			   what, (uint64_t)(dpa / FMD_MIB));
		return -1;
	}
	return rid;
}

/*
 * The region of host @h a DPA of that host's is in, bounded by its Region
 * Length as the mock allocates within it; -1 for none.
 */
static int host_region_of(struct fmd_component *dev, int h, uint64_t dpa)
{
	for (int r = 0; r < FMD_MAX_DC_REGIONS; r++) {
		struct fmd_dc_region *reg = fmd_dc_find_region(dev, h, (uint8_t)r);

		if (reg && reg->region_len && dpa >= reg->base_dpa &&
		    dpa - reg->base_dpa < reg->region_len)
			return r;
	}
	return -1;
}

static void mock_record_add(struct fmd_ctx *ctx, struct fmd_component *dev,
			    const char *what, int h, uint64_t dpa, uint64_t len,
			    const uint8_t tag[FMD_DC_TAG_LEN], uint16_t seq,
			    uint8_t rid, bool pending)
{
	struct fmd_dc_extent *ext;

	if (fmd_dc_find_extent(dev, h, dpa)) {
		load_error("%s: host %d already has an extent at %" PRIu64 " MB",
			   what, h, (uint64_t)(dpa / FMD_MIB));
		return;
	}
	ext = fmd_dc_extent_add(ctx, dev, h, dpa, len, tag, seq, rid);
	if (!ext) {
		load_error("%s: out of memory", what);
		return;
	}
	ext->pending = pending;
}

/* "all", "part", "none" or "never" into @out; false if it is none of them */
static bool parse_mock_answer(json_t *v, bool add, enum fmd_dc_mock_answer *out)
{
	const char *s = json_string_value(v);

	if (!v)
		return true;
	if (!s)
		return false;
	if (!strcmp(s, "all"))
		*out = FMD_DC_MOCK_ALL;
	else if (!strcmp(s, "part"))
		*out = FMD_DC_MOCK_PART;
	else if (!strcmp(s, "none") && add)
		*out = FMD_DC_MOCK_NONE;
	else if (!strcmp(s, "never"))
		*out = FMD_DC_MOCK_NEVER;
	else
		return false;
	return true;
}

/*
 * "host_response": { "after_ticks": 3, "add": "part", "release": "never" }
 * How the hosts of the device answer an add or a release, after that many
 * turns of the event loop (docs/mock-topology.md). Without it they answer
 * at once. A host "shall accept all or none of the sharable capacity"
 * (CXL r4.0 Section 8.2.10.9.9.3): "part" of an add is refused on a device
 * with a Sharable region.
 */
static void parse_host_response(struct fmd_component *dev, struct fmd_dcd_info *dcd,
				json_t *obj)
{
	json_t *ticks, *v;
	const char *key;

	if (!obj)
		return;
	if (!json_is_object(obj)) {
		load_error("%s: dcd host_response is not an object", dev->id);
		return;
	}
	dcd->mock_host.set = true;
	ticks = json_object_get(obj, "after_ticks");
	if (ticks && (!json_is_integer(ticks) || json_integer_value(ticks) < 0 ||
		      json_integer_value(ticks) > 100000))
		load_error("%s: dcd host_response after_ticks is not an integer from 0 "
			   "to 100000", dev->id);
	else if (ticks)
		dcd->mock_host.after_ticks = (int)json_integer_value(ticks);
	if (!parse_mock_answer(json_object_get(obj, "add"), true, &dcd->mock_host.add))
		load_error("%s: dcd host_response add is not all, part, none or never",
			   dev->id);
	if (!parse_mock_answer(json_object_get(obj, "release"), false,
			       &dcd->mock_host.release))
		load_error("%s: dcd host_response release is not all, part or never",
			   dev->id);
	json_object_foreach(obj, key, v) {
		if (strcmp(key, "after_ticks") && strcmp(key, "add") &&
		    strcmp(key, "release") && strcmp(key, "_comment"))
			load_error("%s: dcd host_response has no '%s'", dev->id, key);
	}
}

/*
 * "tags": [ { "tag": "<uuid>", "fm_referenced": true, "pending_hosts": [2] } ]
 * Entries of the device's 5608h list besides those its extents give.
 * "pending_hosts" sets bits of the Pending Reference Bitmap, "an LD for
 * which the tagged capacity has been added with no host response yet"
 * (Table 7-78), with no extent: a device whose 5603h does not list an add
 * the host has not answered (that it does or does not, the specification
 * does not say). That and "fm_referenced" with no extent are the mock's
 * means to show what a device could report.
 */
static void parse_dc_tags(struct fmd_component *dev, struct fmd_dcd_info *dcd,
			  json_t *arr)
{
	size_t idx;
	json_t *item;

	if (!arr)
		return;
	if (!json_is_array(arr)) {
		load_error("%s: dcd tags is not a list", dev->id);
		return;
	}
	free(dcd->mock_tags);
	dcd->mock_tags = calloc(json_array_size(arr) ? json_array_size(arr) : 1,
				sizeof(*dcd->mock_tags));
	dcd->n_mock_tags = 0;
	if (!dcd->mock_tags)
		return;

	json_array_foreach(arr, idx, item) {
		struct fmd_dc_tag *t = &dcd->mock_tags[dcd->n_mock_tags];
		const char *tag_str = json_str_or(item, "tag", "");
		json_t *jpend = json_object_get(item, "pending_hosts");
		size_t pidx;
		json_t *v;

		memset(t, 0, sizeof(*t));
		if (fmd_dc_tag_from_str(tag_str, t->tag) < 0 ||
		    fmd_dc_tag_is_zero(t->tag)) {
			load_error("%s: dcd tag %zu: '%s' is not a tag", dev->id, idx,
				   tag_str);
			continue;
		}
		if (jpend && !json_is_array(jpend)) {
			load_error("%s: dcd tag %zu: pending_hosts is not a list",
				   dev->id, idx);
			continue;
		}
		json_array_foreach(jpend, pidx, v) {
			json_int_t h = json_is_integer(v) ? json_integer_value(v) : -1;

			if (h < 0 || h >= dcd->num_hosts || h > FMD_DC_MAX_HOST_ID ||
			    !fmd_dc_host_component(dev, (int)h)) {
				load_error("%s: dcd tag %zu: pending host %" JSON_INTEGER_FORMAT
					   " is not one of the %d hosts", dev->id, idx, h,
					   dcd->num_hosts);
				continue;
			}
			t->pend[h / 8] |= (uint8_t)(1 << (h % 8));
		}
		if (json_is_true(json_object_get(item, "fm_referenced")))
			fmd_dc_mock_ref_set(dcd, t->tag, true);
		dcd->n_mock_tags++;
	}
}

/*
 * The mock's capacity is an offset into a region ("phys"), the same for
 * every host that has it. Two hosts, or a host and what an FM reference
 * keeps, have the same capacity only as shared capacity: with the same
 * Tag, "identical for all hosts sharing the same extent" (Table 8-230),
 * in a Sharable region. Anything else is two things in one place, which
 * the mock's device cannot have.
 */
struct mock_phys {
	int host;			/* -1: what an FM reference keeps */
	uint64_t dpa, phys, len;
	const uint8_t *tag;
	uint8_t rid, flags;
};

static void check_mock_phys(struct fmd_component *dev, struct fmd_dcd_info *dcd)
{
	struct fmd_component *child;
	struct fmd_dc_mock_hold *hold;
	struct mock_phys *v;
	size_t n = 0;

	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT)
		n++;
	for (hold = dcd->mock_orphans; hold; hold = hold->next)
		n++;
	v = calloc(n ? n : 1, sizeof(*v));
	if (!v)
		return;

	n = 0;
	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
		struct fmd_dc_extent *ext = fmd_to_dc_extent(child);
		struct fmd_dc_region *r = fmd_dc_find_region(dev, ext->host_id,
							      ext->region_id);

		if (!r)
			continue;
		v[n++] = (struct mock_phys){ ext->host_id, ext->start_dpa,
					     ext->start_dpa - r->base_dpa, ext->len,
					     ext->tag, ext->region_id, r->flags };
	}
	for (hold = dcd->mock_orphans; hold; hold = hold->next) {
		uint8_t flags = 0;

		for (int h = 0; h < dcd->num_hosts; h++) {
			struct fmd_dc_region *r = fmd_dc_find_region(dev, h, hold->region_id);

			if (r)
				flags = r->flags;
		}
		v[n++] = (struct mock_phys){ -1, 0, hold->phys, hold->len, hold->tag,
					     hold->region_id, flags };
	}

	for (size_t i = 0; i < n; i++) {
		for (size_t j = i + 1; j < n; j++) {
			struct mock_phys *a = &v[i], *b = &v[j];
			bool same_tag;

			/* one host's own overlaps are the validator's */
			if (a->rid != b->rid || (a->host == b->host && a->host >= 0))
				continue;
			if (a->phys >= b->phys + b->len || b->phys >= a->phys + a->len)
				continue;
			same_tag = !memcmp(a->tag, b->tag, FMD_DC_TAG_LEN) &&
				   !fmd_dc_tag_is_zero(a->tag);
			if (same_tag && (a->flags & FMD_DC_REGION_SHAREABLE))
				continue;
			load_error("%s: dcd: region %u capacity at offset %" PRIu64 " MB of "
				   "host %d and at offset %" PRIu64 " MB of host %d (-1: "
				   "what an FM reference keeps) is the same: %s",
				   dev->id, a->rid,
				   (uint64_t)(a->phys / FMD_MIB), a->host,
				   (uint64_t)(b->phys / FMD_MIB), b->host,
				   !same_tag ? "they have different tags, or none" :
				   "the region is not Sharable");
		}
	}
	free(v);
}

static int parse_dcd(struct fmd_ctx *ctx, json_t *jdev, struct fmd_component *dev)
{
	json_t *jdcd = json_object_get(jdev, "dcd");
	struct fmd_dcd_info *dcd;
	struct fmd_component *child;
	uint64_t region_base[FMD_MAX_DC_REGIONS] = {0};
	uint64_t region_len[FMD_MAX_DC_REGIONS] = {0};
	uint64_t host_base[FMD_DC_MAX_HOST_ID + 1];
	bool hosts[FMD_DC_MAX_HOST_ID + 1];
	char what[FMD_MAX_ID_LEN + 64];
	uint32_t max_extents, max_tags;
	int64_t num_hosts;
	int default_hosts;
	int n_regions = 0, n_extents = 0;
	json_t *arr, *item;
	size_t idx;

	if (!jdcd || !json_is_object(jdcd))
		return 0;

	switch (dev->type) {
	case FMD_COMPONENT_SLD:
		default_hosts = 1;
		break;
	case FMD_COMPONENT_MLD:
		default_hosts = fmd_to_mld(dev)->ld_count;
		break;
	case FMD_COMPONENT_MHD:
		/* Host IDs are pool LD indices, see docs/DCD-FM-API.md */
		default_hosts = fmd_to_mhd(dev)->total_lds;
		break;
	default:
		return -1;
	}

	dcd = calloc(1, sizeof(*dcd));
	if (!dcd)
		return -1;

	/* Get DCD Info (5600h) */
	/* Number of Hosts is one byte (Table 7-65) */
	num_hosts = json_int_or(jdcd, "num_hosts", default_hosts);
	if (num_hosts < 0 || num_hosts > FMD_DC_MAX_HOST_ID) {
		load_error("%s: dcd: more than %d hosts", dev->id, FMD_DC_MAX_HOST_ID);
		num_hosts = FMD_DC_MAX_HOST_ID;
	}
	dcd->num_hosts = (uint8_t)num_hosts;
	dcd->add_policies = parse_policies(json_object_get(jdcd, "add_policies"), false,
					   FMD_DC_ADD_FREE | FMD_DC_ADD_CONTIGUOUS |
					   FMD_DC_ADD_PRESCRIPTIVE);
	dcd->release_policies = parse_policies(json_object_get(jdcd, "release_policies"), true,
					       FMD_DC_REL_TAG_BASED | FMD_DC_REL_PRESCRIPTIVE);
	max_extents = (uint32_t)json_int_or(jdcd, "max_extents", 256);
	max_tags = (uint32_t)json_int_or(jdcd, "max_tags", 64);
	dcd->extents_supported = dcd->extents_available = max_extents;
	dcd->tags_supported = dcd->tags_available = max_tags;

	fmd_for_each_child_type(dev, child, FMD_COMPONENT_LD) {
		struct fmd_ld *ld = fmd_to_ld(child);
		ld->dc_extents_supported = ld->dc_extents_available = max_extents;
		ld->dc_tags_supported = ld->dc_tags_available = max_tags;
	}

	/* Regions: Get Host DC Region Configuration (5601h), one copy per host */
	arr = json_object_get(jdcd, "regions");
	if (arr && json_is_array(arr)) {
		json_array_foreach(arr, idx, item) {
			int rid = (int)json_int_or(item, "region_id", (int64_t)idx);
			uint64_t len_mb = json_uint_or(item, "region_len_mb", 0);
			uint64_t base_mb = json_uint_or(item, "base_mb", 0);
			uint64_t decode_mb = json_uint_or(item, "decode_len_mb", len_mb);
			uint64_t bs_mb = json_uint_or(item, "block_size_mb", 256);
			bool sanitize = json_is_true(json_object_get(item, "sanitize_on_release"));
			json_t *jcfg = json_object_get(item, "sanitize_configurable");
			json_t *jbs = json_object_get(item, "supported_block_sizes_mb");
			uint8_t flags = 0;

			if (rid < 0 || rid >= FMD_MAX_DC_REGIONS ||
			    !json_object_get(item, "region_len_mb") ||
			    (len_mb != 0 && bs_mb == 0)) {
				load_error("%s: dcd region %d: no region_len_mb, no "
					   "block size, or not one of regions 0 to %d",
					   dev->id, rid, FMD_MAX_DC_REGIONS - 1);
				continue;
			}

			if (rid + 1 > dcd->num_regions)
				dcd->num_regions = (uint8_t)(rid + 1);

			/*
			 * Region Length: "Report 0 if the region is unavailable
			 * for Dynamic Capacity" (Table 8-347). The region is
			 * supported and has no capacity: it is skipped, as
			 * discovery skips it, and no extent can be in it.
			 */
			if (len_mb == 0)
				continue;
			region_base[rid] = base_mb * FMD_MIB;
			region_len[rid] = len_mb * FMD_MIB;

			if (json_is_true(json_object_get(item, "shareable")))
				flags |= FMD_DC_REGION_SHAREABLE;
			if (json_is_true(json_object_get(item, "nonvolatile")))
				flags |= FMD_DC_REGION_NONVOLATILE;
			if (json_is_true(json_object_get(item, "hw_coherency")))
				flags |= FMD_DC_REGION_HW_COHERENT;
			/*
			 * A DCD "shall set the Dynamic Capacity DSMAS Flag" of
			 * each region (Section 9.13.3). Bit[5] of Attributes1,
			 * "Interconnect specific Dynamic Capacity Management",
			 * is taken to be that flag, which cannot be confirmed
			 * without the CDAT specification: set unless the file
			 * says false.
			 */
			if (!json_is_false(json_object_get(item, "interconnect_dcm")))
				flags |= FMD_DC_REGION_INTERCONNECT_DCM;
			if (json_is_true(json_object_get(item, "read_only")))
				flags |= FMD_DC_REGION_READ_ONLY;
			if (!jcfg || json_is_true(jcfg))
				dcd->sanitize_cfg_mask |= (uint8_t)(1 << rid);

			if (jbs && json_is_array(jbs)) {
				size_t bidx;
				json_t *jb;
				json_array_foreach(jbs, bidx, jb) {
					if (json_is_integer(jb) && json_integer_value(jb) > 0)
						dcd->blk_sz_mask[rid] |=
							1ULL << (20 + fmd_ilog2_u64((uint64_t)json_integer_value(jb)));
				}
			}
			dcd->blk_sz_mask[rid] |= 1ULL << (20 + fmd_ilog2_u64(bs_mb));

			snprintf(what, sizeof(what), "%s: dcd region %d", dev->id, rid);
			parse_host_set(what, item, dcd->num_hosts, dcd->num_hosts, hosts);
			parse_host_bases(what, json_object_get(item, "host_base_mb"), hosts,
					 region_base[rid], host_base);
			for (int h = 0; h < dcd->num_hosts; h++) {
				struct fmd_component *owner;
				struct fmd_dc_region *r;

				if (!hosts[h])
					continue;
				owner = fmd_dc_host_component(dev, h);
				if (!owner) {
					load_error("%s: dcd region %d: host %d has no logical device",
						   dev->id, rid, h);
					continue;
				}

				r = fmd_dc_region_add(ctx, owner, (uint8_t)rid, (uint16_t)h);
				if (!r)
					continue;
				r->base_dpa = host_base[h];
				r->decode_len = decode_mb * FMD_MIB;
				r->region_len = region_len[rid];
				r->block_size = bs_mb * FMD_MIB;
				r->flags = flags;
				r->sanitize_on_release = sanitize;
				n_regions++;
			}
		}
	}

	dcd->total_dc_capacity = json_uint_or(jdcd, "total_capacity_mb", 0) * FMD_MIB;
	if (dcd->total_dc_capacity == 0) {
		for (int r = 0; r < FMD_MAX_DC_REGIONS; r++)
			dcd->total_dc_capacity += region_len[r];
	}

	parse_host_response(dev, dcd, json_object_get(jdcd, "host_response"));

	/* Attach before extents so the counters can be adjusted */
	switch (dev->type) {
	case FMD_COMPONENT_SLD:
		fmd_to_sld(dev)->dcd = dcd;
		break;
	case FMD_COMPONENT_MLD:
		fmd_to_mld(dev)->dcd = dcd;
		break;
	default:
		fmd_to_mhd(dev)->dcd = dcd;
		break;
	}

	/*
	 * Extents: Get DC Region Extent Lists (5603h) + DC List Tags (5608h).
	 * An entry of the file is capacity: one extent of each host it names.
	 * "hosts" or "host_id" put it at the same offset into the region of
	 * each, "start_mb" being in the DPA space "base_mb" gives; "per_host"
	 * gives each host's own "start_mb", in that host's DPA space. With no
	 * host at all, it is capacity an FM reference keeps that no host
	 * holds.
	 */
	arr = json_object_get(jdcd, "extents");
	if (arr && json_is_array(arr)) {
		json_array_foreach(arr, idx, item) {
			uint64_t dpa = json_uint_or(item, "start_mb", 0) * FMD_MIB;
			uint64_t len = json_uint_or(item, "len_mb", 0) * FMD_MIB;
			const char *tag_str = json_str_or(item, "tag", "");
			bool pending = json_is_true(json_object_get(item, "pending"));
			bool fm_ref = json_is_true(json_object_get(item, "fm_referenced"));
			uint16_t seq = (uint16_t)json_int_or(item, "shared_seq", 0);
			json_t *jper = json_object_get(item, "per_host");
			uint8_t tag[FMD_DC_TAG_LEN];
			int rid = -1, n_hosts = 0;

			snprintf(what, sizeof(what), "%s: dcd extent %zu", dev->id, idx);
			if (fmd_dc_tag_from_str(tag_str, tag) < 0)
				load_error("%s: invalid tag '%s'", what, tag_str);

			if (jper) {
				size_t pidx;
				json_t *p;

				if (!json_is_array(jper) || json_object_get(item, "hosts") ||
				    json_object_get(item, "host_id")) {
					load_error("%s: per_host is not a list, or is given "
						   "with hosts or host_id", what);
					continue;
				}
				json_array_foreach(jper, pidx, p) {
					json_t *jh = json_object_get(p, "host_id");
					json_int_t h = json_is_integer(jh) ? json_integer_value(jh) : -1;
					uint64_t hdpa = json_uint_or(p, "start_mb", 0) * FMD_MIB;
					uint64_t hlen = json_uint_or(p, "len_mb", len / FMD_MIB) * FMD_MIB;
					json_t *jpend = json_object_get(p, "pending");
					int hrid;

					if (h < 0 || h >= dcd->num_hosts ||
					    !fmd_dc_host_component(dev, (int)h)) {
						load_error("%s: per_host %zu: host_id is not one of "
							   "the %d hosts", what, pidx, dcd->num_hosts);
						continue;
					}
					if (!json_object_get(p, "start_mb")) {
						load_error("%s: per_host %zu: no start_mb", what, pidx);
						continue;
					}
					hrid = host_region_of(dev, (int)h, hdpa);
					if (hlen == 0 || hrid < 0) {
						load_error("%s: per_host %zu: %" PRIu64 " MB is empty or "
							   "is outside region base to base + length of "
							   "every region of host %d", what, pidx,
							   (uint64_t)(hdpa / FMD_MIB), (int)h);
						continue;
					}
					n_hosts++;
					mock_record_add(ctx, dev, what, (int)h, hdpa, hlen, tag,
							(uint16_t)json_int_or(p, "shared_seq", seq),
							(uint8_t)hrid,
							jpend ? json_is_true(jpend) : pending);
				}
			} else {
				rid = extent_region(what, region_base, region_len,
						    dpa, len);
				if (rid < 0)
					continue;

				parse_host_set(what, item, dcd->num_hosts, 1, hosts);
				for (int h = 0; h < dcd->num_hosts; h++) {
					struct fmd_dc_region *r;

					if (!hosts[h])
						continue;
					r = fmd_dc_find_region(dev, h, (uint8_t)rid);
					if (!r) {
						load_error("%s: host %d does not have region %d",
							   what, h, rid);
						continue;
					}
					n_hosts++;
					/* the same offset into the host's region */
					mock_record_add(ctx, dev, what, h,
							r->base_dpa + (dpa - region_base[rid]), len,
							tag, seq, (uint8_t)rid, pending);
				}
			}
			n_extents += n_hosts;

			if (fm_ref)
				fmd_dc_mock_ref_set(dcd, tag, true);
			if (!n_hosts) {
				struct fmd_dc_mock_hold *hold;

				if (!fm_ref) {
					load_error("%s: no host holds it, and it is not "
						   "fm_referenced", what);
					continue;
				}
				if (rid < 0)
					rid = extent_region(what, region_base,
							    region_len, dpa, len);
				if (rid < 0)
					continue;
				hold = calloc(1, sizeof(*hold));
				if (!hold)
					continue;
				memcpy(hold->tag, tag, FMD_DC_TAG_LEN);
				hold->region_id = (uint8_t)rid;
				hold->shared_seq = seq;
				hold->phys = dpa - region_base[rid];
				hold->len = len;
				hold->next = dcd->mock_orphans;
				dcd->mock_orphans = hold;
			}
		}
	}
	parse_dc_tags(dev, dcd, json_object_get(jdcd, "tags"));
	check_mock_phys(dev, dcd);

	/* "it shall accept all or none of the sharable capacity" (8.2.10.9.9.3) */
	if (dcd->mock_host.set && dcd->mock_host.add == FMD_DC_MOCK_PART) {
		for (int h = 0; h < dcd->num_hosts; h++) {
			struct fmd_component *owner = fmd_dc_host_component(dev, h);
			struct fmd_component *rc;
			bool sharable = false;

			if (!owner)
				continue;
			fmd_for_each_child_type(owner, rc, FMD_COMPONENT_DC_REGION)
				sharable |= !!(fmd_to_dc_region(rc)->flags &
					       FMD_DC_REGION_SHAREABLE);
			if (sharable) {
				load_error("%s: dcd host_response add part: a host shall "
					   "accept all or none of sharable capacity, and "
					   "host %d has a Sharable region", dev->id, h);
				break;
			}
		}
	}

	/*
	 * Number of Available Extents and Tags, Section 9.13.3.3, and Dynamic
	 * Capacity List Tags (5608h)
	 */
	fmd_dc_mock_changed(dev);

	fmd_info(ctx, "Mock DCD %s: %d hosts, %d regions (%d host views), %d extents, %" PRIu64 " MB dynamic",
		 dev->id, dcd->num_hosts, dcd->num_regions, n_regions, n_extents,
		 (uint64_t)(dcd->total_dc_capacity / FMD_MIB));

	return 0;
}

/*
 * The health and media status an LD of @jdev has when it gives none of its
 * own: the device's health_info, else 0
 */
static void ld_default_health(json_t *jdev, uint8_t *health, uint8_t *media)
{
	json_t *health_obj = json_object_get(jdev, "health_info");

	*health = health_obj ?
		(uint8_t)json_int_or(health_obj, "health_status", 0) : 0;
	*media = health_obj ?
		(uint8_t)json_int_or(health_obj, "media_status", 0) : 0;
}

static int parse_device(struct fmd_ctx *ctx, json_t *jdev,
			struct fmd_component *parent)
{
	const char *id;
	const char *type_str;
	int ld_count;

	id = json_str_or(jdev, "id", NULL);
	if (!id || id[0] == '\0') {
		fmd_err(ctx, "Mock device missing or empty 'id' field");
		return -1;
	}

	/* Check for explicit type field first */
	type_str = json_str_or(jdev, "type", NULL);

	/* Handle MHD type explicitly */
	if (type_str && strcmp(type_str, "MHD") == 0) {
		struct fmd_mhd *mhd = parse_mhd(jdev, id);
		if (!mhd)
			return -1;

		if (!mock_add(ctx, &mhd->base, parent))
			return -1;

		/* Get default health for LDs */
		uint8_t def_health, def_media;

		ld_default_health(jdev, &def_health, &def_media);

		/* Parse LD pool */
		json_t *ld_pool = json_object_get(jdev, "ld_pool");
		if (ld_pool && json_is_array(ld_pool)) {
			size_t ld_idx;
			json_t *jld;

			json_array_foreach(ld_pool, ld_idx, jld) {
				if (ld_idx >= FMD_MAX_LD_POOL) {
					load_error("more than %d LDs in a pool, the most cxl-fmd keeps",
						   FMD_MAX_LD_POOL);
					break;
				}

				struct fmd_ld *ld = parse_ld(jld, id, ld_idx, "pool_index",
							     def_health, def_media);
				if (ld)
					mock_add(ctx, &ld->base, &mhd->base);
			}

			mhd->total_lds = (uint8_t)json_array_size(ld_pool);
			mhd->max_lds = mhd->total_lds;
		}

		/* Parse heads */
		json_t *heads = json_object_get(jdev, "heads");
		if (heads && json_is_array(heads)) {
			size_t head_idx;
			json_t *jhead;

			json_array_foreach(heads, head_idx, jhead) {
				if (head_idx >= FMD_MAX_HEADS) {
					load_error("more than %d heads, the most cxl-fmd keeps",
						   FMD_MAX_HEADS);
					break;
				}

				struct fmd_head *head = parse_head(jhead, id, head_idx);
				if (head && mock_add(ctx, &head->base, &mhd->base)) {

					/* Update LD bindings based on head's lds array */
					json_t *jlds = json_object_get(jhead, "lds");
					update_ld_bindings_for_head(mhd, head, jlds);
				}
			}

			mhd->num_heads = (uint8_t)json_array_size(heads);
		}

		if (fmd_create_mhd_memory_resources(ctx, mhd))
			load_error("%s: its memory domain could not be made", id);
		parse_dcd(ctx, jdev, &mhd->base);

		fmd_info(ctx, "Mock MHD %s: %d heads, %d LDs", id, mhd->num_heads, mhd->total_lds);
		return 0;
	}

	ld_count = (int)json_int_or(jdev, "ld_count", 1);

	if (ld_count <= 1) {
		/* SLD */
		struct fmd_sld *sld = parse_sld(jdev, id);
		if (!sld)
			return -1;

		if (!mock_add(ctx, &sld->base, parent))
			return -1;
		if (fmd_create_sld_memory_resources(ctx, sld))
			load_error("%s: its memory domain could not be made", id);
		parse_dcd(ctx, jdev, &sld->base);
		parse_event_records(ctx, jdev, &sld->base);

		fmd_info(ctx, "Mock SLD %s: %" PRIu64 " MB",
			 id, (uint64_t)(sld->memory_size / (1024ULL * 1024)));
	} else {
		/* MLD */
		struct fmd_mld *mld = parse_mld(jdev, id);
		struct fmd_component *child;

		if (!mld)
			return -1;

		/* Set switch_port if MLD is behind a switch port */
		if (parent && parent->type == FMD_COMPONENT_PORT) {
			struct fmd_port *port = fmd_to_port(parent);
			mld->switch_port = port->port_number;
		}

		if (!mock_add(ctx, &mld->base, parent))
			return -1;

		/* Get default health for LDs */
		uint8_t def_health, def_media;

		ld_default_health(jdev, &def_health, &def_media);

		/* Parse LDs */
		json_t *lds = json_object_get(jdev, "logical_devices");
		if (lds && json_is_array(lds)) {
			size_t ld_idx;
			json_t *jld;

			json_array_foreach(lds, ld_idx, jld) {
				if (ld_idx >= FMD_MAX_LD_COUNT) {
					load_error("more than %d LDs in an MLD", FMD_MAX_LD_COUNT);
					break;
				}

				struct fmd_ld *ld = parse_ld(jld, id, ld_idx, "ld_id",
							     def_health, def_media);
				struct fmd_component *other;

				if (!ld)
					continue;
				/*
				 * One LD per LD-ID: a second would give the
				 * domain two chunks with one ID.
				 */
				fmd_for_each_child_type(&mld->base, other, FMD_COMPONENT_LD) {
					if (fmd_to_ld(other)->ld_id == ld->ld_id)
						break;
				}
				if (other) {
					load_error("%s: two LDs with LD-ID %d", id, ld->ld_id);
					fmd_component_free(&ld->base);
					continue;
				}
				mock_add(ctx, &ld->base, &mld->base);
			}

			/* Update ld_count based on array size */
			size_t array_size = json_array_size(lds);
			if (array_size > 0 && array_size <= FMD_MAX_LD_COUNT)
				mld->ld_count = (uint8_t)array_size;
		} else {
			/* Create default LDs with equal memory distribution */
			json_t *memdev = json_object_get(jdev, "identify_memory_device");
			uint64_t total_mb = memdev ?
				json_uint_or(memdev, "total_capacity_mb", 0) : 0;
			uint64_t per_ld_mb = total_mb / mld->ld_count;

			for (int i = 0; i < mld->ld_count; i++) {
				char ld_id_str[FMD_MAX_ID_LEN];
				(void)snprintf(ld_id_str, sizeof(ld_id_str), "%s_ld%d", id, i);

				struct fmd_ld *ld = fmd_ld_create(ld_id_str, i);
				if (ld) {
					ld->health_valid = true;
					ld->memory_size = per_ld_mb * 1024ULL * 1024;
					/* all persistent, as parse_ld() has an LD by default */
					ld->memdev.total_capacity = per_ld_mb / 256;
					ld->memdev.persistent_capacity = per_ld_mb / 256;
					/* 100% ≈ 255 in CXL format (8-bit fraction) */
					ld->qos_allocated_bw = 255;
					ld->qos_limit_bw = 255;
					ld->health.health_status = def_health;
					ld->health.media_status = def_media;
					mock_add(ctx, &ld->base, &mld->base);
				}
			}
		}

		/* an LD's commands are its MLD's cel_commands */
		fmd_for_each_child_type(&mld->base, child, FMD_COMPONENT_LD)
			fmd_to_ld(child)->supported_cmds = mld->supported_cmds;

		if (fmd_create_mld_memory_resources(ctx, mld))
			load_error("%s: its memory domain could not be made", id);
		parse_dcd(ctx, jdev, &mld->base);
		parse_event_records(ctx, jdev, &mld->base);

		fmd_info(ctx, "Mock MLD %s: %d LDs", id, mld->ld_count);
	}

	return 0;
}


/*
 * "bind_result", "unbind_result": what the mock switch answers Bind vPPB
 * and Unbind vPPB with (see mock_bg_start() in src/discovery.c). The return
 * codes are those of Table 8-208.
 */
static uint16_t parse_bind_result(json_t *jsw, const char *key)
{
	static const struct {
		const char *name;
		uint16_t rc;
	} results[] = {
		{ "success", CXLMI_RET_SUCCESS },
		{ "invalid_input", CXLMI_RET_INPUT },
		{ "internal_error", CXLMI_RET_INTERNAL },
		{ "busy", CXLMI_RET_BUSY },
		{ "unsupported", CXLMI_RET_UNSUPPORTED },
	};
	const char *str = json_str_or(jsw, key, "success");

	for (size_t i = 0; i < ARRAY_SIZE(results); i++) {
		if (!strcmp(str, results[i].name))
			return results[i].rc;
	}
	load_error("%s \"%s\" is not success, invalid_input, internal_error, "
		   "busy or unsupported", key, str);
	return CXLMI_RET_SUCCESS;
}

/*
 * Parse vPPB binding status from string
 */
static enum fmd_vppb_binding_status parse_binding_status(const char *str)
{
	if (!str || strcmp(str, "unbound") == 0)
		return FMD_VPPB_UNBOUND;
	if (strcmp(str, "bound_physical_port") == 0)
		return FMD_VPPB_BOUND_PHYSICAL_PORT;
	if (strcmp(str, "bound_ld") == 0)
		return FMD_VPPB_BOUND_LD;
	if (strcmp(str, "bound_pbr") == 0)
		return FMD_VPPB_BOUND_PBR;
	if (strcmp(str, "busy") == 0)
		return FMD_VPPB_BUSY;
	load_error("binding_status \"%s\" is not unbound, busy, "
		   "bound_physical_port, bound_ld or bound_pbr", str);
	return FMD_VPPB_UNBOUND;
}

/*
 * A PID, @val, named @what: 000h to FFEh. "PID FFFh is reserved" (CXL r4.0
 * Section 7.7.6.5), and is what a PID field holds when no PID is assigned
 * (Tables 8-303 and 7-122). FMD_PID_NONE, with a load error, for what is
 * none.
 */
static uint16_t pid_value(json_t *val, const char *what)
{
	uint64_t n;

	if (!json_number(val, what, false, UINT64_MAX, &n))
		return FMD_PID_NONE;
	if (n >= FMD_PID_NONE) {
		load_error("%s %#llx is not a PID, 000h to FFEh: \"PID FFFh is "
			   "reserved\" (CXL r4.0 Section 7.7.6.5)", what,
			   (unsigned long long)n);
		return FMD_PID_NONE;
	}
	return (uint16_t)n;
}

/*
 * "base" and "entry" of @obj, @key of a PID binding, into @base and @entry:
 * a Latency or BW Entry Base Unit (8 bytes) and Entry (2 bytes) of Get PID
 * Binding (Table 7-126). Both 0 if @obj is not given.
 */
static void parse_hmat_entry(json_t *obj, const char *what, const char *key,
			     uint64_t *base, uint16_t *entry)
{
	char name[FMD_MAX_ID_LEN + 128];
	json_t *val;
	uint64_t n;

	if (!obj)
		return;
	if (!json_is_object(obj)) {
		load_error("%s: %s is not an object", what, key);
		return;
	}
	val = json_object_get(obj, "base");
	snprintf(name, sizeof(name), "%s: %s: base", what, key);
	if (val && json_number(val, name, false, UINT64_MAX, &n))
		*base = n;
	val = json_object_get(obj, "entry");
	snprintf(name, sizeof(name), "%s: %s: entry", what, key);
	if (val && json_number(val, name, false, UINT16_MAX, &n))
		*entry = (uint16_t)n;
}

/*
 * The PID binding of a Downstream ES VCS, as Get PID Binding (5705h, CXL
 * r4.0 Table 7-126) would have answered for it:
 *
 *   "pid_binding": { "pid": "0x100",
 *                    "latency": { "base": "0x3e8", "entry": 5 },
 *                    "bandwidth": { "base": "0x3e8", "entry": 16 } }
 *
 * "pid" is "the PID of the Host edge port" the VCS is bound to (Section
 * 7.7.12.3); not given, it is unbound, "FFFh if unbound". cxl-fmd sends
 * 5705h only for a Downstream ES VCS (fmd_pbr_switch_read()), so it is
 * refused on any other VCS. Whether the PID is a Host Edge Port's is the
 * checker's.
 */
static void parse_pid_binding(struct fmd_switch *sw, struct fmd_vcs *vcs,
			      json_t *jb)
{
	struct fmd_pid_binding *b = &vcs->pid_binding;
	char what[FMD_MAX_ID_LEN + 32];
	char name[FMD_MAX_ID_LEN + 64];
	json_t *jpid;

	if (!jb)
		return;
	snprintf(what, sizeof(what), "%s VCS %d", sw->base.id, vcs->vcs_id);
	if (!json_is_object(jb)) {
		load_error("%s: pid_binding is not an object", what);
		return;
	}
	if (!fmd_vcs_ds_es(sw, vcs)) {
		load_error("%s: pid_binding of a VCS that is not a Downstream ES "
			   "VCS: an enabled VCS whose upstream_port_id is a Fabric "
			   "Port (Get PID Binding is sent for no other, CXL r4.0 "
			   "Table 7-125)", what);
		return;
	}
	memset(b, 0, sizeof(*b));
	b->pid = FMD_PID_NONE;
	jpid = json_object_get(jb, "pid");
	if (jpid) {
		snprintf(name, sizeof(name), "%s: pid_binding: pid", what);
		b->pid = pid_value(jpid, name);
	}
	snprintf(name, sizeof(name), "%s: pid_binding", what);
	parse_hmat_entry(json_object_get(jb, "latency"), name, "latency",
			 &b->lat_base, &b->lat);
	parse_hmat_entry(json_object_get(jb, "bandwidth"), name, "bandwidth",
			 &b->bw_base, &b->bw);
	b->read = true;
}

/*
 * Parse VCS configuration for a switch.
 * Resolves vPPB bindings to physical port and LD pointers.
 */
static void parse_vcs_config(struct fmd_ctx *ctx, struct fmd_switch *sw,
			     json_t *jvcs_array)
{
	size_t vcs_idx;
	json_t *jvcs;

	if (!jvcs_array || !json_is_array(jvcs_array))
		return;

	json_array_foreach(jvcs_array, vcs_idx, jvcs) {
		if (vcs_idx >= FMD_MAX_VCS) {
			load_error("more than %d VCSs in a switch", FMD_MAX_VCS);
			break;
		}

		struct fmd_vcs *vcs = &sw->vcs[vcs_idx];

		vcs->vcs_id = (uint8_t)json_int_or(jvcs, "vcs_id", vcs_idx);
		vcs->state = (uint8_t)json_int_or(jvcs, "state", 1); /* 1 = enabled */
		vcs->hdm_decoders = (uint8_t)json_int_or(jvcs, "hdm_decoders", 8);
		vcs->upstream_port_id = (uint8_t)json_int_or(jvcs, "upstream_port_id", 0);
		parse_pid_binding(sw, vcs, json_object_get(jvcs, "pid_binding"));

		/* Parse vPPB bindings */
		json_t *jvppbs = json_object_get(jvcs, "vppbs");
		if (jvppbs && json_is_array(jvppbs)) {
			size_t vppb_idx;
			json_t *jvppb;

			json_array_foreach(jvppbs, vppb_idx, jvppb) {
				if (vppb_idx >= FMD_MAX_VPPB) {
					load_error("more than %d vPPBs in a VCS", FMD_MAX_VPPB);
					break;
				}

				struct fmd_vppb *vppb = &vcs->vppbs[vppb_idx];

				vppb->vppb_id = (uint8_t)json_int_or(jvppb, "vppb_id", vppb_idx);

				const char *status = json_str_or(jvppb, "binding_status", "unbound");
				vppb->binding_status = parse_binding_status(status);

				vppb->bound_port_id = (uint8_t)json_int_or(jvppb, "bound_port_id", 0);
				/*
				 * Bound LD ID is FFh unless the vPPB is bound
				 * to an LD (Table 7-34): an absent one is FFh,
				 * and any other on a vPPB that is not bound_ld
				 * is warned of and made FFh.
				 */
				vppb->bound_ld_id = (uint8_t)json_int_or(jvppb, "bound_ld_id",
									 FMD_VPPB_NO_LD);
				if (vppb->binding_status != FMD_VPPB_BOUND_LD &&
				    vppb->bound_ld_id != FMD_VPPB_NO_LD) {
					fmd_warn(ctx, "mock topology: %s VCS %d vPPB %d is "
						 "%s with bound_ld_id %d: Bound LD ID is "
						 "FFh unless the vPPB is bound_ld (Table "
						 "7-34), taken as 255", sw->base.id,
						 vcs->vcs_id, vppb->vppb_id, status,
						 vppb->bound_ld_id);
					vppb->bound_ld_id = FMD_VPPB_NO_LD;
				}
				/*
				 * Bound PID, "PID of the bound vPPB", of one
				 * whose Binding Status is 04h (Table 7-34):
				 * the PID it sends to, not one of its own
				 */
				if (vppb->binding_status == FMD_VPPB_BOUND_PBR) {
					json_t *jpid = json_object_get(jvppb, "bound_pbr_id");
					char what[FMD_MAX_ID_LEN + 64];

					snprintf(what, sizeof(what), "%s VCS %d vPPB %d: "
						 "bound_pbr_id", sw->base.id, vcs->vcs_id,
						 vppb->vppb_id);
					if (jpid)
						vppb->bound_pbr_id = pid_value(jpid, what);
					else
						load_error("%s VCS %d vPPB %d: bound_pbr, "
							   "and no bound_pbr_id", sw->base.id,
							   vcs->vcs_id, vppb->vppb_id);
				} else {
					vppb->bound_pbr_id = (uint16_t)json_int_or(jvppb, "bound_pbr_id", 0);
				}
				if (json_object_get(jvppb, "pid") ||
				    json_object_get(jvppb, "pids"))
					load_error("%s VCS %d vPPB %d: a vPPB has no pid: "
						   "\"vDSPs and vUSPs are never assigned "
						   "PIDs\" (CXL r4.0 Section 7.7.6.4)",
						   sw->base.id, vcs->vcs_id, vppb->vppb_id);

				vcs->num_vppbs++;
			}
		}

		sw->num_vcs++;
		fmd_dbg(ctx, "Mock VCS %d: %d vPPBs, USP=%d",
			vcs->vcs_id, vcs->num_vppbs, vcs->upstream_port_id);
	}
}

/*
 * The Fabric Manager a PBR fabric is described to, the "fm" of the file:
 *
 *   "fm": { "uuid": "6c1f0a4e-93d2-4b7a-8e15-2f6d0c9b7a31", "pid": "0x001",
 *           "switch": "sw0" }
 *
 * A PBR component names the FM registered as its primary by a PID and a
 * UUID (Identify PBR Component, CXL r4.0 Table 8-303): a switch whose
 * "owner" is "self" names this one. "switch" is the switch the FM is on,
 * the one every switch that is "reached_through" another is reached from.
 * Kept while the file is read.
 */
static struct mock_fm {
	bool present;
	uint8_t uuid[16];
	uint16_t pid;
	const char *sw;		/* NULL if it names none */
} mock_fm;

/*
 * "pid" of @obj: 000h to FFEh. "PID FFFh is reserved" (Section
 * 7.7.6.5), and is what a PID field holds when no PID is assigned (Table
 * 8-303): one that is not given is that, unless it is @required.
 */
static uint16_t parse_pid(json_t *obj, const char *what, bool required)
{
	json_t *val = json_object_get(obj, "pid");
	char name[FMD_MAX_ID_LEN + 32];

	if (!val) {
		if (required)
			load_error("%s: no pid", what);
		return FMD_PID_NONE;
	}
	snprintf(name, sizeof(name), "%s: pid", what);
	return pid_value(val, name);
}

/* "uuid" of @obj, which has to have one, as RFC 4122 writes a UUID */
static bool parse_fm_uuid(json_t *obj, const char *what, uint8_t uuid[16])
{
	json_t *val = json_object_get(obj, "uuid");
	const char *str = json_string_value(val);

	if (!val) {
		load_error("%s: no uuid", what);
		return false;
	}
	if (!str || strlen(str) != FMD_UUID_STR_LEN - 1 ||
	    !fmd_uuid_parse(str, strlen(str), uuid)) {
		load_error("%s: uuid \"%s\" is not a UUID (as RFC 4122 writes "
			   "one, and not the nil UUID)", what, str ? str : "");
		return false;
	}
	return true;
}

static void parse_fm(json_t *root)
{
	json_t *jfm = json_object_get(root, "fm");

	memset(&mock_fm, 0, sizeof(mock_fm));
	if (!jfm)
		return;
	if (!json_is_object(jfm)) {
		load_error("fm is not an object: a fabric is described to one "
			   "Fabric Manager");
		return;
	}
	mock_fm.present = true;
	parse_fm_uuid(jfm, "fm", mock_fm.uuid);
	mock_fm.pid = parse_pid(jfm, "fm", true);
	mock_fm.sw = json_str_or(jfm, "switch", NULL);
}

/* Dynamic routing modes, Identify PBR Switch byte Bh (Table 7-114) */
static const struct {
	const char *name;
	uint8_t bit;
} routing_modes[] = {
	{ "random", 0 },
	{ "congestion_avoidance", 1 },
	{ "advanced_congestion_avoidance", 2 },
	{ "vendor_specific_1", 6 },
	{ "vendor_specific_2", 7 },
};

/* A count of one byte: Number of DRTs or of RGTs (Table 7-114) */
static uint8_t pbr_count(json_t *obj, const char *key, uint8_t def)
{
	json_t *val = json_object_get(obj, key);
	uint64_t n;

	if (!val || !json_number(val, key, false, UINT8_MAX, &n))
		return def;
	return (uint8_t)n;
}

/* What only the primary FM of a switch is answered, and @sw has another */
static void pbr_not_read(json_t *obj, const struct fmd_switch *sw,
			 const char *key)
{
	if (json_object_get(obj, key))
		load_error("%s: %s is of a switch this FM is the primary FM of: "
			   "to another the switch fails every command but "
			   "Identify, Get Supported Logs, Get Log, Identify PBR "
			   "Component and Claim Ownership (CXL r4.0 Section "
			   "7.7.12.2)", sw->base.id, key);
}

/*
 * What a switch is in a PBR fabric, the "pbr" of a switch: as Identify PBR
 * Component (0700h, Table 8-303) and, to its primary FM, Identify PBR
 * Switch (5700h, Table 7-114) would have answered.
 *
 *   "pbr": { "owner": "self", "pid": "0x010",
 *            "drts": 1, "rgts": 0, "gae_support_map": "0x0",
 *            "routing_modes": ["random"],
 *            "reached_through": { "switch": "sw0", "port": 4 } }
 *   "pbr": { "owner": "other", "pid": "0x011",
 *            "primary_fm": { "pid": "0x002", "uuid": "..." } }
 *
 * "owner" is "self" (the primary FM is the "fm" of the file), "other" (it
 * is "primary_fm") or "none" (no primary FM; the default). A switch whose
 * owner is not "self" is only observed, as fmd_pbr_probe() leaves one: the
 * file is the result of a discovery, and nothing claims a switch. The
 * state is the one the probe gives, too. Returns whether the switch is one
 * that is only observed.
 */
static bool parse_pbr(struct fmd_ctx *ctx, json_t *jsw, struct fmd_switch *sw)
{
	static const char *const own_keys[] = {
		"drts", "rgts", "gae_support_map", "routing_modes",
	};
	json_t *jpbr = json_object_get(jsw, "pbr");
	struct fmd_pbr_switch *pbr = &sw->pbr;
	const char *id = sw->base.id;
	json_t *jfm, *jreach, *jmodes;
	const char *owner;

	if (!jpbr)
		return false;
	if (!json_is_object(jpbr)) {
		load_error("%s: pbr is not an object", id);
		return false;
	}

	owner = json_str_or(jpbr, "owner", "none");
	if (!strcmp(owner, "self")) {
		pbr->owner = FMD_PBR_SELF;
	} else if (!strcmp(owner, "other")) {
		pbr->owner = FMD_PBR_OTHER;
	} else if (!strcmp(owner, "none")) {
		pbr->owner = FMD_PBR_UNOWNED;
	} else {
		load_error("%s: owner \"%s\" is not self, other or none", id,
			   owner);
		pbr->owner = FMD_PBR_UNOWNED;
	}

	pbr->id.pid = parse_pid(jpbr, id, false);
	pbr->id.primary_fm_pid = FMD_PID_NONE;
	pbr->id.secondary_fm_pid = FMD_PID_NONE;
	pbr->state = FMD_PBR_STATE_IDENTIFIED;

	jfm = json_object_get(jpbr, "primary_fm");
	if (jfm && pbr->owner != FMD_PBR_OTHER) {
		load_error("%s: primary_fm is of a switch whose owner is other: "
			   "the primary FM of one whose owner is self is the fm "
			   "of the topology", id);
	} else if (pbr->owner == FMD_PBR_OTHER) {
		char what[FMD_MAX_ID_LEN + 16];

		snprintf(what, sizeof(what), "%s primary_fm", id);
		if (!json_is_object(jfm)) {
			load_error("%s: owner is other, and it has no primary_fm",
				   id);
		} else {
			pbr->id.primary_fm_pid = parse_pid(jfm, what, true);
			if (parse_fm_uuid(jfm, what, pbr->id.primary_fm_uuid) &&
			    mock_fm.present &&
			    !memcmp(pbr->id.primary_fm_uuid, mock_fm.uuid,
				    sizeof(mock_fm.uuid)))
				load_error("%s: owner is other, and primary_fm "
					   "has the UUID of fm: a switch is this "
					   "FM's by that UUID (Identify PBR "
					   "Component, CXL r4.0 Table 8-303)", id);
		}
	}

	if (pbr->owner == FMD_PBR_SELF && !mock_fm.present) {
		load_error("%s: owner is self, and the topology has no fm to be "
			   "the primary FM of it", id);
	} else if (pbr->owner == FMD_PBR_SELF) {
		pbr->id.primary_fm_pid = mock_fm.pid;
		memcpy(pbr->id.primary_fm_uuid, mock_fm.uuid,
		       sizeof(mock_fm.uuid));
		/* as fmd_pbr_probe() */
		if (pbr->id.pid != FMD_PID_NONE)
			pbr->state = FMD_PBR_STATE_OWNED;
		if (ctx->config.fm_pid != FMD_PID_NONE &&
		    mock_fm.pid != FMD_PID_NONE &&
		    mock_fm.pid != ctx->config.fm_pid) {
			pbr->fm_pid_mismatch = true;
			fmd_warn(ctx, "%s: its primary FM has this FM's UUID and "
				 "the PID %03xh, not the %03xh of --fm-pid: no "
				 "command changes the PID of a registered FM",
				 id, mock_fm.pid, ctx->config.fm_pid);
		}

		/* Identify PBR Switch (5700h), Table 7-114 */
		pbr->ident.gae_support_map = json_uint_or(jpbr, "gae_support_map", 0);
		pbr->ident.num_drts = pbr_count(jpbr, "drts", 1);
		pbr->ident.num_rgts = pbr_count(jpbr, "rgts", 0);
		pbr->ident_valid = true;

		jmodes = json_object_get(jpbr, "routing_modes");
		if (jmodes && !json_is_array(jmodes))
			load_error("%s: routing_modes is not an array", id);
		for (size_t i = 0; i < json_array_size(jmodes); i++) {
			const char *mode = json_string_value(json_array_get(jmodes, i));
			size_t m;

			for (m = 0; m < ARRAY_SIZE(routing_modes); m++) {
				if (mode && !strcmp(mode, routing_modes[m].name))
					break;
			}
			if (m == ARRAY_SIZE(routing_modes)) {
				load_error("%s: routing mode \"%s\" is not random, "
					   "congestion_avoidance, "
					   "advanced_congestion_avoidance, "
					   "vendor_specific_1 or vendor_specific_2",
					   id, mode ? mode : "");
				continue;
			}
			pbr->ident.routing_modes_supported |=
				(uint8_t)(1u << routing_modes[m].bit);
		}
	} else {
		for (size_t i = 0; i < ARRAY_SIZE(own_keys); i++)
			pbr_not_read(jpbr, sw, own_keys[i]);
		/*
		 * Its ports and VCSs are for the validator to refuse; these
		 * two would give it some without a word
		 */
		pbr_not_read(jsw, sw, "physical_ports");
		pbr_not_read(jsw, sw, "max_vcs");
	}

	/* the switch it is behind, and that switch's Fabric Port */
	jreach = json_object_get(jpbr, "reached_through");
	if (jreach) {
		const char *parent = json_string_value(json_object_get(jreach, "switch"));
		json_t *jport = json_object_get(jreach, "port");
		uint64_t port = 0;

		if (!parent || !parent[0] || !jport)
			load_error("%s: reached_through names no switch or no "
				   "port", id);
		else if (json_number(jport, "reached_through port", false,
				     UINT8_MAX, &port)) {
			snprintf(pbr->parent, sizeof(pbr->parent), "%s", parent);
			pbr->parent_port = (uint8_t)port;
		}
	}

	return fmd_pbr_observe_only(sw);
}

/* The entry of @ports, the "ports" of a switch, for port @number */
static json_t *port_json(json_t *ports, uint8_t number)
{
	size_t idx;
	json_t *jport;

	json_array_foreach(ports, idx, jport) {
		if ((uint8_t)json_int_or(jport, "port_number", idx) == number)
			return jport;
	}
	return NULL;
}

/* Instance ID is one byte (Table 7-122) */
#define MOCK_MAX_PORT_PIDS	256

/*
 * The PID targets of a switch whose primary FM is this one, as Get PID
 * Target List (5703h, CXL r4.0 Table 7-122) would have answered, from its
 * ports in the order of their numbers. Each port is a target: a Fabric
 * Port, a Host Edge Port for a USP, with the first VCS whose USP it is (0
 * if it is that of none), and a Downstream Edge Port for any other. The
 * Target ID and the Physical Port ID are the port number, which is the
 * mock's choice for the Target ID. A port has an entry, with an Instance
 * ID, for each PID of its "pids":
 *
 *   { "port_number": 0, "type": "upstream", "pids": ["0x100", "0x101"] }
 *
 * and one that is given none has one entry with FFFh, "FFFh if
 * unassigned". Another FM is answered nothing ("pids" of a port of a
 * switch that is not this FM's, or is no PBR switch, are refused where the
 * port is loaded).
 */
static void mock_pid_targets(json_t *jsw, struct fmd_switch *sw)
{
	json_t *ports = json_object_get(jsw, "ports");
	struct fmd_pbr_switch *pbr = &sw->pbr;
	struct fmd_pid_target *t;
	int n = 0;

	if (pbr->owner != FMD_PBR_SELF || fmd_pbr_observe_only(sw))
		return;

	for (int number = 0; number <= UINT8_MAX; number++) {
		size_t npids;

		if (!fmd_switch_find_port(sw, number))
			continue;
		npids = json_array_size(json_object_get(
				port_json(ports, (uint8_t)number), "pids"));
		if (npids > MOCK_MAX_PORT_PIDS)
			npids = MOCK_MAX_PORT_PIDS;	/* said below */
		n += npids ? (int)npids : 1;
	}
	t = calloc(n ? n : 1, sizeof(*t));
	if (!t) {
		load_error("%s: no memory for its PID targets", sw->base.id);
		return;
	}
	pbr->targets = t;

	for (int number = 0; number <= UINT8_MAX; number++) {
		const struct fmd_port *port = fmd_switch_find_port(sw, number);
		json_t *pids = json_object_get(port_json(ports, (uint8_t)number),
					       "pids");
		size_t npids = json_array_size(pids);
		char what[FMD_MAX_ID_LEN + 32];
		uint8_t type, vcs_id = 0;

		if (!port)
			continue;
		if (pids && !json_is_array(pids))
			load_error("%s port %d: pids is not an array", sw->base.id,
				   number);
		if (npids > MOCK_MAX_PORT_PIDS) {
			load_error("%s port %d: more than %d pids: Instance ID is "
				   "one byte (CXL r4.0 Table 7-122)", sw->base.id,
				   number, MOCK_MAX_PORT_PIDS);
			npids = MOCK_MAX_PORT_PIDS;
		}

		if (port->state == FMD_PORT_FABRIC) {
			type = FMD_PID_TARGET_FABRIC;
		} else if (port->state == FMD_PORT_USP) {
			type = FMD_PID_TARGET_HOST_EDGE;
			for (int v = 0; v < sw->num_vcs; v++) {
				if (sw->vcs[v].upstream_port_id == number) {
					vcs_id = sw->vcs[v].vcs_id;
					break;
				}
			}
		} else {
			type = FMD_PID_TARGET_DS_EDGE;
		}

		snprintf(what, sizeof(what), "%s port %d: pid", sw->base.id,
			 number);
		for (size_t i = 0; i < (npids ? npids : 1); i++, t++) {
			t->target_id = (uint16_t)number;
			t->type = type;
			t->instance = (uint8_t)i;
			t->vcs_id = vcs_id;
			t->port = (uint8_t)number;
			t->pid = npids ? pid_value(json_array_get(pids, i), what) :
					 FMD_PID_NONE;
		}
	}
	pbr->ntargets = n;
	pbr->total_targets = (uint16_t)n;
	pbr->targets_valid = true;
}

/* One end of a link of "links" */
struct mock_link_end {
	struct fmd_switch *sw;
	struct fmd_port *port;	/* of a switch this FM reads; NULL otherwise */
	uint8_t number;
	uint16_t pid;		/* what that port sends as its PID */
};

/*
 * End @key ("a" or "b") of link @n, @jlink, into @end. A switch this FM is
 * the primary FM of has the port, a Fabric Port, and what the port sends
 * as its PID is the first of its "pids". Of another PBR switch no port is
 * known: the end is a port number, and may give the PID that port sends,
 * "pid". Returns false, with a load error, if it is no end of a link.
 */
static bool parse_link_end(size_t n, json_t *jlink, const char *key,
			   struct mock_link_end *end)
{
	json_t *jend = json_object_get(jlink, key);
	json_t *jport = json_object_get(jend, "port");
	json_t *jpid = json_object_get(jend, "pid");
	const char *id = json_string_value(json_object_get(jend, "switch"));
	struct fmd_component *comp;
	char what[48];
	uint64_t number;

	memset(end, 0, sizeof(*end));
	end->pid = FMD_PID_NONE;
	if (!jend) {
		load_error("link %zu: no %s", n, key);
		return false;
	}
	if (!id || !id[0] || !jport) {
		load_error("link %zu: %s names no switch or no port", n, key);
		return false;
	}
	snprintf(what, sizeof(what), "link %zu %s: port", n, key);
	if (!json_number(jport, what, false, UINT8_MAX, &number))
		return false;
	end->number = (uint8_t)number;

	comp = fmd_topology_find(&load_ctx->topology, id);
	if (!comp || comp->type != FMD_COMPONENT_SWITCH ||
	    fmd_to_switch(comp)->pbr.owner == FMD_PBR_NOT) {
		load_error("link %zu: switch %s is not a PBR switch of the "
			   "topology", n, id);
		return false;
	}
	end->sw = fmd_to_switch(comp);
	/*
	 * The Link Partner ID is "the first 16 bytes of the Identify Output
	 * Payload" (Section 7.7.11.5.1), of which the serial number is what
	 * tells two switches of a kind apart: see fmd_port_peer()
	 */
	if (!end->sw->identify.serial_num) {
		load_error("link %zu: %s has no serial_number: its Link Partner "
			   "ID would name no switch", n, id);
		return false;
	}

	if (fmd_pbr_observe_only(end->sw)) {
		if (jpid) {
			snprintf(what, sizeof(what), "link %zu %s: pid", n, key);
			end->pid = pid_value(jpid, what);
		}
		return true;
	}
	if (jpid) {
		load_error("link %zu: %s gives a pid, and %s is this FM's: what "
			   "its port sends is the first of the pids of the port",
			   n, key, id);
		return false;
	}
	end->port = fmd_switch_find_port(end->sw, end->number);
	if (!end->port) {
		load_error("link %zu: %s has no port %d", n, id, end->number);
		return false;
	}
	if (end->port->state != FMD_PORT_FABRIC) {
		load_error("link %zu: port %d of %s is not a Fabric Port: \"PBR "
			   "FPort may be connected only to a PBR FPort of a "
			   "different PBR switch\" (CXL r4.0 Section 7.7.5)", n,
			   end->number, id);
		return false;
	}
	/* Instance 0 of the port: "FFFh if unassigned" */
	for (int i = 0; i < end->sw->pbr.ntargets; i++) {
		const struct fmd_pid_target *t = &end->sw->pbr.targets[i];

		if (t->port == end->number && t->instance == 0)
			end->pid = t->pid;
	}
	return true;
}

/*
 * What the port at @end received from the port at @far: the Link Partner
 * Info VDM "includes the following details about the sender" (Section
 * 7.7.11.5.1), as Get PBR Link Partner Info (5702h, Table 7-119) gives
 * them. The FC VC lists are left 0: the file says nothing of them.
 */
static void mock_link_partner(const struct mock_link_end *end,
			      const struct mock_link_end *far)
{
	struct fmd_link_partner *lp;

	if (!end->port)
		return;		/* of a switch that is not read */
	lp = &end->port->lp;
	memset(lp, 0, sizeof(*lp));
	lp->valid = true;
	lp->far_port = far->number;
	lp->pid = far->pid;
	lp->dev_type = FMD_LINK_PARTNER_SWITCH;
	fmd_switch_link_id(far->sw, lp->id);
	/* "If this value has not been initialized, this value shall read all 0s" */
	if (far->sw->pbr.id.primary_fm_pid != FMD_PID_NONE)
		memcpy(lp->primary_fm_uuid, far->sw->pbr.id.primary_fm_uuid,
		       sizeof(lp->primary_fm_uuid));
}

/*
 * The Inter-Switch Links of a PBR fabric, the "links" of the file: each
 * joins a Fabric Port of one PBR switch to one of another.
 *
 *   "links": [ { "a": { "switch": "sw0", "port": 4 },
 *                "b": { "switch": "sw1", "port": 4 } } ]
 *
 * It is the only thing that gives a port a link partner: each end that is
 * a port of a switch of this FM's is loaded with what Get PBR Link Partner
 * Info (5702h) would have answered for it, which is what the other end
 * sends (mock_link_partner()). The file is the result of a discovery, so a
 * link is known by a port that received something: one between two
 * switches this FM reads no port of is refused.
 */
static void parse_links(json_t *root)
{
	json_t *links = json_object_get(root, "links");
	struct mock_link_end (*ends)[2];
	size_t nlinks, n;
	json_t *jlink;

	if (!links)
		return;
	if (!json_is_array(links)) {
		load_error("links is not an array");
		return;
	}
	nlinks = json_array_size(links);
	ends = calloc(nlinks ? nlinks : 1, sizeof(*ends));
	if (!ends) {
		load_error("links: no memory");
		return;
	}

	json_array_foreach(links, n, jlink) {
		struct mock_link_end *a = &ends[n][0], *b = &ends[n][1];
		bool ok, twice = false;

		if (!json_is_object(jlink)) {
			load_error("link %zu is not an object", n);
			continue;
		}
		ok = parse_link_end(n, jlink, "a", a);
		ok = parse_link_end(n, jlink, "b", b) && ok;
		if (!ok) {
			a->sw = b->sw = NULL;	/* the end of no link */
			continue;
		}
		if (a->sw == b->sw) {
			load_error("link %zu: both ends are ports of %s: \"PBR "
				   "FPort may be connected only to a PBR FPort of "
				   "a different PBR switch\" (CXL r4.0 Section "
				   "7.7.5)", n, a->sw->base.id);
			a->sw = b->sw = NULL;
			continue;
		}
		if (!a->port && !b->port) {
			load_error("link %zu: neither end is a port of a switch "
				   "of this FM's: no port it reads has received "
				   "anything on it", n);
			a->sw = b->sw = NULL;
			continue;
		}
		/* a port is one end of one link */
		for (size_t m = 0; m < n; m++) {
			for (int e = 0; e < 4; e++) {
				const struct mock_link_end *end = &ends[n][e / 2];
				const struct mock_link_end *old = &ends[m][e % 2];

				if (old->sw != end->sw || old->number != end->number)
					continue;
				load_error("link %zu: port %d of %s is an end of "
					   "link %zu as well", n, end->number,
					   end->sw->base.id, m);
				twice = true;
			}
		}
		if (twice)
			continue;
		mock_link_partner(a, b);
		mock_link_partner(b, a);
	}
	free(ends);
}

/*
 * What a mock switch port has when the file does not say (Get Physical
 * Port State, Table 7-21): Supported CXL Modes, Supported Link Speeds
 * Vector, and for a CXL device on a link that is up, Connected Device Mode
 * 2h, CXL 68B Flit and VH mode. The mock's choice.
 */
#define MOCK_PORT_CXL_MODES	0x06
#define MOCK_PORT_LINK_SPEEDS	0x1F
#define MOCK_PORT_DEV_MODE	0x2

/* The Connected Device Type of a port with @jdev on it, from its ld_count */
static enum fmd_conn_dev_type mock_conn_dev_type(json_t *jdev)
{
	int ld_count = (int)json_int_or(jdev, "ld_count", 1);

	return (ld_count > 1) ? FMD_CONN_MLD : FMD_CONN_SLD;
}

static int parse_switch(struct fmd_ctx *ctx, json_t *jsw, json_t *devices)
{
	const char *id;
	struct fmd_switch *sw;
	struct fmd_component *child;
	int num_ports = 0;
	bool observed;

	id = json_str_or(jsw, "id", NULL);
	if (!id || id[0] == '\0') {
		fmd_err(ctx, "Mock switch missing or empty 'id' field");
		return -1;
	}

	sw = fmd_switch_create(id);
	if (!sw)
		return -1;

	/* Identify info */
	parse_identify(jsw, &sw->identify);
	sw->identify.component_type = CXL_COMPONENT_SWITCH;

	/* What it is in a PBR fabric, before what only its primary FM reads */
	observed = parse_pbr(ctx, jsw, sw);

	/* VCS configuration: none until a vcs array is parsed */
	sw->max_vcs = observed ? 0 : (uint8_t)json_int_or(jsw, "max_vcs", 8);
	/* binds and unbinds in the background, as a switch does them */
	sw->mock_bind_time_ms = (unsigned int)json_uint_or(jsw, "bind_time_ms", 0);
	sw->mock_bind_result = parse_bind_result(jsw, "bind_result");
	sw->mock_unbind_result = parse_bind_result(jsw, "unbind_result");

	if (!mock_add(ctx, &sw->base, NULL))
		return -1;

	/* Parse ports array if present */
	json_t *ports = json_object_get(jsw, "ports");
	if (ports && json_is_array(ports)) {
		size_t port_idx;
		json_t *jport;

		json_array_foreach(ports, port_idx, jport) {
			uint8_t port_num = (uint8_t)json_int_or(jport, "port_number", port_idx);
			const char *type_str = json_str_or(jport, "type", "downstream");
			bool is_upstream = (strcmp(type_str, "upstream") == 0);
			bool is_fabric = (strcmp(type_str, "fabric") == 0);

			if (!is_upstream && !is_fabric && strcmp(type_str, "downstream") != 0)
				load_error("port %d: type \"%s\" is not upstream, "
					   "downstream or fabric", port_num, type_str);
			/* see mock_pid_targets() */
			if (json_object_get(jport, "pids") &&
			    (sw->pbr.owner != FMD_PBR_SELF || observed))
				load_error("port %d: pids are of a port of a PBR "
					   "switch this FM is the primary FM of: Get "
					   "PID Target List (5703h) is of the PBR "
					   "Switch command set, and fails for another "
					   "FM (CXL r4.0 Section 7.7.12.2)", port_num);

			/* a port that is not a USP is named as discovery names it */
			char port_id[FMD_MAX_ID_LEN];
			if (is_upstream)
				(void)snprintf(port_id, sizeof(port_id), "%s_usp%d", id, port_num);
			else
				(void)snprintf(port_id, sizeof(port_id), "%s_dsp%d", id, port_num);

			struct fmd_port *port = fmd_port_create(port_id, port_num);
			if (!port)
				continue;

			const char *link = json_str_or(jport, "link_status", is_upstream ? "up" : "down");
			if (strcmp(link, "up") == 0)
				port->link_status = FMD_LINK_UP;
			else if (strcmp(link, "training") == 0)
				port->link_status = FMD_LINK_TRAINING;
			else if (strcmp(link, "down") == 0)
				port->link_status = FMD_LINK_DOWN;
			else
				load_error("port %d: link_status \"%s\" is not up, down "
					   "or training", port_num, link);
			/* PCIe encoding: 5 is 32.0 GT/s */
			port->max_link_speed = (uint8_t)json_int_or(jport, "max_link_speed", 5);
			port->current_link_speed = (port->link_status == FMD_LINK_UP) ?
				(uint8_t)json_int_or(jport, "current_link_speed", 5) : 0;

			if (is_upstream) {
				/* USP - mark as upstream and add to tree */
				port->state = FMD_PORT_USP;
				port->conn_dev_type = FMD_CONN_NONE;
				port->max_link_width = (uint8_t)json_int_or(jport, "max_link_width", 16);
				port->negotiated_link_width = (uint8_t)json_int_or(jport, "negotiated_link_width", 16);
				/* the same defaults as a DSP's, below */
				port->supported_cxl_modes = (uint8_t)json_int_or(jport,
					"port_cxl_ver_bitmask", MOCK_PORT_CXL_MODES);
				port->supported_link_speeds = (uint8_t)json_int_or(jport,
					"supported_link_speeds", MOCK_PORT_LINK_SPEEDS);
				if (mock_add(ctx, &port->base, &sw->base))
					sw->num_usps++;
				fmd_dbg(ctx, "Mock USP %s: link=%s",
					port_id, port->link_status == FMD_LINK_UP ? "up" : "down");
				continue;
			}

			/*
			 * DSP or Fabric Port configuration. Current Port
			 * Configuration State 5h is Fabric Port (Table 7-21);
			 * fmd_port_create() starts a port as a DSP.
			 */
			if (is_fabric)
				port->state = FMD_PORT_FABRIC;

			/* Connected Device Type, Get Physical Port State (Table 7-21) */
			const char *conn = json_str_or(jport, "conn_dev_type", "none");
			if (strcmp(conn, "none") == 0)
				port->conn_dev_type = FMD_CONN_NONE;
			else if (strcmp(conn, "pcie") == 0)
				port->conn_dev_type = FMD_CONN_PCIE;
			else if (strcmp(conn, "type1") == 0)
				port->conn_dev_type = FMD_CONN_TYPE1;
			else if (strcmp(conn, "type2") == 0)
				port->conn_dev_type = FMD_CONN_TYPE2;
			else if (strcmp(conn, "sld") == 0)
				port->conn_dev_type = FMD_CONN_SLD;
			else if (strcmp(conn, "mld") == 0)
				port->conn_dev_type = FMD_CONN_MLD;
			else if (strcmp(conn, "pbr") == 0)
				port->conn_dev_type = FMD_CONN_PBR;
			else
				load_error("port %d: conn_dev_type \"%s\" is not none, "
					   "pcie, type1, type2, sld, mld or pbr",
					   port_num, conn);

			port->max_link_width = (uint8_t)json_int_or(jport, "max_link_width", 16);
			port->negotiated_link_width = (uint8_t)json_int_or(jport, "negotiated_link_width", 16);
			port->supported_ld_count = (uint8_t)json_int_or(jport, "supported_ld_count", 16);

			/*
			 * CXL mode information (Get Physical Port State). Connected
			 * Device Mode 0h is "Connection is not CXL or is
			 * disconnected" (Table 7-21): a CXL device on a port whose
			 * link is up is given 2h, CXL 68B Flit and VH mode, one of
			 * the modes of the default Supported CXL Modes below. That
			 * default is the mock's choice. The field is reserved
			 * unless the port is a DSP, so a Fabric Port's default
			 * is 0h.
			 */
			bool cxl_dev = !is_fabric &&
				       (port->conn_dev_type == FMD_CONN_TYPE1 ||
					port->conn_dev_type == FMD_CONN_TYPE2 ||
					port->conn_dev_type == FMD_CONN_SLD ||
					port->conn_dev_type == FMD_CONN_MLD);
			port->conn_dev_mode = (uint8_t)json_int_or(jport, "conn_dev_cxl_ver",
				(cxl_dev && port->link_status == FMD_LINK_UP) ?
				MOCK_PORT_DEV_MODE : 0);
			port->supported_cxl_modes = (uint8_t)json_int_or(jport,
				"port_cxl_ver_bitmask", MOCK_PORT_CXL_MODES);
			port->supported_link_speeds = (uint8_t)json_int_or(jport,
				"supported_link_speeds", MOCK_PORT_LINK_SPEEDS);

			if (!mock_add(ctx, &port->base, &sw->base))
				continue;
			/* a Fabric Port is neither a USP nor a DSP */
			if (!is_fabric)
				sw->num_dsps++;

			fmd_dbg(ctx, "Mock %s %s: conn=%d link=%s",
				is_fabric ? "Fabric Port" : "port",
				port_id, port->conn_dev_type,
				port->link_status == FMD_LINK_UP ? "up" : "down");
		}
	} else if (!observed) {
		/* Create default ports based on physical_ports count */
		int default_ports = (int)json_int_or(jsw, "physical_ports", 8);

		num_ports = 1;	/* port 0, the USP, is not created */
		for (int i = 1; i < default_ports; i++) { /* Skip port 0 (USP) */
			char port_id[FMD_MAX_ID_LEN];
			(void)snprintf(port_id, sizeof(port_id), "%s_dsp%d", id, i);

			struct fmd_port *port = fmd_port_create(port_id, i);
			if (port) {
				port->link_status = FMD_LINK_DOWN;
				port->conn_dev_type = FMD_CONN_NONE;
				if (mock_add(ctx, &port->base, &sw->base))
					sw->num_dsps++;
			}
		}
	}

	/* Find devices attached to this switch */
	if (devices && json_is_array(devices)) {
		size_t idx;
		json_t *jdev;

		json_array_foreach(devices, idx, jdev) {
			const char *parent_sw = json_str_or(jdev, "parent_switch", NULL);
			if (!parent_sw || strcmp(parent_sw, id) != 0)
				continue;

			int parent_port = (int)json_int_or(jdev, "parent_port", -1);
			if (parent_port < 0)
				continue;

			/*
			 * A head is a port of a Multi-Headed device, so the
			 * device is not on one switch port: each head is on
			 * a port of its own.
			 */
			if (!strcmp(json_str_or(jdev, "type", ""), "MHD")) {
				load_error("%s: a Multi-Headed device is not on one "
					   "switch port; give each head its "
					   "parent_switch and parent_port",
					   json_str_or(jdev, "id", "?"));
				continue;
			}

			/* Find the port */
			struct fmd_port *port = fmd_topology_find_port(&ctx->topology, id, parent_port);
			if (!port) {
				/* Create the port if it doesn't exist */
				char port_id[FMD_MAX_ID_LEN];
				(void)snprintf(port_id, sizeof(port_id), "%s_dsp%d", id, parent_port);
				port = fmd_port_create(port_id, parent_port);
				if (port) {
					port->link_status = FMD_LINK_UP;
					port->conn_dev_type = mock_conn_dev_type(jdev);
					/* as a port the file describes gets by default */
					port->conn_dev_mode = MOCK_PORT_DEV_MODE;
					port->supported_cxl_modes = MOCK_PORT_CXL_MODES;
					port->supported_link_speeds = MOCK_PORT_LINK_SPEEDS;
					if (mock_add(ctx, &port->base, &sw->base))
						sw->num_dsps++;
					else
						port = NULL;
				}
			}

			if (port) {
				/*
				 * A port the file describes keeps the Connected
				 * Device Type it gives: whether that agrees with
				 * the device on it is for the validator to say.
				 * One it gives none gets it from ld_count.
				 */
				if (port->conn_dev_type == FMD_CONN_NONE)
					port->conn_dev_type = mock_conn_dev_type(jdev);

				/* Parse device under this port */
				if (parse_device(ctx, jdev, &port->base) < 0)
					load_error("device %zu could not be loaded", idx);
			}
		}
	}

	fmd_info(ctx, "Mock switch %s: %d USP(s), %d DSPs",
		 id, sw->num_usps, sw->num_dsps);

	/* Parse VCS configuration (after devices so references resolve) */
	json_t *jvcs = json_object_get(jsw, "vcs");
	if (jvcs) {
		parse_vcs_config(ctx, sw, jvcs);
		fmd_switch_resolve_vppb_bindings(&ctx->topology, sw);
		fmd_info(ctx, "Mock switch %s: %d VCS(s) configured", id, sw->num_vcs);
	}

	parse_event_records(ctx, jsw, &sw->base);

	/* after the VCSs: a Host Edge Port has the VCS it is the USP of */
	mock_pid_targets(jsw, sw);

	/*
	 * Populate sw_identify (Identify Switch Device response) per DSP0288.
	 * These values are used by Redfish handlers for Switch resource.
	 * "Number of Physical Ports: Total number of physical ports in the
	 * CXL switch, including inactive/disabled ports" (CXL r4.0 Table
	 * 7-18): every port the switch has, a USP, a DSP or a Fabric Port,
	 * and the USP that a switch given no ports array has as its port 0,
	 * which has no port of its own here.
	 */
	fmd_for_each_child_type(&sw->base, child, FMD_COMPONENT_PORT)
		num_ports++;
	sw->sw_identify.num_vcs = sw->num_vcs;
	sw->sw_identify.num_physical_ports = (uint8_t)num_ports;
	sw->sw_identify.num_total_vppb = 0;
	sw->sw_identify.num_active_vppb = 0;
	for (int i = 0; i < sw->num_vcs; i++) {
		sw->sw_identify.num_total_vppb += sw->vcs[i].num_vppbs;
		for (int j = 0; j < sw->vcs[i].num_vppbs; j++) {
			if (sw->vcs[i].vppbs[j].binding_status != FMD_VPPB_UNBOUND)
				sw->sw_identify.num_active_vppb++;
		}
		/* Use first VCS's HDM decoder count */
		if (i == 0)
			sw->sw_identify.num_hdm_decoder_per_usp = sw->vcs[i].hdm_decoders;
	}

	/*
	 * Create hosts for each VCS (switch-attached hosts)
	 * Each VCS represents a host connection via its USP. A VCS that is
	 * not enabled has none: its USP ID is "Valid only when the VCS is
	 * enabled" (Table 7-34). Nor has a Downstream ES VCS, one whose
	 * upstream_port_id is a Fabric Port: its host is on the Host ES
	 * (Section 7.7.6.1).
	 */
	for (int i = 0; i < sw->num_vcs; i++) {
		struct fmd_vcs *vcs = &sw->vcs[i];
		char host_id[FMD_MAX_ID_LEN];
		struct fmd_host *host;

		if (vcs->state != VCS_ENABLED)
			continue;
		if (fmd_vcs_ds_es(sw, vcs)) {
			fmd_info(ctx, "Mock switch %s: VCS %d is a Downstream ES "
				 "VCS, on Fabric Port %d: no host", id,
				 vcs->vcs_id, vcs->upstream_port_id);
			continue;
		}

		snprintf(host_id, sizeof(host_id), "%.50s_host%d", id, vcs->vcs_id);

		host = fmd_host_create(host_id);
		if (host) {
			snprintf(host->name, sizeof(host->name), "Host via %s VCS %d",
				 id, vcs->vcs_id);
			snprintf(host->switch_id, sizeof(host->switch_id), "%s", id);
			host->vcs_id = vcs->vcs_id;
			host->usp_port_id = vcs->upstream_port_id;
			host->direct_attached = false;

			if (mock_add(ctx, &host->base, NULL))
				fmd_info(ctx, "Mock host %s: VCS %d USP port %d",
					 host_id, vcs->vcs_id, vcs->upstream_port_id);
		}
	}

	return 0;
}


/*
 * The heads of a Multi-Headed device that are on switch ports: each head
 * that gives a parent_switch and parent_port is put on that port.
 *
 * Only a head that presents an SLD can be. A head that presents an MLD is
 * bound by LD, with LD-IDs "relative to that head" (CXL r4.0 Section 2.5.1),
 * and no command reports which LD of the pool each of them is; such a head
 * on a switch cannot be managed, and is refused rather than guessed at.
 */
static void place_heads(struct fmd_ctx *ctx, json_t *jdev)
{
	const char *dev_id = json_str_or(jdev, "id", NULL);
	json_t *heads = json_object_get(jdev, "heads");
	size_t idx;
	json_t *jhead;

	if (!dev_id || strcmp(json_str_or(jdev, "type", ""), "MHD") != 0 ||
	    !heads || !json_is_array(heads))
		return;

	json_array_foreach(heads, idx, jhead) {
		const char *sw_id = json_str_or(jhead, "parent_switch", NULL);
		int port_num = (int)json_int_or(jhead, "parent_port", -1);
		char head_id[FMD_MAX_ID_LEN];
		struct fmd_component *comp;
		struct fmd_port *port;
		struct fmd_head *head;

		if (!sw_id && port_num < 0)
			continue;	/* on a host directly */
		if (!sw_id || port_num < 0) {
			load_error("%s: head %zu needs both parent_switch and "
				   "parent_port", dev_id, idx);
			continue;
		}

		(void)snprintf(head_id, sizeof(head_id), "%.50s_head%d", dev_id, (int)idx);
		comp = fmd_topology_find(&ctx->topology, head_id);
		port = fmd_topology_find_port(&ctx->topology, sw_id, port_num);
		if (!comp || comp->type != FMD_COMPONENT_HEAD)
			continue;	/* the head itself did not load */
		head = fmd_to_head(comp);

		if (!port) {
			load_error("%s: head %zu is on switch %s port %d, which "
				   "the topology does not have", dev_id, idx,
				   sw_id, port_num);
			continue;
		}
		if (port->head || port->base.first_child) {
			load_error("%s: head %zu is on switch %s port %d, which "
				   "already has a device", dev_id, idx, sw_id, port_num);
			continue;
		}
		if (head->presentation != FMD_HEAD_SLD) {
			load_error("%s: head %zu presents an MLD on a switch "
				   "port: not supported, as nothing reports which "
				   "LD of the pool each of its LD-IDs is",
				   dev_id, idx);
			continue;
		}

		head->port = port;
		port->head = head;
	}
}

/*
 * Parse a host system from JSON
 */
static int parse_host(struct fmd_ctx *ctx, json_t *jhost)
{
	const char *id;
	struct fmd_host *host;
	const char *name;

	id = json_str_or(jhost, "id", NULL);
	if (!id || id[0] == '\0') {
		fmd_err(ctx, "Mock host missing or empty 'id' field");
		return -1;
	}

	host = fmd_host_create(id);
	if (!host)
		return -1;

	/* Parse host properties */
	name = json_str_or(jhost, "name", id);
	snprintf(host->name, sizeof(host->name), "%s", name);

	/* Switch attachment info */
	host->vcs_id = (uint8_t)json_int_or(jhost, "vcs_id", 0);
	host->usp_port_id = (uint8_t)json_int_or(jhost, "usp_port_id", 0);
	host->direct_attached = json_is_true(json_object_get(jhost, "direct_attached"));

	/* Without direct_attached, a host with a vcs_id is switch-attached */
	if (!json_object_get(jhost, "direct_attached"))
		host->direct_attached = !json_object_get(jhost, "vcs_id");

	/* a host on a VCS is on a VCS of some switch: which one */
	if (!host->direct_attached) {
		const char *sw_id = json_str_or(jhost, "switch", NULL);

		if (!sw_id)
			load_error("host %s is on VCS %d and does not say of which "
				   "\"switch\"", id, host->vcs_id);
		else
			snprintf(host->switch_id, sizeof(host->switch_id), "%s", sw_id);
	}

	if (!mock_add(ctx, &host->base, NULL))
		return -1;

	fmd_info(ctx, "Mock host %s: %s%s",
		 id, host->name,
		 host->direct_attached ? " (direct-attached)" : "");

	return 0;
}


/*
 * The faults of the emulated Configure PID Binding (src/pid_bind.c), the
 * "pbr_faults" of the file:
 *
 *   "pbr_faults": [ { "switch": "sw1", "action": "bind_pid",
 *                     "rc": "internal_error", "nth": 1 } ]
 *
 * The nth (from 1, 1 if not given) Bind ("bind_pid") or Unbind
 * ("unbind_pid") the switch is asked for is answered rc, one of the return
 * codes of "bind_result": busy and unsupported at once, the others at once
 * too, or at the end of the background operation with "bind_time_ms".
 * Only the PBR switches of this FM's are asked for one.
 */
static void parse_pbr_faults(struct fmd_ctx *ctx, json_t *root)
{
	json_t *faults = json_object_get(root, "pbr_faults"), *jf;
	size_t n;

	if (!faults)
		return;
	if (!json_is_array(faults)) {
		load_error("pbr_faults is not an array");
		return;
	}
	json_array_foreach(faults, n, jf) {
		const char *id, *action;
		struct fmd_component *c;
		struct fmd_switch *sw;
		int64_t nth;
		int op;

		if (!json_is_object(jf)) {
			load_error("pbr_faults %zu is not an object", n);
			continue;
		}
		id = json_str_or(jf, "switch", NULL);
		action = json_str_or(jf, "action", NULL);
		c = id ? fmd_topology_find(&ctx->topology, id) : NULL;
		if (!c || c->type != FMD_COMPONENT_SWITCH ||
		    fmd_to_switch(c)->pbr.owner != FMD_PBR_SELF) {
			load_error("pbr_faults %zu: switch %s is not a PBR switch "
				   "of this FM's in the topology", n,
				   id ? id : "(none)");
			continue;
		}
		sw = fmd_to_switch(c);
		if (!action || (strcmp(action, "bind_pid") &&
				strcmp(action, "unbind_pid"))) {
			load_error("pbr_faults %zu: action \"%s\" is not bind_pid "
				   "or unbind_pid", n, action ? action : "");
			continue;
		}
		op = strcmp(action, "bind_pid") ? 1 : 0;
		if (!json_object_get(jf, "rc")) {
			load_error("pbr_faults %zu: no rc", n);
			continue;
		}
		nth = json_int_or(jf, "nth", 1);
		if (nth < 1 || nth > INT_MAX) {
			load_error("pbr_faults %zu: nth %lld is not 1 or more", n,
				   (long long)nth);
			continue;
		}
		if (sw->mock_npid_faults >= FMD_MOCK_PID_FAULTS) {
			load_error("pbr_faults %zu: %s has %d already, the most "
				   "there may be", n, id, FMD_MOCK_PID_FAULTS);
			continue;
		}
		sw->mock_pid_fault[sw->mock_npid_faults].op = (uint8_t)op;
		sw->mock_pid_fault[sw->mock_npid_faults].nth = (unsigned int)nth;
		sw->mock_pid_fault[sw->mock_npid_faults].rc =
			parse_bind_result(jf, "rc");
		sw->mock_npid_faults++;
	}
}

/*
 * "faults" of the file: what a device does with a command cxl-fmd would
 * send it, in place of carrying it out and saying so:
 *
 *   "faults": [ { "device": "sw1", "command": "5201h", "nth": 2,
 *                 "count": 1, "result": "busy", "delay_ms": 100 } ]
 *
 * "result" is a return code of CXL r4.0 Table 8-208 by name, "no_response"
 * (the device does nothing, and no response comes), "response_lost" (the
 * device carries the command out, and no response comes) or
 * "short_response" (the response has less than the command's output
 * payload). "delay_ms" is how long the device takes to answer; with it
 * "result" may be left out, and the command is carried out, late. The
 * commands are those a mock stands in for, each for the components that
 * take it.
 */
static const struct {
	const char *name;
	int rc;
} fault_results[] = {
	{ "background_command_started", CXLMI_RET_BACKGROUND },
	{ "invalid_input", CXLMI_RET_INPUT },
	{ "unsupported", CXLMI_RET_UNSUPPORTED },
	{ "internal_error", CXLMI_RET_INTERNAL },
	{ "retry_required", CXLMI_RET_RETRY },
	{ "busy", CXLMI_RET_BUSY },
	{ "media_disabled", CXLMI_RET_MEDIADISABLED },
	{ "invalid_physical_address", CXLMI_RET_PADDR },
	{ "permanent_media_failure", CXLMI_RET_MEDIAFAILURE },
	{ "aborted", CXLMI_RET_ABORT },
	{ "invalid_security_state", CXLMI_RET_SECURITY },
	{ "incorrect_passphrase", CXLMI_RET_PASSPHRASE },
	{ "unsupported_mailbox_or_cci", CXLMI_RET_MBUNSUPPORTED },
	{ "invalid_payload_length", CXLMI_RET_PAYLOADLEN },
	{ "interrupted", CXLMI_RET_INTERRUPTED },
	{ "resources_exhausted", CXLMI_RET_RESOURCEEXHAUSTED },
	{ "invalid_extent_list", CXLMI_RET_EXTENT_LIST },
	/* what libcxlmi returns for a command with no reply in time */
	{ "no_response", -ETIMEDOUT },
	{ "response_lost", -ETIMEDOUT },
	/*
	 * and for a reply with Success that is shorter than the output
	 * payload (sanity_check_mctp_rsp(), "Response of %zu bytes, shorter
	 * than %zu")
	 */
	{ "short_response", -EPROTO },
};

/* the most "delay_ms" of a fault */
#define FMD_MOCK_FAULT_DELAY_MAX 10000

/*
 * Whether a mock @c stands in for @opcode, and so can be given a fault
 * for it. *@state says whether the command changes what the mock holds,
 * so that "response_lost" differs from "no_response"; *@output whether
 * its output payload is not empty (CXL r4.0, the payload tables of each
 * command), so that a response can be short of it.
 */
static bool fault_command(struct fmd_component *c, uint16_t opcode,
			  bool *state, bool *output)
{
	/* the Memory of an SLD or of an LD of an MLD has the actions */
	bool memory = c->type == FMD_COMPONENT_SLD || c->type == FMD_COMPONENT_MLD;

	*state = false;
	*output = false;
	switch (opcode) {
	case 0x0002:	/* Background Operation Status: Table 8-217 */
		*output = true;
		return c->type == FMD_COMPONENT_SWITCH;
	case 0x5102:	/* Physical Port Control */
		return c->type == FMD_COMPONENT_SWITCH;
	case 0x5200:	/* Get Virtual CXL Switch Info: Table 7-33 */
		*output = true;
		/*
		 * A PBR switch that is only observed is not asked for its
		 * VCSs (fmd_vcs_refresh()), and a mock's is whose its file
		 * says for as long as it runs: the fault would never be due
		 */
		return c->type == FMD_COMPONENT_SWITCH &&
		       !fmd_pbr_observe_only(fmd_to_switch(c));
	case 0x5201:	/* Bind vPPB */
	case 0x5202:	/* Unbind vPPB */
		*state = true;
		return c->type == FMD_COMPONENT_SWITCH;
	case 0x5706:	/* Configure PID Binding */
		*state = true;
		return c->type == FMD_COMPONENT_SWITCH &&
		       fmd_to_switch(c)->pbr.owner == FMD_PBR_SELF;
	case 0x5402:	/* Set LD Allocations: Table 7-51 */
		*state = true;
		*output = true;
		return c->type == FMD_COMPONENT_MLD || c->type == FMD_COMPONENT_MHD;
	case 0x5602:	/* Set DC Region Configuration: Table 7-69 */
		*output = true;
		/* fall through */
	case 0x5604:	/* Initiate Dynamic Capacity Add */
	case 0x5605:	/* Initiate Dynamic Capacity Release */
	case 0x5606:	/* Dynamic Capacity Add Reference */
	case 0x5607:	/* Dynamic Capacity Remove Reference */
		*state = true;
		return fmd_is_memdev(c) && fmd_memdev_dcd(c);
	case 0x5603:	/* Get DC Region Extent Lists: Table 7-71 */
	case 0x5608:	/* Dynamic Capacity List Tags: Table 7-77 */
		*output = true;
		return fmd_is_memdev(c) && fmd_memdev_dcd(c);
	case 0x4100:	/* Get Partition Info: Table 8-310 */
		*output = true;
		return memory;
	case 0x4101:	/* Set Partition Info */
		*state = true;
		return memory;
	case 0x4304:	/* Scan Media */
	case 0x4501:	/* Set Passphrase */
	case 0x4502:	/* Disable Passphrase */
	case 0x4503:	/* Unlock */
	case 0x4504:	/* Freeze Security State */
	case 0x4505:	/* Passphrase Secure Erase */
		return memory;
	default:
		return false;
	}
}

static void parse_faults(struct fmd_ctx *ctx, struct fmd_mock_fabric *fabric,
			 json_t *root)
{
	json_t *faults = json_object_get(root, "faults"), *jf;
	size_t n;

	if (!faults)
		return;
	if (!json_is_array(faults)) {
		load_error("faults is not an array");
		return;
	}
	if (!json_array_size(faults))
		return;
	fabric->faults = calloc(json_array_size(faults), sizeof(*fabric->faults));
	if (!fabric->faults) {
		load_error("faults: out of memory");
		return;
	}
	json_array_foreach(faults, n, jf) {
		struct fmd_mock_fault *f = &fabric->faults[fabric->fault_count];
		const char *id, *cmd, *result;
		struct fmd_component *c;
		unsigned int opcode = 0;
		json_int_t nth, count, delay;
		json_t *jn, *jd;
		bool state, output, found = false;
		int len = 0;

		if (!json_is_object(jf)) {
			load_error("faults %zu is not an object", n);
			continue;
		}
		id = json_str_or(jf, "device", NULL);
		cmd = json_str_or(jf, "command", NULL);
		result = json_str_or(jf, "result", NULL);
		c = id ? fmd_topology_find(&ctx->topology, id) : NULL;
		if (!c) {
			load_error("faults %zu: no component %s in the topology", n,
				   id ? id : "(none)");
			continue;
		}
		/* an opcode as the specification writes it: 5201h */
		if (cmd && strlen(cmd) == 5 && cmd[4] == 'h') {
			while (len < 4 && isxdigit((unsigned char)cmd[len]))
				len++;
		}
		if (len != 4 || sscanf(cmd, "%4x", &opcode) != 1) {
			load_error("faults %zu: command \"%s\" is not an opcode, "
				   "four hexadecimal digits and h", n, cmd ? cmd : "");
			continue;
		}
		if (!fault_command(c, (uint16_t)opcode, &state, &output)) {
			load_error("faults %zu: %04xh is not a command a mock %s "
				   "can be given a fault for", n, opcode, id);
			continue;
		}
		jd = json_object_get(jf, "delay_ms");
		delay = jd ? json_integer_value(jd) : 0;
		if (jd && (!json_is_integer(jd) || delay < 0 ||
			   delay > FMD_MOCK_FAULT_DELAY_MAX)) {
			load_error("faults %zu: delay_ms is not an integer from 0 "
				   "to %d", n, FMD_MOCK_FAULT_DELAY_MAX);
			continue;
		}
		for (size_t i = 0; result && i < ARRAY_SIZE(fault_results); i++) {
			if (strcmp(result, fault_results[i].name))
				continue;
			f->rc = fault_results[i].rc;
			found = true;
		}
		/* late, and otherwise as with no fault */
		if (!json_object_get(jf, "result") && jd) {
			f->rc = 0;
			found = true;
		}
		if (!found) {
			load_error("faults %zu: result \"%s\" is not a return code "
				   "by name, no_response, response_lost or "
				   "short_response", n, result ? result : "");
			continue;
		}
		f->acted = result && !strcmp(result, "response_lost");
		if (f->acted && !state) {
			load_error("faults %zu: response_lost: %04xh changes "
				   "nothing a mock holds; use no_response", n,
				   opcode);
			continue;
		}
		if (f->rc == -EPROTO && !output) {
			load_error("faults %zu: short_response: %04xh has no "
				   "output payload to be short of", n, opcode);
			continue;
		}
		/*
		 * Success, with less than the output payload: the command
		 * was carried out
		 */
		if (f->rc == -EPROTO)
			f->acted = state;
		jn = json_object_get(jf, "nth");
		nth = jn ? json_integer_value(jn) : 1;
		if ((jn && !json_is_integer(jn)) || nth < 1 || nth > INT_MAX) {
			load_error("faults %zu: nth is not an integer from 1 to %d",
				   n, INT_MAX);
			continue;
		}
		jn = json_object_get(jf, "count");
		count = jn ? json_integer_value(jn) : 1;
		if ((jn && !json_is_integer(jn)) || count < 0 || count > INT_MAX) {
			load_error("faults %zu: count is not an integer from 0 to %d",
				   n, INT_MAX);
			continue;
		}
		snprintf(f->device, sizeof(f->device), "%s", id);
		f->opcode = (uint16_t)opcode;
		f->nth = (unsigned int)nth;
		f->count = (unsigned int)count;
		f->delay_ms = (unsigned int)delay;
		fabric->fault_count++;
	}
}

/* the counts of "faults": commands are also sent with fabric_lock shared */
static pthread_mutex_t fault_lock = PTHREAD_MUTEX_INITIALIZER;

int fmd_mock_fault(struct fmd_ctx *ctx, const char *device, uint16_t opcode,
		   bool *acted)
{
	struct fmd_mock_fabric *fabric = ctx->mock_fabric;
	const struct fmd_mock_fault *due = NULL;

	*acted = false;
	if (!fabric || !fabric->fault_count)
		return 0;

	pthread_mutex_lock(&fault_lock);
	for (int i = 0; i < fabric->fault_count; i++) {
		struct fmd_mock_fault *f = &fabric->faults[i];

		if (f->opcode != opcode || strcmp(f->device, device))
			continue;
		f->seen++;
		/* the first of the file that is due */
		if (!due && f->seen >= f->nth &&
		    (!f->count || f->seen - f->nth < f->count))
			due = f;
	}
	pthread_mutex_unlock(&fault_lock);
	if (!due)
		return 0;

	/*
	 * The device takes its time, and the caller waits for it as it
	 * waits for a device, with the locks it sends a command under
	 */
	if (due->delay_ms) {
		struct timespec ts = {
			.tv_sec = due->delay_ms / 1000,
			.tv_nsec = (long)(due->delay_ms % 1000) * 1000000L,
		};

		while (nanosleep(&ts, &ts) && errno == EINTR)
			;
	}

	*acted = due->acted;
	if (due->rc > 0)
		fmd_info(ctx, "%s: mock fault: %04xh %s", device, opcode,
			 cxlmi_cmd_retcode_tostr(due->rc));
	else if (due->rc == -EPROTO)
		fmd_info(ctx, "%s: mock fault: %04xh is %s with a short response",
			 device, opcode,
			 due->acted ? "carried out, and answered" : "answered");
	else if (due->rc)
		fmd_info(ctx, "%s: mock fault: %04xh %s", device, opcode,
			 due->acted ? "is carried out, and its response lost" :
				      "is not answered");
	else
		fmd_info(ctx, "%s: mock fault: %04xh is answered %u ms late",
			 device, opcode, due->delay_ms);
	return due->rc;
}

int fmd_mock_load(struct fmd_ctx *ctx, const char *path)
{
	json_t *root = NULL;
	json_error_t error;
	struct fmd_mock_fabric *fabric = NULL;
	int ret = -1;

	fmd_info(ctx, "Loading mock topology from %s", path);
	load_ctx = ctx;
	load_errors = 0;

	/*
	 * Parse JSON file. A key given twice in one object is an error: all
	 * but the last would be dropped without a word, a second "fm" or
	 * "pbr" among them.
	 */
	root = json_load_file(path, JSON_REJECT_DUPLICATES, &error);
	if (!root) {
		fmd_err(ctx, "Failed to parse %s: %s (line %d)",
			path, error.text, error.line);
		return -1;
	}

	/* Allocate fabric metadata */
	fabric = calloc(1, sizeof(*fabric));
	if (!fabric) {
		fmd_err(ctx, "Failed to allocate mock fabric");
		goto out;
	}

	/* Parse metadata */
	fabric->version = (int)json_int_or(root, "version", 1);
	const char *desc = json_str_or(root, "description", "Mock topology");
	(void)snprintf(fabric->description, sizeof(fabric->description), "%s", desc);
	const char *fab_id = json_str_or(root, "id", "mock_fabric");
	(void)snprintf(fabric->id, sizeof(fabric->id), "%s", fab_id);

	fmd_info(ctx, "Mock fabric: %s (v%d) - %s",
		 fabric->id, fabric->version, fabric->description);

	/* The FM the fabric is described to, before the switches it owns */
	parse_fm(root);

	/* Get devices array for later use */
	json_t *devices = json_object_get(root, "devices");

	/* Parse switches (which will also parse their attached devices) */
	json_t *switches = json_object_get(root, "switches");
	if (switches && json_is_array(switches)) {
		size_t idx;
		json_t *jsw;

		json_array_foreach(switches, idx, jsw) {
			if (parse_switch(ctx, jsw, devices) < 0)
				load_error("switch %zu could not be loaded", idx);
		}
	}

	/* The switch the FM is on is a PBR switch of the file */
	if (mock_fm.sw) {
		struct fmd_component *fm_sw = fmd_topology_find(&ctx->topology,
								mock_fm.sw);

		if (!fm_sw || fm_sw->type != FMD_COMPONENT_SWITCH ||
		    fmd_to_switch(fm_sw)->pbr.owner == FMD_PBR_NOT)
			load_error("fm: switch %s is not a PBR switch of the "
				   "topology", mock_fm.sw);
		snprintf(fabric->fm_switch, sizeof(fabric->fm_switch), "%s",
			 mock_fm.sw);
	}

	/* The links between the switches, when all of them are there */
	parse_links(root);
	parse_pbr_faults(ctx, root);

	/* Parse direct-attached devices (no parent_switch) */
	if (devices && json_is_array(devices)) {
		size_t idx;
		json_t *jdev;

		json_array_foreach(devices, idx, jdev) {
			const char *parent_sw = json_str_or(jdev, "parent_switch", NULL);
			if (parent_sw)
				continue; /* Already handled by switch parsing */

			if (parse_device(ctx, jdev, NULL) < 0)
				load_error("device %zu could not be loaded", idx);
		}
	}

	/* Put the heads that are on switch ports on them */
	if (devices && json_is_array(devices)) {
		size_t idx;
		json_t *jdev;

		json_array_foreach(devices, idx, jdev)
			place_heads(ctx, jdev);
	}

	/* Parse hosts */
	json_t *hosts = json_object_get(root, "hosts");
	if (hosts && json_is_array(hosts)) {
		size_t idx;
		json_t *jhost;

		json_array_foreach(hosts, idx, jhost) {
			if (parse_host(ctx, jhost) < 0)
				load_error("host %zu could not be loaded", idx);
		}
	}

	/*
	 * If no hosts were defined, create a default local host.
	 * This represents the system running cxl-fmd for direct-attached devices.
	 */
	if (ctx->topology.root->host_count == 0) {
		struct fmd_host *local_host = fmd_host_create("local");
		if (local_host) {
			snprintf(local_host->name, sizeof(local_host->name),
				 "Local System");
			local_host->direct_attached = true;
			if (mock_add(ctx, &local_host->base, NULL))
				fmd_info(ctx, "Created default local host for direct-attached devices");
		}
	}

	parse_unplug(ctx, fabric, json_object_get(root, "unplug"));
	parse_external(ctx, fabric, json_object_get(root, "external"));
	parse_faults(ctx, fabric, root);

	/* a device on a switch or port that is not there was never added */
	if (devices && json_is_array(devices)) {
		size_t idx;
		json_t *jdev;

		json_array_foreach(devices, idx, jdev) {
			const char *dev_id = json_str_or(jdev, "id", NULL);
			const char *parent_sw = json_str_or(jdev, "parent_switch", NULL);

			if (dev_id && parent_sw &&
			    !fmd_topology_find(&ctx->topology, dev_id))
				load_error("device %s is on switch %s port %lld, "
					   "which the topology does not have", dev_id,
					   parent_sw,
					   (long long)json_int_or(jdev, "parent_port", -1));
		}
	}

	if (load_errors) {
		fmd_err(ctx, "%s: %d error(s)", path, load_errors);
		goto out;
	}

	/*
	 * The identity of the FM is the topology's, whatever fm-uuid of a
	 * state directory holds: its switches are described as registered
	 * with that UUID and PID. The file is left as it is.
	 */
	if (mock_fm.present) {
		char uuid[FMD_UUID_STR_LEN], kept[FMD_UUID_STR_LEN];

		fmd_uuid_format(mock_fm.uuid, uuid, sizeof(uuid));
		if (ctx->pbr.fm_uuid_valid &&
		    memcmp(ctx->pbr.fm_uuid, mock_fm.uuid, sizeof(mock_fm.uuid))) {
			fmd_uuid_format(ctx->pbr.fm_uuid, kept, sizeof(kept));
			fmd_warn(ctx, "the FM UUID %s of the state directory is "
				 "not used: the topology gives %s", kept, uuid);
		}
		memcpy(ctx->pbr.fm_uuid, mock_fm.uuid, sizeof(mock_fm.uuid));
		ctx->pbr.fm_uuid_valid = true;
		if (ctx->config.fm_pid == FMD_PID_NONE)
			ctx->config.fm_pid = mock_fm.pid;
		fmd_info(ctx, "FM UUID %s, PID %03xh (the fm of the topology)",
			 uuid, mock_fm.pid);
	}

	fmd_info(ctx, "Loaded: %d switch(es), %d device(s), %d LD(s), %d host(s)",
		 ctx->topology.root->switch_count,
		 ctx->topology.root->device_count,
		 ctx->topology.root->ld_count,
		 ctx->topology.root->host_count);

	/* Store in context */
	ctx->mock_fabric = fabric;
	fabric = NULL;
	ret = 0;

out:
	if (fabric)
		fmd_mock_free(fabric);
	if (root)
		json_decref(root);
	return ret;
}

void fmd_mock_free(struct fmd_mock_fabric *fabric)
{
	if (!fabric)
		return;

	/* The topology tree owns all components now */
	free(fabric->unplug);
	free(fabric->external);
	free(fabric->faults);
	free(fabric);
}

/*
 * A device pulled out of a switch port: the port links down and reports no
 * device (Connected Device Type 00h). This is a surprise removal, and for
 * an MLD "The switch will automatically unbind any existing LD bindings"
 * (CXL r4.0 Section 7.6.6.8). For an SLD on a bound port, "the FM can be notified but is not involved"
 * (Section 7.6.6.7), and neither section says what becomes of the binding.
 * A vPPB bound to an SLD port "behaves the same as a PPB in a PCIe switch"
 * (Section 7.2.3.1), so cxl-fmd assumes it stays bound, and so it stays.
 * Then cxl-fmd does what it does when a switch reports this: the same calls
 * as a port read again after a Physical Switch Event Record.
 */
int fmd_mock_unplug_next(struct fmd_ctx *ctx)
{
	struct fmd_mock_fabric *fabric = ctx->mock_fabric;
	struct fmd_component *dev;
	struct fmd_switch *sw;
	struct fmd_port *port;
	const char *id;

	if (!fabric || fabric->unplug_next >= fabric->unplug_count)
		return -1;
	id = fabric->unplug[fabric->unplug_next++];

	pthread_rwlock_wrlock(&ctx->fabric_lock);

	dev = fmd_topology_find(&ctx->topology, id);
	if (!dev || !dev->parent || dev->parent->type != FMD_COMPONENT_PORT ||
	    !dev->parent->parent ||
	    dev->parent->parent->type != FMD_COMPONENT_SWITCH) {
		pthread_rwlock_unlock(&ctx->fabric_lock);
		fmd_warn(ctx, "mock: %s is not on a switch port to be unplugged", id);
		return 0;
	}
	port = fmd_to_port(dev->parent);
	sw = fmd_to_switch(dev->parent->parent);
	fmd_info(ctx, "mock: %s is pulled out of port %d of %s", id,
		 port->port_number, sw->base.id);

	if (dev->type == FMD_COMPONENT_MLD) {
		for (int v = 0; v < sw->num_vcs; v++) {
			struct fmd_vcs *vcs = &sw->vcs[v];

			for (int i = 0; i < vcs->num_vppbs; i++) {
				struct fmd_vppb *vppb = &vcs->vppbs[i];

				if (vppb->binding_status != FMD_VPPB_BOUND_LD ||
				    vppb->bound_port_id != port->port_number)
					continue;
				fmd_vppb_set_unbound(vppb);
			}
		}
	}

	port->conn_dev_type = FMD_CONN_NONE;
	port->conn_dev_mode = 0;
	port->link_status = FMD_LINK_DOWN;
	port->negotiated_link_width = 0;
	port->current_link_speed = 0;

	fmd_switch_port_device_removed(ctx, sw, port, dev);
	fmd_binding_marks_prune(ctx, sw->base.id);

	pthread_rwlock_unlock(&ctx->fabric_lock);
	return 0;
}

static void external_apply(struct fmd_ctx *ctx,
			   const struct fmd_mock_external *e);

/*
 * A bind or unbind made outside cxl-fmd: the next of the topology's
 * "external" list. The switch's table changes with no task. With
 * emit_event, the switch records a Binding Change, as "Successful bind and
 * unbind operations generate events to the Informational Event Log" (Table
 * 7-80), and it is acted on as one read from a switch's log.
 */
int fmd_mock_external_next(struct fmd_ctx *ctx)
{
	struct fmd_mock_fabric *fabric = ctx->mock_fabric;
	struct fmd_mock_external *e;

	if (!fabric)
		return -1;
	/* a request that reads the switch takes the next one too */
	pthread_rwlock_wrlock(&ctx->fabric_lock);
	if (fabric->external_next >= fabric->external_count) {
		pthread_rwlock_unlock(&ctx->fabric_lock);
		return -1;
	}
	e = &fabric->external[fabric->external_next];
	if (e->on_read) {
		pthread_rwlock_unlock(&ctx->fabric_lock);
		fmd_warn(ctx, "mock: the next external entry waits for a read of "
			 "%s, not for a signal", e->switch_id);
		return 0;
	}
	fabric->external_next++;
	external_apply(ctx, e);
	pthread_rwlock_unlock(&ctx->fabric_lock);
	return 0;
}

void fmd_mock_external_on_read(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	struct fmd_mock_fabric *fabric = ctx->mock_fabric;
	struct fmd_mock_external *e;

	if (!fabric || fabric->external_next >= fabric->external_count)
		return;
	e = &fabric->external[fabric->external_next];
	if (!e->on_read || strcmp(e->switch_id, sw->base.id))
		return;
	fabric->external_next++;
	external_apply(ctx, e);
}

/* Make @e: fabric_lock held for writing */
static void external_apply(struct fmd_ctx *ctx, const struct fmd_mock_external *e)
{
	struct fmd_switch *sw;
	struct fmd_vcs *vcs;
	struct fmd_vppb *vppb;

	sw = fmd_topology_find_switch(&ctx->topology, e->switch_id);
	vcs = sw ? fmd_switch_find_vcs(sw, e->vcs_id) : NULL;
	vppb = vcs ? fmd_vcs_find_vppb(vcs, e->vppb_id) : NULL;
	if (!vppb || vppb->mock_done_ms) {
		fmd_warn(ctx, "mock: external %s of vPPB %d of VCS %d of %s not "
			 "made: %s", e->bind ? "bind" : "unbind", e->vppb_id,
			 e->vcs_id, e->switch_id,
			 vppb ? "the switch is binding or unbinding it" :
				"it is not there");
		return;
	}

	if (e->bind) {
		vppb->binding_status = e->ld_id != 0xFFFF ?
			FMD_VPPB_BOUND_LD : FMD_VPPB_BOUND_PHYSICAL_PORT;
		vppb->bound_port_id = e->port_id;
		vppb->bound_ld_id = e->ld_id != 0xFFFF ? (uint8_t)e->ld_id :
							 FMD_VPPB_NO_LD;
	} else {
		fmd_vppb_set_unbound(vppb);
	}
	vppb->bound_pbr_id = 0;
	fmd_switch_resolve_vppb_bindings(&ctx->topology, sw);
	fmd_info(ctx, "mock: vPPB %d of VCS %d of %s %s outside cxl-fmd%s",
		 e->vppb_id, e->vcs_id, sw->base.id,
		 e->bind ? "bound" : "unbound",
		 e->emit_event ? "" : ", with no event record");

	/*
	 * The table is the mock switch's, and what a Connection is computed
	 * from: with or without a record, it is seen at once. What the record
	 * changes is that a task following the vPPB ends.
	 */
	fmd_binding_marks_prune(ctx, sw->base.id);
	if (e->emit_event) {
		fmd_mock_binding_record(sw, 0, e->vcs_id, vppb);
		fmd_task_binding_changed(ctx, sw, e->vcs_id, e->vppb_id, false,
					 vppb->binding_status,
					 vppb->bound_port_id,
					 vppb->bound_ld_id);
	}
}

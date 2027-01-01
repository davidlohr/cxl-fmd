/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * CXL Fabric Manager Daemon - Device Discovery
 *
 * Discovery Algorithm:
 * 1. For each MCTP endpoint, send Identify (0001h); for a memory device
 *    opened through the kernel (/dev/cxl), read what it would say from
 *    sysfs (src/sysfs.c)
 * 2. Check component_type:
 *    - TYPE3: Send Get Multi-Headed Info (5500h): more than one head is an
 *      MHD; otherwise Get LD Info (5400h) tells an MLD from an SLD
 *    - SWITCH: Identify Switch Device (5100h), then Get Physical Port
 *      State (5101h), recurse into each port
 * 3. SLD discovery: Memdev Identify (4000h), Partition Info (4100h), Health (4200h)
 * 4. MLD discovery: LD Info (5400h), LD Allocations (5401h), QoS commands,
 *                   tunneled per-LD memdev commands
 *
 * For switch-attached devices, conn_dev_type from Get Physical Port State
 * tells us SLD (0x4) vs MLD (0x5) directly - no need for Get LD Info.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <errno.h>
#include <dirent.h>
#include <limits.h>

#include <sys/stat.h>
#include <sys/sysmacros.h>

#include "cxl-fmd.h"
#include "mock.h"  /* For FMD_CMD_* definitions */

/*
 * A return code of a CCI command: see enum fmd_probe. libcxlmi returns a
 * negative errno when the command did not reach the device or its
 * response did not come back (a timeout, a route that is down), or when
 * the response is malformed (-EPROTO): that says nothing of the device,
 * and it is tried again, unless it says the transport will never carry
 * the command: a kernel mailbox that will not pass it (-EPERM, -ENOTTY,
 * -EOPNOTSUPP, -ENOSYS) passes it no better later, and the device is
 * taken not to have it. A response that lists more entries than were
 * asked for (-EOVERFLOW) is read here as one of the moment too; a caller
 * that can do without the list tells it apart first, with
 * fmd_list_overrun(). These readings are cxl-fmd's.
 */
enum fmd_probe fmd_probe_result(int rc)
{
	if (rc == 0)
		return FMD_PROBE_OK;
	if (rc < 0) {
		switch (-rc) {
		case EPERM:
		case ENOTTY:
		case EOPNOTSUPP:
		case ENOSYS:
			return FMD_PROBE_ABSENT;
		default:
			return FMD_PROBE_TRANSIENT;
		}
	}
	if (rc == CXLMI_RET_UNSUPPORTED || rc == CXLMI_RET_MBUNSUPPORTED)
		return FMD_PROBE_ABSENT;
	return FMD_PROBE_TRANSIENT;
}

bool fmd_list_overrun(struct fmd_ctx *ctx, const char *id, uint16_t opcode,
		      const char *name, const char *what, int rc)
{
	if (rc != -EOVERFLOW)
		return false;
	fmd_warn(ctx, "%s: %s (%04xh) listed more %s than were asked for: "
		 "they are not known", id, name, opcode, what);
	return true;
}

bool fmd_retry_due(struct fmd_retry *r)
{
	if (r->failures >= FMD_RETRY_MAX)
		return false;
	if (r->skip) {
		r->skip--;
		return false;
	}
	return true;
}

bool fmd_retry_failed(struct fmd_retry *r)
{
	if (r->failures < FMD_RETRY_MAX)
		r->failures++;
	/* 0, 1, 3, 7, then 15 times let pass before the next try */
	r->skip = (1u << (r->failures - 1 < 4 ? r->failures - 1 : 4)) - 1;
	return r->failures >= FMD_RETRY_MAX;
}

/*
 * Command Effects Log (CEL) UUID
 */
static const uint8_t cel_uuid[16] = CXLMI_LOG_UUID_CEL;

/*
 * Map CCI opcode to supported_cmds bitmask
 *
 * Returns the FMD_CMD_* bit for known opcodes, 0 for unknown
 */
static uint64_t opcode_to_cmd_bit(uint16_t opcode)
{
	switch (opcode) {
	/* Generic Component Commands */
	case 0x0001: return FMD_CMD_IDENTIFY;
	case 0x0002: return FMD_CMD_BG_OP_STATUS;
	case 0x0003: return FMD_CMD_GET_RSP_MSG_LIMIT;
	case 0x0004: return FMD_CMD_SET_RSP_MSG_LIMIT;

	/* Log Commands */
	case 0x0400: return FMD_CMD_GET_SUPPORTED_LOGS;
	case 0x0401: return FMD_CMD_GET_LOG;
	case 0x0402: return FMD_CMD_GET_LOG_CAPS;
	case 0x0403: return FMD_CMD_CLEAR_LOG;

	/* Memory Device Commands */
	case 0x4000: return FMD_CMD_MEMDEV_IDENTIFY;
	case 0x4001: return FMD_CMD_MEMDEV_CAPACITY;
	case 0x4100: return FMD_CMD_GET_PARTITION_INFO;
	case 0x4101: return FMD_CMD_SET_PARTITION_INFO;
	case 0x4200: return FMD_CMD_GET_HEALTH_INFO;
	case 0x4201: return FMD_CMD_GET_ALERT_CONFIG;
	case 0x4202: return FMD_CMD_SET_ALERT_CONFIG;
	case 0x4203: return FMD_CMD_GET_SHUTDOWN_STATE;
	case 0x4204: return FMD_CMD_SET_SHUTDOWN_STATE;
	case 0x4300: return FMD_CMD_GET_POISON_LIST;
	case 0x4301: return FMD_CMD_INJECT_POISON;
	case 0x4302: return FMD_CMD_CLEAR_POISON;

	/* Persistent Memory Data-at-rest Security */
	case 0x4500: return FMD_CMD_GET_SECURITY_STATE;
	case 0x4501: return FMD_CMD_SET_PASSPHRASE;
	case 0x4502: return FMD_CMD_DISABLE_PASSPHRASE;
	case 0x4503: return FMD_CMD_UNLOCK;
	case 0x4504: return FMD_CMD_FREEZE_SECURITY_STATE;
	case 0x4505: return FMD_CMD_PASSPHRASE_SECURE_ERASE;

	default:
		return 0;
	}
}

uint64_t fmd_cmd_bit(uint16_t opcode)
{
	return opcode_to_cmd_bit(opcode);
}

/*
 * The limit of a component reached through one more Tunnel Management
 * Command (5300h) than @parent, whichever target of it the hop is to
 */
static uint16_t tunnelled_msg_limit(const struct fmd_component *parent)
{
	return fmd_path_msg_limit(fmd_cci_msg_limit(parent),
				  &FMD_PATH({ CXLMI_TUNNEL_HOP_PORT, 0 }));
}

/* A CEL entry is 4 bytes and there are 2^16 opcodes */
#define CEL_MAX_SIZE (4 * 65536)

/*
 * Get supported commands from Command Effects Log (CEL)
 *
 * Fetches the CEL from the device and converts the opcodes to a bitmask.
 * Returns 0 on success, -1 on error. On error, supported_cmds is set to
 * a reasonable default.
 *
 * @part, if not NULL, is given the Command Effect of Set Partition Info
 * (4101h) when the CEL was read whole and lists it, and is marked not
 * known otherwise: "all possible command effects for a given command
 * shall be reported by the device in the CEL" (CXL r4.0 Section
 * 8.2.10.5.2.1).
 *
 * @cel_pbr, if not NULL, is given the commands of the PBR command sets the
 * CEL lists (fmd_pbr_cel_bit()), and none if the CEL could not be read.
 */
static int get_supported_commands(struct fmd_ctx *ctx,
				  const struct fmd_component *comp,
				  struct cxlmi_tunnel_info *ti,
				  uint64_t *supported_cmds,
				  struct fmd_cel_effect *part,
				  uint16_t *cel_pbr)
{
	struct cxlmi_endpoint *ep = comp->ep;
	struct cxlmi_cmd_get_supported_logs_rsp *logs_rsp = NULL;
	struct cxlmi_cmd_get_log_cel_rsp *cel_rsp = NULL;
	struct cxlmi_cmd_get_log_req log_req;
	uint32_t cel_size = 0;
	uint32_t chunk;
	int num_entries;
	int rc;

	*supported_cmds = FMD_CMD_DEFAULT_MEMDEV;
	if (part)
		part->known = false;
	if (cel_pbr)
		memset(cel_pbr, 0, 4 * sizeof(*cel_pbr));

	/* Allocate buffer for supported logs response */
	/* the entry count is 16 bits and the device's to choose */
	logs_rsp = calloc(1, sizeof(*logs_rsp) +
			  UINT16_MAX * sizeof(logs_rsp->entries[0]));
	if (!logs_rsp)
		return -1;

	/* Get Supported Logs (0400h) */
	rc = cxlmi_cmd_get_supported_logs(ep, ti, logs_rsp, UINT16_MAX);
	if (rc) {
		fmd_dbg(ctx, "Get Supported Logs failed: %d", rc);
		goto out;
	}

	/* Find CEL in the supported logs list */
	for (int i = 0; i < logs_rsp->num_supported_log_entries; i++) {
		if (memcmp(logs_rsp->entries[i].uuid, cel_uuid, sizeof(cel_uuid)) == 0) {
			cel_size = logs_rsp->entries[i].log_size;
			break;
		}
	}

	/* whole entries only, and no more than there are opcodes */
	if (cel_size > CEL_MAX_SIZE)
		cel_size = CEL_MAX_SIZE;
	cel_size -= cel_size % sizeof(*cel_rsp);

	if (cel_size == 0) {
		fmd_dbg(ctx, "CEL not found in supported logs");
		rc = -1;
		goto out;
	}

	/* Allocate buffer for CEL entries */
	cel_rsp = calloc(1, cel_size);
	if (!cel_rsp) {
		rc = -1;
		goto out;
	}

	/* Get Log (0401h) - fetch CEL */
	/*
	 * Get Log returns Length bytes from Offset: read the CEL in parts
	 * that fit a response, a whole number of entries each.
	 */
	chunk = fmd_cci_msg_limit(comp);
	chunk -= chunk % sizeof(*cel_rsp);
	for (uint32_t off = 0; off < cel_size; off += chunk) {
		memset(&log_req, 0, sizeof(log_req));
		memcpy(log_req.uuid, cel_uuid, sizeof(cel_uuid));
		log_req.offset = off;
		log_req.length = cel_size - off < chunk ? cel_size - off : chunk;

		rc = cxlmi_cmd_get_log_cel(ep, ti, &log_req,
					   cel_rsp + off / sizeof(*cel_rsp));
		if (rc) {
			fmd_dbg(ctx, "Get Log (CEL) failed: %d", rc);
			goto out;
		}
	}

	/* Parse CEL entries and build supported_cmds bitmask */
	*supported_cmds = 0;
	num_entries = cel_size / sizeof(struct cxlmi_cmd_get_log_cel_rsp);
	for (int i = 0; i < num_entries; i++) {
		uint64_t bit = opcode_to_cmd_bit(cel_rsp[i].opcode);
		int pbr_bit = fmd_pbr_cel_bit(cel_rsp[i].opcode);

		*supported_cmds |= bit;
		if (cel_pbr && pbr_bit >= 0)
			cel_pbr[pbr_bit / 16] |= 1u << (pbr_bit % 16);
		if (part && cel_rsp[i].opcode == 0x4101) {
			part->known = true;
			part->effect = cel_rsp[i].command_effect;
		}

		fmd_dbg(ctx, "CEL[%d]: opcode=0x%04x effect=0x%04x%s",
			i, cel_rsp[i].opcode, cel_rsp[i].command_effect,
			bit ? "" : " (unmapped)");
	}

	fmd_dbg(ctx, "Supported commands: 0x%016" PRIx64, *supported_cmds);
	rc = 0;

out:
	free(logs_rsp);
	free(cel_rsp);
	return rc;
}

int fmd_cel_read_pbr(struct fmd_ctx *ctx, const struct fmd_component *comp,
		     struct cxlmi_tunnel_info *ti, uint16_t cel_pbr[4])
{
	uint64_t cmds;

	return get_supported_commands(ctx, comp, ti, &cmds, NULL, cel_pbr);
}

/* Forward declarations */
static int discovered_add(struct fmd_ctx *ctx, struct fmd_component *comp,
			  struct fmd_component *parent);

/*
 * Link status from the LTSSM State of Get Physical Port State and of Get
 * Head Info (CXL r4.0 Tables 7-21 and 7-64, same encoding). The Link State
 * Flags field next to it is not the link state: it holds lane reversal,
 * PERST#, PRSNT# and power control.
 */
static enum fmd_link_status ltssm_to_link_status(uint8_t ltssm)
{
	switch (ltssm) {
	case 0x04: /* L0 */
	case 0x05: /* L0s */
	case 0x06: /* L1 */
		return FMD_LINK_UP;
	case 0x01: /* Polling */
	case 0x02: /* Configuration */
	case 0x03: /* Recovery */
		return FMD_LINK_TRAINING;
	default:   /* Detect, L2, Disabled, Loopback, Hot Reset, reserved */
		return FMD_LINK_DOWN;
	}
}


/*
 * Get Health Info into @health, @valid saying whether it was read: what
 * was read before is not kept for a read that failed.
 */
static int read_health(struct cxlmi_endpoint *ep, struct cxlmi_tunnel_info *ti,
		       struct cxlmi_cmd_memdev_get_health_info_rsp *health,
		       bool *valid)
{
	struct cxlmi_cmd_memdev_get_health_info_rsp rsp = { 0 };
	int rc = cxlmi_cmd_memdev_get_health_info(ep, ti, &rsp);

	*valid = !rc;
	if (!rc)
		*health = rsp;
	return rc;
}

/*
 * Discover SLD - Simple memory device with single LD
 *
 * Commands: Get Supported Logs (0400h), Get Log/CEL (0401h),
 *           Memdev Identify (4000h), Get Partition Info (4100h),
 *           Get Health Info (4200h)
 *
 * An SLD is reached on an endpoint of its own, without tunneling: one on a
 * switch port cannot be reached through the switch (see
 * fmd_sld_behind_switch()), and is not discovered here.
 *
 * Its capacity is read before it is added under the root:
 * one whose Identify Memory Device fails for the moment is not added, and
 * is discovered again later (-EAGAIN). One that does not support it is
 * added, of unknown capacity (1). Returns 0 once it is added and read, and
 * a negative value when it is not added, @sld then freed.
 */
static int discover_sld(struct fmd_ctx *ctx, struct fmd_sld *sld)
{
	struct cxlmi_endpoint *ep;
	int rc;

	ep = sld->base.ep;
	if (!ep) {
		fmd_component_free(&sld->base);
		return -1;
	}

	/* Memdev Identify (4000h) - no tunneling for SLD */
	rc = cxlmi_cmd_memdev_identify(ep, CXLMI_NO_TUNNEL, &sld->memdev);
	if (rc && fmd_probe_result(rc) == FMD_PROBE_TRANSIENT) {
		fmd_warn(ctx, "%s: memdev identify failed for now (%d): "
			 "discovered later", sld->base.id, rc);
		fmd_component_free(&sld->base);
		return -EAGAIN;
	}
	if (discovered_add(ctx, &sld->base, NULL))
		return -1;
	if (rc) {
		fmd_warn(ctx, "%s: memdev identify failed: %d", sld->base.id, rc);
		return 1;
	}

	sld->memory_size = CXL_TO_BYTES(sld->memdev.total_capacity);
	sld->volatile_size = CXL_TO_BYTES(sld->memdev.volatile_capacity);
	sld->persistent_size = CXL_TO_BYTES(sld->memdev.persistent_capacity);

	/* Get supported commands from CEL */
	get_supported_commands(ctx, &sld->base, CXLMI_NO_TUNNEL, &sld->supported_cmds,
			       &sld->set_partition_effect, NULL);

	fmd_dbg(ctx, "%s: FW=%.16s total=%" PRIu64 "MB volatile=%" PRIu64 "MB persistent=%" PRIu64 "MB",
		sld->base.id, sld->memdev.fw_revision,
		(uint64_t)(sld->memory_size / (1024ULL * 1024)),
		(uint64_t)(sld->volatile_size / (1024ULL * 1024)),
		(uint64_t)(sld->persistent_size / (1024ULL * 1024)));

	/* Get Partition Info (4100h) - no tunneling for SLD */
	rc = cxlmi_cmd_memdev_get_partition_info(ep, CXLMI_NO_TUNNEL, &sld->partition);
	if (rc)
		fmd_dbg(ctx, "%s: get partition info failed: %d", sld->base.id, rc);

	/* Get Health Info (4200h) - no tunneling for SLD */
	rc = read_health(ep, CXLMI_NO_TUNNEL, &sld->health, &sld->health_valid);
	if (rc)
		fmd_warn(ctx, "%s: get health info failed: %d", sld->base.id, rc);

	return 0;
}


/*
 * Discover per-LD info using tunneled commands
 *
 * LDs always need tunneling (fmd_mld_ld_tunnel()):
 * - Direct-attached MLD: CXLMI_TUNNEL_MLD(ld)
 * - Switch-attached MLD: CXLMI_TUNNEL_SWITCH_MLD(port, ld), after the
 *   path to the switch
 *
 * Commands: Identify (0001h), Get Supported Logs (0400h), Get Log/CEL (0401h),
 *           Memdev Identify (4000h), Get Partition Info (4100h),
 *           Get Health Info (4200h)
 *
 * None is sent to an LD that has no path (fmd_ld_reachable()): it is known
 * as far as its MLD told of it.
 */
static void discover_ld(struct fmd_ctx *ctx, struct fmd_ld *ld,
			struct fmd_mld *mld)
{
	struct cxlmi_endpoint *ep;
	struct cxlmi_tunnel_info ti_buf, *ti;
	int rc;

	ep = mld->base.ep;
	if (!ep)
		return;

	/* Select tunnel based on MLD topology */
	if (!fmd_mld_ld_tunnel(mld, ld->ld_id, &ti_buf, &ti)) {
		fmd_info(ctx, "%s: LD%d is beyond the layers of tunnelling a "
			 "request may have: not read", mld->base.id, ld->ld_id);
		return;
	}

	/* Identify (0001h) */
	rc = cxlmi_cmd_identify(ep, ti, &ld->identify);
	if (rc)
		fmd_dbg(ctx, "%s: LD%d identify failed: %d",
			mld->base.id, ld->ld_id, rc);

	/* Get supported commands from CEL */
	get_supported_commands(ctx, &ld->base, ti, &ld->supported_cmds, NULL,
			       NULL);

	/* Memdev Identify (4000h) */
	rc = cxlmi_cmd_memdev_identify(ep, ti, &ld->memdev);
	if (rc)
		fmd_dbg(ctx, "%s: LD%d memdev identify failed: %d",
			mld->base.id, ld->ld_id, rc);

	/* Get Partition Info (4100h) */
	rc = cxlmi_cmd_memdev_get_partition_info(ep, ti, &ld->partition);
	if (rc)
		fmd_dbg(ctx, "%s: LD%d get partition info failed: %d",
			mld->base.id, ld->ld_id, rc);

	/* Get Health Info (4200h) */
	rc = read_health(ep, ti, &ld->health, &ld->health_valid);
	if (rc)
		fmd_warn(ctx, "%s: LD%d get health info failed: %d",
			mld->base.id, ld->ld_id, rc);

	fmd_dbg(ctx, "%s: LD%d memory=%" PRIu64 "MB health=%d media=%d",
		mld->base.id, ld->ld_id,
		(uint64_t)(ld->memory_size / (1024ULL * 1024)),
		ld->health.health_status, ld->health.media_status);
}

/*
 * Add @comp, discovered, under @parent (NULL: the root). An Id some
 * component has already is refused (fmd_topology_add()): logged, and
 * @comp freed (by fmd_topology_add()). Returns 0 or the error; the caller
 * is not to use @comp after an error.
 */
static int discovered_add(struct fmd_ctx *ctx, struct fmd_component *comp,
			  struct fmd_component *parent)
{
	char id[FMD_MAX_ID_LEN];
	int rc;

	snprintf(id, sizeof(id), "%s", comp->id);
	rc = fmd_topology_add(&ctx->topology, comp, parent);
	if (rc)
		fmd_err(ctx, "%s: not added: %s", id,
			rc == -EEXIST ? "a component has that ID already" : "error");
	return rc;
}

/*
 * Get QoS Control (5403h) of @mld, on @ep through @ti. One that fails for
 * the moment (enum fmd_probe) is not the device saying that nothing is
 * enabled: it is marked unread, and read again (fmd_mld_qos_refresh()).
 * Any other failure is the device's answer, and is not asked again.
 */
static void mld_qos_control_read(struct fmd_ctx *ctx, struct fmd_mld *mld,
				 struct cxlmi_endpoint *ep,
				 struct cxlmi_tunnel_info *ti)
{
	struct cxlmi_cmd_fmapi_get_qos_control_rsp qos_ctrl = {0};
	int rc = cxlmi_cmd_fmapi_get_qos_control(ep, ti, &qos_ctrl);

	mld->qos_control_unread = rc &&
				  fmd_probe_result(rc) == FMD_PROBE_TRANSIENT;
	if (rc) {
		fmd_dbg(ctx, "%s: get qos control failed: %d%s", mld->base.id,
			rc, mld->qos_control_unread ? ": read again later" : "");
		return;
	}

	/* Table 7-52, all of it */
	mld->qos_control.enabled = qos_ctrl.qos_telemetry_control & 0x01;
	mld->qos_control.temp_throughput_reduction_enabled =
		qos_ctrl.qos_telemetry_control & 0x02;
	mld->qos_control.egress_moderate_pct = qos_ctrl.egress_moderate_percentage;
	mld->qos_control.egress_severe_pct = qos_ctrl.egress_severe_percentage;
	mld->qos_control.backpressure_sample_interval = qos_ctrl.backpressure_sample_interval;
	mld->qos_control.reqcmp_basis = qos_ctrl.recmpbasis;
	mld->qos_control.completion_collection_interval =
		qos_ctrl.completion_collection_interval;
}

/*
 * Get QoS Allocated BW (5406h), or Get QoS BW Limit (5408h) if @limit, of
 * the first @nld LDs of @mld, on @ep through @ti: the fraction of each in
 * @frac, which has room for FMD_MAX_LD_COUNT. Returns how many the device
 * listed, 0 for a failure that is its answer, and -EAGAIN when they could
 * not be read for the moment (enum fmd_probe) or there was no memory for
 * the response: nothing is then known of them, and they are to be read
 * again.
 */
static int mld_qos_bw_read(struct fmd_ctx *ctx, struct fmd_mld *mld,
			   struct cxlmi_endpoint *ep,
			   struct cxlmi_tunnel_info *ti, uint8_t nld,
			   bool limit, uint8_t *frac)
{
	/* the two responses are one layout: a count, then a byte for each LD */
	union {
		struct cxlmi_cmd_fmapi_get_qos_allocated_bw_rsp alloc;
		struct cxlmi_cmd_fmapi_get_qos_bw_limit_rsp limit;
	} *rsp;
	const char *name = limit ? "bw limit" : "allocated bw";
	int rc, n;

	if (nld > FMD_MAX_LD_COUNT)
		nld = FMD_MAX_LD_COUNT;
	rsp = calloc(1, sizeof(*rsp) + FMD_CCI_LIST_MAX * sizeof(uint8_t));
	if (!rsp) {
		fmd_warn(ctx, "%s: out of memory for get qos %s: read again "
			 "later", mld->base.id, name);
		return -EAGAIN;
	}

	if (limit) {
		struct cxlmi_cmd_fmapi_get_qos_bw_limit_req req = {
			.number_ld = nld,
			.start_ld_id = 0
		};

		rc = cxlmi_cmd_fmapi_get_qos_bw_limit(ep, ti, &req, &rsp->limit);
		FMD_CCI_LIST_CLAMP(rsp->limit.number_ld, nld);
		n = rsp->limit.number_ld;
		memcpy(frac, rsp->limit.qos_limit_fraction, n);
	} else {
		struct cxlmi_cmd_fmapi_get_qos_allocated_bw_req req = {
			.number_ld = nld,
			.start_ld_id = 0
		};

		rc = cxlmi_cmd_fmapi_get_qos_allocated_bw(ep, ti, &req, &rsp->alloc);
		FMD_CCI_LIST_CLAMP(rsp->alloc.number_ld, nld);
		n = rsp->alloc.number_ld;
		memcpy(frac, rsp->alloc.qos_allocation_fraction, n);
	}
	free(rsp);

	if (rc) {
		bool again = fmd_probe_result(rc) == FMD_PROBE_TRANSIENT;

		fmd_dbg(ctx, "%s: get qos %s failed: %d%s", mld->base.id, name,
			rc, again ? ": read again later" : "");
		return again ? -EAGAIN : 0;
	}
	return n;
}

/*
 * Discover MLD - Complex memory device with multiple LDs
 *
 * Commands: Get LD Info (5400h), Get LD Allocations (5401h),
 *           Get QoS Control (5403h), Get QoS Status (5405h),
 *           Get QoS Allocated BW (5406h), Get QoS BW Limit (5408h),
 *           Per-LD: tunneled Memdev Identify, Partition Info, Health Info
 *
 * Get LD Info and Get LD Allocations, which say what LDs it has and of
 * what size, are read before it is added under @parent (NULL: the root):
 * if either fails for the moment (enum fmd_probe), or the granularity is
 * reserved, it is not added, and -EAGAIN says to discover it again later.
 * One that does not support them is added as far as it is known. Returns
 * 0 once it is added and read, 1 if it is added without its LDs, and a
 * negative value when it is not added, @mld then freed. The other
 * commands do not keep it from being added.
 *
 * -ENOMEM is as -EAGAIN, without the count of tries: there was no memory
 * for it or for one of its LDs, which says nothing of the device. It is
 * not added, or is removed again: an MLD is not kept with fewer LDs than
 * it reported.
 *
 * Get QoS Control, Get QoS Allocated BW and Get QoS BW Limit that could
 * not be read for the moment are marked unread, and read again by
 * fmd_mld_qos_refresh().
 */
static int discover_mld(struct fmd_ctx *ctx, struct fmd_mld *mld,
			struct fmd_component *parent)
{
	struct cxlmi_cmd_fmapi_get_ld_info_rsp ld_info = {0};
	struct cxlmi_cmd_fmapi_get_ld_allocations_req alloc_req;
	struct cxlmi_cmd_fmapi_get_ld_allocations_rsp *alloc_rsp = NULL;
	struct cxlmi_cmd_fmapi_get_qos_status_rsp qos_status = {0};
	uint8_t alloc_bw[FMD_MAX_LD_COUNT], limit_bw[FMD_MAX_LD_COUNT];
	int nalloc_bw, nlimit_bw;
	struct cxlmi_endpoint *ep;
	struct cxlmi_tunnel_info ti_buf, *ti;
	size_t rsp_size;
	uint64_t granularity = CXL_CAPACITY_UNIT; /* until 5401h says otherwise */
	uint64_t ld_bytes[FMD_MAX_LD_COUNT];	/* allocation of each LD */
	uint8_t nld, nalloc = 0;
	bool transient = false;
	int rc;
	int i;

	ep = mld->base.ep;
	if (!ep) {
		fmd_component_free(&mld->base);
		return -1;
	}

	/*
	 * MLD component commands: tunnel through switch if behind one. It is
	 * not under its port yet, so the path is the port's.
	 */
	if (parent) {
		struct fmd_path path;

		if (!fmd_port_dev_path(fmd_to_port(parent), &path)) {
			fmd_component_free(&mld->base);
			return -1;
		}
		ti = fmd_path_tunnel(&path, &ti_buf);
	} else {
		ti = CXLMI_NO_TUNNEL;
	}

	/* Get LD Info (5400h) */
	rc = cxlmi_cmd_fmapi_get_ld_info(ep, ti, &ld_info);
	if (rc && fmd_probe_result(rc) == FMD_PROBE_TRANSIENT) {
		fmd_warn(ctx, "%s: get ld info failed for now (%d): discovered "
			 "later", mld->base.id, rc);
		fmd_component_free(&mld->base);
		return -EAGAIN;
	}
	if (rc) {
		/* it will not say: an MLD whose LDs are not known */
		fmd_warn(ctx, "%s: get ld info failed: %d, its LDs not known",
			 mld->base.id, rc);
		mld->ld_info_unread = true;
		return discovered_add(ctx, &mld->base, parent) ? -1 : 1;
	}

	/*
	 * LD Count is the "number of logical devices supported" (Table
	 * 7-46). How many of them exist is the Number of LDs "enabled in the
	 * device" of Get LD Allocations (Table 7-48), read below; until then
	 * every supported LD is taken to.
	 */
	mld->max_ld_count = ld_info.ld_count < FMD_MAX_LD_COUNT ?
			    ld_info.ld_count : FMD_MAX_LD_COUNT;
	mld->ld_count = mld->max_ld_count;
	mld->qos_telemetry_capability = ld_info.qos_telemetry_capability;
	mld->memory_granularity = 1; /* 256 MB, until 5401h says otherwise */

	/*
	 * Memory Size: "Total device memory capacity" (Table 7-46), what
	 * the domain is, of which the LD allocations read below are part.
	 * The table gives no unit: bytes is cxl-fmd's reading, as libcxlmi
	 * passes the field on as it is. 0 tells nothing.
	 */
	mld->pool_capacity = ld_info.memory_size;
	mld->pool_capacity_valid = ld_info.memory_size != 0;

	/* Get LD Allocations (5401h) */
	nld = mld->ld_count;

	rsp_size = sizeof(struct cxlmi_cmd_fmapi_get_ld_allocations_rsp) +
		   FMD_CCI_LIST_MAX * sizeof(struct cxlmi_cmd_fmapi_ld_allocations_list);
	alloc_rsp = calloc(1, rsp_size);
	if (!alloc_rsp) {
		fmd_warn(ctx, "%s: failed to allocate LD allocations buffer", mld->base.id);
		fmd_component_free(&mld->base);
		return -ENOMEM;
	}

	/*
	 * As many LDs at a time as fit a response, from Start LD ID on. The
	 * device returns min(limit, LDs enabled), so no more is asked for
	 * than there are: the first request is for one LD, whose response
	 * says how many are enabled. 16 LDs do not fit the 256 bytes every
	 * CCI supports.
	 */
	while (nalloc < nld) {
		uint8_t want = nalloc ? fmd_cci_list_fit(&mld->base, 4, 16,
							 nld - nalloc) : 1;

		alloc_req.start_ld_id = nalloc;
		alloc_req.ld_allocation_list_limit = want;
		memset(alloc_rsp, 0, rsp_size);

		rc = cxlmi_cmd_fmapi_get_ld_allocations(ep, ti, &alloc_req, alloc_rsp);
		/* a device that does that does it again: LD sizes unknown */
		if (fmd_list_overrun(ctx, mld->base.id, 0x5401,
				     "Get LD Allocations", "LD allocations", rc))
			break;
		if (rc) {
			transient = fmd_probe_result(rc) == FMD_PROBE_TRANSIENT;
			fmd_warn(ctx, "%s: get ld allocations failed: %d%s",
				 mld->base.id, rc, transient ?
				 ": discovered later" : ", LD sizes unknown");
			break;
		}
		if (alloc_rsp->memory_granularity > 2) {
			/* without the unit, the multipliers mean nothing */
			fmd_warn(ctx, "%s: reserved memory granularity %d, LD sizes "
				 "unknown: discovered later", mld->base.id,
				 alloc_rsp->memory_granularity);
			transient = true;
			break;
		}

		/*
		 * Memory Granularity: 0h = 256 MB, 1h = 512 MB, 2h = 1 GB
		 * (CXL r4.0 Table 7-48). Kept as a count of 256 MB units,
		 * which is what Set LD Allocations converts with.
		 */
		mld->memory_granularity = 1 << alloc_rsp->memory_granularity;
		granularity = mld->memory_granularity * CXL_CAPACITY_UNIT;

		/* Number of LDs: those enabled, of the ones supported */
		if (nalloc == 0 && alloc_rsp->number_ld < nld) {
			nld = alloc_rsp->number_ld;
			mld->ld_count = nld;
		}

		FMD_CCI_LIST_CLAMP(alloc_rsp->ld_allocation_list_len, want);
		if (alloc_rsp->ld_allocation_list_len == 0)
			break;
		for (i = 0; i < alloc_rsp->ld_allocation_list_len; i++) {
			struct cxlmi_cmd_fmapi_ld_allocations_list *a =
				&alloc_rsp->ld_allocation_list[i];

			/* 8-byte multipliers: a size past 64 bits is none */
			if (__builtin_add_overflow(a->range_1_allocation_mult,
						   a->range_2_allocation_mult,
						   &ld_bytes[nalloc]) ||
			    __builtin_mul_overflow(ld_bytes[nalloc], granularity,
						   &ld_bytes[nalloc])) {
				fmd_warn(ctx, "%s: LD %d allocation does not fit in "
					 "64 bits: taken to be 0", mld->base.id, nalloc);
				ld_bytes[nalloc] = 0;
			}
			nalloc++;
		}
	}
	free(alloc_rsp);

	/*
	 * The LDs and their sizes are what the device is: one whose
	 * allocations cannot be read for the moment is not added, as one
	 * with LDs of no memory, and is discovered again later. One that
	 * does not support Get LD Allocations is added, its LDs of unknown
	 * size, as nothing will change that.
	 */
	if (transient) {
		fmd_component_free(&mld->base);
		return -EAGAIN;
	}
	if (discovered_add(ctx, &mld->base, parent))
		return -1;

	fmd_info(ctx, "%s: MLD with %d logical devices of %d supported",
		 mld->base.id, mld->ld_count, mld->max_ld_count);

	/* Get QoS Control (5403h) */
	mld_qos_control_read(ctx, mld, ep, ti);

	/* Get QoS Status (5405h) */
	rc = cxlmi_cmd_fmapi_get_qos_status(ep, ti, &qos_status);
	if (rc == 0) {
		mld->qos_status.backpressure_avg_valid = true;
		mld->qos_status.backpressure_avg_pct = qos_status.backpressure_avg_percentage;
	}

	/* Get QoS Allocated BW (5406h) and BW Limit (5408h) */
	nalloc_bw = mld_qos_bw_read(ctx, mld, ep, ti, nld, false, alloc_bw);
	nlimit_bw = mld_qos_bw_read(ctx, mld, ep, ti, nld, true, limit_bw);

	/* Create LD children */
	for (i = 0; i < mld->ld_count && i < FMD_MAX_LD_COUNT; i++) {
		char ld_id_str[128];
		struct fmd_ld *ld;

		(void)snprintf(ld_id_str, sizeof(ld_id_str), "%.50s_ld%d", mld->base.id, i);

		/*
		 * The LDs it has are what it reported: without one of them
		 * it is not that device, and is not kept as one of fewer.
		 * It goes, to be discovered again whole.
		 */
		ld = fmd_ld_create(ld_id_str, i);
		if (!ld) {
			fmd_err(ctx, "%s: out of memory for LD %d: not added, "
				"discovered again later", mld->base.id, i);
			fmd_topology_remove(&ctx->topology, &mld->base);
			return -ENOMEM;
		}
		ld->base.msg_limit = tunnelled_msg_limit(&mld->base);

		/* Memory size from allocations */
		if (i < nalloc)
			ld->memory_size = ld_bytes[i];

		/* QoS from bandwidth responses: a fraction not read is not 0 */
		if (nalloc_bw < 0)
			ld->qos_allocated_bw_unread = true;
		else if (i < nalloc_bw)
			ld->qos_allocated_bw = alloc_bw[i];
		if (nlimit_bw < 0)
			ld->qos_limit_bw_unread = true;
		else if (i < nlimit_bw)
			ld->qos_limit_bw = limit_bw[i];

		/* Add to topology */
		if (discovered_add(ctx, &ld->base, &mld->base))
			continue;

		/* Discover per-LD info via tunneled commands */
		discover_ld(ctx, ld, mld);
	}

	return 0;
}

void fmd_mld_qos_refresh(struct fmd_ctx *ctx, struct fmd_mld *mld)
{
	uint8_t frac[FMD_MAX_LD_COUNT];
	struct cxlmi_tunnel_info *ti, ti_buf;
	struct fmd_component *child;
	uint8_t nld = mld->ld_count < FMD_MAX_LD_COUNT ? mld->ld_count :
							 FMD_MAX_LD_COUNT;

	if (!mld->base.ep || !fmd_mld_tunnel(mld, &ti_buf, &ti))
		return;

	if (mld->qos_control_unread)
		mld_qos_control_read(ctx, mld, mld->base.ep, ti);

	for (int limit = 0; limit < 2; limit++) {
		bool unread = false;
		int n;

		fmd_for_each_child_type(&mld->base, child, FMD_COMPONENT_LD) {
			const struct fmd_ld *ld = fmd_to_ld(child);

			unread |= limit ? ld->qos_limit_bw_unread :
					  ld->qos_allocated_bw_unread;
		}
		if (!unread)
			continue;
		n = mld_qos_bw_read(ctx, mld, mld->base.ep, ti, nld, limit, frac);
		if (n < 0)
			continue;	/* unread still */
		fmd_for_each_child_type(&mld->base, child, FMD_COMPONENT_LD) {
			struct fmd_ld *ld = fmd_to_ld(child);

			if (limit) {
				ld->qos_limit_bw_unread = false;
				if (ld->ld_id < n)
					ld->qos_limit_bw = frac[ld->ld_id];
			} else {
				ld->qos_allocated_bw_unread = false;
				if (ld->ld_id < n)
					ld->qos_allocated_bw = frac[ld->ld_id];
			}
		}
	}
}


/*
 * The LD Map of Get Multi-Headed Info (5500h) into @map, one entry for each
 * pool LD: "Port number of the head to which each LD is assigned, starting
 * at Start LD ID" (CXL r4.0 Table 7-61). @rsp is the device's answer to a
 * request from LD 0 for @asked entries; the rest is asked for a page at a
 * time from Start LD ID (Table 7-60), as many entries as fit a response:
 * of the 255 LDs a pool can have, 248 fit the 256 bytes every CCI
 * supports. "LD Map Length = Min (LD Map List Limit, (Number of LDs – Start
 * LD ID))." Returns whether all Number of LDs entries were read, *@nread
 * being how many were; a page that fails, starts elsewhere, is empty, or
 * reports another Number of LDs ends the read.
 */
static bool read_ld_map(struct fmd_ctx *ctx, struct fmd_mhd *mhd,
			struct cxlmi_endpoint *ep,
			struct cxlmi_cmd_fmapi_get_multiheaded_info_rsp *rsp,
			size_t rsp_size, unsigned int asked, uint8_t *map,
			int *nread)
{
	struct cxlmi_cmd_fmapi_get_multiheaded_info_req req = { 0 };
	int nlds = rsp->num_lds, got = 0;

	for (;;) {
		int len = rsp->ld_map_len;

		if (rsp->start_ld_id != got) {
			fmd_warn(ctx, "%s: LD Map from LD %d asked for, from LD %d "
				 "returned", mhd->base.id, got, rsp->start_ld_id);
			break;
		}
		if (len > (int)asked)
			len = asked;
		if (len > nlds - got)
			len = nlds - got;
		if (len <= 0 && got < nlds) {
			fmd_warn(ctx, "%s: no LD Map entry from LD %d, of %d LDs",
				 mhd->base.id, got, nlds);
			break;
		}
		memcpy(map + got, rsp->ld_map, len);
		got += len;
		if (got >= nlds)
			break;

		asked = fmd_cci_list_fit(&mhd->base, 8, 1, nlds - got);
		req.start_ld_id = got;
		req.ld_map_list_limit = asked;
		memset(rsp, 0, rsp_size);
		if (cxlmi_cmd_fmapi_get_multiheaded_info(ep, CXLMI_NO_TUNNEL,
							  &req, rsp)) {
			fmd_warn(ctx, "%s: get multiheaded info from LD %d failed",
				 mhd->base.id, got);
			break;
		}
		if (rsp->num_lds != nlds) {
			fmd_warn(ctx, "%s: %d LDs, then %d, while the LD Map was "
				 "read", mhd->base.id, nlds, rsp->num_lds);
			break;
		}
	}
	*nread = got;
	if (got < nlds)
		fmd_warn(ctx, "%s: %d of the LD Map's %d entries read: what each "
			 "head presents is not known", mhd->base.id, got, nlds);
	return got >= nlds;
}

/* Index of the head of @nheads whose Port Number @port_num is, 0xFF if none */
static uint8_t ld_map_head(const uint8_t *head_port, int nheads, uint8_t port_num)
{
	for (int h = 0; h < nheads; h++) {
		if (head_port[h] == port_num)
			return h;
	}
	return 0xFF;
}

/*
 * Discover MHD - Multi-Headed Device with multiple CXL upstream ports
 *
 * Commands: Get Multi-Headed Info (5500h), Get Head Info (5501h),
 *           Per-LD discovery similar to MLD
 *
 * Get Multi-Headed Info, which says what heads and LDs it has, is read
 * before it is added under the root: if it fails for the
 * moment (enum fmd_probe) the device is not added, and -EAGAIN says to
 * discover it again later. @replaces, if not NULL, is the component the
 * device was known as until now, under the same ID: it is removed when
 * @mhd is added, and is left as it is when @mhd is not.
 * Returns 0 once it is added and read, 1 if it is added but could not be
 * read whole, and a negative value when it is not added, @mhd then freed.
 * -ENOMEM: there was no memory for it, its heads or its pool LDs, which
 * says nothing of the device. It is not added, or is removed again, to be
 * discovered again later: it is not kept with fewer heads or LDs than it
 * reported. @replaces may be gone by then.
 */
static int discover_mhd(struct fmd_ctx *ctx, struct fmd_mhd *mhd,
			struct fmd_component *replaces)
{
	struct cxlmi_cmd_fmapi_get_multiheaded_info_req mh_req = {0};
	struct cxlmi_cmd_fmapi_get_multiheaded_info_rsp *mh_rsp = NULL;
	struct cxlmi_cmd_fmapi_get_head_info_req head_req = {0};
	struct cxlmi_cmd_fmapi_get_head_info_rsp *head_rsp = NULL;
	struct cxlmi_cmd_fmapi_get_ld_info_rsp ld_info = { 0 };
	struct cxlmi_endpoint *ep, *pool_ep;
	struct cxlmi_tunnel_info *ti, pool_tbuf;
	size_t mh_rsp_size;
	size_t head_rsp_size;
	uint8_t head_port[FMD_MAX_HEADS];	/* Port Number of each head */
	uint8_t ld_map[FMD_CCI_LIST_MAX];	/* the LD Map, of up to 255 LDs */
	int per_head[FMD_MAX_HEADS] = { 0 };	/* LDs the map gives each head */
	int nhead_ports = 0, mapped = 0;
	unsigned int asked;
	bool overrun;
	int rc;
	int i;

	ep = mhd->base.ep;
	if (!ep) {
		fmd_component_free(&mhd->base);
		return -1;
	}

	/*
	 * Get Multi-Headed Info (5500h): the LD Map from LD 0, as much of it
	 * as fits a response (read_ld_map() asks for the rest)
	 */
	asked = fmd_cci_list_fit(&mhd->base, 8, 1, FMD_CCI_LIST_MAX);
	mh_req.start_ld_id = 0;
	mh_req.ld_map_list_limit = asked;

	mh_rsp_size = sizeof(struct cxlmi_cmd_fmapi_get_multiheaded_info_rsp) +
		      FMD_CCI_LIST_MAX;
	mh_rsp = calloc(1, mh_rsp_size);
	if (!mh_rsp) {
		fmd_component_free(&mhd->base);
		return -ENOMEM;
	}

	/*
	 * its heads and LDs: without them for the moment it is not added. A
	 * response that lists more of the LD Map than was asked for still
	 * says how many there are (libcxlmi keeps Number of LDs and Number
	 * of Heads): the map is not known, where each LD is either.
	 */
	rc = cxlmi_cmd_fmapi_get_multiheaded_info(ep, CXLMI_NO_TUNNEL, &mh_req, mh_rsp);
	overrun = fmd_list_overrun(ctx, mhd->base.id, 0x5500,
				   "Get Multi-Headed Info", "LD Map entries", rc);
	if (rc && !overrun && fmd_probe_result(rc) == FMD_PROBE_TRANSIENT) {
		fmd_warn(ctx, "%s: get multiheaded info failed for now (%d): "
			 "discovered later", mhd->base.id, rc);
		free(mh_rsp);
		fmd_component_free(&mhd->base);
		return -EAGAIN;
	}
	if (replaces) {
		struct fmd_component *was_on = replaces->parent;

		fmd_info(ctx, "%s: was taken for a device of one head: it is "
			 "a Multi-Headed device", mhd->base.id);
		fmd_topology_remove(&ctx->topology, replaces);
		/* no vPPB points at what has gone */
		if (was_on && was_on->type == FMD_COMPONENT_PORT && was_on->parent)
			fmd_switch_resolve_vppb_bindings(&ctx->topology,
							 fmd_to_switch(was_on->parent));
	}
	if (discovered_add(ctx, &mhd->base, NULL)) {
		free(mh_rsp);
		return -1;
	}
	if (rc && !overrun) {
		fmd_warn(ctx, "%s: get multiheaded info failed: %d", mhd->base.id, rc);
		free(mh_rsp);
		return 1;
	}
	/* answered with no tunnel: the LD Pool CCI (enum fmd_cci_role) */
	fmd_mhd_add_route(mhd, ep, NULL, FMD_CCI_POOL, -1,
			  mhd->base.msg_limit);

	/*
	 * Get LD Info (5400h) on the LD Pool CCI: its Memory Size is the
	 * "Total device memory capacity" (Table 7-46), read as for an MLD.
	 * Only the Multi-Headed command set is "required on the LD Pool CCI"
	 * (Section 7.6.7.5); a device that does not answer has its domain
	 * as large as the allocations of its pool LDs, which is no more than
	 * what it has (cxl-fmd's choice).
	 */
	if (!fmd_mhd_pool_route(mhd, &pool_ep, &ti, &pool_tbuf) &&
	    !cxlmi_cmd_fmapi_get_ld_info(pool_ep, ti, &ld_info) &&
	    ld_info.memory_size) {
		mhd->pool_capacity = ld_info.memory_size;
		mhd->pool_capacity_valid = true;
	} else {
		fmd_warn(ctx, "%s: no Memory Size from Get LD Info on the "
			 "LD Pool CCI: the domain is the pool LDs' "
			 "allocations", mhd->base.id);
	}

	mhd->num_heads = mh_rsp->num_heads;
	mhd->total_lds = mh_rsp->num_lds;
	mhd->max_lds = mh_rsp->num_lds;

	/* the whole map, kept LDs or not: what each head presents needs it */
	mhd->ld_map_complete = !overrun &&
			       read_ld_map(ctx, mhd, ep, mh_rsp, mh_rsp_size,
					   asked, ld_map, &mapped);

	fmd_info(ctx, "%s: MHD with %d heads, %d LDs in pool",
		 mhd->base.id, mhd->num_heads, mhd->total_lds);

	/* the specification sets no such limit: these are cxl-fmd's own */
	if (mhd->num_heads > FMD_MAX_HEADS || mhd->total_lds > FMD_MAX_LD_POOL)
		fmd_warn(ctx, "%s: only the first %d heads and %d pool LDs are "
			 "kept, of %d and %d: the device is only partly managed",
			 mhd->base.id, FMD_MAX_HEADS, FMD_MAX_LD_POOL,
			 mhd->num_heads, mhd->total_lds);

	/* Get Head Info (5501h) for all heads */
	/* no more heads than are kept: 8 blocks fit any response */
	head_req.start_head = 0;
	head_req.num_heads = mhd->num_heads < FMD_MAX_HEADS ?
			     mhd->num_heads : FMD_MAX_HEADS;

	head_rsp_size = sizeof(struct cxlmi_cmd_fmapi_get_head_info_rsp) +
			FMD_CCI_LIST_MAX * sizeof(struct cxlmi_cmd_fmapi_get_head_info_blkfmt);
	head_rsp = calloc(1, head_rsp_size);
	if (!head_rsp)
		goto nomem;

	rc = cxlmi_cmd_fmapi_get_head_info(ep, CXLMI_NO_TUNNEL, &head_req, head_rsp);
	if (rc) {
		fmd_warn(ctx, "%s: get head info failed: %d", mhd->base.id, rc);
		/* Continue without head details */
		head_rsp->num_heads = 0;
	}
	FMD_CCI_LIST_CLAMP(head_rsp->num_heads, head_req.num_heads);

	/* Create head children */
	for (i = 0; i < mhd->num_heads && i < FMD_MAX_HEADS; i++) {
		char head_id_str[FMD_MAX_ID_LEN];
		struct fmd_head *head;

		(void)snprintf(head_id_str, sizeof(head_id_str), "%.50s_head%d",
			       mhd->base.id, i);

		head = fmd_head_create(head_id_str, i);
		if (!head)
			goto nomem;

		head->state = FMD_HEAD_ENABLED;

		/* Fill from head info response if available */
		if (i < head_rsp->num_heads) {
			struct cxlmi_cmd_fmapi_get_head_info_blkfmt *hi =
				&head_rsp->head_info_list[i];

			head->port_number = hi->port_num;
			head->port_number_valid = true;
			head_port[i] = hi->port_num;
			nhead_ports = i + 1;
			/*
			 * "Bits[5:0]" of their bytes, "Bits[7:6]: Reserved"
			 * (CXL r4.0 Table 7-64), as the ports' (Table 7-21)
			 */
			head->max_link_width = hi->max_link_width &
					       CXLMI_LINK_FIELD_MASK;
			head->negotiated_link_width = hi->negotiated_link_width &
						      CXLMI_LINK_FIELD_MASK;

			/* A head whose link is not up is not in use */
			if (ltssm_to_link_status(hi->ltssm_state) != FMD_LINK_UP)
				head->state = FMD_HEAD_DISABLED;
		}

		if (discovered_add(ctx, &head->base, &mhd->base))
			continue;

		fmd_dbg(ctx, "%s: head %d link_width=%d state=%d",
			mhd->base.id, i, head->negotiated_link_width, head->state);
	}

	/*
	 * Create LD pool children and map them to heads.
	 * ld_map[i] is the Port Number of the head pool LD i is assigned
	 * to, 0xFF for none (see below).
	 */
	for (i = 0; i < mhd->total_lds && i < FMD_MAX_LD_POOL; i++) {
		char ld_id_str[FMD_MAX_ID_LEN];
		struct fmd_ld *ld;
		uint8_t binding_point = 0xFF;

		(void)snprintf(ld_id_str, sizeof(ld_id_str), "%.50s_ld%d",
			       mhd->base.id, i);

		ld = fmd_ld_create(ld_id_str, i);
		if (!ld)
			goto nomem;

		/*
		 * The LD Map gives the port number of the head an LD is
		 * assigned to, FFh for none. The head with that Port Number
		 * in Get Head Info is the one: without the port numbers the
		 * LD cannot be placed, and is left unassigned.
		 */
		if (i < mapped && ld_map[i] != 0xFF) {
			binding_point = ld_map_head(head_port, nhead_ports,
						    ld_map[i]);
			if (binding_point == 0xFF)
				fmd_warn(ctx, "%s: pool LD %d is on port %d, "
					 "which is no head of the device",
					 mhd->base.id, i, ld_map[i]);
		}

		ld->binding_point_id = binding_point;
		/*
		 * Which LD-ID the head gives it is not reported: "The MH-MLD
		 * maps the LD-IDs received at a head to the device-wide LD
		 * index in the MH-MLD's LD pool" (Section 2.5.1), and Get
		 * Multi-Headed Info gives only the head (Table 7-61).
		 */
		ld->visible_ld_id = FMD_LD_NONE;
		ld->base.msg_limit = tunnelled_msg_limit(&mhd->base);

		if (discovered_add(ctx, &ld->base, &mhd->base))
			continue;

		/*
		 * The LD Pool CCI tunnels "management commands to all LDs
		 * within the device" (Section 2.5). Each LD is a Type 3
		 * device: Identify Memory Device gives its capacity.
		 */
		rc = cxlmi_cmd_memdev_identify(ep, CXLMI_TUNNEL_MLD(i), &ld->memdev);
		if (rc)
			fmd_dbg(ctx, "%s: pool LD %d memdev identify failed: %d",
				mhd->base.id, i, rc);
		else
			ld->memory_size = CXL_TO_BYTES(ld->memdev.total_capacity);

		/* and its partitioning and health, as for the LD of an MLD */
		rc = cxlmi_cmd_memdev_get_partition_info(ep, CXLMI_TUNNEL_MLD(i),
							 &ld->partition);
		if (rc)
			fmd_dbg(ctx, "%s: pool LD %d get partition info failed: %d",
				mhd->base.id, i, rc);
		rc = read_health(ep, CXLMI_TUNNEL_MLD(i), &ld->health,
				 &ld->health_valid);
		if (rc)
			fmd_warn(ctx, "%s: pool LD %d get health info failed: %d",
				mhd->base.id, i, rc);

		fmd_dbg(ctx, "%s: pool LD %d bound to head %d",
			mhd->base.id, i,
			binding_point == 0xFF ? -1 : binding_point);
	}

	/*
	 * What each head presents: "A head with one LD mapped shall present
	 * itself as an SLD and a head with more than one LD mapped shall
	 * present itself as an MLD" (CXL r4.0 Section 2.5). The LDs are
	 * counted over the whole LD Map, those past the LDs kept included.
	 * Without the whole map, or the head's Port Number, which is what the
	 * map names it by, the count is not known, and neither is what the
	 * head presents. "A head ... shall have at least one and no more than
	 * 16 LDs mapped": one with none is not known either. An entry whose
	 * port is no head's is of a head not kept, or of one whose Port
	 * Number was not read, which is unknown already.
	 */
	for (i = 0; i < mapped; i++) {
		uint8_t h = ld_map[i] == 0xFF ? 0xFF :
			    ld_map_head(head_port, nhead_ports, ld_map[i]);

		if (h != 0xFF)
			per_head[h]++;
	}
	for (i = 0; i < mhd->num_heads && i < FMD_MAX_HEADS; i++) {
		struct fmd_head *head = fmd_mhd_find_head(mhd, i);

		if (!head)
			continue;
		head->ld_count = per_head[i];
		if (!mhd->ld_map_complete || !head->port_number_valid ||
		    per_head[i] == 0)
			head->presentation = FMD_HEAD_UNKNOWN;
		else
			head->presentation = per_head[i] > 1 ? FMD_HEAD_MLD :
							       FMD_HEAD_SLD;

		fmd_dbg(ctx, "%s: head %d has %d LDs, presents as %s",
			mhd->base.id, i, per_head[i],
			fmd_head_presentation_name(head->presentation));
	}

	free(mh_rsp);
	free(head_rsp);

	return 0;

nomem:
	/* its heads and pool LDs are what it reported, not those there was
	 * memory for */
	fmd_err(ctx, "%s: out of memory for its heads and LDs: not added, "
		"discovered again later", mhd->base.id);
	free(mh_rsp);
	free(head_rsp);
	fmd_topology_remove(&ctx->topology, &mhd->base);
	return -ENOMEM;
}


/*
 * Which head of @mhd the FM-owned LD of a head is of, when one is found by
 * the device's serial number: -1 if that cannot be told. Nothing it answers
 * says (Identify gives the device's serial number, Get LD Info the LDs of
 * its head, Section 2.5.1). A head with an FM-owned LD presents an MLD: "a
 * head with more than one LD mapped shall present itself as an MLD"
 * (Section 2.5), and an SLD has none, as Get LD Info "is prohibited for an
 * SLD" (Table 8-397). So it is taken to be the one head that presents an
 * MLD, has its link up, and is not placed on a switch port, if there is
 * only one (cxl-fmd's inference). With two or more, none is, nor when
 * what a head presents is not known (FMD_HEAD_UNKNOWN), or a head is not
 * kept: that head could be another that presents an MLD. Another route to
 * the same head does not take it: one head's FM-owned LD can be reached on
 * an endpoint of its own and through a switch.
 */
static int fmld_route_head(struct fmd_mhd *mhd)
{
	struct fmd_component *child;
	int found = -1;

	if (mhd->num_heads > FMD_MAX_HEADS)
		return -1;
	fmd_for_each_child_type(&mhd->base, child, FMD_COMPONENT_HEAD) {
		if (fmd_to_head(child)->presentation == FMD_HEAD_UNKNOWN)
			return -1;
	}
	fmd_for_each_child_type(&mhd->base, child, FMD_COMPONENT_HEAD) {
		struct fmd_head *head = fmd_to_head(child);

		if (head->port || head->presentation != FMD_HEAD_MLD ||
		    head->state != FMD_HEAD_ENABLED)
			continue;
		if (found >= 0)
			return -1;
		found = head->head_id;
	}
	return found;
}

/*
 * @mhd is reached on @ep, along @path, at a CCI of @role: through switch
 * port @port (NULL: on an endpoint of its own). The route is kept (struct
 * fmd_route). The FM-owned LD of a head on a switch port places the head
 * there when fmld_route_head() can tell which it is, and the port then
 * has the head as its device: one component, the Multi-Headed device,
 * reached two ways.
 */
static void mhd_route_found(struct fmd_ctx *ctx, struct fmd_mhd *mhd,
			    struct cxlmi_endpoint *ep,
			    const struct fmd_path *path,
			    enum fmd_cci_role role, uint16_t msg_limit,
			    struct fmd_port *port)
{
	int idx = role == FMD_CCI_HEAD_FMLD ? fmld_route_head(mhd) : -1;
	struct fmd_head *head = idx >= 0 ? fmd_mhd_find_head(mhd, idx) : NULL;

	fmd_mhd_add_route(mhd, ep, path, role, idx, msg_limit);
	if (port && head && !port->head && !port->base.first_child) {
		head->port = port;
		port->head = head;
		fmd_switch_resolve_vppb_bindings(&ctx->topology,
						 fmd_to_switch(port->base.parent));
	}
	if (port)
		fmd_info(ctx, "%s: reached through %s port %d as well%s", mhd->base.id,
			 port->base.parent->id, port->port_number,
			 head && head->port == port ? ", its head there placed" :
			 ": which head is there is not known");
	else
		fmd_info(ctx, "%s: reached on another endpoint as well (CCI role %d, "
			 "head %d)", mhd->base.id, role, idx);
}

/*
 * Switch port @port of @sw no longer has the head it had: it is no longer
 * a DSP, or reports another kind of device, or none. The head is on no
 * port, and the route through the port is dropped, as the device on the
 * port is no longer known to be the head.
 */
static void head_left_port(struct fmd_ctx *ctx, struct fmd_switch *sw,
			   struct fmd_port *port)
{
	struct fmd_head *head = port->head;
	struct fmd_component *dev = head->base.parent;

	fmd_info(ctx, "%s: port %d no longer has head %d of %s", sw->base.id,
		 port->port_number, head->head_id, dev ? dev->id : "?");
	head->port = NULL;
	port->head = NULL;
	if (dev && dev->type == FMD_COMPONENT_MHD) {
		struct fmd_mhd *mhd = fmd_to_mhd(dev);
		struct fmd_path path = sw->path;
		/*
		 * The route is the switch's path and then the port, as it
		 * was recorded: the port alone only if the switch has an
		 * endpoint of its own. A path with no room for the port's
		 * hop is the route of nothing.
		 */
		bool routed = !fmd_path_append(&path, CXLMI_TUNNEL_HOP_PORT,
					       port->port_number);

		for (int i = 0; routed && i < mhd->nroutes; i++) {
			const struct fmd_route *r = &mhd->routes[i];

			if (r->ep == port->base.ep &&
			    fmd_path_equal(&r->path, &path))
				mhd->routes[i--] = mhd->routes[--mhd->nroutes];
		}
	}
	/* no vPPB points at what has gone */
	fmd_switch_resolve_vppb_bindings(&ctx->topology, sw);
}

/* The ID of the device of Device Serial Number @serial, in @id */
static void serial_dev_id(char id[FMD_MAX_ID_LEN], uint64_t serial)
{
	(void)snprintf(id, FMD_MAX_ID_LEN, "cxl_%016" PRIx64, serial);
}

/*
 * Whether the MLD on @port is no longer @dev, the one that was found there,
 * but another.
 *
 * A port that had an MLD and has one again says nothing of which: Get
 * Physical Port State has no field that identifies the device (Table
 * 7-21), and a device taken out and another put in between two reads of
 * the port can leave every field as it was. So the device is asked,
 * each time the port is read, as it was when it was found: "Device Serial
 * Number: Unique identifier for this device" (Identify, Table 8-216). That
 * is cxl-fmd's choice; the specification asks for Identify only "When a
 * component is discovered" (Section 7.6.6.1).
 *
 * Only an answer that names another device says so. An Identify that
 * fails says nothing, and the device is kept. One that was found with no
 * serial number is named by its port and has nothing to compare: it is
 * not asked. Nor is one whose link is not up (down, or training), which
 * could not answer.
 */
static bool port_mld_replaced(struct fmd_ctx *ctx, struct fmd_port *port,
			      struct fmd_component *dev)
{
	struct cxlmi_cmd_identify_rsp identify = { 0 };
	struct cxlmi_tunnel_info tbuf;
	struct fmd_path path;
	uint64_t serial;

	if (dev->type != FMD_COMPONENT_MLD)
		return false;
	serial = fmd_to_mld(dev)->identify.serial_num;
	if (!serial || port->link_status != FMD_LINK_UP ||
	    !fmd_port_dev_path(port, &path))
		return false;
	if (cxlmi_cmd_identify(port->base.ep, fmd_path_tunnel(&path, &tbuf),
			       &identify))
		return false;
	if (identify.serial_num == serial)
		return false;

	fmd_info(ctx, "%s: the MLD on port %d is no longer %s: its serial "
		 "number is %#018" PRIx64, port->base.parent->id,
		 port->port_number, dev->id, (uint64_t)identify.serial_num);
	return true;
}

/*
 * Discover devices attached to a switch port
 *
 * An SLD is added as the switch reports it. An MLD is identified through
 * the switch, and added once what it is has been read (discover_mld()):
 * -EAGAIN says that it could not be for the moment. -ENOMEM says that
 * there was no memory for the device, its LDs or its memory resources:
 * nothing of it is kept, and the port, which has no device then, has it
 * discovered at its next read (check_port_device()).
 */
static int discover_port_device(struct fmd_ctx *ctx, struct fmd_port *port)
{
	char dev_id[FMD_MAX_ID_LEN];
	int rc;

	/*
	 * Generate device ID from parent switch and port number.
	 */
	(void)snprintf(dev_id, sizeof(dev_id), "%.32s_port%d_dev",
		       port->base.parent->id, port->port_number);

	switch (port->conn_dev_type) {
	case FMD_CONN_SLD: {
		struct fmd_sld *sld = fmd_sld_create(dev_id);
		if (!sld)
			return -ENOMEM;

		/*
		 * All the switch says of an SLD is that one is there. An SLD
		 * port is not a target of the Tunnel Management Command, which
		 * reaches "switch MLD Ports, valid LDs within an MLD, and the
		 * LD Pool CCI in a Multi-Headed device" (Section 7.6.7.3.1),
		 * so nothing can be asked of the device through the switch.
		 * If it has a CCI of its own it is discovered there, as a
		 * separate component: nothing either CCI reports ties the two
		 * together.
		 */
		rc = discovered_add(ctx, &sld->base, &port->base);
		if (rc)
			return rc;

		fmd_info(ctx, "%s: SLD %s on port %d: not manageable through "
			 "the switch, capacity unknown",
			 port->base.parent->id, dev_id, port->port_number);
		break;
	}

	case FMD_CONN_MLD: {
		struct cxlmi_cmd_identify_rsp identify = { 0 };
		struct cxlmi_tunnel_info tbuf;
		struct fmd_path path;
		struct fmd_mld *mld;

		/*
		 * The switch is itself reached along a path, and one more
		 * layer of tunnelling is more than a request may have
		 * (fmd_path_ok()): all that is known of the device is that
		 * the port has one.
		 */
		if (!fmd_port_dev_path(port, &path)) {
			fmd_info(ctx, "%s: MLD on port %d is beyond the layers "
				 "of tunnelling a request may have: not "
				 "discovered", port->base.parent->id,
				 port->port_number);
			break;
		}

		/*
		 * A command tunnelled to an MLD port goes to the FM-owned LD:
		 * "This command instructs a switch to tunnel the provided
		 * command to the FM-owned LD of the MLD on the specified port"
		 * (Section 7.6.7.3.1). Its Identify
		 * gives the serial number that names the device, the same
		 * however it is reached. Without one it is named by its port.
		 */
		rc = cxlmi_cmd_identify(port->base.ep,
					fmd_path_tunnel(&path, &tbuf), &identify);
		if (rc && fmd_probe_result(rc) == FMD_PROBE_TRANSIENT) {
			fmd_warn(ctx, "%s: MLD on port %d: identify failed for "
				 "now (%d): discovered later",
				 port->base.parent->id, port->port_number, rc);
			return -EAGAIN;
		}
		if (rc == 0 && identify.serial_num) {
			serial_dev_id(dev_id, identify.serial_num);
			struct fmd_component *known =
				fmd_topology_find(&ctx->topology, dev_id);

			/*
			 * The device on the port is a head of a Multi-Headed
			 * device known already: the switch has it as an MLD,
			 * so it is a head that presents one, and what answered
			 * is its FM-owned LD.
			 */
			if (known && known->type == FMD_COMPONENT_MHD) {
				mhd_route_found(ctx, fmd_to_mhd(known), port->base.ep,
						&path,
						FMD_CCI_HEAD_FMLD,
						tunnelled_msg_limit(&port->base), port);
				break;
			}
			/*
			 * It was found on another switch port, which may
			 * not have it any more: two MLDs that changed
			 * places are each on the port the other had, and
			 * the port read first would be left with none
			 * until it is read again. That port's device is
			 * asked, and removed if it is another.
			 */
			if (known && known->type == FMD_COMPONENT_MLD &&
			    known->parent && known->parent != &port->base &&
			    known->parent->type == FMD_COMPONENT_PORT &&
			    known->parent->parent &&
			    known->parent->parent->type == FMD_COMPONENT_SWITCH &&
			    port_mld_replaced(ctx, fmd_to_port(known->parent),
					      known)) {
				fmd_switch_port_device_removed(ctx,
					fmd_to_switch(known->parent->parent),
					fmd_to_port(known->parent), known);
				known = NULL;
			}
			if (known) {
				fmd_info(ctx, "%s: MLD %s on port %d is already known",
					 port->base.parent->id, dev_id,
					 port->port_number);
				break;
			}
		}

		mld = fmd_mld_create(dev_id);
		if (!mld)
			return -ENOMEM;
		if (rc == 0)
			mld->identify = identify;

		/* MLD behind switch - store port for tunneling */
		mld->switch_port = port->port_number;
		mld->base.ep = port->base.ep;
		mld->base.msg_limit = tunnelled_msg_limit(&port->base);

		/* added under the port once what it is has been read */
		rc = discover_mld(ctx, mld, &port->base);
		if (rc)
			return rc;
		rc = fmd_create_mld_memory_resources(ctx, mld);
		if (rc == -ENOMEM) {
			/* as memdev_set_up(): not kept without them */
			fmd_err(ctx, "%s: out of memory for the memory resources "
				"of %s: not added, discovered again later",
				port->base.parent->id, dev_id);
			fmd_topology_remove(&ctx->topology, &mld->base);
			return rc;
		}
		if (rc == 0)
			fmd_dcd_discover(ctx, &mld->base);

		fmd_info(ctx, "%s: discovered MLD %s on port %d (%d LDs)",
			 port->base.parent->id, dev_id, port->port_number,
			 mld->ld_count);
		break;
	}

	default:
		/* only SLDs and MLDs are discovered through a switch port */
		break;
	}

	return 0;
}

/*
 * The two bytes at 5h of a vPPB entry of Get Virtual CXL Switch Info, Table
 * 7-34, read as its Binding Status says:
 *  - 02h or 03h: "Bits[7:0]: vPPB[Start vPPB] Bound Port ID: Physical port
 *    number of the bound port. Valid only when Binding Status is 02h or
 *    03h."
 *  - "Bits[15:8]: vPPB[Start vPPB] Bound LD ID: LD-ID of the LD that is
 *    bound to the port from the MLD on an associated physical port. Valid
 *    only when vPPB[Start vPPB] Binding Status is 03h; otherwise, the value
 *    is FFh." It is kept as FFh for any other status, whatever the switch
 *    put there.
 *  - 04h, on a PBR switch: "Bits[11:0]: vPPB[Start vPPB] Bound PID: PID of
 *    the bound vPPB ... Bits[15:12]: Reserved." The bytes are no port and no
 *    LD then.
 * A Bound Port ID that is not valid is kept as 0 (cxl-fmd's choice).
 */
static void decode_vppb_binding(struct fmd_vppb *vppb,
				const struct cxlmi_cmd_fmapi_vppb_info *src)
{
	bool port_valid = fmd_vppb_port_bound(src->binding_status);

	vppb->bound_port_id = port_valid ? src->bound_port_id : 0;
	vppb->bound_ld_id = src->binding_status == FMD_VPPB_BOUND_LD ?
			    src->bound_ld_id : FMD_VPPB_NO_LD;
	vppb->bound_pbr_id = src->binding_status == FMD_VPPB_BOUND_PBR ?
			     CXLMI_VPPB_BOUND_PID(src) : 0;
}

/*
 * Get Virtual CXL Switch Info (5200h) for one VCS, CXL r4.0 Tables 7-32 to
 * 7-34. Returns 0 with @vcs filled in, -ENOENT if the switch says the VCS ID
 * is invalid, -EIO if it could not be asked, -E2BIG with @vcs filled in
 * with its first FMD_MAX_VPPB vPPBs and truncated set if it has more: a
 * binding past them is not seen.
 */
static int query_vcs(struct fmd_ctx *ctx, struct fmd_switch *sw, uint8_t vcs_id,
		     struct fmd_vcs *vcs)
{
	struct cxlmi_cmd_fmapi_get_vcs_info_req *req;
	struct cxlmi_cmd_fmapi_get_vcs_info_rsp *rsp;
	struct cxlmi_cmd_fmapi_vcs_info_block *block;
	int total = FMD_MAX_VPPB, got = 0, rc = 0;
	struct cxlmi_tunnel_info tbuf;
	bool truncated = false;

	req = calloc(1, sizeof(*req) + 1);
	rsp = calloc(1, sizeof(*rsp) + sizeof(*block) +
		     FMD_MAX_VPPB * sizeof(struct cxlmi_cmd_fmapi_vppb_info));
	if (!req || !rsp) {
		free(req);
		free(rsp);
		return -ENOMEM;
	}

	/*
	 * Start vPPB and vPPB List Limit are there for "devices that have
	 * small maximum command message sizes": read the vPPBs as many at a
	 * time as fit a response. The list holds min(vPPB List Limit, Number
	 * of vPPBs) entries from Start vPPB on.
	 */
	while (got < total) {
		int want = fmd_cci_list_fit(&sw->base, 4 + sizeof(*block),
					    sizeof(block->vppbs[0]), total - got);
		int count;

		req->start_vppb = got;
		req->vppb_list_limit = want;
		req->num_vcs = 1;
		req->vcs_id_list[0] = vcs_id;

		rc = cxlmi_cmd_fmapi_get_vcs_info(sw->base.ep,
						  fmd_switch_tunnel(sw, &tbuf),
						  req, rsp);
		/* the blocks differ in size: libcxlmi finds the first */
		block = rc ? NULL : cxlmi_fmapi_vcs_info_block(rsp, want, 0);
		if (rc || rsp->num_vcs == 0 || !block) {
			fmd_dbg(ctx, "%s: VCS %d query failed", sw->base.id, vcs_id);
			rc = -EIO;
			break;
		}

		/* FFh: Invalid VCS ID, all subsequent field values are invalid */
		if (block->vcs_state == 0xff) {
			rc = -ENOENT;
			break;
		}

		if (got == 0) {
			memset(vcs, 0, sizeof(*vcs));
			vcs->vcs_id = block->vcs_id;
			vcs->state = block->vcs_state;
			vcs->upstream_port_id = block->usp_id;
			vcs->hdm_decoders = sw->sw_identify.num_hdm_decoder_per_usp;
			if (block->num_vppbs < total) {
				total = block->num_vppbs;
			} else if (block->num_vppbs > total) {
				fmd_warn(ctx, "%s: VCS %d has %d vPPBs, only the "
					 "first %d are managed: the switch is "
					 "read as incomplete", sw->base.id,
					 vcs_id, block->num_vppbs, total);
				truncated = true;
			}
		}

		count = total - got < want ? total - got : want;
		for (int i = 0; i < count; i++) {
			struct cxlmi_cmd_fmapi_vppb_info *src = &block->vppbs[i];
			struct fmd_vppb *vppb = &vcs->vppbs[vcs->num_vppbs++];

			vppb->vppb_id = got + i;
			vppb->binding_status = src->binding_status;
			decode_vppb_binding(vppb, src);
		}
		got += count;
		if (count == 0)
			break;
	}

	free(req);
	free(rsp);
	if (rc)
		return rc;

	vcs->truncated = truncated;
	fmd_dbg(ctx, "%s: VCS %d state=%d USP=%d vPPBs=%d%s",
		sw->base.id, vcs->vcs_id, vcs->state,
		vcs->upstream_port_id, vcs->num_vppbs,
		truncated ? " (truncated)" : "");
	return truncated ? -E2BIG : 0;
}

struct fmd_vcs *fmd_switch_find_vcs(struct fmd_switch *sw, uint8_t vcs_id)
{
	for (int i = 0; i < sw->num_vcs; i++) {
		if (sw->vcs[i].vcs_id == vcs_id)
			return &sw->vcs[i];
	}
	return NULL;
}

/* see the header: enabled, and its USP ID names a Fabric Port */
bool fmd_vcs_ds_es(const struct fmd_switch *sw, const struct fmd_vcs *vcs)
{
	const struct fmd_port *port;

	if (vcs->state != VCS_ENABLED)
		return false;
	port = fmd_switch_find_port(sw, vcs->upstream_port_id);
	return port && port->state == FMD_PORT_FABRIC;
}

struct fmd_vppb *fmd_vcs_find_vppb(struct fmd_vcs *vcs, uint8_t vppb_id)
{
	for (int i = 0; i < vcs->num_vppbs; i++) {
		if (vcs->vppbs[i].vppb_id == vppb_id)
			return &vcs->vppbs[i];
	}
	return NULL;
}

/* Whether ID @id is set in a 256-bit bitmask of Identify Switch Device */
static bool id_active(const uint8_t *bitmask, int id)
{
	return bitmask[id / 8] & (1 << (id % 8));
}

/*
 * The read of @sw's VCSs could not be made at all: nothing was asked of the
 * switch. What is kept of each VCS is from before, and is marked so: no
 * caller takes it, or the absence of a VCS, as what the switch has now
 * (fmd_vcs_check(), task_observe(), fmd_tasks_reconcile()). Returns @err.
 */
static int vcs_not_read(struct fmd_switch *sw, int err)
{
	for (int i = 0; i < sw->num_vcs; i++)
		sw->vcs[i].stale = true;
	sw->vcs_unread = true;
	return err;
}

/*
 * Read the VCSs of a switch: every VCS set in the Active VCS Bitmask of
 * Identify Switch Device.
 *
 * The table is replaced only once it has been read. A VCS that cannot be
 * asked about keeps what was last known of it, marked stale, so a failed
 * command does not make its bindings look unbound, and one the switch calls
 * invalid goes. The table is in the order the VCSs were read, not indexed by
 * VCS ID: use fmd_switch_find_vcs(). Returns -EIO if a VCS could not be
 * read: what is kept of it, or its absence when nothing was, is not what the
 * switch has now. So it is of every VCS when the read cannot be made: there
 * is no memory for the table (-ENOMEM), or Identify Switch Device has never
 * answered (-EIO).
 *
 * The table holds FMD_MAX_VCS VCSs of FMD_MAX_VPPB vPPBs (cxl-fmd's
 * limits; Number of VCSs and Number of vPPBs are 1-byte fields, Tables
 * 7-18 and 7-34). A VCS with more vPPBs is kept with the first ones and
 * truncated set, and an active VCS past the table is left out: either way
 * a binding may not be seen, so the switch is incomplete
 * (fmd_switch_complete()) and the return is -E2BIG, unless -EIO.
 */
/*
 * Mock: the background operations of @sw whose time is up are over: a vPPB
 * becomes what its bind or unbind makes it, or stays what it was if the
 * operation fails, and a Configure PID Binding is carried out. Returns
 * whether one is still running.
 */
static bool mock_bg_advance(struct fmd_switch *sw)
{
	int64_t now = fmd_mono_ms();
	bool running = false;

	for (int v = 0; v < sw->num_vcs; v++) {
		for (int i = 0; i < sw->vcs[v].num_vppbs; i++) {
			struct fmd_vppb *vppb = &sw->vcs[v].vppbs[i];

			if (!vppb->mock_done_ms)
				continue;
			if (now < vppb->mock_done_ms) {
				running = true;
				continue;
			}
			vppb->binding_status = vppb->mock_next_status;
			vppb->bound_port_id = vppb->mock_next_port_id;
			vppb->bound_ld_id = vppb->mock_next_ld_id;
			if (vppb->binding_status != FMD_VPPB_BOUND_PBR)
				vppb->bound_pbr_id = 0;
			vppb->mock_done_ms = 0;
			/* "Failed bind and unbind operations generate
			 * events to the Warning Event Log" */
			if (sw->mock_bg_rc != CXLMI_RET_SUCCESS)
				fmd_mock_binding_record(sw, 1, sw->vcs[v].vcs_id,
							vppb);
		}
	}
	/* an emulated Configure PID Binding (src/pid_bind.c) */
	if (sw->mock_pid_done_ms && now < sw->mock_pid_done_ms) {
		running = true;
	} else if (sw->mock_pid_done_ms) {
		if (sw->mock_bg_rc == CXLMI_RET_SUCCESS)
			fmd_mock_pid_apply(sw, &sw->mock_pid_req);
		sw->mock_pid_done_ms = 0;
	}
	return running;
}

void fmd_mock_bg_settle(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	if (fmd_tasks_follow(ctx, sw))
		return;
	if (!mock_bg_advance(sw))
		fmd_switch_resolve_vppb_bindings(&ctx->topology, sw);
}

int fmd_vcs_refresh(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	struct fmd_vcs *table;
	bool unread = false, incomplete = false;
	int n = 0, ret;

	if (!ctx || !sw)
		return -EINVAL;
	if (unlikely(fmd_is_mock(ctx))) {
		bool acted;

		/*
		 * Mock: the table is all there is, and its read is one read,
		 * of every VCS. A fault of the file has the switch answer
		 * Get Virtual CXL Switch Info otherwise: each VCS is then
		 * kept as it was, stale, and the read is -EIO, as of a switch
		 * that answers for none of its VCSs (below); nothing of the
		 * switch is looked at. An only observed switch is not asked.
		 */
		if (!fmd_pbr_observe_only(sw) &&
		    fmd_mock_fault(ctx, sw->base.id, 0x5200, &acted)) {
			for (int i = 0; i < sw->num_vcs; i++)
				fmd_dbg(ctx, "%s: VCS %d query failed", sw->base.id,
					sw->vcs[i].vcs_id);
			ret = vcs_not_read(sw, -EIO);
			fmd_binding_marks_prune(ctx, sw->base.id);
			fmd_tasks_reconcile(ctx, sw, ret);
			return ret;
		}
		/* read, after a read a fault had fail */
		if (unlikely(sw->vcs_unread)) {
			for (int i = 0; i < sw->num_vcs; i++)
				sw->vcs[i].stale = false;
			sw->vcs_unread = false;
		}
		fmd_mock_bg_settle(ctx, sw);
		fmd_mock_external_on_read(ctx, sw);
		fmd_binding_marks_prune(ctx, sw->base.id);
		fmd_tasks_reconcile(ctx, sw, 0);
		return 0;
	}
	/* no VCS of it is known, and 5200h is not sent to ask */
	if (fmd_pbr_observe_only(sw))
		return 0;

	/*
	 * Identify Switch Device has never answered: which VCSs are active
	 * is not known, and a bitmask that was not read names none to ask
	 * about. That is no read of them, not a switch with no VCS.
	 */
	if (!sw->sw_identified)
		return vcs_not_read(sw, -EIO);

	table = calloc(FMD_MAX_VCS, sizeof(*table));
	if (!table)
		return vcs_not_read(sw, -ENOMEM);
	sw->vcs_incomplete = false;

	/* every bit of the Active VCS Bitmask is a VCS ID */
	for (int id = 0; id < 256 && n < FMD_MAX_VCS; id++) {
		struct fmd_vcs *old;
		int rc;

		if (!id_active(sw->sw_identify.active_vcs_bitmask, id))
			continue;

		rc = query_vcs(ctx, sw, id, &table[n]);
		if (rc == -ENOENT)
			continue;
		old = fmd_switch_find_vcs(sw, id);
		if (rc == -E2BIG) {
			/* read, with only its first FMD_MAX_VPPB vPPBs */
			incomplete = true;
			table[n].stale = false;
		} else if (rc) {
			unread = true;
			if (!old)
				continue;
			table[n] = *old;
			table[n].stale = true;
		} else {
			table[n].stale = false;
		}
		/*
		 * 5200h does not say what a Downstream ES VCS is bound to by
		 * PID: what Get PID Binding gave last (fmd_pbr_switch_read())
		 * is still of the VCS while it is in the state it was, on
		 * the port it was
		 */
		if (old && old->state == table[n].state &&
		    old->upstream_port_id == table[n].upstream_port_id)
			table[n].pid_binding = old->pid_binding;
		n++;
	}

	/* an active VCS that was passed over because there was no room */
	for (int id = 0; id < 256; id++) {
		bool have = false;

		if (!id_active(sw->sw_identify.active_vcs_bitmask, id))
			continue;
		for (int i = 0; i < n; i++)
			have |= table[i].vcs_id == id;
		if (!have && n == FMD_MAX_VCS) {
			fmd_warn(ctx, "%s: VCS %d is active and is not managed "
				 "(at most %d VCSs are): the switch is read "
				 "as incomplete", sw->base.id, id, FMD_MAX_VCS);
			sw->vcs_incomplete = true;
			break;
		}
	}

	memcpy(sw->vcs, table, sizeof(sw->vcs));
	sw->num_vcs = n;
	sw->vcs_unread = unread;
	free(table);
	ret = unread ? -EIO : incomplete || sw->vcs_incomplete ? -E2BIG : 0;

	/* the port and LD each bound vPPB points at */
	fmd_switch_resolve_vppb_bindings(&ctx->topology, sw);
	/* bindings this run made that the vPPBs no longer hold */
	fmd_binding_marks_prune(ctx, sw->base.id);
	/*
	 * tasks that lost track of their vPPB, and can see it again: a VCS
	 * left out is not taken as gone
	 */
	fmd_tasks_reconcile(ctx, sw, ret);

	return ret;
}

enum fmd_vcs_view fmd_vcs_check(const struct fmd_switch *sw, uint8_t vcs_id)
{
	for (int i = 0; i < sw->num_vcs; i++) {
		const struct fmd_vcs *vcs = &sw->vcs[i];

		if (vcs->vcs_id != vcs_id)
			continue;
		if (vcs->stale)
			return FMD_VCS_UNREAD;
		return vcs->truncated ? FMD_VCS_TRUNCATED : FMD_VCS_FRESH;
	}
	/* not in the table: not read, left out, or not there */
	if (sw->vcs_unread)
		return FMD_VCS_UNREAD;
	return sw->vcs_incomplete ? FMD_VCS_TRUNCATED : FMD_VCS_GONE;
}

bool fmd_vcs_fresh(const struct fmd_switch *sw, uint8_t vcs_id)
{
	return fmd_vcs_check(sw, vcs_id) == FMD_VCS_FRESH;
}

bool fmd_switch_complete(const struct fmd_switch *sw)
{
	if (sw->vcs_unread || sw->vcs_incomplete)
		return false;
	for (int i = 0; i < sw->num_vcs; i++) {
		if (sw->vcs[i].stale || sw->vcs[i].truncated)
			return false;
	}
	return true;
}


/*
 * The device on a switch port is no longer there: when the port is read
 * again, it reports no device, or another kind of one. Deciding that from
 * Connected Device Type is cxl-fmd's; the specification does not say what
 * a port reports after a removal.
 *
 * How the FM learns of it depends on the port (CXL r4.0): "When a device
 * is Hot-Removed from an unbound port on a switch ... The switch notifies
 * the FM by generating Physical Switch Event Records" (Section 7.6.6.7);
 * of a surprise removal, "The switch notifies the FM of a surprise removal
 * by generating Virtual CXL Switch Event Records" (Section 7.6.6.8); of an
 * SLD or PCIe device on a bound port, "the FM can be notified but is not
 * involved" (Section 7.6.6.7), and it may hear of it only when the port is
 * read again on the --rescan timer.
 *
 * It goes, with its LDs, memory domains and chunks, its dynamic capacity
 * and the event records kept for it.
 *
 * The connections to it are the switch's to decide: a connection is a vPPB
 * bound for a host. For an SLD on a bound port, neither section says what
 * becomes of the binding; a vPPB bound to an SLD port "behaves the same as
 * a PPB in a PCIe switch" (Section 7.2.3.1), so cxl-fmd assumes that it
 * stays bound to the port, and that a device plugged back into it is the
 * host's again. On a surprise removal of an MLD, "The switch will
 * automatically unbind any existing LD bindings" (Section 7.6.6.8). On a
 * managed hot-removal of an MLD, "The FM unbinds each assigned LD with the
 * Unbind vPPB command as it receives notifications from each host"
 * (Section 7.6.6.7), which cxl-fmd does not do (a known gap). So the
 * vPPBs are read again after the ports: a Connection is a vPPB binding, and
 * one whose device has gone stands, Absent, for as long as its vPPB is
 * bound (see fmd_conn_for_each()).
 */
void fmd_switch_port_device_removed(struct fmd_ctx *ctx, struct fmd_switch *sw,
				    struct fmd_port *port, struct fmd_component *dev)
{
	fmd_info(ctx, "%s: port %d no longer has %s, which is removed",
		 sw->base.id, port->port_number, dev->id);

	fmd_topology_remove(&ctx->topology, dev);

	/* no vPPB points at what has gone */
	fmd_switch_resolve_vppb_bindings(&ctx->topology, sw);
}

/* The kind of device a memory device component is, as a port reports it */
static enum fmd_conn_dev_type memdev_conn_type(struct fmd_component *dev)
{
	return dev->type == FMD_COMPONENT_MLD ? FMD_CONN_MLD : FMD_CONN_SLD;
}

/*
 * A port of a switch, from its Get Physical Port State information block:
 * a port that is not known yet is added, and one that is has its state
 * brought up to date. A device that has appeared on it is discovered, and
 * one that is no longer there is removed.
 *
 * @lp: what Get PBR Link Partner Info gave for the port, if it is one end
 * of a PBR link (pinfo_pbr_link()). NULL if that was not read: the port
 * then keeps the link partner it had, while it is still such a port.
 */
static void add_switch_port(struct fmd_ctx *ctx, struct fmd_switch *sw,
			    struct cxlmi_cmd_fmapi_port_state_info_block *pinfo,
			    const struct fmd_link_partner *lp)
{
	uint8_t state = pinfo->config_state & CXLMI_PORT_CONFIG_STATE_MASK;
	struct fmd_component *child, *dev = NULL;
	char port_id[128];
	struct fmd_port *port = NULL;
	enum fmd_conn_dev_type was = FMD_CONN_NONE;
	bool known, isl_was_down = false;

	/* Fh: Invalid Port_ID. There is no such port */
	if (state == 0xf)
		return;

	port = fmd_switch_find_port(sw, pinfo->port_id);
	known = port != NULL;

	if (!known) {
		/* a USP is named as one, as the mock topologies name theirs */
		(void)snprintf(port_id, sizeof(port_id), "%.50s_%s%d", sw->base.id,
			       state == 0x4 ? "usp" : "dsp", pinfo->port_id);

		port = fmd_port_create(port_id, pinfo->port_id);
		if (!port)
			return;
	} else {
		was = port->conn_dev_type;
		port->conn_dev_mode = 0;
		port->conn_dev_type = FMD_CONN_NONE;
		isl_was_down = fmd_port_isl_down(&ctx->topology, port);
	}

	/*
	 * The port information block of Table 7-21. The widths and speeds
	 * are Bits[5:0] of their bytes, encoded as in the PCIe Link
	 * Capabilities, Link Capabilities 2 and Link Status registers.
	 */
	port->link_status = ltssm_to_link_status(pinfo->ltssm_state);
	port->supported_cxl_modes = pinfo->supported_cxl_modes;
	port->max_link_width = pinfo->max_link_width & CXLMI_LINK_FIELD_MASK;
	port->negotiated_link_width = pinfo->negotiated_link_width & CXLMI_LINK_FIELD_MASK;
	port->supported_link_speeds = pinfo->supported_link_speeds_vector & CXLMI_LINK_FIELD_MASK;
	port->max_link_speed = pinfo->max_link_speed & CXLMI_LINK_FIELD_MASK;
	port->current_link_speed = pinfo->current_link_speed & CXLMI_LINK_FIELD_MASK;
	port->supported_ld_count = pinfo->supported_ld_count;

	/*
	 * Connected Device Mode is reserved unless the port is a DSP, and
	 * Connected Device Type unless it is a DSP or a Fabric Port.
	 */
	if (state == 0x3)
		port->conn_dev_mode = pinfo->conn_dev_mode & CXLMI_CONN_DEV_MODE_MASK;
	if (state == 0x3 || state == 0x5)
		port->conn_dev_type = pinfo->conn_dev_type;

	/*
	 * Current Port Configuration State is Bits[3:0]; Bit[4] is GAE
	 * Support. A port that is not a DSP or a USP must not be left
	 * in the state fmd_port_create() starts it in, which is DSP.
	 */
	switch (state) {
	case 0x1: /* Bind in progress */
		port->state = FMD_PORT_BIND_IN_PROGRESS;
		break;
	case 0x2: /* Unbind in progress */
		port->state = FMD_PORT_UNBIND_IN_PROGRESS;
		break;
	case 0x3: /* DSP */
		port->state = FMD_PORT_DSP;
		break;
	case 0x4: /* USP */
		port->state = FMD_PORT_USP;
		break;
	case 0x0: /* Disabled */
		port->state = FMD_PORT_DISABLED;
		break;
	case 0x5: /* Fabric Port of a PBR switch */
		port->state = FMD_PORT_FABRIC;
		break;
	default:  /* reserved */
		port->state = FMD_PORT_RESERVED;
		break;
	}

	/* Add to topology */
	if (!known && discovered_add(ctx, &port->base, &sw->base))
		return;

	/*
	 * What the far end of a PBR link said of itself, here and not
	 * further down: a Fabric Port is not a DSP, and a DSP with a PBR
	 * component on it has no device that is discovered through it.
	 */
	if (!fmd_port_pbr_link(port)) {
		memset(&port->lp, 0, sizeof(port->lp));
		lp = &port->lp;
	} else if (lp) {
		/* what was tried was for the link partner it had before */
		if (lp->valid != port->lp.valid ||
		    lp->dev_type != port->lp.dev_type ||
		    memcmp(lp->id, port->lp.id, sizeof(lp->id))) {
			fmd_retry_reset(&port->lp_retry);
			port->lp_far = false;
		}
		port->lp = *lp;
	}
	if (!port->lp.valid) {
		fmd_retry_reset(&port->lp_retry);
		port->lp_far = false;
	}
	/* an Inter-Switch Link that went down, or is up again: said once */
	if (known && fmd_port_isl_down(&ctx->topology, port) != isl_was_down) {
		const struct fmd_port *peer = fmd_port_peer(&ctx->topology,
							    port);

		if (!isl_was_down)
			fmd_warn(ctx, "%s: the Inter-Switch Link out port %d, "
				 "to port %d of %s, is down", sw->base.id,
				 port->port_number, peer->port_number,
				 peer->base.parent ? peer->base.parent->id : "?");
		else
			fmd_info(ctx, "%s: the Inter-Switch Link out port %d "
				 "is up again", sw->base.id, port->port_number);
	}

	fmd_dbg(ctx, "%s: port %d conn_type=%d link=%s width=%d",
		sw->base.id, port->port_number,
		port->conn_dev_type,
		port->link_status == FMD_LINK_UP ? "up" : "down",
		port->negotiated_link_width);

	fmd_for_each_child(&port->base, child) {
		if (fmd_is_memdev(child)) {
			dev = child;
			break;
		}
	}

	/*
	 * A head of a Multi-Headed device placed on the port stays while the
	 * port is a DSP that reports what the head presents (Section 2.5),
	 * and is otherwise gone from it, as a device would be: one whose
	 * presentation is not known matches nothing.
	 */
	if (port->head) {
		if (port->state == FMD_PORT_DSP &&
		    port->head->presentation != FMD_HEAD_UNKNOWN &&
		    port->conn_dev_type == fmd_head_conn_type(port->head->presentation))
			return;
		head_left_port(ctx, sw, port);
	}

	/*
	 * Connected Device Type "is reserved for all values of Current Port
	 * Configuration State except 3h (DSP) or 5h (Fabric Port)" (Table
	 * 7-21). Only a DSP can have a memory device on it, so only DSPs are
	 * checked for removals. One that reports no device where there was
	 * one, or another kind of device ("A bound port will not advertise
	 * support for MLDs during negotiation, so MLD components will link up
	 * as an SLD"), no longer has the one that was there. A link that is
	 * down with the device still detected, a surprise Link Down, is not a
	 * removal: "the presence pin ... will remain asserted".
	 */
	if (port->state != FMD_PORT_DSP)
		return;

	if (dev && (port->conn_dev_type != memdev_conn_type(dev) ||
		    port_mld_replaced(ctx, port, dev))) {
		fmd_switch_port_device_removed(ctx, sw, port, dev);
		dev = NULL;
	}

	/* another device, or none: what was tried for the last one is past */
	if (port->conn_dev_type != was)
		fmd_retry_reset(&port->dev_retry);

	/*
	 * A device on a port that has none is discovered. One that could
	 * not be for the moment is not there, and is tried again (struct
	 * fmd_retry).
	 */
	if (!dev && fmd_retry_due(&port->dev_retry)) {
		if (discover_port_device(ctx, port) != -EAGAIN)
			fmd_retry_reset(&port->dev_retry);
		else if (fmd_retry_failed(&port->dev_retry))
			fmd_err(ctx, "%s: the device on port %d could not be "
				"discovered in %d tries: not tried again until it "
				"changes", sw->base.id, port->port_number,
				FMD_RETRY_MAX);
	}
}

/*
 * Whether a port information block (Table 7-21) is of one end of a PBR
 * link, as fmd_port_pbr_link() tells of the port it makes: Current Port
 * Configuration State 5h, Fabric Port, or 3h, DSP, with the Connected
 * Device Type 06h, PBR component
 */
static bool pinfo_pbr_link(const struct cxlmi_cmd_fmapi_port_state_info_block *pinfo)
{
	uint8_t state = pinfo->config_state & CXLMI_PORT_CONFIG_STATE_MASK;

	return state == 0x5 ||
	       (state == 0x3 && pinfo->conn_dev_type == FMD_CONN_PBR);
}

/*
 * Get Physical Port State (5101h) for @nports ports of a switch, as many at
 * a time as fit a request and its response, and bring each of them up to
 * date: see add_switch_port(). The ports of each response that are ends of
 * PBR links are asked what they received from the far end (Get PBR Link
 * Partner Info, 5702h: fmd_pbr_link_partners()) before they are.
 */
static int read_switch_ports(struct fmd_ctx *ctx, struct fmd_switch *sw,
			     const uint8_t *port_ids, int nports)
{
	struct cxlmi_cmd_fmapi_get_phys_port_state_req *port_req;
	struct cxlmi_cmd_fmapi_get_phys_port_state_rsp *port_rsp;
	struct cxlmi_tunnel_info tbuf;
	struct fmd_component *child;
	struct fmd_link_partner *lps;
	uint8_t links[FMD_CCI_LIST_MAX];
	int rc = 0;

	port_req = calloc(1, sizeof(*port_req) + FMD_CCI_LIST_MAX);
	port_rsp = calloc(1, sizeof(*port_rsp) + FMD_CCI_LIST_MAX *
			  sizeof(struct cxlmi_cmd_fmapi_port_state_info_block));
	lps = calloc(FMD_CCI_LIST_MAX, sizeof(*lps));
	if (!port_req || !port_rsp || !lps) {
		free(port_req);
		free(port_rsp);
		free(lps);
		return -1;
	}

	for (int done = 0; done < nports; ) {
		int want = fmd_cci_list_fit(&sw->base, 4,
				sizeof(struct cxlmi_cmd_fmapi_port_state_info_block),
				nports - done);
		int nlinks;
		bool lp_read;

		port_req->num_ports = want;
		memcpy(port_req->ports, port_ids + done, want);
		memset(port_rsp, 0, sizeof(*port_rsp));

		rc = cxlmi_cmd_fmapi_get_phys_port_state(sw->base.ep,
						fmd_switch_tunnel(sw, &tbuf),
						port_req, port_rsp);
		if (rc) {
			fmd_warn(ctx, "%s: get physical port state failed: %d",
				 sw->base.id, rc);
			/* the ports read so far are still ports of the switch */
			if (done)
				rc = 0;
			/* libcxlmi's -EAGAIN is not discovery's "try again" */
			else if (rc < 0)
				rc = -EIO;
			break;
		}
		FMD_CCI_LIST_CLAMP(port_rsp->num_ports, want);
		/* none of the ports asked for: the ones read so far are kept */
		if (!port_rsp->num_ports) {
			fmd_warn(ctx, "%s: get physical port state: no ports",
				 sw->base.id);
			if (!done)
				rc = -EIO;
			break;
		}

		nlinks = 0;
		for (int i = 0; i < port_rsp->num_ports; i++) {
			if (pinfo_pbr_link(&port_rsp->ports[i]))
				links[nlinks++] = port_rsp->ports[i].port_id;
		}
		/* if it fails for the moment the ports keep what they had */
		lp_read = !fmd_pbr_link_partners(ctx, sw, links, nlinks, lps);

		nlinks = 0;
		for (int i = 0; i < port_rsp->num_ports; i++) {
			const struct fmd_link_partner *lp = NULL;

			if (pinfo_pbr_link(&port_rsp->ports[i])) {
				if (lp_read)
					lp = &lps[nlinks];
				nlinks++;
			}
			add_switch_port(ctx, sw, &port_rsp->ports[i], lp);
		}
		/* the blocks are of the first ports asked for: the rest next */
		done += port_rsp->num_ports;
	}

	free(port_req);
	free(port_rsp);
	free(lps);

	/* what the ports are now */
	sw->num_dsps = sw->num_usps = 0;
	fmd_for_each_child_type(&sw->base, child, FMD_COMPONENT_PORT) {
		if (fmd_to_port(child)->state == FMD_PORT_DSP)
			sw->num_dsps++;
		else if (fmd_to_port(child)->state == FMD_PORT_USP)
			sw->num_usps++;
	}

	return rc;
}

/*
 * Read some ports of a switch again, the ones an event said have changed,
 * and its VCSs. Called with fabric_lock held exclusively.
 */
int fmd_switch_refresh_ports(struct fmd_ctx *ctx, struct fmd_switch *sw,
			     const uint8_t *port_ids, int nports)
{
	int rc;

	if (unlikely(fmd_is_mock(ctx)) || nports <= 0 ||
	    fmd_pbr_observe_only(sw))
		return 0;

	rc = read_switch_ports(ctx, sw, port_ids, nports);
	fmd_vcs_refresh(ctx, sw);

	/* an Inter-Switch Link that is down: who is still reached */
	for (int i = 0; i < nports; i++) {
		if (fmd_port_isl_down(&ctx->topology,
				      fmd_switch_find_port(sw, port_ids[i]))) {
			fmd_pbr_isl_down(ctx, sw);
			break;
		}
	}
	return rc;
}

/*
 * Discover switch - enumerate ports and devices attached to them
 *
 * 1. Identify Switch Device (5100h) - port count, enabled ports/VCSs
 * 2. Get Physical Port State (5101h) - for each enabled port
 * 3. Get Virtual CXL Switch Info (5200h) - for each enabled VCS
 * 4. A host for each enabled VCS that has none yet
 * 5. Of a PBR switch whose primary FM this is: Get PID Target List (5703h),
 *    Get Table Descriptors (5707h) and, of each Downstream ES VCS, Get PID
 *    Binding (5705h), fmd_pbr_switch_read()
 */
static int discover_switch(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	struct cxlmi_tunnel_info tbuf;
	struct cxlmi_endpoint *ep;
	uint8_t port_ids[256];
	int rc;
	int num_ports;
	int nports;

	ep = sw->base.ep;
	if (!ep)
		return -1;

	/*
	 * FM-API Identify Switch Device (5100h), unless fmd_pbr_probe() has
	 * just read it
	 */
	if (sw->pbr.sw_identify_read) {
		sw->pbr.sw_identify_read = false;
		sw->sw_identified = true;
	} else {
		rc = cxlmi_cmd_fmapi_identify_sw_device(ep,
							fmd_switch_tunnel(sw, &tbuf),
							&sw->sw_identify);
		if (rc) {
			fmd_warn(ctx, "%s: FM-API switch identify failed: %d",
				 sw->base.id, rc);
			/* libcxlmi's -EAGAIN is not discovery's "try again" */
			return rc < 0 ? -EIO : rc;
		}
		sw->sw_identified = true;
	}

	sw->max_vcs = sw->sw_identify.num_vcs;
	num_ports = sw->sw_identify.num_physical_ports;
	fmd_info(ctx, "%s: switch with %d ports, %d VCS(s), %d vPPBs",
		 sw->base.id, num_ports,
		 sw->sw_identify.num_vcs, sw->sw_identify.num_total_vppb);

	/*
	 * Get Physical Port State (5101h) for the ports in the Active Port
	 * Bitmask.
	 */
	nports = 0;
	for (int id = 0; id < 256 && nports < num_ports; id++) {
		if (id_active(sw->sw_identify.active_port_bitmask, id))
			port_ids[nports++] = id;
	}

	rc = read_switch_ports(ctx, sw, port_ids, nports);
	if (rc)
		return rc;

	/* Step 3: Discover VCS configuration */
	fmd_vcs_refresh(ctx, sw);

	/*
	 * Step 4: Create host entries for each VCS
	 *
	 * Each VCS represents a host connection via its USP (Upstream Switch Port).
	 * Per OCP CMS model, hosts are represented as Systems with Fabric Endpoints.
	 * A VCS that is not enabled has none: its USP ID is "Valid only when
	 * the VCS is enabled" (Table 7-34), as for a mock switch. Nor has a
	 * Downstream ES VCS, whose USP ID is a Fabric Port: its host is on
	 * the Host ES (Section 7.7.6.1).
	 */
	for (int vcs_idx = 0; vcs_idx < sw->num_vcs; vcs_idx++) {
		struct fmd_vcs *vcs = &sw->vcs[vcs_idx];
		char host_id[FMD_MAX_ID_LEN];
		struct fmd_host *host;

		if (vcs->state != VCS_ENABLED)
			continue;
		if (fmd_vcs_ds_es(sw, vcs)) {
			fmd_dbg(ctx, "%s: VCS %d is a Downstream ES VCS, on "
				"Fabric Port %d: no host", sw->base.id,
				vcs->vcs_id, vcs->upstream_port_id);
			continue;
		}

		snprintf(host_id, sizeof(host_id), "%.50s_host%d", sw->base.id, vcs->vcs_id);

		/* the host of a VCS that was there already */
		if (fmd_topology_find_host(&ctx->topology, host_id))
			continue;

		host = fmd_host_create(host_id);
		if (host) {
			snprintf(host->name, sizeof(host->name), "Host via %.46s VCS %d",
				 sw->base.id, vcs->vcs_id);
			snprintf(host->switch_id, sizeof(host->switch_id), "%s",
				 sw->base.id);
			host->vcs_id = vcs->vcs_id;
			host->usp_port_id = vcs->upstream_port_id;
			host->direct_attached = false;  /* Switch-attached */

			if (discovered_add(ctx, &host->base, NULL))
				continue;

			fmd_dbg(ctx, "Created host %s for VCS %d USP port %d",
				host_id, vcs->vcs_id, vcs->upstream_port_id);
		}
	}

	/* Resolve vPPB port and LD pointers now that all devices are discovered */
	fmd_switch_resolve_vppb_bindings(&ctx->topology, sw);

	/*
	 * What only a PBR switch has, of one whose primary FM this is. A
	 * command of it that fails says so, and is no failure of the
	 * switch's discovery: it is sent again when the switch is read
	 * again.
	 */
	fmd_pbr_switch_read(ctx, sw);

	return 0;
}


/*
 * The Message Payload limit of a component on its own endpoint: the smaller
 * of what it accepts in a request, from Identify, and what it sends in a
 * response, from Get Response Message Limit (0003h). A component that will
 * not say is held to the 256 bytes all of them support.
 *
 * @from_sysfs: @identify was read from sysfs, for a memory device's
 * mailbox, where Get Response Message Limit is "PMB = Prohibited on the
 * primary and secondary mailboxes" (Table 8-215) and is not sent. The
 * kernel holds a mailbox's requests and responses to the one payload size
 * (cxl-fmd's reading), which @identify has.
 */
static uint16_t endpoint_msg_limit(struct cxlmi_endpoint *ep,
				   const struct cxlmi_cmd_identify_rsp *identify,
				   bool from_sysfs)
{
	struct cxlmi_cmd_get_response_msg_limit_rsp rsp = { 0 };
	unsigned int req_n = identify->max_msg_size, rsp_n = 8;

	if (from_sysfs)
		rsp_n = req_n;
	else if (cxlmi_cmd_get_response_msg_limit(ep, NULL, &rsp) == 0)
		rsp_n = rsp.limit;

	if (req_n < 8 || req_n > 10)	/* 2^8 to 2^10; anything else is not a size */
		req_n = 8;
	if (rsp_n < 8 || rsp_n > 10)
		rsp_n = 8;

	return 1 << (req_n < rsp_n ? req_n : rsp_n);
}

/*
 * Memory device @dev, added by discover_sld(), discover_mld() or
 * discover_mhd(), which returned @rc (0 or 1): its memory resources if it
 * was read whole, its Dynamic Capacity if they were made, and its events
 * enabled whatever the outcome. Returns @rc, or the error of making the
 * memory resources.
 *
 * -ENOMEM: there was no memory for them. A device is not served without
 * its domain and chunks, as one that has no memory: @dev is removed, which
 * the caller is not to use again, and its endpoint discovers it again
 * later (discover_new_endpoints()).
 */
static int memdev_set_up(struct fmd_ctx *ctx, struct fmd_component *dev,
			 int rc)
{
	if (rc == 0) {
		switch (dev->type) {
		case FMD_COMPONENT_SLD:
			rc = fmd_create_sld_memory_resources(ctx, fmd_to_sld(dev));
			break;
		case FMD_COMPONENT_MLD:
			rc = fmd_create_mld_memory_resources(ctx, fmd_to_mld(dev));
			break;
		case FMD_COMPONENT_MHD:
			rc = fmd_create_mhd_memory_resources(ctx, fmd_to_mhd(dev));
			break;
		default:
			break;
		}
	}
	if (rc == -ENOMEM) {
		fmd_err(ctx, "%s: out of memory for its memory resources: not "
			"added, discovered again later", dev->id);
		fmd_topology_remove(&ctx->topology, dev);
		return rc;
	}
	if (rc == 0)
		fmd_dcd_discover(ctx, dev);
	fmd_device_events_enable(ctx, dev);
	return rc;
}

/*
 * A Multi-Headed device on @ep, which answered Get Multi-Headed Info with
 * no tunnel: discovered, added at the root, and its memory and Dynamic
 * Capacity read. @replaces: see discover_mhd(). As discover_mhd().
 */
static int discover_new_mhd(struct fmd_ctx *ctx, const char *dev_id,
			    struct cxlmi_endpoint *ep,
			    const struct cxlmi_cmd_identify_rsp *identify,
			    uint16_t msg_limit, struct fmd_component *replaces)
{
	struct fmd_mhd *mhd = fmd_mhd_create(dev_id);
	int rc;

	if (!mhd)
		return -ENOMEM;

	mhd->identify = *identify;
	mhd->base.ep = ep;
	mhd->base.msg_limit = msg_limit;

	/* added once what it is has been read */
	rc = discover_mhd(ctx, mhd, replaces);
	if (rc < 0)
		return rc;
	rc = memdev_set_up(ctx, &mhd->base, rc);
	if (rc == -ENOMEM)
		return rc;	/* @mhd is gone */

	fmd_info(ctx, "%s: MHD with %d heads, %d LDs",
		 dev_id, mhd->num_heads, mhd->total_lds);
	return rc;
}

static void endpoint_forget(struct cxlmi_endpoint *ep);

/*
 * @ep has answered Identify with the serial number of @known, a device
 * discovered already: the "unique identifier for this device" (Table
 * 8-216), so it is the same device, reached another way (Section 2.5
 * lets a Multi-Headed device be reached on its LD Pool CCI and on its
 * heads). What CCI @ep is is asked:
 *
 *  - One that answers Get Multi-Headed Info with no tunnel, and more than
 *    one head, is an LD Pool CCI, as on first discovery. A device that
 *    was taken for one of a single head, an MLD or an SLD, reached first
 *    on one of its heads, is a Multi-Headed device: it is discovered on
 *    @ep, and replaces what it was taken for, whose route is kept as that
 *    of a head (its FM-owned LD for an MLD).
 *  - Of a Multi-Headed device, one that answers Get LD Info instead is a
 *    head's FM-owned LD, and anything else is a CCI of the device whose
 *    role is not known. The route is kept (mhd_route_found()).
 *  - A switch that was found behind another, and reached along a path
 *    from that one's endpoint, is reached on @ep from then on.
 *  - Otherwise, the device stays as it was first found.
 *
 * A probe that fails for the moment returns -EAGAIN: @ep is asked again
 * later. Returns as discover_endpoint().
 */
static int discover_known_endpoint(struct fmd_ctx *ctx, struct fmd_component *known,
				   struct cxlmi_endpoint *ep,
				   const struct cxlmi_cmd_identify_rsp *identify,
				   bool from_sysfs)
{
	struct cxlmi_cmd_fmapi_get_multiheaded_info_req mh_req = {
		.start_ld_id = 0,
		.ld_map_list_limit = 1,		/* as in discover_endpoint() */
	};
	union {
		struct cxlmi_cmd_fmapi_get_multiheaded_info_rsp rsp;
		uint8_t room[sizeof(struct cxlmi_cmd_fmapi_get_multiheaded_info_rsp) +
			     FMD_CCI_LIST_MAX];
	} mh = { 0 };
	struct cxlmi_cmd_fmapi_get_ld_info_rsp ld_info = { 0 };
	enum fmd_cci_role role = FMD_CCI_UNKNOWN;
	bool overrun;
	int rc;

	/*
	 * A switch that was found behind another (fmd_pbr_sync()), where
	 * it shares that switch's endpoint, and is now on one of its own:
	 * it is reached there from now on, with no tunnel to go through and
	 * no other switch to depend on, and can send its notifications.
	 * What was read of it stands. Its limit is asked only if it is read
	 * at all: Get Response Message Limit is not a command a PBR switch
	 * accepts from an FM that is not its primary.
	 */
	if (known->type == FMD_COMPONENT_SWITCH &&
	    identify->component_type == CXL_COMPONENT_SWITCH &&
	    fmd_path_len(&fmd_to_switch(known)->path)) {
		struct fmd_switch *sw = fmd_to_switch(known);

		fmd_info(ctx, "%s: on an endpoint of its own now: reached "
			 "there, and no longer through %s", known->id,
			 sw->pbr.parent[0] ? sw->pbr.parent : "another switch");
		fmd_switch_reached(ctx, sw, ep, &FMD_PATH({ 0 }),
				   fmd_pbr_observe_only(sw) ? 0 :
				   endpoint_msg_limit(ep, identify, from_sysfs));
		sw->pbr.parent[0] = '\0';
		sw->pbr.parent_port = 0;
		fmd_retry_reset(&sw->pbr.reach_retry);
		fmd_switch_events_enable(ctx, sw);
		return 1;
	}

	if (identify->component_type != CXL_COMPONENT_TYPE3 ||
	    (known->type != FMD_COMPONENT_MHD && known->type != FMD_COMPONENT_MLD &&
	     known->type != FMD_COMPONENT_SLD)) {
		fmd_info(ctx, "%s: reached on another endpoint as well, "
			 "discovered once", known->id);
		return 1;
	}

	/* Number of Heads is kept when the LD Map is longer than asked */
	rc = cxlmi_cmd_fmapi_get_multiheaded_info(ep, CXLMI_NO_TUNNEL, &mh_req, &mh.rsp);
	overrun = fmd_list_overrun(ctx, known->id, 0x5500,
				   "Get Multi-Headed Info", "LD Map entries", rc);
	if (!overrun && fmd_probe_result(rc) == FMD_PROBE_TRANSIENT) {
		fmd_warn(ctx, "%s: get multiheaded info on another endpoint failed "
			 "for now (%d): asked again later", known->id, rc);
		return -EAGAIN;
	}
	if ((rc == 0 || overrun) && mh.rsp.num_heads > 1)
		role = FMD_CCI_POOL;

	if (known->type != FMD_COMPONENT_MHD) {
		struct fmd_route was = { .ep = known->ep, .head = -1,
					 .msg_limit = known->msg_limit };
		struct fmd_port *port = NULL;
		struct fmd_component *comp;
		char dev_id[FMD_MAX_ID_LEN];

		if (role != FMD_CCI_POOL) {
			fmd_info(ctx, "%s: reached on another endpoint as well, "
				 "discovered once", known->id);
			return 1;
		}

		/* the way it was reached, which the removal forgets */
		if (known->type == FMD_COMPONENT_MLD) {
			struct fmd_mld *mld = fmd_to_mld(known);

			was.role = FMD_CCI_HEAD_FMLD;
			/* with no path, it was not reached: no route to keep */
			if (!fmd_mld_path(mld, &was.path))
				was.ep = NULL;
		}
		if (known->parent && known->parent->type == FMD_COMPONENT_PORT)
			port = fmd_to_port(known->parent);
		snprintf(dev_id, sizeof(dev_id), "%s", known->id);

		rc = discover_new_mhd(ctx, dev_id, ep, identify,
				      endpoint_msg_limit(ep, identify, from_sysfs),
				      known);
		/*
		 * No memory for the Multi-Headed device after @known was
		 * removed for it: @ep discovers it again later. So does
		 * the endpoint @known was reached on, or the route to that
		 * head is lost: a port's device is discovered at the next
		 * read of the port.
		 */
		if (rc == -ENOMEM && !port && was.ep &&
		    !fmd_topology_find(&ctx->topology, dev_id))
			endpoint_forget(was.ep);
		if (rc < 0)
			return rc;
		/* @known is gone; the device is the MHD now */
		comp = fmd_topology_find(&ctx->topology, dev_id);
		if (comp && comp->type == FMD_COMPONENT_MHD && was.ep)
			mhd_route_found(ctx, fmd_to_mhd(comp), was.ep, &was.path,
					was.role, was.msg_limit, port);
		return rc;
	}

	if (role != FMD_CCI_POOL) {
		rc = cxlmi_cmd_fmapi_get_ld_info(ep, CXLMI_NO_TUNNEL, &ld_info);
		if (fmd_probe_result(rc) == FMD_PROBE_TRANSIENT) {
			fmd_warn(ctx, "%s: get ld info on another endpoint failed "
				 "for now (%d): asked again later", known->id, rc);
			return -EAGAIN;
		}
		if (rc == 0)
			role = FMD_CCI_HEAD_FMLD;
	}
	mhd_route_found(ctx, fmd_to_mhd(known), ep, NULL, role,
			endpoint_msg_limit(ep, identify, from_sysfs), NULL);
	return 1;
}

/*
 * Read a switch that is in the topology and that cxl-fmd may read (not
 * fmd_pbr_observe_only()), for the first time. Its Message Payload limit is
 * asked here and not before: Get Response Message Limit (0003h) is not one
 * of the commands a PBR switch accepts from an FM that is not its primary.
 * A switch reached along a path keeps the limit it was given.
 */
int fmd_switch_set_up(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	if (!fmd_path_len(&sw->path))
		sw->base.msg_limit = endpoint_msg_limit(sw->base.ep,
							&sw->identify, false);

	/*
	 * Have it say when something changes before it is read, so
	 * that nothing changes unseen between the two.
	 */
	fmd_switch_events_enable(ctx, sw);
	return discover_switch(ctx, sw);
}

/* The switch on @ep itself, which those behind it are reached through */
static struct fmd_switch *endpoint_switch(struct fmd_ctx *ctx,
					  const struct cxlmi_endpoint *ep)
{
	struct fmd_component *comp;

	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		if (comp->ep == ep && !fmd_path_len(&fmd_to_switch(comp)->path))
			return fmd_to_switch(comp);
	}
	return NULL;
}

/*
 * What is under @parent and was reached as it was, on @old, is reached on
 * @ep: a port as its switch, a device on a port through one more Tunnel
 * Management Command, and what is under a device as the device
 */
static void reach_children(struct fmd_component *parent,
			   const struct cxlmi_endpoint *old,
			   struct cxlmi_endpoint *ep)
{
	struct fmd_component *child;

	fmd_for_each_child(parent, child) {
		if (child->ep != old)
			continue;
		child->ep = ep;
		child->msg_limit = parent->type == FMD_COMPONENT_PORT ?
				   tunnelled_msg_limit(parent) : parent->msg_limit;
		reach_children(child, old, ep);
	}
}

void fmd_switch_reached(struct fmd_ctx *ctx, struct fmd_switch *sw,
			struct cxlmi_endpoint *ep, const struct fmd_path *path,
			uint16_t msg_limit)
{
	struct cxlmi_endpoint *old = sw->base.ep;
	const struct fmd_switch *root;

	/*
	 * Along a path, what the path can carry of the limit of the switch
	 * on the endpoint, whose CCI every command goes through: what the
	 * switch itself accepts is at least the 256 bytes that is held to
	 * (fmd_path_msg_limit())
	 */
	if (fmd_path_len(path)) {
		root = endpoint_switch(ctx, ep);
		msg_limit = fmd_path_msg_limit(fmd_cci_msg_limit(root ?
						&root->base : NULL), path);
	}
	sw->base.ep = ep;
	sw->path = *path;
	sw->base.msg_limit = msg_limit;
	/* wherever it was not (fmd_pbr_path_check()), it is here */
	sw->pbr.unreachable = false;
	reach_children(&sw->base, old, ep);
}

int fmd_switch_remote_add(struct fmd_ctx *ctx, const struct fmd_switch *via,
			  uint8_t port, const struct fmd_path *path,
			  const struct cxlmi_cmd_identify_rsp *identify,
			  struct fmd_switch **out)
{
	char dev_id[FMD_MAX_ID_LEN];
	struct fmd_switch *sw;
	int observe, rc;

	*out = NULL;
	/* the name it has on an endpoint of its own: see discover_endpoint() */
	serial_dev_id(dev_id, identify->serial_num);
	/*
	 * A component has that name: one with the same Device Serial Number,
	 * and not the same Link Partner ID, or fmd_pbr_sync() had not asked
	 * this one. It cannot be added, so it is not asked whose it is
	 * either: that claims it.
	 */
	if (fmd_topology_find(&ctx->topology, dev_id)) {
		fmd_warn(ctx, "%s: the switch behind port %d of %s has the "
			 "Device Serial Number of a component that is known, "
			 "and is not that component: not added, not claimed, "
			 "and not asked again while the port has this link "
			 "partner", dev_id, port, via->base.id);
		return -EEXIST;
	}
	sw = fmd_switch_create(dev_id);
	if (!sw)
		return -ENOMEM;
	sw->identify = *identify;
	fmd_switch_reached(ctx, sw, via->base.ep, path, 0);

	/*
	 * As a switch on an endpoint (discover_endpoint()): a claim of it
	 * outlives a switch that is not added, by the endpoint it is reached
	 * on and its serial number, and it is not claimed a second time
	 * when it is found again
	 */
	fmd_pbr_claim_take(ctx, sw);
	observe = fmd_pbr_probe(ctx, sw);
	if (observe >= 0 && sw->pbr.owner == FMD_PBR_NOT) {
		/* "MP = Mandatory for PBR Components" (Table 8-215) */
		fmd_warn(ctx, "%s: found behind port %d of %s, as a PBR switch "
			 "is, and it does not answer Identify PBR Component: "
			 "not added", dev_id, port, via->base.id);
		observe = -ENOTSUP;
	}
	if (observe < 0) {
		/* not again, if the claim cannot be kept */
		if (fmd_pbr_claim_keep(ctx, sw))
			observe = -ECANCELED;
		fmd_component_free(&sw->base);
		return observe;
	}
	snprintf(sw->pbr.parent, sizeof(sw->pbr.parent), "%s", via->base.id);
	sw->pbr.parent_port = port;

	fmd_info(ctx, "%s: switch found behind port %d of %s", dev_id, port,
		 via->base.id);
	rc = discovered_add(ctx, &sw->base, NULL);
	if (rc)
		return rc;
	*out = sw;
	return observe;
}

/*
 * Discover the component on an endpoint that has answered Identify, or
 * whose Identify was read from sysfs (@from_sysfs: see fmd_sysfs_identify()).
 * Returns 0 if it was added, 1 if it is one that is already known, -EAGAIN
 * if it could not be discovered for the moment (nothing is added: it is to
 * be tried again), -ENOMEM if there was no memory for it (nothing of it is
 * kept: it is to be discovered again), and another negative value or a CCI
 * return code if it could not be discovered, or not whole.
 */
static int discover_endpoint(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
			     const struct cxlmi_cmd_identify_rsp *id, int index,
			     bool from_sysfs)
{
	struct cxlmi_cmd_identify_rsp identify = *id;
	char dev_id[FMD_MAX_ID_LEN];
	uint16_t msg_limit;
	int rc, observe;

	/*
	 * The Device Serial Number of Identify is the "unique identifier for
	 * this device" (Table 8-216), and names the component. A device can
	 * be reached more than one way: on two interconnects, by MCTP and by
	 * its mailbox, or as the MLD on a switch port and on its own. It is
	 * one component however it is reached: the first way stands, but for
	 * a Multi-Headed device, which keeps each, and for a switch that was
	 * found behind another, which is reached on its own endpoint from
	 * then on (discover_known_endpoint()).
	 *
	 * A serial number of 0 identifies nothing. Such a device is named
	 * after its endpoint, and is never taken for another.
	 */
	if (identify.serial_num) {
		serial_dev_id(dev_id, identify.serial_num);
		struct fmd_component *known = fmd_topology_find(&ctx->topology, dev_id);

		if (known)
			return discover_known_endpoint(ctx, known, ep, &identify,
						       from_sysfs);
	} else {
		(void)snprintf(dev_id, sizeof(dev_id), "cxl_ep%d", index);
	}

	fmd_info(ctx, "Discovered endpoint %s: vendor=%04x device=%04x type=%d",
		 dev_id, identify.vendor_id, identify.device_id,
		 identify.component_type);

	switch (identify.component_type) {
	case CXL_COMPONENT_SWITCH: {
		struct fmd_switch *sw = fmd_switch_create(dev_id);
		if (!sw)
			return -ENOMEM;

		sw->identify = identify;
		sw->base.ep = ep;

		/*
		 * Whether it is a PBR switch, and whose, before anything
		 * else is sent: one that is not this FM's accepts nothing
		 * else (fmd_pbr_observe_only()), and is added as it is. One
		 * that cannot say for the moment is not added. A claim of
		 * it whose outcome is not known outlives it: the switch
		 * found again has it, and is not claimed a second time.
		 */
		observe = 0;
		if (ctx->config.pbr_probe) {
			fmd_pbr_claim_take(ctx, sw);
			observe = fmd_pbr_probe(ctx, sw);
			if (observe < 0) {
				/*
				 * not again, if the claim cannot be kept:
				 * not -ENOMEM, which has it discovered again
				 */
				if (fmd_pbr_claim_keep(ctx, sw))
					observe = -ECANCELED;
				fmd_component_free(&sw->base);
				return observe;
			}
		}
		rc = discovered_add(ctx, &sw->base, NULL);
		if (rc || observe)
			return rc;

		/*
		 * It is added, and its endpoint is known: what there was no
		 * memory to read of it is read by the re-scan
		 * (fmd_rescan()), not by discovering it again.
		 */
		rc = fmd_switch_set_up(ctx, sw);
		if (rc == -ENOMEM)
			rc = -EIO;
		break;
	}

	case CXL_COMPONENT_TYPE3: {
		/*
		 * Direct-attached Type 3 - determine device type:
		 * 1. Try Get Multi-Headed Info (5500h) - if num_heads > 1, it's MHD
		 * 2. Otherwise, try Get LD Info (5400h) - an MLD answers it
		 * 3. Otherwise it's an SLD
		 */
		struct cxlmi_cmd_fmapi_get_multiheaded_info_req mh_req = {0};
		union {
			struct cxlmi_cmd_fmapi_get_multiheaded_info_rsp rsp;
			uint8_t room[sizeof(struct cxlmi_cmd_fmapi_get_multiheaded_info_rsp) +
				     FMD_CCI_LIST_MAX];
		} mh = { 0 };
		struct cxlmi_cmd_fmapi_get_ld_info_rsp ld_info = {0};
		bool overrun;

		msg_limit = endpoint_msg_limit(ep, &identify, from_sysfs);

		/*
		 * Try MHD detection first. Only the number of heads is wanted,
		 * but an LD Map List Limit of 0 is not a request for no
		 * entries: the field shall be at least 1 (CXL r4.0 Table
		 * 7-60), and libcxlmi expects one entry back.
		 */
		mh_req.start_ld_id = 0;
		mh_req.ld_map_list_limit = 1;
		rc = cxlmi_cmd_fmapi_get_multiheaded_info(ep, CXLMI_NO_TUNNEL,
							  &mh_req, &mh.rsp);
		overrun = fmd_list_overrun(ctx, dev_id, 0x5500,
					   "Get Multi-Headed Info",
					   "LD Map entries", rc);

		/*
		 * What kind of device it is is decided only on what it says:
		 * a command it answers, or one it does not support. One that
		 * fails otherwise says nothing of it, and the device is
		 * discovered again later (see enum fmd_probe). One that
		 * lists more of the LD Map than was asked for still says how
		 * many heads it has, which is what is asked here.
		 */
		if (!overrun && fmd_probe_result(rc) == FMD_PROBE_TRANSIENT) {
			fmd_warn(ctx, "%s: get multiheaded info failed for now "
				 "(%d): discovered later", dev_id, rc);
			return -EAGAIN;
		}

		if ((rc == 0 || overrun) && mh.rsp.num_heads > 1) {
			/* Multi-Headed Device */
			rc = discover_new_mhd(ctx, dev_id, ep, &identify,
					      msg_limit, NULL);
			break;
		}

		/*
		 * Not multi-headed. Get LD Info is mandatory for an MLD and
		 * prohibited for an SLD (Table 8-397, MM and MMS): a device
		 * that answers it is an MLD, however many LDs it supports.
		 */
		rc = cxlmi_cmd_fmapi_get_ld_info(ep, CXLMI_NO_TUNNEL, &ld_info);
		if (fmd_probe_result(rc) == FMD_PROBE_TRANSIENT) {
			fmd_warn(ctx, "%s: get ld info failed for now (%d): "
				 "discovered later", dev_id, rc);
			return -EAGAIN;
		}
		if (rc) {
			/* SLD - direct-attached, no tunneling ever */
			struct fmd_sld *sld = fmd_sld_create(dev_id);
			if (!sld)
				return -ENOMEM;

			sld->identify = identify;
			sld->base.ep = ep;
			sld->base.msg_limit = msg_limit;

			rc = discover_sld(ctx, sld);
			if (rc < 0)
				return rc;
			rc = memdev_set_up(ctx, &sld->base, rc);
			if (rc == -ENOMEM)
				return rc;	/* @sld is gone */

			fmd_info(ctx, "%s: SLD with %" PRIu64 " MB",
				 dev_id, (uint64_t)(sld->memory_size / (1024ULL * 1024)));
		} else {
			/* FM-owned LD on a type 3 MLD directly attached */
			struct fmd_mld *mld = fmd_mld_create(dev_id);
			if (!mld)
				return -ENOMEM;

			mld->identify = identify;
			mld->switch_port = -1;  /* Direct-attached */
			mld->base.ep = ep;
			mld->base.msg_limit = msg_limit;

			rc = discover_mld(ctx, mld, NULL);
			if (rc < 0)
				return rc;
			rc = memdev_set_up(ctx, &mld->base, rc);
			if (rc == -ENOMEM)
				return rc;	/* @mld is gone */

			if (mld->ld_info_unread)
				fmd_info(ctx, "%s: MLD, its LDs not known", dev_id);
			else
				fmd_info(ctx, "%s: MLD with %d LDs",
					 dev_id, mld->ld_count);
		}
		break;
	}

	case CXL_COMPONENT_GFD:
		fmd_warn(ctx, "%s: GFD not supported, skipping", dev_id);
		return 0;

	default:
		fmd_warn(ctx, "%s: unknown component type %d, skipping",
			 dev_id, identify.component_type);
		return 0;
	}

	return rc;
}

/*
 * What cxl-fmd keeps of an endpoint libcxlmi has open, hung off it with
 * cxlmi_endpoint_set_userdata(): made when cxl-fmd first sees the
 * endpoint (endpoint_record()), as the scan of /dev/cxl opens it or as
 * discovery first meets it, and freed before the endpoint is closed
 * (fmd_endpoint_close()) or at shutdown (fmd_endpoints_free()), as
 * libcxlmi drops it with the endpoint without freeing it. An endpoint
 * opened later at the address of one that was closed is new to cxl-fmd.
 */
struct fmd_endpoint {
	bool known;		/* discovered, or found to be a known device */
	bool retrying;		/* not discovered for the moment: retry */
	struct fmd_retry retry;	/* when it is asked again */
	/*
	 * Opened through the kernel's mailbox (/dev/cxl), whose event logs
	 * are not the FM's (fmd_endpoint_owns_events()); and what it is,
	 * read in sysfs once, when it was opened (fmd_sysfs_identify()):
	 * what a node is does not change while it is open, and sysfs may
	 * have gone by the time it is discovered (unbound).
	 */
	bool ioctl;
	enum fmd_sysfs_kind kind;
	struct cxlmi_cmd_identify_rsp identify;	/* FMD_SYSFS_TYPE3 */
};

/* What cxl-fmd keeps of @ep, made if @make; NULL if none (or no memory) */
static struct fmd_endpoint *endpoint_record(struct cxlmi_endpoint *ep,
					    bool make)
{
	struct fmd_endpoint *e = cxlmi_endpoint_get_userdata(ep);

	if (e || !make)
		return e;
	e = calloc(1, sizeof(*e));
	if (e)
		cxlmi_endpoint_set_userdata(ep, e);
	return e;
}

static void endpoint_record_free(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep)
{
	struct fmd_endpoint *e = cxlmi_endpoint_get_userdata(ep);

	if (!e)
		return;
	/* nknown_eps numbers the endpoints: it is not taken back */
	if (e->retrying)
		ctx->nretry_eps--;
	cxlmi_endpoint_set_userdata(ep, NULL);
	free(e);
}

void fmd_endpoint_close(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep)
{
	endpoint_record_free(ctx, ep);
	cxlmi_close(ep);
}

void fmd_endpoints_free(struct fmd_ctx *ctx)
{
	struct cxlmi_endpoint *ep;

	if (!ctx->cxlmi)
		return;
	cxlmi_for_each_endpoint(ctx->cxlmi, ep)
		endpoint_record_free(ctx, ep);
}

static void endpoint_mark_known(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep)
{
	struct fmd_endpoint *e = endpoint_record(ep, false);

	if (e && !e->known) {
		e->known = true;
		ctx->nknown_eps++;
	}
}

/*
 * @ep, discovered, is to be discovered again: what was found on it has
 * gone for want of memory. nknown_eps is not taken back.
 */
static void endpoint_forget(struct cxlmi_endpoint *ep)
{
	struct fmd_endpoint *e = endpoint_record(ep, false);

	if (e)
		e->known = false;
}

/* Whether @ep was opened through the kernel's mailbox */
static bool endpoint_is_ioctl(struct cxlmi_endpoint *ep)
{
	struct fmd_endpoint *e = endpoint_record(ep, false);

	return e && e->ioctl;
}

int fmd_endpoint_attach_ioctl(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
			      const char *name, const char *sysfs_dir)
{
	struct fmd_endpoint *e = endpoint_record(ep, true);

	if (!e)
		return -1;
	e->ioctl = true;
	e->kind = fmd_sysfs_identify(name, sysfs_dir, &e->identify);
	if (e->kind == FMD_SYSFS_SKIP)
		fmd_warn(ctx, "/dev/cxl/%s is not a CXL Type 3 memory device, "
			 "nor of class 0C0B00h: not discovered", name);
	return 0;
}

bool fmd_endpoint_owns_events(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep)
{
	(void)ctx;
	if (!ep)
		return false;
	return !endpoint_is_ioctl(ep);
}

bool fmd_mctp_restricted(uint16_t opcode)
{
	switch (opcode) {
	case 0x4101:	/* Set Partition Info */
	case 0x4103:	/* Set LSA */
	case 0x4302:	/* Clear Poison */
	case 0x4304:	/* Scan Media */
	case 0x4400:	/* Sanitize */
	case 0x4401:	/* Secure Erase */
	case 0x4501:	/* Set Passphrase */
	case 0x4502:	/* Disable Passphrase */
	case 0x4503:	/* Unlock */
	case 0x4504:	/* Freeze Security State */
	case 0x4505:	/* Passphrase Secure Erase */
	case 0x4600:	/* Security Send */
	case 0x4701:	/* Set SLD QoS Control */
		return true;
	default:
		return false;
	}
}

/*
 * Note 4 binds the system, and no CCI command says whether a device's
 * mailboxes are operational: Mailbox Interfaces Ready, "When set, the
 * device is ready to accept commands through the mailbox register
 * interfaces" (Table 8-212), is a bit of the Memory Device Status
 * Register (Section 8.2.9.5.1.1), which the FM does not read over MCTP.
 * So, as cxl-fmd's choice, a
 * command note 4 covers goes only where it is not an MCTP message, unless
 * the operator, who can know that no host drives the device, says
 * otherwise with --allow-mctp-restricted:
 *
 *  - An SLD attached directly through the kernel's mailbox (an ioctl
 *    endpoint) is sent it.
 *  - An SLD on an MCTP endpoint of its own is not.
 *  - An LD of an MLD is reached with the Tunnel Management Command. A
 *    switch tunnels to "the FM-owned LD of the MLD on the specified port,
 *    using the transport defined in Section 7.6.3.1" (Section 7.6.7.3.1),
 *    which is the MCTP PCIe VDM binding; that a tunnel within the MLD is
 *    not an MCTP message the specification does not say. Every tunnelled
 *    command is taken as MCTP, through a kernel mailbox too.
 *  - A mock has no endpoints: its devices are taken as on MCTP, cxl-fmd's
 *    default transport, so that a mock answers as such a device would.
 */
bool fmd_mctp_restricted_allowed(struct fmd_ctx *ctx,
				 const struct fmd_component *dev,
				 uint16_t opcode)
{
	if (!fmd_mctp_restricted(opcode) || ctx->config.allow_mctp_restricted)
		return true;
	if (!dev || dev->type != FMD_COMPONENT_SLD || !dev->ep ||
	    fmd_sld_behind_switch(dev) || fmd_is_mock(ctx))
		return false;
	return endpoint_is_ioctl(dev->ep);
}

/* Whether /dev/cxl/@name has been opened */
static bool ioctl_node_open(struct fmd_ctx *ctx, const char *name)
{
	struct cxlmi_endpoint *ep;

	cxlmi_for_each_endpoint(ctx->cxlmi, ep) {
		const char *devname = cxlmi_endpoint_get_devname(ep);

		if (devname && !strcmp(devname, name))
			return true;
	}
	return false;
}

/*
 * Open what has appeared in /dev/cxl: every character device there, as
 * libcxlmi's cxlmi_scan() would, each with the device sysfs has for its
 * number (fmd_sysfs_char_dir()), so that what it is can be read there.
 */
static void scan_ioctl_nodes(struct fmd_ctx *ctx)
{
	struct dirent *de;
	DIR *dir;
	int nopen = 0;

	dir = opendir("/dev/cxl");
	if (!dir) {
		if (errno != ENOENT)
			fmd_warn(ctx, "ioctl scan failed: /dev/cxl: %s",
				 strerror(errno));
		return;
	}
	while ((de = readdir(dir)) != NULL) {
		struct cxlmi_endpoint *ep;
		char path[PATH_MAX], *sysfs_dir;
		struct stat st;

		if (de->d_name[0] == '.')
			continue;
		(void)snprintf(path, sizeof(path), "/dev/cxl/%s", de->d_name);
		if (stat(path, &st) || !S_ISCHR(st.st_mode))
			continue;
		if (ioctl_node_open(ctx, de->d_name))
			continue;

		/*
		 * libcxlmi opens the node by its name again: one that is
		 * replaced in between (removed, and another given its name)
		 * is opened with the identity in sysfs of the one stat()
		 * saw. That cannot be told without the descriptor, which
		 * libcxlmi does not give, for an fstat().
		 */
		ep = cxlmi_open(ctx->cxlmi, de->d_name);
		if (!ep) {
			fmd_dbg(ctx, "%s could not be opened", path);
			continue;
		}
		sysfs_dir = fmd_sysfs_char_dir(NULL, st.st_rdev);
		if (!sysfs_dir)
			fmd_warn(ctx, "%s: no device in sysfs for %u:%u (is sysfs "
				 "mounted?): a memory device is named after its "
				 "endpoint, and the journal does not know it again",
				 path, major(st.st_rdev), minor(st.st_rdev));
		if (fmd_endpoint_attach_ioctl(ctx, ep, de->d_name, sysfs_dir)) {
			/* not known as the kernel's: not kept, opened again later */
			fmd_err(ctx, "%s: out of memory", path);
			fmd_endpoint_close(ctx, ep);
		} else {
			nopen++;
		}
		free(sysfs_dir);
	}
	closedir(dir);
	fmd_dbg(ctx, "ioctl scan found %d endpoint(s)", nopen);
}

/* Look for endpoints that have not been opened */
static void scan_endpoints(struct fmd_ctx *ctx)
{
	int rc;

	/* Scan for MCTP endpoints */
	if (ctx->config.scan_mctp) {
		fmd_dbg(ctx, "Scanning MCTP for CXL devices...");
		rc = cxlmi_scan_mctp(ctx->cxlmi);
		if (rc < 0) {
			fmd_warn(ctx, "MCTP scan failed (is mctpd running?): "
				 "%s", strerror(-rc));
		} else {
			fmd_dbg(ctx, "MCTP scan found %d endpoint(s)", rc);
		}
	}

	/* Scan for ioctl endpoints */
	if (ctx->config.scan_ioctl) {
		fmd_dbg(ctx, "Scanning /dev/cxl/ for CXL devices...");
		scan_ioctl_nodes(ctx);
	}
}

/* The retry state of an endpoint, made if @make; NULL if it has none */
static struct fmd_retry *endpoint_retry(struct fmd_ctx *ctx,
					struct cxlmi_endpoint *ep, bool make)
{
	struct fmd_endpoint *e = endpoint_record(ep, false);

	if (!e || (!e->retrying && !make))
		return NULL;
	if (!e->retrying) {
		e->retrying = true;
		fmd_retry_reset(&e->retry);
		ctx->nretry_eps++;
	}
	return &e->retry;
}

static void endpoint_retry_drop(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep)
{
	struct fmd_endpoint *e = endpoint_record(ep, false);

	if (e && e->retrying) {
		e->retrying = false;
		ctx->nretry_eps--;
	}
}

/*
 * Probe again an endpoint whose FM-API is off (cxlmi_endpoint_probe()),
 * before it is discovered. libcxlmi probes an MCTP endpoint when it opens
 * it, with Identify, and turns FM-API on for a switch or a Type 3 device;
 * one whose probe failed is opened with FM-API off, and each FM-API
 * command then fails with EOPNOTSUPP, which discovery takes as a command
 * set the device does not have (fmd_probe_result()): an MLD would be added
 * as an SLD, a switch with no ports. "When a component is discovered, the
 * FM shall issue the Identify command ... prior to issuing any other
 * commands ... A return of "Retry Required" indicates that the component
 * is not yet ready to accept commands" (CXL r4.0 Section 7.6.6.1).
 *
 * A probe that fails, however (Retry Required, Internal Error, no reply),
 * is a device that is not ready: it is sent nothing else, and probed
 * again with the backoff and the cap of one (struct fmd_retry). That is
 * the endpoint's one budget: the failed probes count against the cap of
 * the discovery that follows them (-EAGAIN), as tries of the same device
 * that was not ready. Only a
 * probe that answers decides: FM-API on, or still off for a component
 * that has none (a GFD, a reserved Component Type), which is then
 * discovered as it is. libcxlmi does not probe again by itself.
 *
 * Returns whether to discover @ep now.
 */
static bool probe_endpoint(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep)
{
	struct fmd_retry *retry;
	int rc;

	rc = cxlmi_endpoint_probe(ep);
	if (rc == 0)
		return true;
	if (rc < 0)
		fmd_warn(ctx, "an endpoint with FM-API off could not be probed: "
			 "%s", strerror(-rc));
	else
		fmd_warn(ctx, "an endpoint with FM-API off could not be probed: "
			 "Identify returned %d", rc);
	retry = endpoint_retry(ctx, ep, true);
	if (retry && !fmd_retry_failed(retry))
		return false;
	fmd_err(ctx, "an endpoint with FM-API off could not be probed in %d "
		"tries: not tried again until cxl-fmd is restarted",
		FMD_RETRY_MAX);
	endpoint_retry_drop(ctx, ep);
	endpoint_mark_known(ctx, ep);
	return false;
}

/* The switch that said first that it has no PID, first */
static int assign_due_cmp(const void *a, const void *b)
{
	const struct fmd_switch *x = *(struct fmd_switch *const *)a;
	const struct fmd_switch *y = *(struct fmd_switch *const *)b;

	return x->pbr.assign_due < y->pbr.assign_due ? -1 :
	       x->pbr.assign_due > y->pbr.assign_due;
}

/* Whether @sw is to be assigned a PID, and is behind another switch or not */
static bool assign_is_due(const struct fmd_switch *sw, bool remote)
{
	/* not one that nothing is sent to (fmd_pbr_path_check()) */
	return sw->pbr.assign_due && !sw->pbr.unreachable &&
	       (fmd_path_len(&sw->path) != 0) == remote;
}

/*
 * Claim the switches that have no PID and no primary FM, which assigns
 * each a PID (fmd_pbr_assign()): once every endpoint has been discovered,
 * and every switch that is found has said the PID it has, so that none of
 * them is given the PID of another; in the order they were found. So is
 * one of an earlier pass that is claimed again, as one whose claim failed.
 *
 * Those on an endpoint of their own first, before the switches behind
 * them are looked for: nothing is behind a switch that is not this FM's
 * as far as cxl-fmd can see. Those found behind another switch (@remote)
 * once fmd_pbr_sync() has found what it finds in the pass: see
 * assign_remote_pids().
 */
static void assign_pids(struct fmd_ctx *ctx, bool remote)
{
	struct fmd_component *comp;
	struct fmd_switch **due;
	int n = 0;

	/* reading a switch adds to the topology */
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH)
		n += assign_is_due(fmd_to_switch(comp), remote);
	if (!n)
		return;
	due = calloc(n, sizeof(*due));
	if (!due) {
		fmd_err(ctx, "out of memory: the switches with no PID are not "
			"claimed before the next re-scan");
		return;
	}
	n = 0;
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		if (assign_is_due(fmd_to_switch(comp), remote))
			due[n++] = fmd_to_switch(comp);
	}
	/* as they were found: which is assigned which PID is not left to chance */
	qsort(due, n, sizeof(*due), assign_due_cmp);
	for (int i = 0; i < n; i++) {
		if (!fmd_pbr_assign(ctx, due[i]))
			fmd_switch_set_up(ctx, due[i]);
	}
	free(due);
}

/*
 * After fmd_pbr_sync(): the PIDs of the switches behind another that have
 * none, if the pass looked at every port. One that stopped as it had spent
 * what it may (it left where in ctx->pbr.cursor) has not asked every
 * neighbour for its PID, and a PID that is free now may be that of a
 * switch the next pass finds. The switches stay marked, and are assigned
 * their PIDs by the pass that ends.
 */
static void assign_remote_pids(struct fmd_ctx *ctx)
{
	if (!ctx->pbr.cursor.sw[0])
		assign_pids(ctx, true);
}

/*
 * Discover the endpoints that have not been. An endpoint whose Identify
 * fails stays unknown and is asked again the next time: "Retry Required"
 * is how a component says it is not ready yet. So does one whose device
 * could not be discovered for the moment (discover_endpoint() -EAGAIN),
 * with backoff and up to a cap (struct fmd_retry): nothing of it is added
 * until it is. A memory device opened through the kernel is not sent
 * Identify: what it would say was read from sysfs when it was opened,
 * which does not fail. Any other endpoint whose FM-API libcxlmi has off is
 * probed first (probe_endpoint()), and not discovered until a probe has
 * answered.
 */
static int discover_new_endpoints(struct fmd_ctx *ctx)
{
	struct {
		struct cxlmi_endpoint *ep;
		struct cxlmi_cmd_identify_rsp identify;
		int rc;
		bool from_sysfs;
	} *found;
	struct cxlmi_endpoint *ep;
	int nfound = 0;
	int count = 0;
	int rc;

	/*
	 * Identify (0001h) every endpoint, then discover the switches before
	 * anything else: a switch says what is on its ports, and a device
	 * found there is placed in the fabric, which the same device seen on
	 * an endpoint of its own is not.
	 *
	 * Identify is "PMB = Prohibited on the primary and secondary
	 * mailboxes" of a Type 1/2/3 device (Table 8-215), which is what the
	 * kernel's /dev/cxl/memN is. Of an endpoint opened there, what it is
	 * is read from sysfs (fmd_sysfs_identify()):
	 *
	 *  - A Type 3 memory device is not sent Identify, nor Get Response
	 *    Message Limit (0003h), which is PMB as well: sysfs has what
	 *    they would say.
	 *  - A node whose PCI function is of class 0C0B00h, a "CXL Fabric
	 *    Management Host Interface controller" such as a switch's
	 *    mailbox CCI, where Identify is not prohibited, is sent it; so
	 *    is one with no sysfs that is not named as a memory device is.
	 *  - Anything else, such as a Type 2 device's memory device, is not
	 *    discovered (cxl-fmd's choice), and not looked at again.
	 *
	 * An MCTP endpoint is sent Identify, which is "MO = Mandatory for
	 * components that implement an MCTP-based CCI".
	 */
	cxlmi_for_each_endpoint(ctx->cxlmi, ep)
		nfound++;
	found = calloc(nfound ? nfound : 1, sizeof(*found));
	if (!found)
		return -1;

	nfound = 0;
	cxlmi_for_each_endpoint(ctx->cxlmi, ep) {
		struct fmd_endpoint *e;
		enum fmd_sysfs_kind kind;
		struct fmd_retry *retry;

		/* the first time cxl-fmd sees it, if not opened by it: kept */
		e = endpoint_record(ep, true);
		if (!e) {
			fmd_err(ctx, "out of memory: an endpoint is not "
				"discovered before the next re-scan");
			continue;
		}
		if (e->known)
			continue;
		retry = endpoint_retry(ctx, ep, false);
		if (retry && !fmd_retry_due(retry))
			continue;
		kind = e->ioctl ? e->kind : FMD_SYSFS_IDENTIFY;
		if (kind == FMD_SYSFS_SKIP) {
			/* said when it was opened (fmd_endpoint_attach_ioctl()) */
			endpoint_mark_known(ctx, ep);
			continue;
		}
		if (kind != FMD_SYSFS_TYPE3 && !cxlmi_endpoint_has_fmapi(ep) &&
		    !probe_endpoint(ctx, ep))
			continue;
		found[nfound].ep = ep;
		if (kind == FMD_SYSFS_TYPE3) {
			found[nfound].identify = e->identify;
			found[nfound].rc = 0;
			found[nfound].from_sysfs = true;
		} else {
			found[nfound].rc = cxlmi_cmd_identify(ep, NULL,
							      &found[nfound].identify);
			if (found[nfound].rc)
				fmd_err(ctx, "Identify command failed: %d",
					found[nfound].rc);
		}
		nfound++;
	}

	/*
	 * Switches, then the endpoints that answered Identify, then the
	 * memory devices read from sysfs: of a device reached by MCTP as
	 * well, with the same serial, the first way stands, and that is to
	 * be MCTP, where its event logs are the FM's
	 * (fmd_endpoint_owns_events()) and an MLD answers Get LD Info
	 * (5400h). Not left to the order libcxlmi lists them in, which puts
	 * the endpoint opened last first.
	 */
	for (int pass = 0; pass < 3; pass++) {
		for (int i = 0; i < nfound; i++) {
			bool is_switch = found[i].identify.component_type ==
					 CXL_COMPONENT_SWITCH;
			int want = is_switch ? 0 : found[i].from_sysfs ? 2 : 1;

			if (found[i].rc || want != pass)
				continue;
			/* numbered in the order they are discovered */
			rc = discover_endpoint(ctx, found[i].ep,
					       &found[i].identify, ctx->nknown_eps,
					       found[i].from_sysfs);
			/*
			 * No memory says nothing of the device, and is not
			 * one of its tries: nothing of it was kept, and the
			 * endpoint is not known, so the next re-scan
			 * discovers it.
			 */
			if (rc == -ENOMEM) {
				fmd_err(ctx, "out of memory: an endpoint's "
					"device is not discovered before the "
					"next re-scan");
				continue;
			}
			if (rc == -EAGAIN) {
				struct fmd_retry *retry =
					endpoint_retry(ctx, found[i].ep, true);

				if (retry && !fmd_retry_failed(retry))
					continue;
				fmd_err(ctx, "an endpoint's device could not be "
					"discovered in %d tries: not tried again "
					"until cxl-fmd is restarted", FMD_RETRY_MAX);
			}
			endpoint_retry_drop(ctx, found[i].ep);
			endpoint_mark_known(ctx, found[i].ep);
			if (rc == 0)
				count++;
		}
	}
	free(found);

	assign_pids(ctx, false);
	return count;
}

/* Everything a switch says of itself, again. fabric_lock held exclusively */
int fmd_switch_rediscover(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	/* one that is only observed has nothing that may be read */
	if (!sw->base.ep || fmd_pbr_observe_only(sw))
		return 0;
	return discover_switch(ctx, sw);
}

/* the LD of an MLD or Multi-Headed device, as discovery read its health */
static int refresh_ld_health(struct fmd_ctx *ctx, struct fmd_ld *ld)
{
	struct fmd_component *dev = ld->base.parent;
	struct cxlmi_tunnel_info tbuf, *ti;
	int rc;

	if (!dev || !dev->ep)
		return 0;
	if (dev->type == FMD_COMPONENT_MLD) {
		/* an LD with no path is not asked: its health stays not known */
		if (!fmd_mld_ld_tunnel(fmd_to_mld(dev), ld->ld_id, &tbuf, &ti))
			return 0;
	} else if (dev->type == FMD_COMPONENT_MHD) {
		/* the pool LD, through the LD Pool CCI, as discover_mhd() */
		DEFINE_CXLMI_TUNNEL_MLD(t, ld->ld_id);
		tbuf = t;
		ti = &tbuf;
	} else {
		return 0;
	}

	rc = read_health(dev->ep, ti, &ld->health, &ld->health_valid);
	if (rc)
		fmd_warn(ctx, "%s: LD%d get health info failed: %d: no Health "
			 "reported until it is read", dev->id, ld->ld_id, rc);
	return rc != 0;
}

/*
 * Health Status and Media Status change: "When transitioning from 0 to 1,
 * the device shall add an event to the Warning or Failure Event Log" (and
 * the like for each bit), and of Media Status "When transitioning from any
 * state to any other state, the device shall add an event to the Failure
 * or Fatal Event Log" (CXL r4.0 Table 8-315). A bit going back to 0 adds
 * none. So health is read again when such a log has records
 * (src/event_log.c), and on the --rescan timer (fmd_rescan()); when is
 * cxl-fmd's choice.
 */
int fmd_refresh_health(struct fmd_ctx *ctx, struct fmd_component *dev)
{
	struct fmd_component *child;
	int failed = 0;

	if (!dev)
		return 0;

	switch (dev->type) {
	case FMD_COMPONENT_SLD: {
		struct fmd_sld *sld = fmd_to_sld(dev);
		int rc;

		/* one on a switch port has no CCI cxl-fmd reaches */
		if (!dev->ep || (dev->parent && dev->parent->type == FMD_COMPONENT_PORT))
			return 0;
		rc = read_health(dev->ep, CXLMI_NO_TUNNEL, &sld->health,
				 &sld->health_valid);
		if (rc)
			fmd_warn(ctx, "%s: get health info failed: %d: no Health "
				 "reported until it is read", dev->id, rc);
		return rc != 0;
	}
	case FMD_COMPONENT_MLD:
	case FMD_COMPONENT_MHD:
		fmd_for_each_child_type(dev, child, FMD_COMPONENT_LD)
			failed += refresh_ld_health(ctx, fmd_to_ld(child));
		return failed;
	case FMD_COMPONENT_LD:
		return refresh_ld_health(ctx, fmd_to_ld(dev));
	default:
		return 0;
	}
}

/*
 * The IDs of the components of the @ntypes types of @types there are, one
 * type after the other, in *@ids (to be freed); returns how many, or -1 if
 * there is no memory for them.
 */
static int component_ids(struct fmd_ctx *ctx,
			 const enum fmd_component_type *types, size_t ntypes,
			 char (**ids)[FMD_MAX_ID_LEN])
{
	struct fmd_component *comp;
	int n = 0, max = 0;

	for (size_t t = 0; t < ntypes; t++)
		fmd_for_each_type(&ctx->topology, comp, types[t])
			max++;
	*ids = calloc(max ? max : 1, sizeof(**ids));
	if (!*ids)
		return -1;
	for (size_t t = 0; t < ntypes; t++)
		fmd_for_each_type(&ctx->topology, comp, types[t])
			snprintf((*ids)[n++], FMD_MAX_ID_LEN, "%s", comp->id);
	return n;
}

/* The IDs of the memory devices there are, as component_ids() */
static int memdevs(struct fmd_ctx *ctx, char (**ids)[FMD_MAX_ID_LEN])
{
	static const enum fmd_component_type types[] = {
		FMD_COMPONENT_SLD, FMD_COMPONENT_MLD, FMD_COMPONENT_MHD,
	};

	return component_ids(ctx, types, ARRAY_SIZE(types), ids);
}

/* The IDs of the MLDs and Multi-Headed devices there are, as component_ids() */
static int ld_devices(struct fmd_ctx *ctx, char (**ids)[FMD_MAX_ID_LEN])
{
	static const enum fmd_component_type types[] = {
		FMD_COMPONENT_MLD, FMD_COMPONENT_MHD,
	};

	return component_ids(ctx, types, ARRAY_SIZE(types), ids);
}

/* whether a memory device is directly attached: on no switch port */
static bool direct_device(struct fmd_ctx *ctx)
{
	static const enum fmd_component_type types[] = {
		FMD_COMPONENT_SLD, FMD_COMPONENT_MLD, FMD_COMPONENT_MHD,
	};
	struct fmd_component *comp;

	for (size_t t = 0; t < ARRAY_SIZE(types); t++) {
		fmd_for_each_type(&ctx->topology, comp, types[t]) {
			if (!comp->parent || comp->parent->type != FMD_COMPONENT_PORT)
				return true;
		}
	}
	return false;
}

/*
 * The default "local" host, the system running cxl-fmd, which the directly
 * attached devices are the memory of: made when there is no host and a
 * device that is on no switch port. Decided each time the topology may
 * have changed, at the end of fmd_discover() and of fmd_rescan(), not
 * once: a device that was not ready at start-up is found by a re-scan, and
 * a host that could not be allocated is made by the next. Not for the
 * devices on a switch's ports: they are not this system's, and the hosts
 * of a switch are those of its VCSs, which may not have been read yet.
 * fabric_lock held exclusively, or start-up.
 */
static void local_host_decide(struct fmd_ctx *ctx)
{
	const struct fmd_fabric *root = ctx->topology.root;
	struct fmd_host *host;

	if (root->host_count || !direct_device(ctx))
		return;
	host = fmd_host_create("local");
	if (!host) {
		fmd_err(ctx, "out of memory: no \"local\" host before the next "
			"re-scan");
		return;
	}
	snprintf(host->name, sizeof(host->name), "Local System");
	host->direct_attached = true;
	if (!discovered_add(ctx, &host->base, NULL))
		fmd_dbg(ctx, "Created default local host for direct-attached devices");
}

/*
 * Bring the topology up to date with what is there now.
 *
 * "When a device is Hot-Added to an unbound port on a switch, the FM
 * receives a notification ... FM issues the Get Physical Port State
 * command for the physical port that has linked up to discover the
 * connected device type" (CXL r4.0 Section 7.6.6.7). So, for every switch:
 * its ports are read again, a port it did not have is added, the state of
 * the others is brought up to date, and a device that has appeared on one
 * is discovered. Its VCSs are read again, and a VCS it did not have gets
 * its host. Endpoints that have appeared, or that were not ready, are
 * discovered as at start-up.
 *
 * A device that a port no longer reports is removed, with what it had:
 * see fmd_switch_port_device_removed(). Requests hold pointers into the topology only
 * while they hold fabric_lock, which this holds exclusively.
 *
 * It also reads again what no notification reports: Get DCD Info that
 * could not be read before, the allocations of MLDs and MHDs, the health
 * of memory devices, and partitions staged for a reset.
 *
 * Returns how many components were added, or -1 on error.
 */
int fmd_rescan(struct fmd_ctx *ctx)
{
	struct fmd_component *comp;
	struct fmd_switch **switches;
	char (*lds)[FMD_MAX_ID_LEN] = NULL, (*devs)[FMD_MAX_ID_LEN] = NULL;
	struct fmd_fabric *root;
	unsigned int added, removed;
	int n = 0, nlds, ndevs, *depth;

	if (!ctx || !ctx->cxlmi)
		return -1;

	pthread_rwlock_wrlock(&ctx->fabric_lock);
	root = ctx->topology.root;
	added = ctx->topology.added;
	removed = ctx->topology.removed;

	/* the switches there are now: new ones are discovered whole below */
	switches = calloc(root->switch_count ? root->switch_count : 1,
			  sizeof(*switches));
	depth = calloc(root->switch_count ? root->switch_count : 1,
		       sizeof(*depth));
	/* the MLDs and MHDs there are now: new ones are read whole below */
	nlds = ld_devices(ctx, &lds);
	/* the memory devices there are now: new ones' health is just read */
	ndevs = memdevs(ctx, &devs);
	if (!switches || !depth || nlds < 0 || ndevs < 0) {
		free(switches);
		free(depth);
		free(lds);
		free(devs);
		pthread_rwlock_unlock(&ctx->fabric_lock);
		return -1;
	}
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		if (comp->ep && n < root->switch_count)
			switches[n++] = fmd_to_switch(comp);
	}

	/*
	 * Get DCD Info that could not be read for the moment, of the
	 * devices found before this re-scan
	 */
	fmd_dcd_retry_pending(ctx);

	/*
	 * A switch behind another after those it was found behind, one
	 * behind the other, which its path goes through and which say
	 * whether it is still there and whose they are now
	 * (fmd_pbr_recheck()): one reached by its PID alone is reached
	 * through them all the same. Then after those of shorter paths.
	 */
	for (int i = 0; i < n; i++)
		depth[i] = fmd_pbr_switch_depth(ctx, switches[i]);
	for (int i = 1; i < n; i++) {
		struct fmd_switch *sw = switches[i];
		int d = depth[i], j = i;

		for (; j && (depth[j - 1] > d ||
			     (depth[j - 1] == d &&
			      fmd_path_len(&switches[j - 1]->path) >
			      fmd_path_len(&sw->path))); j--) {
			switches[j] = switches[j - 1];
			depth[j] = depth[j - 1];
		}
		switches[j] = sw;
		depth[j] = d;
	}

	for (int i = 0; i < n; i++) {
		struct fmd_switch *sw = switches[i];

		/* nothing along a path that no longer leads to it */
		if (!fmd_pbr_path_check(ctx, sw))
			continue;
		/*
		 * A switch of this FM's says first whose it is now, and
		 * which PID it has: nothing more to one another FM has
		 * taken, nor to one that was reset, before it is claimed
		 * again
		 */
		switch (fmd_pbr_recheck(ctx, sw)) {
		case 0:
			break;
		case 2:
			fmd_switch_set_up(ctx, sw);
			continue;
		default:
			continue;
		}
		if (!fmd_pbr_observe_only(sw)) {
			discover_switch(ctx, sw);
			continue;
		}
		/*
		 * Only observed: who its primary FM is now (0700h), and no
		 * more, unless it is this FM now. One that lists this FM
		 * and refuses it is not asked again.
		 */
		if (sw->pbr.owner != FMD_PBR_SELF && !fmd_pbr_probe(ctx, sw))
			fmd_switch_set_up(ctx, sw);
	}
	free(switches);
	free(depth);

	scan_endpoints(ctx);
	discover_new_endpoints(ctx);

	/*
	 * Allocations others made, or changed: no notification says so
	 * (cxl-fmd's reading: the specification defines none for them).
	 */
	for (int i = 0; i < nlds; i++) {
		struct fmd_component *dev = fmd_topology_find(&ctx->topology, lds[i]);

		if (dev && (dev->type == FMD_COMPONENT_MLD ||
			    dev->type == FMD_COMPONENT_MHD))
			fmd_ld_alloc_refresh(ctx, dev);
		/* and the QoS that discovery could not read */
		if (dev && dev->type == FMD_COMPONENT_MLD)
			fmd_mld_qos_refresh(ctx, fmd_to_mld(dev));
	}
	free(lds);

	/* health, which no event says has gone back to normal */
	for (int i = 0; i < ndevs; i++)
		fmd_refresh_health(ctx, fmd_topology_find(&ctx->topology, devs[i]));
	free(devs);

	/* partitions staged for a reset: whether it has come */
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SLD)
		fmd_sld_partition_refresh(ctx, fmd_to_sld(comp));

	/* the switches behind those that are read, then the PIDs of them all */
	fmd_pbr_sync(ctx);
	assign_remote_pids(ctx);
	fmd_pbr_pid_conflicts(ctx);
	/* and one that two of this FM's have, the one's alone */
	fmd_pbr_pid_update(ctx);

	/*
	 * Before Linux 6.17: the components not asked for notifications for
	 * want of a wildcard listener that may open now, a listener a new
	 * component's ask opened above too. Last: a switch is sent nothing
	 * before it is known to be this FM's still (fmd_pbr_recheck()).
	 */
	fmd_events_reask(ctx);

	/* the "local" host, of devices this re-scan found */
	local_host_decide(ctx);

	added = ctx->topology.added - added;
	removed = ctx->topology.removed - removed;
	if (added || removed)
		fmd_info(ctx, "Re-scan: %u component(s) added, %u removed: "
			 "%d switch(es), %d device(s), %d LD(s), %d host(s)",
			 added, removed, root->switch_count, root->device_count,
			 root->ld_count, root->host_count);
	pthread_rwlock_unlock(&ctx->fabric_lock);

	return added;
}

/*
 * Main discovery entry point
 */
int fmd_discover(struct fmd_ctx *ctx)
{
	int count;

	if (!ctx || !ctx->cxlmi)
		return -1;

	scan_endpoints(ctx);
	count = discover_new_endpoints(ctx);
	if (count < 0)
		return -1;

	/* the switches behind those that were found, and a PID for those of
	 * them that have none and no primary FM */
	fmd_pbr_sync(ctx);
	assign_remote_pids(ctx);
	/* a PID that two of what was found have */
	fmd_pbr_pid_conflicts(ctx);

	local_host_decide(ctx);

	fmd_info(ctx, "Discovery complete: %d switch(es), %d device(s), %d LD(s), %d host(s)",
		 ctx->topology.root->switch_count,
		 ctx->topology.root->device_count,
		 ctx->topology.root->ld_count,
		 ctx->topology.root->host_count);

	return count;
}

/*
 * Mock: whether the switch has a bind or unbind under way. A component runs
 * one background command at a time, and answers another with Busy.
 */
static bool mock_bg_busy(struct fmd_switch *sw)
{
	/* an emulated Configure PID Binding (src/pid_bind.c) */
	if (sw->mock_pid_done_ms)
		return true;
	for (int v = 0; v < sw->num_vcs; v++) {
		for (int i = 0; i < sw->vcs[v].num_vppbs; i++) {
			if (sw->vcs[v].vppbs[i].mock_done_ms)
				return true;
		}
	}
	return false;
}

/* @ts, a CLOCK_REALTIME time, in nanoseconds since the Unix epoch */
static uint64_t timespec_ns(const struct timespec *ts)
{
	return (uint64_t)ts->tv_sec * 1000000000ULL + ts->tv_nsec;
}

void fmd_mock_binding_record(struct fmd_switch *sw, int which, uint8_t vcs_id,
			     const struct fmd_vppb *vppb)
{
	static const uint8_t vs_uuid[16] = CXLMI_EVENT_UUID_VIRTUAL_SWITCH;
	struct cxlmi_event_record rec = { 0 };
	struct timespec ts;

	memcpy(rec.uuid, vs_uuid, sizeof(vs_uuid));
	rec.length = 0x80;
	rec.flags[0] = (uint8_t)which;		/* Event Record Severity */
	rec.handle = (uint16_t)(0x8000 | ++sw->mock_record_handle);
	clock_gettime(CLOCK_REALTIME, &ts);
	rec.timestamp = timespec_ns(&ts);
	rec.data[0] = vcs_id;			/* 30h VCS ID */
	rec.data[1] = vppb->vppb_id;		/* 31h vPPB ID */
	rec.data[2] = 0x00;			/* 32h Event Type: Binding Change */
	rec.data[3] = vppb->binding_status;	/* 33h vPPB Binding Status */
	rec.data[4] = vppb->bound_port_id;	/* 34h vPPB Port ID */
	rec.data[5] = vppb->bound_ld_id;	/* 35h vPPB LD ID */
	fmd_log_add(&sw->base, which, &rec);
}

/*
 * Mock: how the mock switch answers a Bind vPPB or Unbind vPPB
 * (@opcode) of @vppb, given its "bind_result" or "unbind_result":
 *  - busy: Busy, at once, as a switch running another background command
 *    does; unsupported: Unsupported, at once. Each is then what the same
 *    return code from a switch is.
 *  - invalid_input, internal_error: Background Command Started. When it is
 *    over the vPPB is as it was, a Binding Change goes to the Warning log
 *    ("Failed bind and unbind operations generate events to the Warning
 *    Event Log", Table 7-80), and Background Operation Status has the
 *    return code. Even with no bind_time_ms: the outcome is in 0002h.
 *  - success, with bind_time_ms: Background Command Started, and the vPPB
 *    becomes @next, @port, @ld when it is over.
 * Returns FMD_OP_STARTED, -EAGAIN or -EIO, or 0 for a success at once, which
 * the caller makes.
 */
static int mock_bg_start(struct fmd_ctx *ctx, struct fmd_switch *sw,
			 struct fmd_vppb *vppb, uint16_t opcode,
			 enum fmd_vppb_binding_status next, uint8_t port,
			 uint8_t ld)
{
	uint16_t result = opcode == 0x5201 ? sw->mock_bind_result :
					     sw->mock_unbind_result;
	const char *what = opcode == 0x5201 ? "bind" : "unbind";

	if (result == CXLMI_RET_BUSY) {
		fmd_warn(ctx, "%s: mock %s vPPB: the switch is busy", sw->base.id,
			 what);
		return -EAGAIN;
	}
	if (result == CXLMI_RET_UNSUPPORTED) {
		fmd_err(ctx, "%s: mock %s vPPB failed: %d (%s)", sw->base.id,
			what, result, cxlmi_cmd_retcode_tostr(result));
		return -EOPNOTSUPP;
	}
	if (result == CXLMI_RET_SUCCESS && !sw->mock_bind_time_ms)
		return 0;
	if (mock_bg_busy(sw))
		return -EAGAIN;

	if (result != CXLMI_RET_SUCCESS) {
		/* it fails: the vPPB stays what it is */
		next = vppb->binding_status;
		port = vppb->bound_port_id;
		ld = vppb->bound_ld_id;
	}
	vppb->binding_status = FMD_VPPB_BUSY;
	vppb->mock_next_status = next;
	vppb->mock_next_port_id = port;
	vppb->mock_next_ld_id = ld;
	vppb->mock_done_ms = fmd_mono_ms() + sw->mock_bind_time_ms;
	sw->mock_bg_opcode = opcode;
	sw->mock_bg_rc = result;
	return FMD_OP_STARTED;
}

/*
 * The vPPB that a bind target is already bound to, NULL if it is unused.
 *
 * The target is a physical port, or one LD of the MLD on it when @ld_id is
 * not FFFFh. A port bound as a whole is in use whatever is asked for, and an
 * LD is in use when that LD is bound. Asking for the whole of a port that has
 * an LD bound finds that LD.
 */
struct fmd_vppb *fmd_switch_bind_target_user(struct fmd_switch *sw,
					     uint8_t port_id, uint16_t ld_id,
					     struct fmd_vcs **user)
{
	for (int v = 0; v < sw->num_vcs; v++) {
		struct fmd_vcs *vcs = &sw->vcs[v];

		for (int i = 0; i < vcs->num_vppbs; i++) {
			struct fmd_vppb *vppb = &vcs->vppbs[i];

			if (!fmd_vppb_port_bound(vppb->binding_status))
				continue;
			if (vppb->bound_port_id != port_id)
				continue;
			if (vppb->binding_status == FMD_VPPB_BOUND_LD &&
			    ld_id != 0xFFFF && vppb->bound_ld_id != ld_id)
				continue;

			*user = vcs;
			return vppb;
		}
	}
	return NULL;
}

/*
 * Whether @vppb, as read, holds port @port_id, and LD @ld_id of it
 * (FMD_LD_NONE: the whole port). Bound Port ID is "Valid only when Binding
 * Status is 02h or 03h", and Bound LD ID "Valid only when vPPB[Start vPPB]
 * Binding Status is 03h" (Table 7-34).
 */
static bool vppb_holds(const struct fmd_vppb *vppb, uint8_t port_id,
		       uint16_t ld_id)
{
	if (ld_id == FMD_LD_NONE)
		return vppb->binding_status == FMD_VPPB_BOUND_PHYSICAL_PORT &&
		       vppb->bound_port_id == port_id;
	return vppb->binding_status == FMD_VPPB_BOUND_LD &&
	       vppb->bound_port_id == port_id && vppb->bound_ld_id == ld_id;
}

int fmd_vppb_errno(uint16_t rc)
{
	switch (rc) {
	case CXLMI_RET_RETRY:
	case CXLMI_RET_BUSY:
		return -EAGAIN;
	case CXLMI_RET_UNSUPPORTED:
		/* Bind and Unbind vPPB are optional (Table 7-31) */
		return -EOPNOTSUPP;
	case CXLMI_RET_INPUT:
		return -EPROTO;
	default:
		return -EIO;
	}
}

/*
 * Mock: what @sw does with the Bind vPPB or Unbind vPPB (@opcode) it would
 * now be sent (fmd_mock_fault()), sent again once if it answers Retry
 * Required, as it is to a switch.
 */
static int mock_vppb_fault(struct fmd_ctx *ctx, struct fmd_switch *sw,
			   uint16_t opcode, bool *acted)
{
	int rc = fmd_mock_fault(ctx, sw->base.id, opcode, acted);

	if (rc == CXLMI_RET_RETRY)
		rc = fmd_mock_fault(ctx, sw->base.id, opcode, acted);
	return rc;
}

static int vppb_cmd_result(struct fmd_ctx *ctx, struct fmd_switch *sw, int rc,
			   uint8_t vcs_id, uint8_t vppb_id, bool bind);

/*
 * What @sw answered, @rc, to Bind vPPB (@bind) or Unbind vPPB of vPPB
 * @vppb_id in VCS @vcs_id, sent again once if it answered Retry Required.
 * Logged; once the switch has taken the command, its VCSs are read again.
 * Returns FMD_OP_STARTED if it carries the command out in the background,
 * 0 if it has done so, or the error fmd_vppb_bind() returns.
 */
static int vppb_cmd_result(struct fmd_ctx *ctx, struct fmd_switch *sw, int rc,
			   uint8_t vcs_id, uint8_t vppb_id, bool bind)
{
	const char *what = bind ? "bind" : "unbind";

	if (rc == CXLMI_RET_RETRY) {
		fmd_warn(ctx, "%s: %s vPPB: Retry Required, twice", sw->base.id,
			 what);
		return -EAGAIN;
	}
	if (rc == CXLMI_RET_BUSY) {
		/* it runs one background command at a time */
		fmd_warn(ctx, "%s: %s vPPB: the switch is busy", sw->base.id, what);
		return -EAGAIN;
	}
	if (rc < 0) {
		/*
		 * Not sent, sent and not answered, or answered with a
		 * response that could not be read: libcxlmi tells these
		 * apart no more than the request can (it has no identifier,
		 * Table 7-35). Whether the switch did it is not known.
		 */
		fmd_err(ctx, "%s: %s vPPB: no response could be read (%d): "
			"whether the switch %s is not known", sw->base.id, what,
			rc, bind ? "bound" : "unbound");
		return -EREMOTEIO;
	}
	if (rc && rc != CXLMI_RET_BACKGROUND) {
		fmd_err(ctx, "%s: %s vPPB failed: %d (%s)",
			sw->base.id, what, rc, cxlmi_cmd_retcode_tostr(rc));
		return fmd_vppb_errno(rc);
	}

	/* Refresh VCS state to reflect the change */
	fmd_vcs_refresh(ctx, sw);

	fmd_info(ctx, "%s: %s of vPPB %d in VCS %d %s",
		 sw->base.id, what, vppb_id, vcs_id,
		 rc == CXLMI_RET_BACKGROUND ? "started" : "done");
	return rc == CXLMI_RET_BACKGROUND ? FMD_OP_STARTED : 0;
}

/*
 * Bind a physical port (or MLD LD) to a vPPB: Bind vPPB (5201h), CXL r4.0
 * Section 7.6.7.2.2.
 *
 * What the specification asks of a bind, and is checked here before the
 * switch is asked:
 *  - @vcs_id is a Virtual CXL Switch ID and @vppb_id the index of the vPPB
 *    within that VCS (Table 7-35). Neither is an index into sw->vcs.
 *  - The vPPB is unbound, and the port is unused: "The Fabric Manager can
 *    bind any unused physical port to the unbound vPPB" (Section 7.2.3.1).
 *    An SLD port is bound to only one VCS; an LD is bound to a host or is
 *    unbound (Section 7.3.4).
 *  - LD ID is the LD-ID if the target port is an MLD port and FFFFh for
 *    other endpoint types (Table 7-35).
 *
 * The VCSs are read first, and the bind is decided on VCS @vcs_id only as
 * just read whole: -ESTALE if it could not be read, -E2BIG if it has more
 * vPPBs than cxl-fmd reads (a binding past them is not seen). Other VCSs
 * are taken as last read: the target in use there is judged on that.
 *
 * Returns 0 once the switch has bound the vPPB and the read after it shows
 * it bound to the target, FMD_OP_STARTED if it is binding it in the
 * background, FMD_OP_UNCONFIRMED if it answered Success and the read after
 * it does not show the binding (or could not be made), -EINVAL for a VCS,
 * vPPB or LD that does not exist, -EALREADY if the vPPB is not unbound,
 * -EBUSY if the target is bound to a vPPB, -EAGAIN if the switch answered
 * Busy, or Retry Required twice, -EOPNOTSUPP if it answered Unsupported,
 * -EPROTO if Invalid Input, -EIO if it refused otherwise, and -EREMOTEIO
 * if no response could be read (libcxlmi's rc < 0), so that whether the
 * switch bound is not known. fmd_vppb_unbind() returns the same.
 */
int fmd_vppb_bind(struct fmd_ctx *ctx, struct fmd_switch *sw,
		  uint8_t vcs_id, uint8_t vppb_id,
		  uint8_t port_id, uint16_t ld_id)
{
	struct cxlmi_cmd_fmapi_bind_vppb_req req;
	struct cxlmi_tunnel_info tbuf, *ti;
	struct fmd_vcs *vcs, *user_vcs = NULL;
	struct fmd_vppb *vppb, *user;
	struct fmd_port *target_port;
	bool acted = false;
	int rc, frc;

	if (!ctx || !sw)
		return -EINVAL;
	/*
	 * A PBR switch whose primary FM is not this one, or that has none:
	 * Bind vPPB is not a command it accepts from this FM, and what it
	 * has is not this FM's to bind (fmd_pbr_recheck())
	 */
	if (fmd_pbr_observe_only(sw)) {
		fmd_warn(ctx, "%s: not this FM's PBR switch now: nothing is "
			 "bound", sw->base.id);
		return -ESTALE;
	}

	/* decide on what the switch has now, not on what discovery found */
	fmd_vcs_refresh(ctx, sw);

	switch (fmd_vcs_check(sw, vcs_id)) {
	case FMD_VCS_UNREAD:
		fmd_warn(ctx, "%s: VCS %d could not be read: nothing is bound",
			 sw->base.id, vcs_id);
		return -ESTALE;
	case FMD_VCS_TRUNCATED:
		fmd_warn(ctx, "%s: VCS %d is not read whole: nothing is bound",
			 sw->base.id, vcs_id);
		return -E2BIG;
	default:
		break;
	}

	vcs = fmd_switch_find_vcs(sw, vcs_id);
	if (!vcs) {
		fmd_err(ctx, "%s: no VCS %d", sw->base.id, vcs_id);
		return -EINVAL;
	}

	vppb = fmd_vcs_find_vppb(vcs, vppb_id);
	if (!vppb) {
		fmd_err(ctx, "%s: no vPPB %d in VCS %d (%d vPPBs)",
			sw->base.id, vppb_id, vcs_id, vcs->num_vppbs);
		return -EINVAL;
	}

	if (vppb->binding_status != FMD_VPPB_UNBOUND) {
		fmd_warn(ctx, "%s: vPPB %d in VCS %d is not unbound (status=%d)",
			 sw->base.id, vppb_id, vcs_id, vppb->binding_status);
		return -EALREADY;
	}
	/* a PID binding task is about to bind it (src/pid_bind.c) */
	if (fmd_pid_task_holds(ctx, sw->base.id, vcs_id, vppb_id)) {
		fmd_warn(ctx, "%s: vPPB %d in VCS %d is being bound to a PID",
			 sw->base.id, vppb_id, vcs_id);
		return -EALREADY;
	}

	/* If the port is not in the topology, the switch validates the LD ID */
	target_port = fmd_topology_find_port(&ctx->topology, sw->base.id, port_id);
	if (target_port) {
		bool is_mld = (target_port->conn_dev_type == FMD_CONN_MLD);

		if (is_mld && ld_id == 0xFFFF) {
			fmd_err(ctx, "%s: MLD port %d requires specific LD-ID (not FFFFh)",
				sw->base.id, port_id);
			return -EINVAL;
		}

		if (!is_mld && ld_id != 0xFFFF) {
			fmd_err(ctx, "%s: non-MLD port %d requires LD-ID=FFFFh (got %d)",
				sw->base.id, port_id, ld_id);
			return -EINVAL;
		}

		/*
		 * Supported LD Count: "Number of additional LDs supported by
		 * this port. All ports must support at least one LD." (Table
		 * 7-21). cxl-fmd reads "additional" as past the one every port
		 * has, so LD-IDs 0 to Supported LD Count; the text can also be
		 * read as the total.
		 */
		if (is_mld && ld_id > target_port->supported_ld_count) {
			fmd_err(ctx, "%s: LD-ID %d is past the %d LDs port %d supports",
				sw->base.id, ld_id,
				target_port->supported_ld_count + 1, port_id);
			return -EINVAL;
		}
	}

	user = fmd_switch_bind_target_user(sw, port_id, ld_id, &user_vcs);
	if (user) {
		if (user->binding_status == FMD_VPPB_BOUND_LD)
			fmd_warn(ctx, "%s: LD %d of port %d is bound to vPPB %d in VCS %d",
				 sw->base.id, user->bound_ld_id, port_id,
				 user->vppb_id, user_vcs->vcs_id);
		else
			fmd_warn(ctx, "%s: port %d is bound to vPPB %d in VCS %d",
				 sw->base.id, port_id, user->vppb_id,
				 user_vcs->vcs_id);
		return -EBUSY;
	}

	if (unlikely(fmd_is_mock(ctx))) {
		/* Mock mode - update local state only */
		fmd_info(ctx, "%s: mock bind vPPB %d in VCS %d to port %d%s",
			 sw->base.id, vppb_id, vcs_id, port_id,
			 ld_id != 0xFFFF ? " (MLD)" : "");

		/*
		 * a fault of the file: what the switch answers is taken as
		 * it is from a switch
		 */
		frc = mock_vppb_fault(ctx, sw, 0x5201, &acted);
		if (frc && !acted)
			return vppb_cmd_result(ctx, sw, frc, vcs_id, vppb_id, true);

		/* in the background, as a switch does it, or refused */
		rc = mock_bg_start(ctx, sw, vppb, 0x5201, (ld_id != 0xFFFF) ?
				   FMD_VPPB_BOUND_LD : FMD_VPPB_BOUND_PHYSICAL_PORT,
				   port_id, (ld_id != 0xFFFF) ? ld_id : FMD_VPPB_NO_LD);
		if (rc)
			return frc ? vppb_cmd_result(ctx, sw, frc, vcs_id,
						     vppb_id, true) : rc;

		vppb->bound_port_id = port_id;
		vppb->bound_ld_id = (ld_id != 0xFFFF) ? ld_id : FMD_VPPB_NO_LD;

		if (ld_id != 0xFFFF)
			vppb->binding_status = FMD_VPPB_BOUND_LD;
		else
			vppb->binding_status = FMD_VPPB_BOUND_PHYSICAL_PORT;

		fmd_switch_resolve_vppb_bindings(&ctx->topology, sw);
		/* done, and the response lost */
		return frc ? vppb_cmd_result(ctx, sw, frc, vcs_id, vppb_id, true) : 0;
	}

	/* Real hardware - send FM-API command */
	memset(&req, 0, sizeof(req));
	req.vcs_id = vcs_id;
	req.vppb_id = vppb_id;
	req.port_id = port_id;
	req.ld_id = ld_id;

	fmd_info(ctx, "%s: binding vPPB %d in VCS %d to port %d%s",
		 sw->base.id, vppb_id, vcs_id, port_id,
		 ld_id != 0xFFFF ? " (MLD LD)" : "");

	/* the switch may bind in the background: that is not a failure */
	ti = fmd_switch_tunnel(sw, &tbuf);
	rc = cxlmi_cmd_fmapi_bind_vppb(sw->base.ep, ti, &req);
	/* "An optional single retry may resolve the issue" (Table 8-208) */
	if (rc == CXLMI_RET_RETRY)
		rc = cxlmi_cmd_fmapi_bind_vppb(sw->base.ep, ti, &req);
	rc = vppb_cmd_result(ctx, sw, rc, vcs_id, vppb_id, true);
	if (rc)
		return rc;

	/* Success: taken as done only once the vPPB, read, shows it */
	vcs = fmd_switch_find_vcs(sw, vcs_id);
	vppb = vcs && !vcs->stale ? fmd_vcs_find_vppb(vcs, vppb_id) : NULL;
	if (!vppb || !vppb_holds(vppb, port_id, ld_id)) {
		fmd_warn(ctx, "%s: the switch bound vPPB %d in VCS %d, and the "
			 "vPPB %s", sw->base.id, vppb_id, vcs_id,
			 vppb ? "does not read bound to it" : "could not be read");
		return FMD_OP_UNCONFIRMED;
	}
	return 0;
}

/*
 * Unbind a vPPB from its physical port/LD: Unbind vPPB (5202h), CXL r4.0
 * Section 7.6.7.2.3. As for bind, @vcs_id and @vppb_id are the switch's IDs.
 *
 * @option is the Unbind Option of Table 7-36:
 *   0: Wait for port Link Down before unbinding
 *   1: Simulate Managed Hot-Remove
 *   2: Simulate Surprise Hot-Remove
 *
 * The request names only the VCS and the vPPB (Table 7-36): nothing in it
 * says what the vPPB is to hold, so the switch unbinds whatever it holds
 * when the command arrives. The vPPB is read just before, and the command
 * is sent only if that read shows it bound to port @port_id, LD @ld_id
 * (FMD_LD_NONE: the whole port), what the caller means to unbind; or, at
 * 01h, if an unbind of exactly that, which cxl-fmd started, is under way
 * (a forced unbind of a managed one). What the switch does between that
 * read and the command cannot be checked.
 *
 * Returns as fmd_vppb_bind() (FMD_OP_UNCONFIRMED: Success, and the read
 * after it does not show the vPPB unbound), and -ESTALE if the VCS could
 * not be read,
 * -ENOENT if the vPPB holds anything else, or nothing, -EAGAIN as well if
 * it reads 01h for an operation not cxl-fmd's (nothing is sent for any of
 * these), -EINVAL for a reserved @option or a VCS or vPPB the switch does
 * not have.
 */
int fmd_vppb_unbind(struct fmd_ctx *ctx, struct fmd_switch *sw,
		    uint8_t vcs_id, uint8_t vppb_id, uint8_t port_id,
		    uint16_t ld_id, enum fmd_unbind_option option)
{
	struct cxlmi_cmd_fmapi_unbind_vppb_req req;
	struct cxlmi_tunnel_info tbuf, *ti;
	const struct fmd_binding_op *op;
	const char *option_str;
	struct fmd_vcs *vcs;
	struct fmd_vppb *vppb;
	bool acted = false;
	int rc, frc;

	if (!ctx || !sw)
		return -EINVAL;

	switch (option) {
	case FMD_UNBIND_WAIT_FOR_CLEAN:
		option_str = "wait-for-clean";
		break;
	case FMD_UNBIND_MANAGED_HOT_REMOVE:
		option_str = "managed";
		break;
	case FMD_UNBIND_SURPRISE_HOT_REMOVE:
		option_str = "surprise";
		break;
	default:
		/* all other encodings are reserved */
		return -EINVAL;
	}
	/* nor Unbind vPPB: see fmd_vppb_bind() */
	if (fmd_pbr_observe_only(sw)) {
		fmd_warn(ctx, "%s: not this FM's PBR switch now: vPPB %d is "
			 "not unbound", sw->base.id, vppb_id);
		return -ESTALE;
	}

	/* the last read before the command */
	fmd_vcs_refresh(ctx, sw);

	vcs = fmd_switch_find_vcs(sw, vcs_id);
	if ((vcs && vcs->stale) ||
	    (!vcs && fmd_vcs_check(sw, vcs_id) == FMD_VCS_UNREAD)) {
		fmd_warn(ctx, "%s: VCS %d could not be read: vPPB %d is not "
			 "unbound", sw->base.id, vcs_id, vppb_id);
		return -ESTALE;
	}
	if (!vcs) {
		fmd_err(ctx, "%s: no VCS %d", sw->base.id, vcs_id);
		return -EINVAL;
	}

	vppb = fmd_vcs_find_vppb(vcs, vppb_id);
	if (!vppb) {
		fmd_err(ctx, "%s: no vPPB %d in VCS %d (%d vPPBs)",
			sw->base.id, vppb_id, vcs_id, vcs->num_vppbs);
		return -EINVAL;
	}

	/* Check if vPPB is bound */
	if (vppb->binding_status == FMD_VPPB_UNBOUND) {
		fmd_warn(ctx, "%s: vPPB %d in VCS %d is not bound",
			 sw->base.id, vppb_id, vcs_id);
		return -ENOENT;
	}

	/* Don't allow unbinding USP (vPPB #0) */
	if (vppb_id == 0) {
		fmd_err(ctx, "%s: cannot unbind USP vPPB (vPPB #0) in VCS %d",
			sw->base.id, vcs_id);
		return -EPERM;
	}

	if (vppb->binding_status == FMD_VPPB_BUSY) {
		/* 01h has no port or LD: only an unbind of ours says what */
		op = fmd_binding_op_find(ctx, sw->base.id, vcs_id, vppb_id);
		if (!op || op->kind != FMD_BIND_OP_UNBIND || !op->task_id[0] ||
		    op->key.port_id != port_id || op->key.ld_id != ld_id) {
			fmd_warn(ctx, "%s: vPPB %d in VCS %d is being bound or "
				 "unbound", sw->base.id, vppb_id, vcs_id);
			return -EAGAIN;
		}
	} else if (!vppb_holds(vppb, port_id, ld_id)) {
		fmd_warn(ctx, "%s: vPPB %d in VCS %d now holds status %02xh, "
			 "port %d, LD %d, not port %d LD %d: not unbound",
			 sw->base.id, vppb_id, vcs_id, vppb->binding_status,
			 vppb->bound_port_id, vppb->bound_ld_id, port_id, ld_id);
		return -ENOENT;
	}

	if (unlikely(fmd_is_mock(ctx))) {
		/* Mock mode - update local state only */
		fmd_info(ctx, "%s: mock unbind vPPB %d in VCS %d (%s hot-remove)",
			 sw->base.id, vppb_id, vcs_id, option_str);

		frc = mock_vppb_fault(ctx, sw, 0x5202, &acted);
		if (frc && !acted)
			return vppb_cmd_result(ctx, sw, frc, vcs_id, vppb_id, false);

		rc = mock_bg_start(ctx, sw, vppb, 0x5202, FMD_VPPB_UNBOUND, 0,
				   FMD_VPPB_NO_LD);
		if (rc)
			return frc ? vppb_cmd_result(ctx, sw, frc, vcs_id,
						     vppb_id, false) : rc;

		fmd_vppb_set_unbound(vppb);
		vppb->bound_pbr_id = 0;

		/* done, and the response lost */
		return frc ? vppb_cmd_result(ctx, sw, frc, vcs_id, vppb_id, false) : 0;
	}

	/* Real hardware - send FM-API command */
	memset(&req, 0, sizeof(req));
	req.vcs_id = vcs_id;
	req.vppb_id = vppb_id;
	req.option = (uint8_t)option;

	fmd_info(ctx, "%s: unbinding vPPB %d in VCS %d (%s hot-remove)",
		 sw->base.id, vppb_id, vcs_id, option_str);

	/* as for bind, the switch may do this in the background */
	ti = fmd_switch_tunnel(sw, &tbuf);
	rc = cxlmi_cmd_fmapi_unbind_vppb(sw->base.ep, ti, &req);
	if (rc == CXLMI_RET_RETRY)
		rc = cxlmi_cmd_fmapi_unbind_vppb(sw->base.ep, ti, &req);
	rc = vppb_cmd_result(ctx, sw, rc, vcs_id, vppb_id, false);
	if (rc)
		return rc;

	/* Success: taken as done only once the vPPB, read, is unbound */
	vcs = fmd_switch_find_vcs(sw, vcs_id);
	vppb = vcs && !vcs->stale ? fmd_vcs_find_vppb(vcs, vppb_id) : NULL;
	if (!vppb || vppb->binding_status != FMD_VPPB_UNBOUND) {
		fmd_warn(ctx, "%s: the switch unbound vPPB %d in VCS %d, and the "
			 "vPPB %s", sw->base.id, vppb_id, vcs_id,
			 vppb ? "does not read unbound" : "could not be read");
		return FMD_OP_UNCONFIRMED;
	}
	return 0;
}

/*
 * How a background bind or unbind on a switch is doing: Background
 * Operation Status (0002h), CXL r4.0 Table 8-217.
 */
int fmd_switch_bg_status(struct fmd_ctx *ctx, struct fmd_switch *sw,
			 uint16_t opcode, int *percent, uint16_t *rc)
{
	struct cxlmi_cmd_bg_op_status_rsp rsp = { 0 };
	struct cxlmi_tunnel_info tbuf;
	int ret;

	*percent = 0;
	*rc = CXLMI_RET_SUCCESS;

	if (unlikely(fmd_is_mock(ctx))) {
		/* Mock: the operation is over when its time is up */
		bool running, acted;

		ret = fmd_mock_fault(ctx, sw->base.id, 0x0002, &acted);
		if (ret) {
			fmd_warn(ctx, "%s: background operation status failed: %d",
				 sw->base.id, ret);
			return -EIO;
		}

		running = mock_bg_advance(sw);
		/* the return code of the last command run in the background */
		if (sw->mock_bg_opcode == opcode)
			*rc = sw->mock_bg_rc;
		if (running) {
			*percent = 50;
			return 1;
		}
		fmd_switch_resolve_vppb_bindings(&ctx->topology, sw);
		*percent = 100;
		return 0;
	}

	ret = cxlmi_cmd_bg_op_status(sw->base.ep, fmd_switch_tunnel(sw, &tbuf),
				     &rsp);
	if (ret) {
		fmd_warn(ctx, "%s: background operation status failed: %d",
			 sw->base.id, ret);
		return -EIO;
	}

	/* Bit[0]: in progress; Bits[7:1]: Percentage Complete */
	*percent = rsp.status >> 1;
	if (rsp.status & 0x01)
		return 1;

	/*
	 * Return Code is that of "the last command executed in the
	 * background", and is valid when Percentage Complete is 100. If
	 * that command is not ours, the switch has run another since: how
	 * ours ended is then only in what the vPPB is now, which the caller
	 * looks at in any case.
	 */
	if (rsp.opcode == opcode && *percent == 100)
		*rc = rsp.returncode;
	*percent = 100;
	return 0;
}

/*
 * Commands sent by requests that hold fabric_lock shared. libcxlmi does not
 * keep two commands on one endpoint apart, and two readers may be on the
 * same one. One lock for all endpoints: there are two such commands, both
 * short, and a reader that sends one is the exception.
 */
static pthread_mutex_t cci_read_lock = PTHREAD_MUTEX_INITIALIZER;

void fmd_cci_read_lock(void)
{
	pthread_mutex_lock(&cci_read_lock);
}

void fmd_cci_read_unlock(void)
{
	pthread_mutex_unlock(&cci_read_lock);
}

/*
 * Where Get and Set Timestamp go. A device on an endpoint of its own takes
 * them directly. Behind a switch, only an MLD can be reached: its port is
 * one of the "switch MLD Ports" that are valid targets of the Tunnel
 * Management Command (Section 7.6.7.3.1), as in discover_port_device(). An
 * SLD on a switch port is not one, and is not asked at all
 * (fmd_sld_behind_switch()). The tunnel is in *@ti, CXLMI_NO_TUNNEL or
 * @buf; returns false, with nothing to send, for an MLD that has no path
 * (fmd_mld_path()).
 */
static bool timestamp_tunnel(struct fmd_component *comp,
			     struct cxlmi_tunnel_info *buf,
			     struct cxlmi_tunnel_info **ti)
{
	*ti = CXLMI_NO_TUNNEL;
	if (comp->type == FMD_COMPONENT_MLD)
		return fmd_mld_tunnel(fmd_to_mld(comp), buf, ti);
	return true;
}

/*
 * Get device timestamp - abstraction for Get Timestamp (0300h)
 *
 * For real hardware: calls cxlmi_cmd_get_timestamp()
 * For mock mode: returns current system time
 *
 * Returns timestamp in nanoseconds since Unix epoch, or 0 on error or, on
 * real hardware, for an SLD on a switch port, which is not asked.
 */
uint64_t fmd_get_device_timestamp(struct fmd_component *comp)
{
	struct timespec ts;

	if (!comp || !comp->fabric)
		return 0;

	/* Real hardware: call CCI command */
	if (likely(comp->ep)) {
		struct cxlmi_cmd_get_timestamp_rsp rsp = {0};
		struct cxlmi_tunnel_info tbuf, *ti;
		int rc;

		if (fmd_sld_behind_switch(comp) ||
		    !timestamp_tunnel(comp, &tbuf, &ti))
			return 0;

		/* sent by a reader: see fmd_cci_read_lock() */
		fmd_cci_read_lock();
		rc = cxlmi_cmd_get_timestamp(comp->ep, ti, &rsp);
		fmd_cci_read_unlock();

		return rc == 0 ? rsp.timestamp : 0;
	}

	/* Mock mode: return current system time */
	if (clock_gettime(CLOCK_REALTIME, &ts) == 0)
		return timespec_ns(&ts);

	return 0;
}

/*
 * Set device timestamp - abstraction for Set Timestamp (0301h)
 *
 * For real hardware: calls cxlmi_cmd_set_timestamp()
 * For mock mode: no-op (accepts the value but doesn't persist)
 *
 * Returns 0 on success, negative on error.
 */
int fmd_set_device_timestamp(struct fmd_component *comp, uint64_t timestamp_ns)
{
	int rc;

	if (!comp || !comp->fabric)
		return -1;

	/* Real hardware: call CCI command */
	if (likely(comp->ep)) {
		struct cxlmi_cmd_set_timestamp_req req = {
			.timestamp = timestamp_ns
		};

		struct cxlmi_tunnel_info tbuf, *ti;

		if (fmd_sld_behind_switch(comp) ||
		    !timestamp_tunnel(comp, &tbuf, &ti))
			return -EOPNOTSUPP;

		rc = cxlmi_cmd_set_timestamp(comp->ep, ti, &req);
		/* libcxlmi's -EOPNOTSUPP is not "nothing to send it to" */
		return rc < 0 ? -EIO : rc;
	}

	/* Mock mode: accept silently (no persistence needed) */
	return 0;
}

/*
 * Get security state - abstraction for Get Security State (4500h)
 *
 * For real hardware: calls cxlmi_cmd_memdev_get_security_state()
 * For mock mode: returns 0 (security disabled)
 *
 * Returns security state bitmask, or 0 on error/mock mode.
 * Security state bits:
 *   Bit 0: User Passphrase Set (security enabled)
 *   Bit 1: Master Passphrase Set
 *   Bit 2: Locked
 *   Bit 3: Frozen
 *   Bit 4: User Passphrase Attempt Count Reached
 *   Bit 5: Master Passphrase Attempt Count Reached
 */
uint32_t fmd_get_security_state(struct fmd_component *comp, int ld_id)
{
	struct cxlmi_cmd_memdev_get_security_state_rsp rsp = {0};
	struct cxlmi_tunnel_info ti_buf, *ti = CXLMI_NO_TUNNEL;

	if (!comp || unlikely(!comp->ep) || fmd_sld_behind_switch(comp))
		return 0;

	if (comp->type == FMD_COMPONENT_MLD &&
	    !fmd_mld_ld_tunnel(fmd_to_mld(comp), ld_id, &ti_buf, &ti))
		return 0;

	int rc;

	/* sent by a reader: see fmd_cci_read_lock() */
	fmd_cci_read_lock();
	rc = cxlmi_cmd_memdev_get_security_state(comp->ep, ti, &rsp);
	fmd_cci_read_unlock();
	if (rc != 0)
		return 0;

	return rsp.security_state;
}


/*
 * The route Get and Set LD Allocations of MLD or Multi-Headed device @dev
 * go on: *@ep through *@ti. An MLD's own CCI, along its path if it is on a
 * switch port (fmd_mld_path()); a Multi-Headed device's LD Pool CCI
 * (fmd_mhd_pool_route()). Returns 0, -ENODEV for a mock, whose LDs are
 * changed with nothing sent, or -EOPNOTSUPP if the MLD has no path or no
 * LD Pool CCI of the Multi-Headed device is known.
 */
static int ld_alloc_route(struct fmd_ctx *ctx, struct fmd_component *dev,
			  struct cxlmi_endpoint **ep, struct cxlmi_tunnel_info **ti,
			  struct cxlmi_tunnel_info *buf)
{
	if (dev->type == FMD_COMPONENT_MLD) {
		struct fmd_mld *mld = fmd_to_mld(dev);

		if (!mld->base.ep)
			return -ENODEV;
		*ep = mld->base.ep;
		return fmd_mld_tunnel(mld, buf, ti) ? 0 : -EOPNOTSUPP;
	}
	if (unlikely(fmd_is_mock(ctx)))
		return -ENODEV;
	return fmd_mhd_pool_route(fmd_to_mhd(dev), ep, ti, buf);
}

/* The Memory Granularity of @dev in bytes, as last read; 0 if not read */
static uint64_t ld_alloc_granularity(const struct fmd_component *dev)
{
	uint8_t units = fmd_ld_pool_field((struct fmd_component *)dev,
					  memory_granularity);

	return (uint64_t)units * CXL_CAPACITY_UNIT;
}

static void ld_alloc_set_granularity(struct fmd_component *dev, uint8_t code)
{
	/* Memory Granularity: 0h = 256 MB, 1h = 512 MB, 2h = 1 GB */
	fmd_ld_pool_field(dev, memory_granularity) = 1 << code;
}

/*
 * Get LD Allocations (5401h) for LDs @start to @start + @count - 1 of @dev,
 * on @ep through @ti, as many at a time as fit a response: the size of
 * each in @bytes, its Range 2 Allocation Multiplier in @range2, and the
 * Memory Granularity code in *@code. Each multiplier "is multiplied with
 * Memory Granularity to calculate the memory allocation range in bytes"
 * (CXL r4.0 Table 7-49).
 *
 * Returns the number of LDs read, from @start on, which the device may
 * answer fewer of than asked (it returns min(limit, LDs enabled)), or -EIO
 * if not even the first could be: a failed command, a response for other
 * LDs than asked, a reserved granularity, a change of granularity between
 * pages, or a size past 64 bits. *@complete, if @complete is not NULL, is
 * false when one of those stopped the read after the first page, so that
 * LDs from @start plus the number returned on were not read; a device
 * that answers no more LDs leaves it true.
 */
static int get_ld_allocations(struct fmd_ctx *ctx, struct fmd_component *dev,
			      struct cxlmi_endpoint *ep, struct cxlmi_tunnel_info *ti,
			      uint8_t start, unsigned int count, uint64_t *bytes,
			      uint64_t *range2, uint8_t *code, bool *complete)
{
	struct cxlmi_cmd_fmapi_get_ld_allocations_req req;
	struct cxlmi_cmd_fmapi_get_ld_allocations_rsp *rsp;
	unsigned int got = 0;
	bool whole = true;
	int rc;

	rsp = calloc(1, sizeof(*rsp) +
		     FMD_CCI_LIST_MAX * sizeof(rsp->ld_allocation_list[0]));
	if (!rsp)
		return -ENOMEM;

	while (got < count) {
		unsigned int want = fmd_cci_list_fit(dev, 4, 16, count - got);

		req.start_ld_id = start + got;
		req.ld_allocation_list_limit = want;
		memset(rsp, 0, sizeof(*rsp) +
		       FMD_CCI_LIST_MAX * sizeof(rsp->ld_allocation_list[0]));
		rc = cxlmi_cmd_fmapi_get_ld_allocations(ep, ti, &req, rsp);
		if (rc || rsp->start_ld_id != req.start_ld_id ||
		    rsp->memory_granularity > 2 ||
		    (got && rsp->memory_granularity != *code)) {
			fmd_warn(ctx, "%s: cannot read the allocation of LD %u: %d",
				 dev->id, req.start_ld_id, rc);
			whole = false;
			break;
		}
		*code = rsp->memory_granularity;
		FMD_CCI_LIST_CLAMP(rsp->ld_allocation_list_len, want);
		if (rsp->ld_allocation_list_len == 0)
			break;
		for (int i = 0; i < rsp->ld_allocation_list_len; i++) {
			struct cxlmi_cmd_fmapi_ld_allocations_list *a =
				&rsp->ld_allocation_list[i];
			uint64_t units;

			if (__builtin_add_overflow(a->range_1_allocation_mult,
						   a->range_2_allocation_mult, &units) ||
			    __builtin_mul_overflow(units, (uint64_t)CXL_CAPACITY_UNIT << *code,
						   &bytes[got])) {
				fmd_warn(ctx, "%s: LD %u allocation does not fit in 64 bits",
					 dev->id, start + got);
				whole = false;
				goto out;
			}
			range2[got++] = a->range_2_allocation_mult;
		}
	}
out:
	free(rsp);
	if (complete)
		*complete = whole;
	return got ? (int)got : -EIO;
}

/*
 * @ld's allocation has been read: it is known again, and the journal's
 * record of a Set LD Allocations whose outcome was not known is ended
 * (src/journal.c)
 */
static void ld_alloc_known(struct fmd_ctx *ctx, struct fmd_ld *ld)
{
	ld->alloc_unknown = false;
	if (ld->journal_id[0]) {
		fmd_journal_end(ctx, ld->journal_id, "Read");
		ld->journal_id[0] = '\0';
	}
}

/*
 * What Get LD Allocations said of @ld of @dev: @bytes allocated, with
 * Range 2 Allocation Multiplier @range2. A change of size is logged.
 */
static void ld_alloc_read(struct fmd_ctx *ctx, struct fmd_component *dev,
			  struct fmd_ld *ld, uint64_t bytes, uint64_t range2)
{
	ld->alloc_range2 = range2;
	if (ld->memory_size != bytes)
		fmd_info(ctx, "%s: LD %u has %" PRIu64 " MB allocated, not %" PRIu64
			 " MB", dev->id, ld->ld_id, bytes >> 20, ld->memory_size >> 20);
	ld->memory_size = bytes;
}

/*
 * Get LD Allocations for @ld alone, on @ep through @ti: @ld takes what it
 * says, and is known again. Returns 0 or the error of get_ld_allocations().
 */
static int read_ld(struct fmd_ctx *ctx, struct fmd_component *dev,
		   struct cxlmi_endpoint *ep, struct cxlmi_tunnel_info *ti,
		   struct fmd_ld *ld)
{
	uint64_t bytes, range2;
	uint8_t code = 0;
	int rc;

	rc = get_ld_allocations(ctx, dev, ep, ti, ld->ld_id, 1, &bytes, &range2, &code,
				NULL);
	if (rc < 0)
		return rc;
	ld_alloc_set_granularity(dev, code);
	ld_alloc_read(ctx, dev, ld, bytes, range2);
	if (ld->alloc_unknown)
		fmd_info(ctx, "%s: LD %u allocation known again", dev->id, ld->ld_id);
	ld_alloc_known(ctx, ld);
	return 0;
}

int fmd_ld_alloc_refresh_ld(struct fmd_ctx *ctx, struct fmd_component *dev,
			    struct fmd_ld *ld)
{
	struct cxlmi_tunnel_info *ti, ti_buf;
	struct cxlmi_endpoint *ep;
	struct fmd_component *child;
	int rc;

	rc = ld_alloc_route(ctx, dev, &ep, &ti, &ti_buf);
	if (rc == -ENODEV)
		return 0;		/* a mock's LDs are what it says */
	if (rc)
		return rc;

	/*
	 * An LD whose allocation is not known (fmd_ld_alloc_set()) has its
	 * chunks counted as if the request was carried out: read before the
	 * domain is made what the LDs have, or nothing is changed.
	 */
	fmd_for_each_child_type(dev, child, FMD_COMPONENT_LD) {
		struct fmd_ld *other = fmd_to_ld(child);

		if (other != ld && other->alloc_unknown) {
			rc = read_ld(ctx, dev, ep, ti, other);
			if (rc)
				return rc;
		}
	}
	rc = read_ld(ctx, dev, ep, ti, ld);
	if (rc)
		return rc;
	return fmd_ld_domain_sync(ctx, dev);
}

int fmd_ld_alloc_refresh(struct fmd_ctx *ctx, struct fmd_component *dev)
{
	struct cxlmi_cmd_fmapi_get_ld_info_rsp ld_info = { 0 };
	uint64_t bytes[FMD_MAX_LD_POOL], range2[FMD_MAX_LD_POOL];
	struct cxlmi_tunnel_info *ti, ti_buf;
	struct cxlmi_endpoint *ep;
	struct fmd_component *child;
	unsigned int count = 0;
	bool complete;
	uint8_t code = 0;
	int rc, got;

	rc = ld_alloc_route(ctx, dev, &ep, &ti, &ti_buf);
	if (rc == -ENODEV)
		return 0;
	if (rc)
		return rc;

	/* Memory Size, as discovery reads it: kept if it cannot be read */
	if (!cxlmi_cmd_fmapi_get_ld_info(ep, ti, &ld_info) && ld_info.memory_size) {
		fmd_ld_pool_field(dev, pool_capacity) = ld_info.memory_size;
		fmd_ld_pool_field(dev, pool_capacity_valid) = true;
	}

	fmd_for_each_child_type(dev, child, FMD_COMPONENT_LD)
		if (fmd_to_ld(child)->ld_id >= count)
			count = fmd_to_ld(child)->ld_id + 1;
	if (!count)
		return 0;
	if (count > FMD_MAX_LD_POOL)
		count = FMD_MAX_LD_POOL;

	got = get_ld_allocations(ctx, dev, ep, ti, 0, count, bytes, range2, &code,
				 &complete);
	if (got < 0)
		return got;	/* nothing changed */

	ld_alloc_set_granularity(dev, code);
	for (int i = 0; i < got; i++) {
		struct fmd_ld *ld = fmd_device_find_ld(dev, i);

		if (!ld)
			continue;
		ld_alloc_read(ctx, dev, ld, bytes[i], range2[i]);
		ld_alloc_known(ctx, ld);
	}
	/*
	 * One not read, past a page that failed, keeps what it had, and is
	 * not known: its allocation as cached may not be the device's
	 * ("Number of LDs enabled in the device", Table 7-48, says it has
	 * one), and the next chunk POST or DELETE of the device reads it
	 * first (fmd_ld_alloc_refresh_ld()).
	 */
	if (!complete) {
		fmd_for_each_child_type(dev, child, FMD_COMPONENT_LD) {
			struct fmd_ld *ld = fmd_to_ld(child);

			if (ld->ld_id >= (unsigned int)got && ld->ld_id < count)
				ld->alloc_unknown = true;
		}
		fmd_warn(ctx, "%s: the allocations of LDs %d to %u were not read: "
			 "not known until they are", dev->id, got, count - 1);
	}
	rc = fmd_ld_domain_sync(ctx, dev);
	return rc ? rc : complete ? 0 : -EAGAIN;
}

/*
 * Whether Set LD Allocations answered with a return code that says the
 * command was not carried out. Invalid Payload Length is checked "prior to
 * processing any command", and Unsupported Mailbox or CCI says it is "not
 * supported on the mailbox or CCI it was issued on" (CXL r4.0 Table
 * 8-208). Invalid Input, Unsupported and Retry Required are taken to
 * change nothing (cxl-fmd's reading: Retry Required "was not completed",
 * as Internal Error, but the one is a request to send it again, and the
 * other is read back).
 */
static bool set_ld_refused(int rc)
{
	switch (rc) {
	case CXLMI_RET_INPUT:
	case CXLMI_RET_UNSUPPORTED:
	case CXLMI_RET_RETRY:
	case CXLMI_RET_PAYLOADLEN:
	case CXLMI_RET_MBUNSUPPORTED:
		return true;
	default:
		return false;
	}
}

int fmd_ld_alloc_set(struct fmd_ctx *ctx, struct fmd_component *dev,
		     struct fmd_ld *ld, uint64_t size_bytes)
{
	struct cxlmi_cmd_fmapi_set_ld_allocations_req *req;
	struct cxlmi_cmd_fmapi_set_ld_allocations_rsp *rsp;
	struct cxlmi_tunnel_info *ti, ti_buf;
	struct cxlmi_endpoint *ep;
	uint64_t granularity, mult;
	int rc;

	rc = ld_alloc_route(ctx, dev, &ep, &ti, &ti_buf);
	if (rc == -ENODEV) {
		bool acted = false;

		/*
		 * a fault of the file, taken as it is from a device (below):
		 * refused, or not known and then read back, which a mock
		 * answers with what the LD has
		 */
		rc = unlikely(fmd_is_mock(ctx)) ?
		     fmd_mock_fault(ctx, dev->id, 0x5402, &acted) : 0;
		if (set_ld_refused(rc)) {
			fmd_warn(ctx, "%s: set LD %u allocation refused: %d",
				 dev->id, ld->ld_id, rc);
			return -EIO;
		}
		if (rc)
			fmd_warn(ctx, "%s: set LD %u allocation: outcome not "
				 "known (%d): read back", dev->id, ld->ld_id, rc);
		if (rc && !acted)
			return 0;
		fmd_info(ctx, "%s: mock set LD %u allocation to %" PRIu64 " MB",
			 dev->id, ld->ld_id, size_bytes >> 20);
		ld->memory_size = size_bytes;
		return 0;
	}
	if (rc) {
		fmd_warn(ctx, "%s: no LD Pool CCI known: pool LD %u not changed",
			 dev->id, ld->ld_id);
		return rc;
	}

	granularity = ld_alloc_granularity(dev);
	mult = granularity ? size_bytes / granularity : 0;
	if (!granularity || size_bytes % granularity || mult < ld->alloc_range2) {
		fmd_warn(ctx, "%s: LD %u cannot have %" PRIu64 " MB: granularity %"
			 PRIu64 " MB, Range 2 %" PRIu64 " units", dev->id, ld->ld_id,
			 size_bytes >> 20, granularity >> 20, ld->alloc_range2);
		return -EINVAL;
	}

	req = calloc(1, sizeof(*req) + sizeof(req->ld_allocation_list[0]));
	rsp = calloc(1, sizeof(*rsp) +
		     FMD_CCI_LIST_MAX * sizeof(rsp->ld_allocation_list[0]));
	if (!req || !rsp) {
		free(req);
		free(rsp);
		return -ENOMEM;
	}
	req->number_ld = 1;
	req->start_ld_id = ld->ld_id;
	req->ld_allocation_list[0].range_1_allocation_mult = mult - ld->alloc_range2;
	req->ld_allocation_list[0].range_2_allocation_mult = ld->alloc_range2;

	rc = cxlmi_cmd_fmapi_set_ld_allocations(ep, ti, req, rsp);
	free(req);
	if (set_ld_refused(rc)) {
		fmd_warn(ctx, "%s: set LD %u allocation refused: %d", dev->id,
			 ld->ld_id, rc);
		free(rsp);
		return -EIO;
	}
	if (rc == 0 && rsp->number_ld >= 1 && rsp->start_ld_id == ld->ld_id &&
	    !__builtin_add_overflow(rsp->ld_allocation_list[0].range_1_allocation_mult,
				    rsp->ld_allocation_list[0].range_2_allocation_mult, &mult) &&
	    !__builtin_mul_overflow(mult, granularity, &mult)) {
		ld->memory_size = mult;
		ld->alloc_range2 = rsp->ld_allocation_list[0].range_2_allocation_mult;
		fmd_info(ctx, "%s: LD %u allocation set to %" PRIu64 " MB", dev->id,
			 ld->ld_id, ld->memory_size >> 20);
		free(rsp);
		return 0;
	}
	free(rsp);

	/*
	 * Neither a response that says what the LD has nor a refusal: an
	 * error that does not say nothing was done, a response that could
	 * not be read (libcxlmi returns a negative errno for one, as for a
	 * message that was not sent or not answered), or a Success for
	 * another LD. What the LD has is read back (cxl-fmd's choice).
	 */
	fmd_warn(ctx, "%s: set LD %u allocation: outcome not known (%d): read back",
		 dev->id, ld->ld_id, rc);
	if (!read_ld(ctx, dev, ep, ti, ld))
		return 0;
	fmd_err(ctx, "%s: LD %u allocation not known: its chunks are kept, and "
		"none is changed until it is read", dev->id, ld->ld_id);
	ld->alloc_unknown = true;
	return -EREMOTEIO;
}

/*
 * Get LD Allocations for the LD, then Set LD Allocations: see
 * fmd_ld_alloc_refresh_ld() and fmd_ld_alloc_set().
 */
static int read_and_set_ld_allocation(struct fmd_ctx *ctx, struct fmd_component *dev,
				      uint8_t ld_id, uint64_t size_bytes)
{
	struct fmd_ld *ld = fmd_device_find_ld(dev, ld_id);
	int rc;

	if (!ld) {
		fmd_warn(ctx, "%s: LD %d not found", dev->id, ld_id);
		return -1;
	}
	if (dev->type == FMD_COMPONENT_MHD && likely(!fmd_is_mock(ctx))) {
		struct cxlmi_endpoint *ep;
		struct cxlmi_tunnel_info *ti, tbuf;

		if (fmd_mhd_pool_route(fmd_to_mhd(dev), &ep, &ti, &tbuf)) {
			fmd_warn(ctx, "%s: no LD Pool CCI known: pool LD %d not changed",
				 dev->id, ld_id);
			return -EOPNOTSUPP;
		}
	}
	rc = fmd_ld_alloc_refresh_ld(ctx, dev, ld);
	if (rc)
		return rc;
	return fmd_ld_alloc_set(ctx, dev, ld, size_bytes);
}

/*
 * Set LD allocation for an MLD via CCI Set LD Allocations (5402h)
 *
 * For mock mode, updates local state only.
 * For hardware mode, Get LD Allocations first, for its Range 2 and the
 * Memory Granularity: see fmd_ld_alloc_set().
 */
int fmd_mld_set_ld_allocation(struct fmd_ctx *ctx, struct fmd_mld *mld,
			      uint8_t ld_id, uint64_t size_bytes)
{
	if (!ctx || !mld)
		return -1;
	return read_and_set_ld_allocation(ctx, &mld->base, ld_id, size_bytes);
}


/*
 * The LD Pool CCI of a Multi-Headed device "may be exposed as an MCTP-based
 * CCI or can be accessed via the Tunnel Management Command command through
 * a head's Mailbox CCI" (CXL r4.0 Section 2.5): the first of the device's
 * routes (struct fmd_route) that is one of the two. An LD Pool CCI is sent
 * its commands with no tunnel; a head's Mailbox CCI with a tunnel to the
 * LD Pool CCI, Target Type 1, "The LD Pool CCI in Multi-Headed devices is
 * targeted using the Target Type field" (Section 7.6.7.3.1). A head's
 * FM-owned LD, or a CCI whose role is not known, is never taken for one.
 * NULL if there is none.
 */
static const struct fmd_route *mhd_pool_route(const struct fmd_mhd *mhd)
{
	for (int i = 0; i < mhd->nroutes; i++) {
		const struct fmd_route *r = &mhd->routes[i];

		if (r->ep && (r->role == FMD_CCI_POOL ||
			      r->role == FMD_CCI_HEAD_MAILBOX))
			return r;
	}
	return NULL;
}

int fmd_mhd_pool_route(struct fmd_mhd *mhd, struct cxlmi_endpoint **ep,
		       struct cxlmi_tunnel_info **ti,
		       struct cxlmi_tunnel_info *buf)
{
	const struct fmd_route *r = mhd_pool_route(mhd);

	if (!r)
		return -EOPNOTSUPP;
	*ep = r->ep;
	*ti = fmd_path_tunnel(&r->path, buf);
	return 0;
}

uint16_t fmd_mhd_pool_route_msg_limit(const struct fmd_mhd *mhd)
{
	const struct fmd_route *r = mhd_pool_route(mhd);

	return r ? r->msg_limit : 0;
}

/*
 * Record that @mhd is reached on @ep, through @ti (CXLMI_NO_TUNNEL for
 * none), at a CCI of @role, of head @head (-1 if not known). A route that
 * is known already is not added twice; past FMD_MAX_ROUTES, none is.
 */
void fmd_mhd_add_route(struct fmd_mhd *mhd, struct cxlmi_endpoint *ep,
		       const struct fmd_path *path, enum fmd_cci_role role,
		       int head, uint16_t msg_limit)
{
	struct fmd_route r = { .ep = ep, .role = role, .head = head,
			       .msg_limit = msg_limit };

	if (path)
		r.path = *path;
	for (int i = 0; i < mhd->nroutes; i++)
		if (mhd->routes[i].ep == ep &&
		    fmd_path_equal(&mhd->routes[i].path, &r.path))
			return;
	if (mhd->nroutes < FMD_MAX_ROUTES)
		mhd->routes[mhd->nroutes++] = r;
}

/*
 * Set LD allocation for an MHD via LD Pool CCI Set LD Allocations (5402h)
 *
 * The pool_ld_id is the device-wide LD index (not head-local LD-ID).
 *
 * For mock mode, updates local state only.
 * For hardware mode, sent on fmd_mhd_pool_route(), or not at all.
 */
int fmd_mhd_set_ld_allocation(struct fmd_ctx *ctx, struct fmd_mhd *mhd,
			      uint8_t pool_ld_id, uint64_t size_bytes)
{
	if (!ctx || !mhd)
		return -1;
	return read_and_set_ld_allocation(ctx, &mhd->base, pool_ld_id, size_bytes);
}


/*
 * The Volatile Capacity of Set Partition Info (4101h) that leaves a device
 * with @next_volatile of volatile capacity in all, in units of 256 MB.
 *
 * @next_volatile is a total, as Next Volatile Capacity is: "the sum of the
 * device's Volatile Only capacity and the capacity that is partitioned for
 * volatile use" (Table 8-310, of Active Volatile Capacity), which is what
 * Memory's StagedVolatileSizeMiB maps to. Volatile Capacity is not:
 * "The amount of partitionable capacity that shall be allocated to
 * volatile capacity, in multiples of 256 MB aligned to the partition
 * alignment requirement reported in the Identify Memory Device command"
 * (Table 8-311), where "Partitionable capacity is equal to (Total Capacity
 * - Volatile Only Capacity - Persistent Only Capacity)" (Section
 * 8.2.10.9.2.2).
 *
 * Returns 0 with *@volatile_capacity set, -EOPNOTSUPP if the device cannot
 * be partitioned: "This command shall fail with an Unsupported error if
 * there is no partitionable capacity (i.e., Identify Memory Device reports
 * Partition Alignment as zero)", and -EINVAL if @next_volatile is less
 * than the Volatile Only capacity, leaves less than the Persistent Only
 * capacity, or is not on the partition alignment: "The device shall
 * return Invalid Input if the specified capacity is not aligned".
 */
int fmd_partition_volatile(const struct cxlmi_cmd_memdev_identify_rsp *id,
			   uint64_t next_volatile, uint64_t *volatile_capacity)
{
	uint64_t fixed = id->volatile_capacity + id->persistent_capacity;
	uint64_t part;

	if (!id->partition_align)
		return -EOPNOTSUPP;
	if (id->total_capacity < fixed || next_volatile < id->volatile_capacity)
		return -EINVAL;

	part = next_volatile - id->volatile_capacity;
	if (part > id->total_capacity - fixed || part % id->partition_align)
		return -EINVAL;

	*volatile_capacity = part;
	return 0;
}

/*
 * Whether Set Partition Info answered with a return code that says the
 * partition was not changed. Of its "Possible Command Return Codes"
 * (CXL r4.0 Section 8.2.10.9.2.2), Unsupported, Invalid Input, Retry
 * Required ("The command was not completed because of a temporary
 * error"), Invalid Payload Length (checked "prior to processing any
 * command"), Media Disabled ("The command could not be completed"), Busy
 * ("Wait until background command completes and then retry the
 * command") and Invalid Security State ("The command is invalid in the
 * current security state"), Table 8-208; and Unsupported Mailbox or CCI,
 * "not supported on the mailbox or CCI it was issued on", as for Set LD
 * Allocations (set_ld_refused()). That these change nothing is cxl-fmd's
 * reading. Internal Error, another code, or a response libcxlmi cannot
 * read (-1, as for a message not sent or not answered) is read back.
 */
static bool set_partition_refused(int rc)
{
	switch (rc) {
	case CXLMI_RET_UNSUPPORTED:
	case CXLMI_RET_INPUT:
	case CXLMI_RET_RETRY:
	case CXLMI_RET_PAYLOADLEN:
	case CXLMI_RET_MEDIADISABLED:
	case CXLMI_RET_BUSY:
	case CXLMI_RET_SECURITY:
	case CXLMI_RET_MBUNSUPPORTED:
		return true;
	default:
		return false;
	}
}

/*
 * What Set Partition Info of @next_volatile makes of @part. Not immediate:
 * "the new configuration shall be reported in the Next Volatile Capacity
 * and Next Persistent Capacity fields" (Table 8-311). Both are totals, so
 * the persistent one is what the volatile one leaves. What an immediate
 * change does to a pending one the specification does not say; cxl-fmd
 * takes it as replaced.
 */
static void partition_apply(const struct cxlmi_cmd_memdev_identify_rsp *id,
			    struct cxlmi_cmd_memdev_get_partition_info_rsp *part,
			    uint64_t next_volatile, bool immediate)
{
	if (immediate) {
		part->active_vmem = next_volatile;
		part->active_pmem = id->total_capacity - next_volatile;
		part->next_vmem = 0;
		part->next_pmem = 0;
	} else {
		part->next_vmem = next_volatile;
		part->next_pmem = id->total_capacity - next_volatile;
	}
}

/*
 * Mock: the partition the SLD @dev has when it is not what cxl-fmd has of
 * it: a Set Partition Info it carried out, with neither its response nor
 * the read back after it (faults of the file). NULL for any other device:
 * what cxl-fmd has is then what the mock holds. An LD's partition is read
 * at discovery only, so nothing would read what a mock kept of it.
 */
static struct cxlmi_cmd_memdev_get_partition_info_rsp *
mock_partition_held(struct fmd_component *dev)
{
	struct fmd_sld *sld = dev->type == FMD_COMPONENT_SLD ? fmd_to_sld(dev) : NULL;

	return sld && sld->mock_partition_held ? &sld->mock_partition : NULL;
}

/*
 * Mock: Get Partition Info (4100h) of @dev, whose partition cxl-fmd has as
 * *@part, into *@back. A fault of the file is taken as the same from a
 * device, and returned; @carried, if not NULL, is what the device has
 * carried out and cxl-fmd does not know of, which is then kept for the
 * read that is answered.
 */
static int mock_partition_read(struct fmd_ctx *ctx, struct fmd_component *dev,
			       const struct cxlmi_cmd_memdev_get_partition_info_rsp *part,
			       const struct cxlmi_cmd_memdev_get_partition_info_rsp *carried,
			       struct cxlmi_cmd_memdev_get_partition_info_rsp *back)
{
	struct cxlmi_cmd_memdev_get_partition_info_rsp *held = mock_partition_held(dev);
	bool acted;
	int rc;

	rc = fmd_mock_fault(ctx, dev->id, 0x4100, &acted);
	if (rc) {
		if (carried && dev->type == FMD_COMPONENT_SLD) {
			fmd_to_sld(dev)->mock_partition = *carried;
			fmd_to_sld(dev)->mock_partition_held = true;
		}
		return rc;
	}
	*back = carried ? *carried : held ? *held : *part;
	if (dev->type == FMD_COMPONENT_SLD)
		fmd_to_sld(dev)->mock_partition_held = false;
	return 0;
}

/*
 * Set Partition Info (4101h): have @next_volatile of volatile capacity in
 * all, in units of 256 MB, at the next reset, or at once if @immediate.
 * Sent on @ep through @ti; with no @ep (mock mode) only @part changes,
 * unless a fault of the file (fmd_mock_fault()) has @dev, the device or
 * the MLD of the LD, answer otherwise: that is taken as it is from a
 * device.
 *
 * Changing the persistent capacity loses its data: "Using this command to
 * change the size of the persistent capacity shall result in the loss of
 * data stored" (Section 8.2.10.9.2.2).
 *
 * Returns 0, -EOPNOTSUPP or -EINVAL as fmd_partition_volatile() does, -EIO
 * if the command was not carried out, or -EREMOTEIO if whether it was is
 * not known (see set_partition_refused()), *@part then as it was.
 */
int fmd_memdev_set_partition(struct fmd_ctx *ctx, struct fmd_component *dev,
			     const char *name,
			     struct cxlmi_endpoint *ep,
			     struct cxlmi_tunnel_info *ti,
			     const struct cxlmi_cmd_memdev_identify_rsp *id,
			     struct cxlmi_cmd_memdev_get_partition_info_rsp *part,
			     uint64_t next_volatile, bool immediate)
{
	struct cxlmi_cmd_memdev_set_partition_info_req req = { 0 };
	uint64_t volatile_capacity;
	bool acted = false;
	int rc;

	rc = fmd_partition_volatile(id, next_volatile, &volatile_capacity);
	if (rc) {
		fmd_warn(ctx, "%s: cannot partition for %" PRIu64 " MB volatile: %s",
			 name, next_volatile * 256, rc == -EOPNOTSUPP ?
			 "Partition Alignment is 0" : "out of range or not aligned");
		return rc;
	}

	if (ep) {
		req.volatile_capacity = volatile_capacity;
		req.flags = immediate ? 0x01 : 0x00;	/* Bit[0]: Immediate */
		rc = cxlmi_cmd_memdev_set_partition_info(ep, ti, &req);
	} else {
		rc = fmd_mock_fault(ctx, dev->id, 0x4101, &acted);
	}
	if (set_partition_refused(rc)) {
		fmd_warn(ctx, "%s: set partition info refused: %d", name, rc);
		return -EIO;
	}
	if (rc != 0) {
		struct cxlmi_cmd_memdev_get_partition_info_rsp back = { 0 };
		uint64_t now;

		/*
		 * A 4101h that reached the device staged its change (or
		 * made it) whether or not its answer came back: what the
		 * device has is read back (cxl-fmd's choice, as for Set LD
		 * Allocations).
		 */
		fmd_warn(ctx, "%s: set partition info: outcome not known (%d): "
			 "read back", name, rc);
		if (ep) {
			rc = cxlmi_cmd_memdev_get_partition_info(ep, ti, &back);
		} else {
			struct cxlmi_cmd_memdev_get_partition_info_rsp *held, has;

			/* what the mock has, with the change if it made it */
			held = mock_partition_held(dev);
			has = held ? *held : *part;
			if (acted)
				partition_apply(id, &has, next_volatile, immediate);
			rc = mock_partition_read(ctx, dev, part, acted ? &has : NULL,
						 &back);
		}
		if (rc) {
			fmd_err(ctx, "%s: partition not known: nothing that "
				"changes it is sent until it is read", name);
			return -EREMOTEIO;
		}
		*part = back;
		now = fmd_partition_next_volatile(&back);
		if (now != next_volatile) {
			fmd_warn(ctx, "%s: partition not set: %" PRIu64 " MB "
				 "volatile next, not %" PRIu64 " MB", name,
				 now * 256, next_volatile * 256);
			return -EIO;
		}
		fmd_info(ctx, "%s: partition set to volatile=%" PRIu64
			 " MB, as read back", name, next_volatile * 256);
		return 0;
	}

	partition_apply(id, part, next_volatile, immediate);
	/* mock: and it is what the device has, whatever a fault had kept */
	if (!ep && dev->type == FMD_COMPONENT_SLD)
		fmd_to_sld(dev)->mock_partition_held = false;

	fmd_info(ctx, "%s: partition set to volatile=%" PRIu64 " MB (immediate=%d)",
		 name, next_volatile * 256, immediate);
	return 0;
}

/*
 * The volatile capacity of a memory device, in all and in units of 256 MB,
 * once what is staged takes effect: Next Volatile Capacity if a change is
 * pending ("If both this field and the Next Persistent Capacity field are
 * 0, there is no pending change to the partitioning", Table 8-310), else
 * Active Volatile Capacity.
 */
uint64_t fmd_partition_next_volatile(const struct cxlmi_cmd_memdev_get_partition_info_rsp *part)
{
	if (part->next_vmem || part->next_pmem)
		return part->next_vmem;
	return part->active_vmem;
}

/*
 * Set volatile/persistent partition for an SLD via Set Partition Info
 * (4101h): see fmd_memdev_set_partition(). @volatile_bytes is the total
 * volatile capacity wanted, a multiple of 256 MB.
 */
int fmd_sld_set_partition(struct fmd_ctx *ctx, struct fmd_sld *sld,
			  uint64_t volatile_bytes, bool immediate)
{
	int rc;

	if (!ctx || !sld)
		return -1;

	if (fmd_sld_behind_switch(&sld->base))
		return -EOPNOTSUPP;

	if (volatile_bytes % CXL_CAPACITY_UNIT)
		return -EINVAL;

	/* without an endpoint (mock mode), local state only */
	rc = fmd_memdev_set_partition(ctx, &sld->base, sld->base.id, sld->base.ep,
				      CXLMI_NO_TUNNEL, &sld->memdev,
				      &sld->partition,
				      volatile_bytes / CXL_CAPACITY_UNIT,
				      immediate);
	if (rc == -EREMOTEIO) {
		fmd_topology_wrlock(&ctx->topology);
		sld->partition_unknown = true;
		fmd_topology_wrunlock(&ctx->topology);
	}
	return rc;
}

/* The first staged chunk of @sld, NULL if it has none */
static struct fmd_mem_chunk *sld_staged_chunk(struct fmd_sld *sld)
{
	struct fmd_component *dom, *child;

	fmd_for_each_child_type(&sld->base, dom, FMD_COMPONENT_DOMAIN)
		fmd_for_each_child_type(dom, child, FMD_COMPONENT_CHUNK)
			if (fmd_to_chunk(child)->staged)
				return fmd_to_chunk(child);
	return NULL;
}

/*
 * See include/cxl-fmd.h. A staged chunk is "the "next" configuration, to
 * become active on the next reset (as specified in the command effects)"
 * (CXL r4.0 Table 8-311), and "If both this field and the Next Persistent
 * Capacity field are 0, there is no pending change to the partitioning"
 * (Table 8-310): with none pending, the reset has come, or the change was
 * undone, and Active Volatile Capacity says which. Which resets those are
 * is read from the CEL at discovery (set_partition_effect) and served on
 * the chunk; nothing tells the FM that one has happened, so cxl-fmd looks
 * again on each re-scan, and when the SLD's event logs have a record
 * (device_logs() in src/event_log.c). Caller holds fabric_lock.
 */
int fmd_sld_partition_refresh(struct fmd_ctx *ctx, struct fmd_sld *sld)
{
	struct cxlmi_cmd_memdev_get_partition_info_rsp part = { 0 };
	struct fmd_component *dom, *child;
	struct fmd_mem_chunk *chunk;
	int rc;

	/*
	 * Mock: what cxl-fmd has is what the mock holds, and no reset comes.
	 * Only a partition that a fault of the file left not known is read,
	 * and that read is the device's to answer, or not, by the file too.
	 */
	if (!sld->base.ep && !(unlikely(fmd_is_mock(ctx)) && sld->partition_unknown))
		return 0;
	/*
	 * A change pending as last read or set: "If both this field and the
	 * Next Persistent Capacity field are 0, there is no pending change to
	 * the partitioning" (Table 8-310). Only a read shows that it has
	 * become active, whether or not a chunk waits for it.
	 */
	if (!sld_staged_chunk(sld) && !sld->partition.next_vmem &&
	    !sld->partition.next_pmem && !sld->partition_unknown)
		return 0;

	if (sld->base.ep)
		rc = cxlmi_cmd_memdev_get_partition_info(sld->base.ep,
							 CXLMI_NO_TUNNEL, &part);
	else
		rc = mock_partition_read(ctx, &sld->base, &sld->partition, NULL,
					 &part);
	if (rc) {
		fmd_warn(ctx, "%s: get partition info failed: %d: its staged "
			 "chunks are kept", sld->base.id, rc);
		return -EIO;
	}

	/*
	 * A DELETE whose 4101h had an outcome not known: the device has what
	 * it asked for, so it was carried out (the chunk staged after it or
	 * active is as fmd_sld_chunk_deleted() leaves it), or it was not, and
	 * the chunk is as it was. A chunk staged goes, as on a DELETE.
	 */
	if (sld->partition_unknown && sld->unknown_delete[0]) {
		chunk = fmd_topology_find_chunk(&ctx->topology, sld->unknown_delete);
		if (chunk && fmd_partition_next_volatile(&part) == sld->unknown_next) {
			fmd_info(ctx, "%s: chunk %s was deleted after all",
				 sld->base.id, chunk->base.id);
			if (!fmd_sld_chunk_deleted(ctx, sld, chunk, sld->unknown_next))
				fmd_chunk_remove(&ctx->topology, chunk);
		}
		sld->unknown_delete[0] = '\0';
	}

	/*
	 * A chunk POSTed before a restart, with an outcome not known (the
	 * journal, src/journal.c): the device has what it asked for, and it
	 * is made again, staged, under its Id and at its offset; or not, and
	 * it is not
	 */
	if (sld->partition_unknown && sld->unknown_post[0]) {
		struct fmd_component *d = NULL;

		fmd_for_each_child_type(&sld->base, dom, FMD_COMPONENT_DOMAIN) {
			d = dom;
			break;
		}
		if (fmd_partition_next_volatile(&part) != sld->unknown_next) {
			fmd_warn(ctx, "%s: chunk %s, POSTed before the restart, "
				 "was not staged: not made again", sld->base.id,
				 sld->unknown_post);
		} else if (fmd_topology_find_chunk(&ctx->topology, sld->unknown_post)) {
			/* there already */
		} else if (!d || (!(chunk = fmd_chunk_create_in_domain_id(&ctx->topology,
					fmd_to_domain(d), sld->unknown_post,
					sld->unknown_post_size, sld->unknown_post_offset,
					"Volatile", -1)) &&
				   /* its range taken by a chunk read back: another */
				   !(chunk = fmd_chunk_create_in_domain_id(&ctx->topology,
					fmd_to_domain(d), sld->unknown_post,
					sld->unknown_post_size, FMD_CHUNK_OFFSET_AUTO,
					"Volatile", -1)))) {
			fmd_err(ctx, "%s: chunk %s, POSTed before the restart, is "
				"staged and cannot be made again", sld->base.id,
				sld->unknown_post);
		} else {
			fmd_info(ctx, "%s: chunk %s, POSTed before the restart, is "
				 "staged: made again", sld->base.id, chunk->base.id);
			chunk->staged = true;
			chunk->staged_vmem = sld->unknown_next;
		}
		sld->unknown_post[0] = '\0';
	}

	/* the journal's record of what made it not known is over */
	if (sld->journal_id[0]) {
		fmd_journal_end(ctx, sld->journal_id, "Read");
		sld->journal_id[0] = '\0';
	}
	fmd_topology_wrlock(&ctx->topology);
	sld->partition = part;
	if (sld->partition_unknown)
		fmd_info(ctx, "%s: partition known again", sld->base.id);
	sld->partition_unknown = false;
	if (!part.next_vmem && !part.next_pmem) {
		fmd_for_each_child_type(&sld->base, dom, FMD_COMPONENT_DOMAIN) {
			fmd_for_each_child_type(dom, child, FMD_COMPONENT_CHUNK) {
				chunk = fmd_to_chunk(child);
				if (!chunk->staged || chunk->removing ||
				    part.active_vmem < chunk->staged_vmem)
					continue;
				fmd_info(ctx, "%s: chunk %s is active", sld->base.id,
					 child->id);
				chunk->staged = false;
			}
		}
	}
	fmd_topology_wrunlock(&ctx->topology);
	if (part.next_vmem || part.next_pmem)
		return 0;

	/*
	 * What is left was not made active, or was removing: it goes. A
	 * removing chunk goes whatever is active (cxl-fmd's choice): with no
	 * change pending, the plan its DELETE was part of has been applied
	 * or withdrawn, and Next Volatile Capacity, one total for the whole
	 * plan, does not tell which of its chunks a withdrawn one kept.
	 */
	while ((chunk = sld_staged_chunk(sld))) {
		if (!chunk->removing)
			fmd_warn(ctx, "%s: chunk %s was staged for %" PRIu64 " MB "
				 "volatile, and %" PRIu64 " MB is active: removed",
				 sld->base.id, chunk->base.id,
				 (uint64_t)chunk->staged_vmem * 256,
				 (uint64_t)part.active_vmem * 256);
		else if (part.active_vmem > chunk->staged_vmem)
			fmd_warn(ctx, "%s: chunk %s was deleted for %" PRIu64 " MB "
				 "volatile, and %" PRIu64 " MB is active: removed",
				 sld->base.id, chunk->base.id,
				 (uint64_t)chunk->staged_vmem * 256,
				 (uint64_t)part.active_vmem * 256);
		else
			fmd_info(ctx, "%s: chunk %s is no longer active: removed",
				 sld->base.id, chunk->base.id);
		fmd_chunk_remove(&ctx->topology, chunk);
	}
	return 0;
}

bool fmd_sld_chunk_deleted(struct fmd_ctx *ctx, struct fmd_sld *sld,
			   struct fmd_mem_chunk *chunk, uint64_t next_vmem)
{
	uint64_t units = chunk->size / CXL_CAPACITY_UNIT;
	bool active = !chunk->staged;
	struct fmd_component *dom, *child;

	fmd_topology_wrlock(&ctx->topology);
	fmd_for_each_child_type(&sld->base, dom, FMD_COMPONENT_DOMAIN) {
		fmd_for_each_child_type(dom, child, FMD_COMPONENT_CHUNK) {
			struct fmd_mem_chunk *other = fmd_to_chunk(child);

			if (other == chunk || !other->staged || other->removing ||
			    (!active && other->staged_vmem <= chunk->staged_vmem))
				continue;
			other->staged_vmem = other->staged_vmem > units ?
					     other->staged_vmem - units : 0;
			fmd_info(ctx, "%s: chunk %s now waits for %" PRIu64 " MB volatile",
				 sld->base.id, child->id,
				 (uint64_t)other->staged_vmem * 256);
		}
	}
	if (active) {
		chunk->staged = true;
		chunk->removing = true;
		chunk->staged_vmem = next_vmem;
	}
	fmd_topology_wrunlock(&ctx->topology);
	return active;
}

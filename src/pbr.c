/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * CXL Fabric Manager Daemon - PBR fabric management
 *
 * What cxl-fmd is to a PBR fabric: the FM UUID, whether a switch is a PBR
 * switch and whose (fmd_pbr_probe()), and the registration as the primary
 * FM of one that has none (fmd_pbr_claim()), with the PIDs in use in the
 * fabric (fmd_pbr_pid_map()) and one that is not, for a switch that has
 * none (fmd_pid_alloc()); and what is read of a switch whose primary FM it
 * is (fmd_pbr_link_partners(), fmd_pbr_switch_read()), with the far end of
 * each of its PBR links (fmd_port_peer()) and the Downstream ES VCS that a
 * vPPB bound to a PID leads to (fmd_pbr_resolve_binding()).
 *
 * A PBR component names the FM registered as its primary by a PID and a
 * UUID (CXL r4.0 Table 8-303, Identify PBR Component), which the FM gives
 * when it registers (Table 8-304, Claim Ownership), and Table 8-304 has no
 * operation by which an FM gives a registration up. So the UUID has to
 * outlive the process: a cxl-fmd that started with a new one would find its
 * own switches registered to an FM that is no more. It is drawn once, and
 * kept in FMD_FM_UUID_FILE of the state directory, beside the journal and
 * under the journal's lock.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/random.h>
#include <sys/stat.h>

#include "cxl-fmd.h"

#define FM_UUID_TMP FMD_FM_UUID_FILE ".tmp"

void fmd_uuid_format(const uint8_t uuid[16], char *buf, size_t len)
{
	snprintf(buf, len, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-"
		 "%02x%02x%02x%02x%02x%02x",
		 uuid[0], uuid[1], uuid[2], uuid[3], uuid[4], uuid[5], uuid[6],
		 uuid[7], uuid[8], uuid[9], uuid[10], uuid[11], uuid[12],
		 uuid[13], uuid[14], uuid[15]);
}

static int hex_digit(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/*
 * The 36 characters of RFC 4122 Section 3 (8-4-4-4-12 hexadecimal digits,
 * of either case), and then nothing, or one newline, as the file has it.
 * The nil UUID (Section 4.1.7) is none: it names no FM.
 */
bool fmd_uuid_parse(const char *text, size_t len, uint8_t uuid[16])
{
	uint8_t out[16], any = 0;
	int n = 0;

	if (len != 36 && !(len == 37 && text[36] == '\n'))
		return false;
	for (int i = 0; i < 36; i++) {
		int d;

		if (i == 8 || i == 13 || i == 18 || i == 23) {
			if (text[i] != '-')
				return false;
			continue;
		}
		d = hex_digit(text[i]);
		if (d < 0)
			return false;
		out[n / 2] = (uint8_t)(n % 2 ? out[n / 2] << 4 | d : d);
		n++;
	}
	for (int i = 0; i < 16; i++)
		any |= out[i];
	if (!any)
		return false;
	memcpy(uuid, out, sizeof(out));
	return true;
}

/*
 * A version 4 UUID (RFC 4122 Section 4.4): 122 random bits, with the
 * version, 4, in the four most significant bits of octet 6 and the
 * variant, 10b, in the two most significant of octet 8. Unlike the boot
 * id, nothing stands in for getrandom(): two Fabric Managers with one UUID
 * would each take the other's switches for its own.
 */
static int uuid_draw(uint8_t uuid[16])
{
	size_t done = 0;

	while (done < 16) {
		ssize_t n = getrandom(uuid + done, 16 - done, 0);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return n < 0 ? -errno : -EIO;
		done += (size_t)n;
	}
	uuid[6] = (uint8_t)((uuid[6] & 0x0f) | 0x40);
	uuid[8] = (uint8_t)((uuid[8] & 0x3f) | 0x80);
	return 0;
}

/*
 * @uuid as the file of @dir_fd, which has none: as the journal is written
 * again (compact_locked() in src/journal.c), to a file beside it, synced,
 * renamed, and the directory synced. Whatever fails, the UUID is not used:
 * one that is registered with and then not found again is a switch lost.
 */
static int uuid_store(struct fmd_ctx *ctx, int dir_fd, const char *dir,
		      const uint8_t uuid[16])
{
	char line[FMD_UUID_STR_LEN + 1];
	size_t len, done = 0;
	int fd, rc = 0;

	fmd_uuid_format(uuid, line, FMD_UUID_STR_LEN);
	len = strlen(line);
	line[len++] = '\n';

	fd = openat(dir_fd, FM_UUID_TMP, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
		    0600);
	if (fd < 0) {
		rc = -errno;
		fmd_err(ctx, "FM UUID: cannot write %s/%s: %s", dir, FM_UUID_TMP,
			strerror(errno));
		return rc;
	}
	/* 0600 whatever the umask, and if the file was left by an earlier run */
	if (fchmod(fd, 0600) < 0)
		rc = -errno;
	while (!rc && done < len) {
		ssize_t n = write(fd, line + done, len - done);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			rc = n < 0 ? -errno : -EIO;
			break;
		}
		done += (size_t)n;
	}
	if (!rc && fmd_journal_sync(fd) < 0)
		rc = -EIO;
	close(fd);
	if (rc) {
		unlinkat(dir_fd, FM_UUID_TMP, 0);
		fmd_err(ctx, "FM UUID: %s/%s not written: %s", dir,
			FMD_FM_UUID_FILE, strerror(-rc));
		return rc;
	}
	if (renameat(dir_fd, FM_UUID_TMP, dir_fd, FMD_FM_UUID_FILE) < 0) {
		rc = -errno;
		unlinkat(dir_fd, FM_UUID_TMP, 0);
		fmd_err(ctx, "FM UUID: cannot rename %s/%s: %s", dir, FM_UUID_TMP,
			strerror(-rc));
		return rc;
	}
	if (fsync(dir_fd) < 0) {
		fmd_err(ctx, "FM UUID: %s/%s written and not synced: %s", dir,
			FMD_FM_UUID_FILE, strerror(errno));
		return -EIO;
	}
	return 0;
}

int fmd_fm_identity_load(struct fmd_ctx *ctx, const char *dir, bool create)
{
	/* room to tell a file that holds more than one UUID */
	char text[FMD_UUID_STR_LEN + 2], str[FMD_UUID_STR_LEN];
	uint8_t uuid[16];
	size_t len = 0;
	int dir_fd, fd, rc = 0;

	ctx->pbr.fm_uuid_valid = false;
	memset(ctx->pbr.fm_uuid, 0, sizeof(ctx->pbr.fm_uuid));

	dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dir_fd < 0) {
		rc = -errno;
		fmd_err(ctx, "FM UUID: cannot open the state directory %s: %s",
			dir, strerror(errno));
		return rc;
	}

	fd = openat(dir_fd, FMD_FM_UUID_FILE, O_RDONLY | O_CLOEXEC);
	if (fd < 0 && errno != ENOENT) {
		rc = -errno;
		fmd_err(ctx, "FM UUID: cannot read %s/%s: %s", dir,
			FMD_FM_UUID_FILE, strerror(errno));
		goto out;
	}
	if (fd < 0) {
		if (!create)
			goto out;
		rc = uuid_draw(uuid);
		if (rc) {
			fmd_err(ctx, "FM UUID: cannot draw one: %s", strerror(-rc));
			goto out;
		}
		rc = uuid_store(ctx, dir_fd, dir, uuid);
		if (rc)
			goto out;
		fmd_uuid_format(uuid, str, sizeof(str));
		fmd_info(ctx, "FM UUID %s, new, kept in %s/%s", str, dir,
			 FMD_FM_UUID_FILE);
		goto have;
	}

	while (len < sizeof(text)) {
		ssize_t n = read(fd, text + len, sizeof(text) - len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			rc = -errno;
			fmd_err(ctx, "FM UUID: cannot read %s/%s: %s", dir,
				FMD_FM_UUID_FILE, strerror(errno));
			close(fd);
			goto out;
		}
		if (!n)
			break;
		len += (size_t)n;
	}
	close(fd);
	if (!fmd_uuid_parse(text, len, uuid)) {
		fmd_err(ctx, "FM UUID: %s/%s does not hold a UUID (one line, as "
			"RFC 4122 writes one, and not the nil UUID). It is not "
			"written again: switches may be registered to the UUID "
			"it held. Put that back, or move the file away to "
			"start as another FM", dir, FMD_FM_UUID_FILE);
		rc = -EPROTO;
		goto out;
	}
	fmd_uuid_format(uuid, str, sizeof(str));
	fmd_info(ctx, "FM UUID %s (%s/%s)", str, dir, FMD_FM_UUID_FILE);
have:
	memcpy(ctx->pbr.fm_uuid, uuid, sizeof(uuid));
	ctx->pbr.fm_uuid_valid = true;
out:
	close(dir_fd);
	return rc;
}

/* 5100h, for what it says of a PBR switch; see enum fmd_probe */
static enum fmd_probe probe_sw_identify(struct fmd_switch *sw, int *rc,
			struct cxlmi_cmd_fmapi_identify_sw_device_rsp *rsp)
{
	struct cxlmi_tunnel_info tbuf;

	memset(rsp, 0, sizeof(*rsp));
	errno = 0;	/* see fmd_probe_result() */
	*rc = cxlmi_cmd_fmapi_identify_sw_device(sw->base.ep,
						 fmd_switch_tunnel(sw, &tbuf),
						 rsp);
	return fmd_probe_result(*rc);
}

/*
 * The rest of fmd_pbr_probe() for a switch whose primary FM is this one:
 * into @pbr and @swid, with what fmd_pbr_probe() returns
 */
static int probe_own(struct fmd_ctx *ctx, struct fmd_switch *sw,
		     struct fmd_pbr_switch *pbr,
		     struct cxlmi_cmd_fmapi_identify_sw_device_rsp *swid)
{
	struct cxlmi_tunnel_info tbuf;
	int rc;

	/*
	 * "The device's PID is also assigned as part of this operation"
	 * (Claim Ownership, Section 8.2.10.8.2): a switch with a primary FM
	 * has a PID, and one that reports none is not said to be owned
	 */
	pbr->state = pbr->id.pid != FMD_PID_NONE ? FMD_PBR_STATE_OWNED :
						   FMD_PBR_STATE_IDENTIFIED;

	if (ctx->config.fm_pid != FMD_PID_NONE &&
	    pbr->id.primary_fm_pid != ctx->config.fm_pid) {
		pbr->fm_pid_mismatch = true;
		fmd_warn(ctx, "%s: its primary FM has this FM's UUID and the "
			 "PID %03xh, not the %03xh of --fm-pid: no command "
			 "changes the PID of a registered FM", sw->base.id,
			 pbr->id.primary_fm_pid, ctx->config.fm_pid);
	}

	/*
	 * The CEL, which lists "the commands in the above list" alone to
	 * an FM that is not the primary (Section 7.7.12.2). Without it the
	 * commands that are optional for a PBR switch are taken as absent.
	 */
	pbr->cel_valid = !fmd_cel_read_pbr(ctx, &sw->base,
					   fmd_switch_tunnel(sw, &tbuf),
					   pbr->cel_pbr);
	if (!pbr->cel_valid)
		fmd_warn(ctx, "%s: the CEL of a PBR switch could not be read",
			 sw->base.id);

	errno = 0;	/* see fmd_probe_result() */
	rc = cxlmi_cmd_fmapi_identify_pbr_switch(sw->base.ep,
						 fmd_switch_tunnel(sw, &tbuf),
						 &pbr->ident);
	switch (fmd_probe_result(rc)) {
	case FMD_PROBE_OK:
		pbr->ident_valid = true;
		return 0;
	case FMD_PROBE_TRANSIENT:
		fmd_warn(ctx, "%s: Identify PBR Switch failed for now (%d): "
			 "discovered later", sw->base.id, rc);
		return -EAGAIN;
	case FMD_PROBE_ABSENT:
		break;
	}

	/*
	 * 5700h is "MPSW = Mandatory for PBR Switches" (Table 8-397), and
	 * the switch says it has it not. 5100h, mandatory for every switch
	 * with an FM API CCI, tells why: refused too, the switch treats
	 * this FM as one that is not its primary, whatever 0700h says;
	 * answered, the PBR Switch command set is not there.
	 */
	memset(&pbr->ident, 0, sizeof(pbr->ident));
	pbr->incomplete = true;
	pbr->last_error.opcode = 0x5700;
	pbr->last_error.rc = rc;

	switch (probe_sw_identify(sw, &rc, swid)) {
	case FMD_PROBE_OK:
		pbr->sw_identify_read = true;
		snprintf(pbr->last_error.msg, sizeof(pbr->last_error.msg),
			 "PBR switch commands (57xxh, MPSW) not implemented");
		fmd_warn(ctx, "%s: %s: read as a switch that is not a PBR "
			 "switch, and no switch is reached through it",
			 sw->base.id, pbr->last_error.msg);
		return 0;
	case FMD_PROBE_TRANSIENT:
		fmd_warn(ctx, "%s: Identify Switch Device failed for now (%d): "
			 "discovered later", sw->base.id, rc);
		return -EAGAIN;
	case FMD_PROBE_ABSENT:
		break;
	}
	pbr->refused = true;
	snprintf(pbr->last_error.msg, sizeof(pbr->last_error.msg),
		 "lists this FM as primary but refuses it");
	fmd_warn(ctx, "%s: %s (5700h and 5100h Unsupported): nothing more is "
		 "sent to it", sw->base.id, pbr->last_error.msg);
	return 1;
}

uint16_t fmd_pid_alloc(struct fmd_pid_map *map, uint16_t first, uint16_t last)
{
	/* FFFh is no PID to assign, in whatever range */
	if (last >= FMD_PID_NONE)
		last = FMD_PID_NONE - 1;
	for (unsigned int pid = first; pid <= last; pid++) {
		if (fmd_pid_used(map, (uint16_t)pid))
			continue;
		fmd_pid_use(map, (uint16_t)pid);
		return (uint16_t)pid;
	}
	return FMD_PID_NONE;
}

static bool link_id_names(const uint8_t id[16], const struct fmd_switch *sw);
static bool pbr_readable(const struct fmd_switch *sw);

/*
 * The PIDs of @first to @last that a DRT of a switch this FM reads has a
 * valid entry for, into @map: each is in use as far as the fabric goes. An
 * entry that is there for a PID nothing known has was written by a static
 * initialization or by an earlier FM, for something cxl-fmd does not see:
 * "PIDs used behind foreign or unreachable switches are invisible". Such a
 * PID is never given to anything. Given to a switch or to a port, it would
 * be this FM's alone, and its entries this FM's to write over.
 *
 * A switch that has no Get DRT is not asked: none of its entries is ever
 * written, as each is read first. Returns 0, -ENOMEM, or -EAGAIN if a table
 * could not be read for now: what is free is then not known.
 */
static int pid_map_routed(struct fmd_ctx *ctx, struct fmd_pid_map *map,
			  uint16_t first, uint16_t last)
{
	unsigned int n = (unsigned int)last - first + 1;
	struct cxlmi_cmd_fmapi_drt_entry *buf;
	struct fmd_component *comp;
	int ret = 0;

	buf = calloc(n, sizeof(*buf));
	if (!buf)
		return -ENOMEM;
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		struct fmd_switch *sw = fmd_to_switch(comp);

		if (!pbr_readable(sw) || !sw->pbr.tables_valid)
			continue;
		for (int i = 0; i < sw->pbr.ntables; i++) {
			const struct fmd_table_desc *t = &sw->pbr.tables[i];
			int rc;

			/* one a Get DRT cannot name is not one a Set DRT can */
			if (t->type != FMD_TABLE_DRT || t->index > 0xff)
				continue;
			errno = 0;	/* see fmd_probe_result() */
			rc = fmd_pbr_drt_get(sw, (uint8_t)t->index, first, n, buf,
					     NULL);
			if (rc && fmd_probe_result(rc) == FMD_PROBE_ABSENT)
				break;
			if (rc) {
				fmd_warn(ctx, "%s: DRT %u, entries %03xh to %03xh: "
					 "not read (%d): no PID is assigned "
					 "before they are", sw->base.id, t->index,
					 first, last, rc);
				ret = -EAGAIN;
				goto out;
			}
			/* Entry Type, Bits[1:0]: "00b = Invalid" (Table 7-133) */
			for (unsigned int k = 0; k < n; k++) {
				if (buf[k].entry_type & 0x3)
					fmd_pid_use(map, (uint16_t)(first + k));
			}
		}
	}
out:
	free(buf);
	return ret;
}

/*
 * The @n lowest PIDs of --pbr-pids that nothing known has (@map) and that
 * no DRT has a valid entry for (pid_map_routed()), into @pids and into
 * @map. Returns how many there are, which is less than @n if no more are
 * free, or what pid_map_routed() returned: then none is taken.
 */
static int pid_alloc_unrouted(struct fmd_ctx *ctx, struct fmd_pid_map *map,
			      uint16_t *pids, unsigned int n)
{
	for (;;) {
		struct fmd_pid_map try = *map;
		unsigned int k = 0, i;
		int rc;

		while (k < n) {
			uint16_t pid = fmd_pid_alloc(&try, ctx->config.pid_first,
						     ctx->config.pid_last);

			if (pid == FMD_PID_NONE)
				break;
			pids[k++] = pid;
		}
		if (!k)
			return 0;
		rc = pid_map_routed(ctx, map, pids[0], pids[k - 1]);
		if (rc)
			return rc;
		/* each round that goes on has one PID more in use */
		for (i = 0; i < k && !fmd_pid_used(map, pids[i]); i++)
			;
		if (i < k)
			continue;
		for (i = 0; i < k; i++)
			fmd_pid_use(map, pids[i]);
		return (int)k;
	}
}

/*
 * Whether @sw was sent a claim that it has not been read since: one whose
 * outcome is not known, or one after which the switch could not be read
 */
static bool claim_held(const struct fmd_switch *sw)
{
	return sw->pbr.claim_id[0] || sw->pbr.claim_made;
}

/*
 * The PIDs @sw has in use, into @map; its own, and that of a claim of it,
 * only with @own; those its vPPBs are bound to, which are PIDs of what
 * they are bound to and not of @sw, only with @bound
 */
static void pid_map_switch(struct fmd_pid_map *map, const struct fmd_switch *sw,
			   bool own, bool bound, const struct fmd_switch *but)
{
	const struct fmd_component *child;


	/* what is no PBR switch was not asked: its 0700h fields are zeros */
	if (sw->pbr.owner != FMD_PBR_NOT) {
		/* FFFh, for none, is in the map from the start */
		if (own)
			fmd_pid_use(map, sw->pbr.id.pid);
		fmd_pid_use(map, sw->pbr.id.primary_fm_pid);
		fmd_pid_use(map, sw->pbr.id.secondary_fm_pid);
		/*
		 * A claim that may have been taken, or was: the switch may
		 * have the PID it assigned, and says another, or none,
		 * until it is read again
		 */
		if (own && claim_held(sw))
			fmd_pid_use(map, sw->pbr.claim_pid);
	}
	for (int v = 0; bound && v < sw->num_vcs; v++) {
		const struct fmd_vcs *vcs = &sw->vcs[v];

		for (int i = 0; i < vcs->num_vppbs; i++) {
			if (vcs->vppbs[i].binding_status == FMD_VPPB_BOUND_PBR)
				fmd_pid_use(map, vcs->vppbs[i].bound_pbr_id);
		}
		/*
		 * And what a Downstream ES VCS is bound to, "the PID of the
		 * Host edge port" (Section 7.7.12.3): FFFh if to none
		 */
		if (vcs->pid_binding.read)
			fmd_pid_use(map, vcs->pid_binding.pid);
	}
	/* "FFFh if unassigned" (Table 7-122) */
	for (int i = 0; sw->pbr.targets_valid && i < sw->pbr.ntargets; i++)
		fmd_pid_use(map, sw->pbr.targets[i].pid);
	/*
	 * What a target may have, as it was asked for and the list not read
	 * since, and what the switch refused a target: fmd_pbr_assign_pids()
	 */
	for (int i = 0; i < sw->pbr.npid_tries; i++) {
		const struct fmd_pid_try *t = &sw->pbr.pid_tries[i];

		if (t->asked)
			fmd_pid_use(map, t->pid_asked);
		for (int k = 0; k < t->tries && k < FMD_PBR_PID_TRIES; k++)
			fmd_pid_use(map, t->refused[k]);
	}
	/*
	 * What each port received as the PID of the far end of its link,
	 * FFFh for one that is "un-initialized" (Section 7.7.11.5.1). What
	 * @but says of itself is not the PID in use elsewhere than at @but.
	 */
	fmd_for_each_child_type(&sw->base, child, FMD_COMPONENT_PORT) {
		const struct fmd_link_partner *lp =
			&fmd_container_of(child, const struct fmd_port, base)->lp;

		if (lp->valid && !(but && link_id_names(lp->id, but)))
			fmd_pid_use(map, lp->pid);
	}
}

void fmd_pbr_pid_map(struct fmd_ctx *ctx, struct fmd_pid_map *map,
		     const struct fmd_switch *but)
{
	struct fmd_component *comp;

	memset(map, 0, sizeof(*map));
	fmd_pid_use(map, FMD_PID_NONE);
	/* FMD_PID_NONE, which is in it, without --fm-pid */
	fmd_pid_use(map, ctx->config.fm_pid);

	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		const struct fmd_switch *sw = fmd_to_switch(comp);

		/* @but below, once, whether it is of the topology or not */
		if (sw != but)
			pid_map_switch(map, sw, true, true, but);
	}
	/* a switch that is being discovered is not of the topology yet */
	if (but)
		pid_map_switch(map, but, false, true, but);
	for (int i = 0; i < ctx->pbr.npending; i++)
		fmd_pid_use(map, ctx->pbr.pending[i].pid);
}

int fmd_pbr_pid_conflicts(struct fmd_ctx *ctx)
{
	struct fmd_component *comp;
	struct fmd_pid_map map;
	int n = 0;

	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		struct fmd_switch *sw = fmd_to_switch(comp);
		uint16_t pid = sw->pbr.id.pid;
		bool conflict = false;

		if (sw->pbr.owner != FMD_PBR_NOT && pid != FMD_PID_NONE) {
			fmd_pbr_pid_map(ctx, &map, sw);
			conflict = fmd_pid_used(&map, pid);
		}
		if (conflict && !sw->pbr.pid_conflict)
			fmd_warn(ctx, "%s: its PID %03xh is in use elsewhere "
				 "in the fabric as well: the PID of another "
				 "switch or of an FM, one a vPPB is bound to, "
				 "or one of a PID target or of a link partner",
				 sw->base.id, pid);
		else if (!conflict && sw->pbr.pid_conflict)
			fmd_info(ctx, "%s: its PID is no longer in use "
				 "elsewhere in the fabric", sw->base.id);
		sw->pbr.pid_conflict = conflict;
		n += conflict;
	}
	return n;
}

int fmd_pbr_claim(struct fmd_ctx *ctx, struct fmd_switch *sw, char *id,
		  size_t len, int *cmd_rc)
{
	struct cxlmi_cmd_claim_ownership_req req = { 0 };
	struct cxlmi_cmd_claim_ownership_rsp rsp;
	uint16_t pid = sw->pbr.id.pid;
	struct cxlmi_tunnel_info tbuf;
	struct fmd_pid_map map;

	if (!ctx->config.pbr_manage || !sw->base.ep ||
	    sw->pbr.id.primary_fm_pid != FMD_PID_NONE)
		return 1;
	if (!ctx->pbr.fm_uuid_valid || ctx->config.fm_pid == FMD_PID_NONE) {
		fmd_warn(ctx, "%s: not claimed: this FM has no %s to register "
			 "with", sw->base.id, ctx->pbr.fm_uuid_valid ? "PID" :
			 "UUID");
		return 1;
	}
	/* the record is what a restart knows a claim by */
	if (!ctx->journal) {
		fmd_warn(ctx, "%s: not claimed: there is no operation journal "
			 "to record the claim in", sw->base.id);
		return 1;
	}
	/*
	 * "FMs connected to a PBR switch via an MCTP-based CCI also consume
	 * a PID" (Section 7.7.6.5): not the switch's
	 */
	if (pid == ctx->config.fm_pid) {
		fmd_warn(ctx, "%s: not claimed: its PID %03xh is the PID of "
			 "--fm-pid", sw->base.id, pid);
		return 1;
	}
	/*
	 * The PID it has is kept, if it is its alone: the registration
	 * cannot be given up, and would be of a switch that routes do not
	 * tell from another component. One that has none is assigned one,
	 * never FFFh: "Attempting to register or assign a PID of FFFh shall
	 * result in an Invalid Input failure return code" (Section
	 * 8.2.10.8.2).
	 */
	fmd_pbr_pid_map(ctx, &map, sw);
	if (pid != FMD_PID_NONE) {
		if (fmd_pid_used(&map, pid)) {
			fmd_warn(ctx, "%s: not claimed: its PID %03xh is in "
				 "use elsewhere in the fabric as well",
				 sw->base.id, pid);
			return 1;
		}
	} else if (sw->pbr.reclaim && sw->pbr.reclaim_pid != FMD_PID_NONE &&
		   sw->pbr.reclaim_pid != ctx->config.fm_pid &&
		   !fmd_pid_used(&map, sw->pbr.reclaim_pid)) {
		/*
		 * The PID it had as this FM's, which nothing else has: the
		 * entries the DRTs have for it lead to this switch, as
		 * cxl-fmd wrote them, and are not taken as those of another
		 * component (pid_alloc_unrouted())
		 */
		pid = sw->pbr.reclaim_pid;
		fmd_pid_use(&map, pid);
	} else {
		int n = pid_alloc_unrouted(ctx, &map, &pid, 1);

		/* what the DRTs route is not known for now: claimed later */
		if (n < 0)
			return -EAGAIN;
		if (!n) {
			fmd_warn(ctx, "%s: not claimed: it has no PID, and "
				 "none of %03xh to %03xh (--pbr-pids) is free",
				 sw->base.id, ctx->config.pid_first,
				 ctx->config.pid_last);
			return 1;
		}
	}

	fmd_op_id(ctx, id, len);
	if (fmd_journal_pbr_claim(ctx, id, sw, pid) < 0)
		return -EIO;

	/* Table 8-304; Operation 00h, Register Primary FM and assign PID */
	req.operation = 0x00;
	req.fm_pid = ctx->config.fm_pid;
	memcpy(req.uuid, ctx->pbr.fm_uuid, sizeof(req.uuid));
	req.assigned_pid = pid;
	sw->pbr.claim_pid = pid;
	sw->pbr.claim_made = true;
	fmd_info(ctx, "%s: Claim Ownership: registering as its primary FM "
		 "(PID %03xh), %s %03xh (%s)", sw->base.id, ctx->config.fm_pid,
		 sw->pbr.id.pid != FMD_PID_NONE ? "its PID kept," :
		 "and assigning it the PID", pid, id);
	*cmd_rc = cxlmi_cmd_claim_ownership(sw->base.ep,
					    fmd_switch_tunnel(sw, &tbuf), &req,
					    &rsp);
	return 0;
}

/*
 * Identify PBR Component after the claim of record @id, which returned
 * @cmd_rc, did not say whose @sw is. The record stays, and is kept on the
 * switch: the next fmd_pbr_probe() of it sends no claim, and ends the
 * record on what the switch shows then. Another claim before that would
 * be a second one of a switch that may be this FM's already, with a
 * second record, and at every re-scan. A switch that is in no topology
 * yet is not kept: the claim then is, by fmd_pbr_claim_keep().
 */
static void claim_unread(struct fmd_ctx *ctx, struct fmd_switch *sw,
			 const char *id, int cmd_rc)
{
	/* said when the claim was sent, not each time 0700h fails after */
	if (strcmp(sw->pbr.claim_id, id))
		fmd_warn(ctx, "%s: what came of Claim Ownership (%s) is not "
			 "known: it is not claimed again before it says who "
			 "its primary FM is, and the record is kept",
			 sw->base.id, id);
	snprintf(sw->pbr.claim_id, sizeof(sw->pbr.claim_id), "%s", id);
	sw->pbr.claim_rc = cmd_rc;
}

int fmd_pbr_claim_keep(struct fmd_ctx *ctx, const struct fmd_switch *sw)
{
	struct fmd_pbr_pending *tmp;

	if (!claim_held(sw))
		return 0;
	tmp = realloc(ctx->pbr.pending,
		      (ctx->pbr.npending + 1) * sizeof(*tmp));
	if (!tmp) {
		fmd_err(ctx, "%s: out of memory: its Claim Ownership%s%s is "
			"not kept, and the switch is not discovered again "
			"before the next start", sw->base.id,
			sw->pbr.claim_id[0] ? ", which the next start ends, " :
			"", sw->pbr.claim_id);
		return -ENOMEM;
	}
	ctx->pbr.pending = tmp;
	tmp += ctx->pbr.npending++;
	memset(tmp, 0, sizeof(*tmp));
	tmp->ep = sw->base.ep;
	tmp->serial = sw->identify.serial_num;
	snprintf(tmp->id, sizeof(tmp->id), "%s", sw->pbr.claim_id);
	tmp->rc = sw->pbr.claim_rc;
	tmp->pid = sw->pbr.claim_pid;
	return 0;
}

void fmd_pbr_claim_take(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	for (int i = 0; i < ctx->pbr.npending; i++) {
		struct fmd_pbr_pending *p = &ctx->pbr.pending[i];

		if (p->ep != sw->base.ep ||
		    p->serial != sw->identify.serial_num)
			continue;
		snprintf(sw->pbr.claim_id, sizeof(sw->pbr.claim_id), "%s",
			 p->id);
		sw->pbr.claim_rc = p->rc;
		sw->pbr.claim_pid = p->pid;
		sw->pbr.claim_made = true;
		*p = ctx->pbr.pending[--ctx->pbr.npending];
		return;
	}
}

void fmd_pbr_cleanup(struct fmd_ctx *ctx)
{
	free(ctx->pbr.pending);
	ctx->pbr.pending = NULL;
	ctx->pbr.npending = 0;
	free(ctx->pbr.isl_users);
	ctx->pbr.isl_users = NULL;
	ctx->pbr.nisl_users = 0;
}

/*
 * What came of the claim of record @id, which returned @cmd_rc: @pbr is
 * @sw as Identify PBR Component shows it after the claim
 */
static void claim_end(struct fmd_ctx *ctx, const struct fmd_switch *sw,
		      struct fmd_pbr_switch *pbr, const char *id, int cmd_rc)
{
	/* that of an earlier claim, if any */
	memset(&pbr->last_error, 0, sizeof(pbr->last_error));

	switch (pbr->owner) {
	case FMD_PBR_SELF:
		fmd_info(ctx, "%s: claimed: this FM is its primary FM (%s)",
			 sw->base.id, id);
		fmd_journal_end(ctx, id, FMD_CLAIM_DONE);
		break;
	case FMD_PBR_OTHER:
		/* fmd_pbr_probe() says which FM */
		fmd_warn(ctx, "%s: Claim Ownership returned %d, and another FM "
			 "is its primary FM (%s)", sw->base.id, cmd_rc, id);
		fmd_journal_end(ctx, id, FMD_CLAIM_LOST);
		break;
	default:
		pbr->last_error.opcode = 0x0701;
		pbr->last_error.rc = cmd_rc;
		snprintf(pbr->last_error.msg, sizeof(pbr->last_error.msg),
			 "Claim Ownership left it with no primary FM");
		if (fmd_retry_failed(&pbr->claim_retry))
			fmd_warn(ctx, "%s: %s (returned %d) %d times: not "
				 "claimed again until cxl-fmd is restarted "
				 "(%s)", sw->base.id, pbr->last_error.msg,
				 cmd_rc, FMD_RETRY_MAX, id);
		else
			fmd_warn(ctx, "%s: %s (returned %d): claimed again "
				 "later (%s)", sw->base.id, pbr->last_error.msg,
				 cmd_rc, id);
		fmd_journal_end(ctx, id, FMD_CLAIM_FAILED);
		break;
	}
}

static void ports_unread(struct fmd_switch *sw);
static void bindings_unread(struct fmd_switch *sw);

/*
 * fmd_pbr_probe(), or with @assign fmd_pbr_assign(): no Identify PBR
 * Component before the claim then, of a switch that said in this pass
 * that it has no PID and no primary FM. With @first, the answer to
 * Identify PBR Component that was just read (fmd_pbr_recheck()), which is
 * not asked for again.
 */
static int pbr_probe(struct fmd_ctx *ctx, struct fmd_switch *sw, bool assign,
		     const struct cxlmi_cmd_identify_pbr_component_rsp *first)
{
	struct cxlmi_cmd_fmapi_identify_sw_device_rsp swid = sw->sw_identify;
	bool known = sw->pbr.owner != FMD_PBR_NOT;
	/* what is not of this answer: said once (fmd_pbr_pid_conflicts()) */
	struct fmd_pbr_switch pbr = {
		.claim_retry = sw->pbr.claim_retry,
		.pid_conflict = sw->pbr.pid_conflict,
		/* the PID it had as this FM's, until it is claimed again */
		.reclaim_pid = sw->pbr.reclaim_pid,
		.reclaim = sw->pbr.reclaim,
		.reset = sw->pbr.reset,
		.pid_was = sw->pbr.pid_was,
		.pid_moved = sw->pbr.pid_moved,
		.update_retry = sw->pbr.update_retry,
		/* where it was found (fmd_pbr_sync()) */
		.parent_port = sw->pbr.parent_port,
		.reach_retry = sw->pbr.reach_retry,
		/* the switch's, until it is seen not to be this FM's */
		.targets = sw->pbr.targets,
		.ntargets = sw->pbr.ntargets,
		.total_targets = sw->pbr.total_targets,
		.targets_valid = sw->pbr.targets_valid,
		.tables = sw->pbr.tables,
		.ntables = sw->pbr.ntables,
		.tables_valid = sw->pbr.tables_valid,
		/* and what is kept of its targets (fmd_pbr_assign_pids()) */
		.pids_retry = sw->pbr.pids_retry,
		.pids_single = sw->pbr.pids_single,
		.pids_none_said = sw->pbr.pids_none_said,
		.pid_tries = sw->pbr.pid_tries,
		.npid_tries = sw->pbr.npid_tries,
		/* and of its DRTs (fmd_pbr_sync()) */
		.drt_retry = sw->pbr.drt_retry,
		.drt_kept = sw->pbr.drt_kept,
		.ndrt_kept = sw->pbr.ndrt_kept,
		.drt_wrote = sw->pbr.drt_wrote,
		.ndrt_wrote = sw->pbr.ndrt_wrote,
		/* and of its RGTs */
		.rgt_had = sw->pbr.rgt_had,
		.nrgt_had = sw->pbr.nrgt_had,
		.rgt_off = sw->pbr.rgt_off,
	};
	char claim[FMD_TASK_ID_LEN] = "";
	/* found behind another switch: see fmd_pbr_sync() */
	bool remote = fmd_path_len(&sw->path) != 0;
	struct cxlmi_tunnel_info tbuf;
	char uuid[FMD_UUID_STR_LEN];
	int rc, claim_rc = 0, ret = 1;

	memcpy(pbr.parent, sw->pbr.parent, sizeof(pbr.parent));
	/* a claim an earlier call could not read the outcome of */
	if (sw->pbr.claim_id[0]) {
		snprintf(claim, sizeof(claim), "%s", sw->pbr.claim_id);
		claim_rc = sw->pbr.claim_rc;
	}
	if (assign) {
		pbr.id = sw->pbr.id;
		pbr.owner = FMD_PBR_UNOWNED;
		goto claim;
	}

again:
	errno = 0;	/* see fmd_probe_result() */
	if (first) {
		pbr.id = *first;
		first = NULL;
		rc = 0;
	} else {
		rc = cxlmi_cmd_identify_pbr_component(sw->base.ep,
						      fmd_switch_tunnel(sw,
									&tbuf),
						      &pbr.id);
	}
	switch (fmd_probe_result(rc)) {
	case FMD_PROBE_OK:
		break;
	case FMD_PROBE_TRANSIENT:
		fmd_warn(ctx, "%s: Identify PBR Component failed for now (%d): "
			 "%s", sw->base.id, rc, known ? "asked again later" :
			 "discovered later");
		if (claim[0])
			claim_unread(ctx, sw, claim, claim_rc);
		return -EAGAIN;
	case FMD_PROBE_ABSENT:
		/* "MP = Mandatory for PBR Components" (Table 8-215) */
		if (claim[0])
			claim_unread(ctx, sw, claim, claim_rc);
		if (known) {
			fmd_warn(ctx, "%s: a PBR switch no longer answers "
				 "Identify PBR Component (%d): kept as it was",
				 sw->base.id, rc);
			return 1;
		}
		return 0;
	}

	if (pbr.id.primary_fm_pid != FMD_PID_NONE) {
		/* FFFh "indicates no primary FM is registered" (Table 8-303) */
		pbr.owner = ctx->pbr.fm_uuid_valid &&
			    !memcmp(pbr.id.primary_fm_uuid, ctx->pbr.fm_uuid,
				    sizeof(ctx->pbr.fm_uuid)) ?
			    FMD_PBR_SELF : FMD_PBR_OTHER;
	} else if (pbr.id.pid != FMD_PID_NONE) {
		pbr.owner = FMD_PBR_UNOWNED;
		if (!known)
			fmd_info(ctx, "%s: it has the PID %03xh and no primary "
				 "FM: taken as a PBR switch for its PID, as one "
				 "initialized statically has", sw->base.id,
				 pbr.id.pid);
	} else if (known || remote) {
		/*
		 * Known as a PBR switch before; or found as the link partner
		 * of a PBR switch, where only a PBR switch sends Link Partner
		 * Info with the Device Type of one (Section 7.7.11.5.1)
		 */
		pbr.owner = FMD_PBR_UNOWNED;
	} else {
		/*
		 * No PID in any field: a PBR switch nobody has claimed, or
		 * a component that is no PBR component and answers 0700h
		 * all the same (nothing prohibits it to one, Table 8-215).
		 * Only a PBR switch refuses 5100h, which is "MSW" (Table
		 * 8-397), to an FM that is not its primary: "All other
		 * commands shall fail" (Section 7.7.12.2). A refusal that
		 * is not the device's Unsupported says nothing of that, and
		 * is left to the discovery of the switch to report.
		 */
		switch (probe_sw_identify(sw, &rc, &swid)) {
		case FMD_PROBE_OK:
			sw->sw_identify = swid;
			sw->pbr.sw_identify_read = true;
			return 0;
		case FMD_PROBE_TRANSIENT:
			fmd_warn(ctx, "%s: Identify Switch Device failed for "
				 "now (%d): discovered later", sw->base.id, rc);
			return -EAGAIN;
		case FMD_PROBE_ABSENT:
			if (rc != CXLMI_RET_UNSUPPORTED)
				return 0;
			break;
		}
		pbr.owner = FMD_PBR_UNOWNED;
	}

	/*
	 * With --pbr-manage a switch with no primary FM is claimed, and
	 * what Identify PBR Component then says is what it is: asked
	 * whatever Claim Ownership returned, as no response, or one that
	 * is not Success, can be of a registration that was made. One that
	 * a claim left with no primary FM is claimed again later, with
	 * backoff (struct fmd_retry). The claim is this call's, or that of
	 * an earlier one whose 0700h failed (claim_unread()): then this
	 * answer ends it, and no claim is sent on it.
	 */
	if (pbr.owner != FMD_PBR_UNOWNED)
		fmd_retry_reset(&pbr.claim_retry);
claim:
	if (claim[0]) {
		claim_end(ctx, sw, &pbr, claim, claim_rc);
		/* ended: not again if the rest of this call fails */
		sw->pbr.claim_id[0] = '\0';
	} else if (pbr.owner == FMD_PBR_UNOWNED && ctx->config.pbr_manage) {
		/*
		 * Behind another switch too, along the path it just answered
		 * along: "The FM uses the Fabric Crawl Out command [...]
		 * using switch port number as the target to manage the
		 * devices on the far end of each switch port. The FM claims
		 * ownership and assigns a PID to each" (Section 7.7.12.2
		 * step 3). That path is through switches of this FM alone:
		 * another's carries out no Fabric Crawl Out for it (step 1).
		 */
		pbr.state = FMD_PBR_STATE_IDENTIFIED;
		pbr.no_claim = sw->pbr.no_claim && sw->pbr.id.pid == pbr.id.pid;
		/* the claim that failed stands as its last error until the next */
		if (pbr.claim_retry.failures)
			pbr.last_error = sw->pbr.last_error;
		if (pbr.no_claim) {
			/* said why, when it was not claimed */
		} else if (pbr.id.pid == FMD_PID_NONE && !assign) {
			/*
			 * A PID is assigned once every switch that is found
			 * in this pass has said the PID it has: one that is
			 * found after this one may have the PID that is free
			 * now. See fmd_pbr_assign().
			 */
			pbr.assign_due = ++ctx->pbr.assign_seq;
		} else if (fmd_retry_due(&pbr.claim_retry)) {
			/* the claim, and its record, are of the switch as read */
			sw->pbr = pbr;
			rc = fmd_pbr_claim(ctx, sw, claim, sizeof(claim),
					   &claim_rc);
			if (!rc) {
				known = true;
				goto again;
			}
			claim[0] = '\0';
			/*
			 * Not claimed, and that stands: but for one that no
			 * PID could be told free for, which is tried again
			 * as a claim that failed is
			 */
			if (rc == -EAGAIN)
				fmd_retry_failed(&pbr.claim_retry);
			else
				pbr.no_claim = true;
		}
	}

	switch (pbr.owner) {
	case FMD_PBR_SELF:
		ret = probe_own(ctx, sw, &pbr, &swid);
		if (ret < 0)
			return ret;
		fmd_info(ctx, "%s: PBR switch with the PID %03xh, this FM its "
			 "primary", sw->base.id, pbr.id.pid);
		break;
	case FMD_PBR_OTHER:
		pbr.state = FMD_PBR_STATE_IDENTIFIED;
		fmd_uuid_format(pbr.id.primary_fm_uuid, uuid, sizeof(uuid));
		if (!known || sw->pbr.owner != FMD_PBR_OTHER)
			fmd_warn(ctx, "%s: PBR switch whose primary FM is "
				 "another (PID %03xh, UUID %s): only observed",
				 sw->base.id, pbr.id.primary_fm_pid, uuid);
		break;
	default:
		pbr.state = FMD_PBR_STATE_IDENTIFIED;
		/* one that is about to be assigned a PID is not said to be */
		if (!known && !pbr.assign_due)
			fmd_warn(ctx, "%s: PBR switch with no primary FM: only "
				 "observed", sw->base.id);
		break;
	}

	/* claimed again, or another's: the PID it had is nothing to it now */
	if (pbr.owner != FMD_PBR_UNOWNED)
		pbr.reclaim = false;
	/* nothing that was read of it as its primary FM is of it now */
	if (pbr.owner != FMD_PBR_SELF || pbr.incomplete) {
		fmd_pbr_switch_unread(&pbr);
		ports_unread(sw);
		bindings_unread(sw);
	}
	sw->sw_identify = swid;
	sw->pbr = pbr;
	return ret;
}

int fmd_pbr_probe(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	return pbr_probe(ctx, sw, false, NULL);
}

int fmd_pbr_assign(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	if (!sw->pbr.assign_due)
		return 1;
	return pbr_probe(ctx, sw, true, NULL);
}

/* The first 16 bytes of the Identify Output Payload @ident was read from */
static void identify_link_id(const struct cxlmi_cmd_identify_rsp *ident,
			     uint8_t id[16])
{
	uint64_t serial = ident->serial_num;

	id[0] = (uint8_t)ident->vendor_id;
	id[1] = (uint8_t)(ident->vendor_id >> 8);
	id[2] = (uint8_t)ident->device_id;
	id[3] = (uint8_t)(ident->device_id >> 8);
	id[4] = (uint8_t)ident->subsys_vendor_id;
	id[5] = (uint8_t)(ident->subsys_vendor_id >> 8);
	id[6] = (uint8_t)ident->subsys_id;
	id[7] = (uint8_t)(ident->subsys_id >> 8);
	for (int i = 0; i < 8; i++)
		id[8 + i] = (uint8_t)(serial >> (8 * i));
}

void fmd_switch_link_id(const struct fmd_switch *sw, uint8_t id[16])
{
	identify_link_id(&sw->identify, id);
}

/*
 * Whether the Link Partner ID @id is that of @sw. One with the Device
 * Serial Number 0 is nobody's: see fmd_port_peer().
 */
static bool link_id_names(const uint8_t id[16], const struct fmd_switch *sw)
{
	uint8_t own[16];

	if (!sw->identify.serial_num)
		return false;
	fmd_switch_link_id(sw, own);
	return !memcmp(id, own, sizeof(own));
}

struct fmd_port *fmd_port_peer(struct fmd_topology *topo,
			       const struct fmd_port *port)
{
	const struct fmd_link_partner *lp = &port->lp;
	struct fmd_component *comp;

	if (!lp->valid || lp->dev_type != FMD_LINK_PARTNER_SWITCH)
		return NULL;
	fmd_for_each_type(topo, comp, FMD_COMPONENT_SWITCH) {
		struct fmd_switch *sw = fmd_to_switch(comp);

		if (link_id_names(lp->id, sw))
			return fmd_switch_find_port(sw, lp->far_port);
	}
	return NULL;
}

bool fmd_port_isl(struct fmd_topology *topo, const struct fmd_port *port)
{
	const struct fmd_port *peer = fmd_port_peer(topo, port);

	/* the peer of the peer: its switch has this switch's ID, and its port
	 * received this port's number */
	return peer && fmd_port_peer(topo, peer) == port;
}

bool fmd_port_isl_down(struct fmd_topology *topo, const struct fmd_port *port)
{
	const struct fmd_port *peer;

	if (!port || port->state != FMD_PORT_FABRIC || !fmd_port_isl(topo, port))
		return false;
	/* the far end, if it was read since, may be the one that says so */
	peer = fmd_port_peer(topo, port);
	return port->link_status != FMD_LINK_UP ||
	       peer->link_status != FMD_LINK_UP;
}

bool fmd_switch_isl_down(struct fmd_topology *topo,
			 const struct fmd_switch *sw)
{
	struct fmd_component *child;

	if (sw->pbr.owner == FMD_PBR_NOT)
		return false;
	fmd_for_each_child_type(&sw->base, child, FMD_COMPONENT_PORT) {
		if (fmd_port_isl_down(topo, fmd_to_port(child)))
			return true;
	}
	return false;
}

void fmd_pbr_switch_unread(struct fmd_pbr_switch *pbr)
{
	free(pbr->targets);
	pbr->targets = NULL;
	pbr->ntargets = 0;
	pbr->total_targets = 0;
	pbr->targets_valid = false;
	free(pbr->tables);
	pbr->tables = NULL;
	pbr->ntables = 0;
	pbr->tables_valid = false;
	free(pbr->pid_tries);
	pbr->pid_tries = NULL;
	pbr->npid_tries = 0;
	pbr->pids_single = false;
	pbr->pids_none_said = false;
	fmd_retry_reset(&pbr->pids_retry);
	free(pbr->drt_kept);
	pbr->drt_kept = NULL;
	pbr->ndrt_kept = 0;
	free(pbr->drt_wrote);
	pbr->drt_wrote = NULL;
	pbr->ndrt_wrote = 0;
	free(pbr->rgt_had);
	pbr->rgt_had = NULL;
	pbr->nrgt_had = 0;
	pbr->rgt_off = false;
	fmd_retry_reset(&pbr->drt_retry);
}

/* No port of @sw has a link partner that was read */
static void ports_unread(struct fmd_switch *sw)
{
	struct fmd_component *child;

	fmd_for_each_child_type(&sw->base, child, FMD_COMPONENT_PORT)
		memset(&fmd_to_port(child)->lp, 0, sizeof(struct fmd_link_partner));
}

/* No VCS of @sw has a PID binding that was read */
static void bindings_unread(struct fmd_switch *sw)
{
	for (int i = 0; i < sw->num_vcs; i++)
		memset(&sw->vcs[i].pid_binding, 0, sizeof(sw->vcs[i].pid_binding));
}

/* A switch the commands of the PBR Switch command set are sent to */
static bool pbr_readable(const struct fmd_switch *sw)
{
	return sw->base.ep && sw->pbr.owner == FMD_PBR_SELF &&
	       !sw->pbr.incomplete && !sw->pbr.unreachable;
}

/*
 * What to make of @rc, which command @opcode, @name, returned of @sw: 0
 * if it succeeded, and -EAGAIN if it failed for the moment. A switch that
 * has the command not (enum fmd_probe) is incomplete from here on, with
 * nothing of what was read of it as a PBR switch: -ENOTSUP.
 */
static int read_result(struct fmd_ctx *ctx, struct fmd_switch *sw,
		       uint16_t opcode, const char *name, int rc)
{
	switch (fmd_probe_result(rc)) {
	case FMD_PROBE_OK:
		return 0;
	case FMD_PROBE_TRANSIENT:
		fmd_warn(ctx, "%s: %s (%04xh) failed for now (%d): what was "
			 "read before stands, and it is read again later",
			 sw->base.id, name, opcode, rc);
		return -EAGAIN;
	case FMD_PROBE_ABSENT:
		break;
	}
	sw->pbr.incomplete = true;
	/* nor is it read as a PBR switch any longer: as probe_own() has it */
	if (sw->pbr.state > FMD_PBR_STATE_OWNED)
		sw->pbr.state = sw->pbr.id.pid != FMD_PID_NONE ?
				FMD_PBR_STATE_OWNED : FMD_PBR_STATE_IDENTIFIED;
	sw->pbr.last_error.opcode = opcode;
	sw->pbr.last_error.rc = rc;
	snprintf(sw->pbr.last_error.msg, sizeof(sw->pbr.last_error.msg),
		 "%s (%04xh, MPSW) not implemented", name, opcode);
	fmd_warn(ctx, "%s: %s: no command of the PBR Switch command set is "
		 "sent to it again, and no switch is reached through it",
		 sw->base.id, sw->pbr.last_error.msg);
	fmd_pbr_switch_unread(&sw->pbr);
	ports_unread(sw);
	bindings_unread(sw);
	return -ENOTSUP;
}

/*
 * One Get PBR Link Partner Info for the @n ports of @ports, into the @lp
 * of each port the switch returns a block for; what libcxlmi returned
 */
static int link_partners_ask(struct fmd_switch *sw,
		struct cxlmi_cmd_fmapi_get_pbr_link_partner_info_req *req,
		struct cxlmi_cmd_fmapi_get_pbr_link_partner_info_rsp *rsp,
		const uint8_t *ports, int n, struct fmd_link_partner *lp)
{
	struct cxlmi_tunnel_info tbuf;
	int rc;

	req->num_ports = (uint8_t)n;
	memcpy(req->port_id_list, ports, (size_t)n);
	memset(rsp, 0, sizeof(*rsp));

	errno = 0;	/* see fmd_probe_result() */
	rc = cxlmi_cmd_fmapi_get_pbr_link_partner_info(sw->base.ep,
						fmd_switch_tunnel(sw, &tbuf),
						req, rsp);
	if (rc)
		return rc;
	FMD_CCI_LIST_CLAMP(rsp->num_ports, n);

	for (int i = 0; i < rsp->num_ports; i++) {
		const struct cxlmi_cmd_fmapi_link_partner_info_block *b =
			&rsp->link_partner_info_list[i];
		struct fmd_link_partner *to = NULL;

		/* by its Port ID: the block of a port that was asked for */
		for (int k = 0; k < n && !to; k++) {
			if (ports[k] == b->port_id && !lp[k].valid)
				to = &lp[k];
		}
		if (!to)
			continue;
		to->valid = true;
		to->far_port = b->far_end_port_id;
		to->pid = b->pid_device_type & FMD_PID_MASK;
		to->dev_type = (uint8_t)(b->pid_device_type >> 12);
		memcpy(to->id, b->link_partner_id, sizeof(to->id));
		to->std_vc = b->std_fc_vc_list;
		to->uio_vc = b->uio_fc_vc_list;
		memcpy(to->primary_fm_uuid, b->primary_fm_uuid,
		       sizeof(to->primary_fm_uuid));
		memcpy(to->secondary_fm_uuid, b->secondary_fm_uuid,
		       sizeof(to->secondary_fm_uuid));
	}
	return 0;
}

int fmd_pbr_link_partners(struct fmd_ctx *ctx, struct fmd_switch *sw,
			  const uint8_t *ports, int nports,
			  struct fmd_link_partner *lp)
{
	static const char name[] = "Get PBR Link Partner Info";
	struct cxlmi_cmd_fmapi_get_pbr_link_partner_info_req *req;
	struct cxlmi_cmd_fmapi_get_pbr_link_partner_info_rsp *rsp;
	int ret = 0;

	if (nports <= 0)
		return 0;
	memset(lp, 0, (size_t)nports * sizeof(*lp));
	if (!pbr_readable(sw))
		return 0;

	req = calloc(1, sizeof(*req) + FMD_CCI_LIST_MAX);
	rsp = calloc(1, sizeof(*rsp) + FMD_CCI_LIST_MAX *
		     sizeof(rsp->link_partner_info_list[0]));
	if (!req || !rsp) {
		free(req);
		free(rsp);
		return -EAGAIN;
	}

	for (int done = 0, want; done < nports && !ret; done += want) {
		int rc;

		/* Table 7-118: 4 bytes, then a block of 36h for each port */
		want = (int)fmd_cci_list_fit(&sw->base, sizeof(*rsp),
				sizeof(rsp->link_partner_info_list[0]),
				(unsigned int)(nports - done));
		rc = link_partners_ask(sw, req, rsp, ports + done, want,
				       lp + done);
		/*
		 * Invalid Input is of the request, and says not of which
		 * port: each is asked for alone, and a port the switch
		 * will not answer for has no link partner that is known
		 */
		if (rc == CXLMI_RET_INPUT && want > 1) {
			rc = 0;
			for (int i = 0; i < want && !rc; i++) {
				rc = link_partners_ask(sw, req, rsp,
						       ports + done + i, 1,
						       lp + done + i);
				if (rc == CXLMI_RET_INPUT)
					rc = 0;
			}
		} else if (rc == CXLMI_RET_INPUT) {
			rc = 0;
		}
		ret = read_result(ctx, sw, 0x5702, name, rc);
	}
	free(req);
	free(rsp);

	if (ret == -ENOTSUP) {
		memset(lp, 0, (size_t)nports * sizeof(*lp));
		ret = 0;
	}
	return ret;
}

/* Get PID Target List, whole: see fmd_pbr_switch_read() */
static int read_targets(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	static const char name[] = "Get PID Target List";
	struct cxlmi_cmd_fmapi_get_pid_target_list_rsp *rsp;
	struct cxlmi_cmd_fmapi_get_pid_target_list_req req;
	struct fmd_pid_target *list = NULL, *more;
	struct cxlmi_tunnel_info tbuf;
	unsigned int fit, want, got, n = 0, total = 0;
	int rc, ret;

	/* Table 7-121: 4 bytes, then a target of 8 for each */
	fit = fmd_cci_list_fit(&sw->base, sizeof(*rsp),
			       sizeof(rsp->target_list[0]), UINT16_MAX);
	rsp = calloc(1, sizeof(*rsp) + fit * sizeof(rsp->target_list[0]));
	if (!rsp)
		return -EAGAIN;

	for (;;) {
		want = n && total - n < fit ? total - n : fit;
		req.start_index = (uint16_t)n;
		req.num_targets = (uint16_t)want;
		memset(rsp, 0, sizeof(*rsp));

		errno = 0;	/* see fmd_probe_result() */
		rc = cxlmi_cmd_fmapi_get_pid_target_list(sw->base.ep,
						fmd_switch_tunnel(sw, &tbuf),
						&req, rsp);
		ret = read_result(ctx, sw, 0x5703, name, rc);
		if (ret)
			goto out;
		got = rsp->num_targets;
		FMD_CCI_LIST_CLAMP(got, want);
		/* the total is what the first response says it is */
		if (!n)
			total = rsp->total_num_targets;
		if (!got)
			break;

		more = realloc(list, (n + got) * sizeof(*list));
		if (!more) {
			ret = -EAGAIN;
			goto out;
		}
		list = more;
		for (unsigned int i = 0; i < got; i++) {
			const struct cxlmi_cmd_fmapi_pid_target *t =
				&rsp->target_list[i];

			list[n + i] = (struct fmd_pid_target) {
				.target_id = t->target_id,
				.type = t->target_type & 0x7,
				.instance = t->instance_id,
				.vcs_id = t->vcs_id,
				.port = t->phys_port_id,
				.pid = t->pid & FMD_PID_MASK,
			};
		}
		n += got;
		if (n >= total)
			break;
	}
	if (n < total)
		fmd_warn(ctx, "%s: %s gave %u of the %u targets it has",
			 sw->base.id, name, n, total);

	free(sw->pbr.targets);
	sw->pbr.targets = list;
	sw->pbr.ntargets = (int)n;
	sw->pbr.total_targets = (uint16_t)total;
	sw->pbr.targets_valid = true;
	list = NULL;
	/* the list says what each target has: nothing is only asked for */
	for (int i = 0; i < sw->pbr.npid_tries; i++)
		sw->pbr.pid_tries[i].asked = false;
out:
	free(list);
	free(rsp);
	return ret;
}

/* Get Table Descriptors, whole: see fmd_pbr_switch_read() */
static int read_tables(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	static const char name[] = "Get Table Descriptors";
	struct cxlmi_cmd_fmapi_get_table_descriptors_rsp *rsp;
	struct cxlmi_cmd_fmapi_get_table_descriptors_req req;
	struct fmd_table_desc *list = NULL, *more;
	struct cxlmi_tunnel_info tbuf;
	unsigned int fit, want, got, n = 0, total;
	int rc, ret = 0;

	/* Number of DRTs and Number of RGTs, Table 7-114 */
	total = sw->pbr.ident_valid ?
		sw->pbr.ident.num_drts + sw->pbr.ident.num_rgts : 0;
	/* Table 7-129: 4 bytes, then a descriptor of 27h for each */
	fit = fmd_cci_list_fit(&sw->base, sizeof(*rsp),
			       sizeof(rsp->table_descriptors_list[0]),
			       UINT16_MAX);
	rsp = calloc(1, sizeof(*rsp) +
		     fit * sizeof(rsp->table_descriptors_list[0]));
	if (!rsp)
		return -EAGAIN;

	while (n < total) {
		want = total - n < fit ? total - n : fit;
		req.start_index = (uint16_t)n;
		req.num_descriptors = (uint16_t)want;
		memset(rsp, 0, sizeof(*rsp));

		errno = 0;	/* see fmd_probe_result() */
		rc = cxlmi_cmd_fmapi_get_table_descriptors(sw->base.ep,
						fmd_switch_tunnel(sw, &tbuf),
						&req, rsp);
		ret = read_result(ctx, sw, 0x5707, name, rc);
		if (ret)
			goto out;
		got = rsp->num_descriptors;
		FMD_CCI_LIST_CLAMP(got, want);
		if (!got)
			break;

		more = realloc(list, (n + got) * sizeof(*list));
		if (!more) {
			ret = -EAGAIN;
			goto out;
		}
		list = more;
		for (unsigned int i = 0; i < got; i++) {
			const struct cxlmi_cmd_fmapi_table_descriptor *d =
				&rsp->table_descriptors_list[i];
			struct fmd_table_desc *t = &list[n + i];

			t->type = d->table_type & 0x3;
			t->index = d->table_index;
			memcpy(t->active_ports, d->active_port_mask,
			       sizeof(t->active_ports));
		}
		n += got;
	}
	if (n < total)
		fmd_warn(ctx, "%s: %s gave %u descriptors, and Identify PBR "
			 "Switch counts %u tables", sw->base.id, name, n, total);

	free(sw->pbr.tables);
	sw->pbr.tables = list;
	sw->pbr.ntables = (int)n;
	sw->pbr.tables_valid = true;
	list = NULL;
out:
	free(list);
	free(rsp);
	return ret;
}

/*
 * Get PID Binding of each Downstream ES VCS: see fmd_pbr_switch_read().
 *
 * The request names a VCS and a vPPB (Table 7-125). A Downstream ES VCS
 * is bound whole, "assigning the PID of the Host edge port to a Downstream
 * ES VCS" (Section 7.7.12.3): Configure PID Binding has its Target vPPB
 * "Reserved when the binding target is a Downstream ES VCS" (Table 7-127).
 * Table 7-125 has it "Reserved when the binding target is a Host ES VCS",
 * the other way about; 0 is sent, which is the reserved value by the one
 * reading and the vUSP by the other ("the USP vPPB, then the DSP vPPBs",
 * Section 7.1.4).
 */
static int binding_read(struct fmd_ctx *ctx, struct fmd_switch *sw,
			struct fmd_vcs *vcs, bool *answered)
{
	static const char name[] = "Get PID Binding";
	struct cxlmi_cmd_fmapi_get_pid_binding_req req = { 0 };
	struct cxlmi_cmd_fmapi_get_pid_binding_rsp rsp;
	struct cxlmi_tunnel_info tbuf;
	int rc, r;

	*answered = true;
	req.target_vcs = vcs->vcs_id;
	memset(&rsp, 0, sizeof(rsp));
	errno = 0;	/* see fmd_probe_result() */
	rc = cxlmi_cmd_fmapi_get_pid_binding(sw->base.ep,
					     fmd_switch_tunnel(sw, &tbuf),
					     &req, &rsp);
	if (rc == CXLMI_RET_BACKGROUND || rc == CXLMI_RET_BUSY) {
		/*
		 * Not given: run in the background, with no payload, or not
		 * run for an operation that is ("Busy: The device is
		 * currently busy processing a background operation", Table
		 * 8-208). What it is bound to is not known until it is read.
		 */
		fmd_info(ctx, "%s: %s (5705h) of VCS %d is kept back by a "
			 "background operation (%d): not read, and read again "
			 "later", sw->base.id, name, vcs->vcs_id, rc);
		memset(&vcs->pid_binding, 0, sizeof(vcs->pid_binding));
		return -EAGAIN;
	}
	r = read_result(ctx, sw, 0x5705, name, rc);
	if (r) {
		*answered = rc >= 0;
		return r;
	}
	vcs->pid_binding = (struct fmd_pid_binding) {
		.read = true,
		.pid = rsp.pid & FMD_PID_MASK,
		.lat_base = rsp.latency_entry_base_unit,
		.lat = rsp.latency_entry,
		.bw_base = rsp.bw_entry_base_unit,
		.bw = rsp.bw_entry,
	};
	fmd_dbg(ctx, "%s: VCS %d, a Downstream ES VCS, is bound to the PID "
		"%03xh", sw->base.id, vcs->vcs_id, vcs->pid_binding.pid);
	return 0;
}

static int read_bindings(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	int ret = 0;

	for (int i = 0; i < sw->num_vcs; i++) {
		struct fmd_vcs *vcs = &sw->vcs[i];
		bool answered;
		int r;

		if (!fmd_vcs_ds_es(sw, vcs)) {
			memset(&vcs->pid_binding, 0, sizeof(vcs->pid_binding));
			continue;
		}
		/* 5200h did not read it: what is known of it stands */
		if (vcs->stale)
			continue;

		r = binding_read(ctx, sw, vcs, &answered);
		if (r == -ENOTSUP)
			return r;
		if (r) {
			ret = r;
			/* no answer at all: the other VCSs are not asked */
			if (!answered)
				break;
		}
	}
	return ret;
}

int fmd_pbr_binding_read(struct fmd_ctx *ctx, struct fmd_switch *sw,
			 struct fmd_vcs *vcs)
{
	bool answered;

	if (!fmd_vcs_ds_es(sw, vcs))
		return -EINVAL;
	/* a mock switch's binding is what the file, or an emulated Configure
	 * PID Binding, made it */
	if (!sw->base.ep)
		return vcs->pid_binding.read ? 0 : -EAGAIN;
	if (!pbr_readable(sw))
		return -ENOTSUP;
	return binding_read(ctx, sw, vcs, &answered);
}

int fmd_pbr_targets_read(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	if (!pbr_readable(sw))
		return -ENOTSUP;
	return read_targets(ctx, sw);
}

int fmd_pbr_switch_read(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	int targets, tables;

	if (!pbr_readable(sw))
		return 0;

	targets = read_targets(ctx, sw);
	if (targets == -ENOTSUP)
		return 0;
	tables = read_tables(ctx, sw);
	if (tables == -ENOTSUP)
		return 0;
	/* one that is kept back is read by a later call: see the header */
	if (read_bindings(ctx, sw) == -ENOTSUP)
		return 0;
	if (targets || tables)
		return -EAGAIN;
	/*
	 * This is the last of what is read of a switch (discover_switch()):
	 * "FM explores all switch ports" (Section 7.7.12.2 step 2)
	 */
	if (sw->pbr.state < FMD_PBR_STATE_READ)
		sw->pbr.state = FMD_PBR_STATE_READ;
	return 0;
}

/* whether @sw has a target of @type on port @port with the PID @pid */
static bool target_has_pid(const struct fmd_switch *sw,
			   enum fmd_pid_target_type type, uint8_t port,
			   int vcs_id, uint16_t pid)
{
	if (!sw->pbr.targets_valid || pid == FMD_PID_NONE)
		return false;
	for (int i = 0; i < sw->pbr.ntargets; i++) {
		const struct fmd_pid_target *t = &sw->pbr.targets[i];

		/* VCS ID: "Valid only when Target Type is 1" (Table 7-122) */
		if (t->type == type && t->port == port && t->pid == pid &&
		    (vcs_id < 0 || t->vcs_id == vcs_id))
			return true;
	}
	return false;
}

const struct fmd_vcs *fmd_pbr_resolve_binding(const struct fmd_ctx *ctx,
					      const struct fmd_switch *sw,
					      const struct fmd_vcs *vcs,
					      const struct fmd_vppb *vppb,
					      const struct fmd_switch **ds_sw)
{
	const struct fmd_switch *found_sw = NULL;
	const struct fmd_vcs *found = NULL;
	struct fmd_component *comp;

	if (ds_sw)
		*ds_sw = NULL;
	/* a vDSP: USP ID is "Valid only when the VCS is enabled" (Table 7-34) */
	if (vppb->binding_status != FMD_VPPB_BOUND_PBR ||
	    vcs->state != VCS_ENABLED || fmd_vcs_ds_es(sw, vcs))
		return NULL;

	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		const struct fmd_switch *d = fmd_to_switch(comp);

		for (int i = 0; i < d->num_vcs; i++) {
			const struct fmd_vcs *w = &d->vcs[i];

			if (!fmd_vcs_ds_es(d, w) || !w->pid_binding.read)
				continue;
			/* the Fabric Port it is on has the Bound PID */
			if (!target_has_pid(d, FMD_PID_TARGET_FABRIC,
					    w->upstream_port_id, -1,
					    vppb->bound_pbr_id))
				continue;
			/* and it is bound to a PID of the vPPB's USP */
			if (!target_has_pid(sw, FMD_PID_TARGET_HOST_EDGE,
					    vcs->upstream_port_id, vcs->vcs_id,
					    w->pid_binding.pid))
				continue;
			/* two it may lead to: nothing says which */
			if (found)
				return NULL;
			found = w;
			found_sw = d;
		}
	}
	if (ds_sw)
		*ds_sw = found_sw;
	return found;
}


/*
 * fmd_pbr_sync(): the switches behind those this FM reads
 */

static uint64_t get_le64(const uint8_t *p)
{
	uint64_t v = 0;

	for (int i = 7; i >= 0; i--)
		v = v << 8 | p[i];
	return v;
}

/* A switch whose ports are gone through, and how many switches it is behind */
struct crawl_sw {
	struct fmd_switch *sw;
	int depth;
};

/* The switch of the topology whose Link Partner ID is @id, NULL if none */
static struct fmd_switch *switch_by_link_id(struct fmd_ctx *ctx,
					    const uint8_t id[16])
{
	struct fmd_component *comp;

	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		if (link_id_names(id, fmd_to_switch(comp)))
			return fmd_to_switch(comp);
	}
	return NULL;
}

/* How many switches @sw was found behind, one after the other */
static int switch_depth(struct fmd_ctx *ctx, const struct fmd_switch *sw)
{
	int depth = 0;

	/* no more of them than there are switches */
	while (sw && sw->pbr.parent[0] &&
	       depth < ctx->topology.root->switch_count) {
		sw = fmd_topology_find_switch(&ctx->topology, sw->pbr.parent);
		depth++;
	}
	return depth;
}

static int crawl_sw_cmp(const void *a, const void *b)
{
	const struct crawl_sw *x = a, *y = b;

	if (x->depth != y->depth)
		return x->depth < y->depth ? -1 : 1;
	return strcmp(x->sw->base.id, y->sw->base.id);
}

/* Whether port @port of a switch at @depth, @id, is after the cursor @cur */
static bool crawl_after(int depth, const char *id, int port, int cur_depth,
			const struct fmd_pbr_cursor *cur)
{
	int cmp;

	if (depth != cur_depth)
		return depth > cur_depth;
	cmp = strcmp(id, cur->sw);
	return cmp ? cmp > 0 : port > cur->port;
}

/* Take @cost of what is left of the pass */
static void crawl_spend(struct fmd_ctx *ctx, unsigned int cost)
{
	ctx->pbr.pass_left -= cost < ctx->pbr.pass_left ? cost :
						       ctx->pbr.pass_left;
}

/*
 * A try failed. It is never the last: a link partner, or a route, can be
 * there after any time. FMD_RETRY_MAX failures leave 15 passes between two
 * tries, and that is kept up.
 */
static void crawl_failed(struct fmd_retry *r)
{
	if (fmd_retry_failed(r))
		r->failures = FMD_RETRY_MAX - 1;
}

/*
 * Identify along @path from @ep: 0 if a switch whose Link Partner ID is
 * @id answered, in @ident; 1 if another component did; what libcxlmi
 * returned if none did
 */
static int crawl_identify(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
			  const struct fmd_path *path, const uint8_t id[16],
			  struct cxlmi_cmd_identify_rsp *ident, int *cmd_rc)
{
	struct cxlmi_tunnel_info tbuf;
	uint8_t got[16];

	memset(ident, 0, sizeof(*ident));
	*cmd_rc = cxlmi_cmd_identify(ep, fmd_path_tunnel(path, &tbuf), ident);
	crawl_spend(ctx, FMD_PBR_COST_IDENTIFY);
	if (*cmd_rc)
		return -1;
	identify_link_id(ident, got);
	return ident->component_type != CXL_COMPONENT_SWITCH ||
	       memcmp(got, id, sizeof(got));
}

/*
 * Whether @x, this FM's and behind another switch, answers along the path
 * of its PID alone: then that is its path. The DRTs of the switches on the
 * way carry a command to that PID there, and its reply back, only if they
 * were written to (Section 7.7.12.2 step 3): cxl-fmd writes none here, and
 * finds what a fabric that was configured before has. What answers is
 * asked who it is, as a PID that two components have leads to one of them.
 */
static void crawl_by_pid(struct fmd_ctx *ctx, struct fmd_switch *x)
{
	struct fmd_path path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID,
					  x->pbr.id.pid });
	struct cxlmi_cmd_identify_rsp ident;
	char text[64];
	uint8_t id[16];
	int rc, cmd_rc;

	fmd_switch_link_id(x, id);
	rc = crawl_identify(ctx, x->base.ep, &path, id, &ident, &cmd_rc);
	if (rc) {
		if (!x->pbr.reach_retry.failures)
			fmd_info(ctx, "%s: not reached by its PID %03xh (%s): "
				 "reached out a port of the switch it is "
				 "behind, and asked by its PID again later",
				 x->base.id, x->pbr.id.pid, rc > 0 ?
				 "another component answers" : "no answer");
		crawl_failed(&x->pbr.reach_retry);
		return;
	}
	fmd_retry_reset(&x->pbr.reach_retry);
	fmd_switch_reached(ctx, x, x->base.ep, &path, 0);
	/* routed to by its PID again, after a reset: fmd_pbr_recheck() */
	x->pbr.reset = false;
	if (x->pbr.state < FMD_PBR_STATE_ROUTED)
		x->pbr.state = FMD_PBR_STATE_ROUTED;
	fmd_path_format(&path, text, sizeof(text));
	fmd_info(ctx, "%s: reached by its PID from now on (%s)", x->base.id,
		 text);
}

/* Whether @x, found behind @port of @s, is to be asked by its PID */
static bool crawl_by_pid_due(const struct fmd_switch *s,
			     const struct fmd_port *port,
			     const struct fmd_switch *x)
{
	/* not yet by its PID alone: out a port, of a switch that may be */
	return fmd_path_len(&x->path) &&
	       x->path.hop[fmd_path_len(&x->path) - 1].type !=
	       CXLMI_TUNNEL_HOP_PBR_PID &&
	       x->pbr.owner == FMD_PBR_SELF && !x->pbr.refused &&
	       x->pbr.id.pid != FMD_PID_NONE &&
	       !strcmp(x->pbr.parent, s->base.id) &&
	       x->pbr.parent_port == port->port_number;
}

/*
 * Whether a switch is looked for out @port: a link that is up, to a PBR
 * switch that has a serial number, as 0 names none
 */
static bool crawl_link(const struct fmd_port *port)
{
	return port && fmd_port_pbr_link(port) &&
	       port->link_status == FMD_LINK_UP && port->lp.valid &&
	       port->lp.dev_type == FMD_LINK_PARTNER_SWITCH &&
	       get_le64(port->lp.id + 8);
}

bool fmd_pbr_path_answers(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	int len = fmd_path_len(&sw->path), rc;
	struct cxlmi_cmd_identify_rsp ident;
	struct cxlmi_tunnel_info tbuf;
	uint8_t id[16], got[16];
	char text[64];

	if (!len || sw->path.hop[len - 1].type != CXLMI_TUNNEL_HOP_PBR_PORT)
		return true;
	fmd_path_format(&sw->path, text, sizeof(text));
	memset(&ident, 0, sizeof(ident));
	rc = cxlmi_cmd_identify(sw->base.ep, fmd_path_tunnel(&sw->path, &tbuf),
				&ident);
	if (rc) {
		fmd_dbg(ctx, "%s: no answer to Identify along %s (%d): nothing "
			"else is sent along it for now", sw->base.id, text, rc);
		return false;
	}
	fmd_switch_link_id(sw, id);
	identify_link_id(&ident, got);
	if (ident.component_type == CXL_COMPONENT_SWITCH &&
	    !memcmp(got, id, sizeof(got)))
		return true;
	/* said once: by fmd_pbr_path_check() if it found it so first */
	if (!sw->pbr.unreachable)
		fmd_warn(ctx, "%s: it is not where it was found, behind port %d "
			 "of %s along %s (another component answers Identify "
			 "there, serial %016llx): nothing is sent to it before "
			 "it is found again", sw->base.id, sw->pbr.parent_port,
			 sw->pbr.parent, text,
			 (unsigned long long)ident.serial_num);
	sw->pbr.unreachable = true;
	return false;
}

/*
 * The routes of a switch behind another: written under --pbr-manage, so
 * that the switch is reached by its PID. See fmd_pbr_sync().
 */

/*
 * The dynamic routing modes of Table 7-87 that Identify PBR Switch says a
 * switch supports: Bit[0] Random, Bit[1] Congestion Avoidance ("Mix with
 * CA"), Bit[2] Advanced Congestion Avoidance (Table 7-114, byte Bh)
 */
#define RGT_MODES_ARCHITECTED 0x07

bool fmd_pbr_rgt_usable(const struct fmd_switch *sw)
{
	const struct fmd_pbr_switch *pbr = &sw->pbr;

	if (pbr->owner != FMD_PBR_SELF || pbr->rgt_off || !pbr->cel_valid ||
	    !fmd_pbr_cel_has(sw, 0x570a) || !fmd_pbr_cel_has(sw, 0x570b) ||
	    !pbr->ident_valid || !pbr->ident.num_rgts ||
	    !(pbr->ident.routing_modes_supported & RGT_MODES_ARCHITECTED) ||
	    !pbr->tables_valid)
		return false;
	/* RGT Index is one byte in Get RGT and Set RGT (Tables 7-135, 7-138) */
	for (int i = 0; i < pbr->ntables; i++) {
		if (pbr->tables[i].type == FMD_TABLE_RGT &&
		    pbr->tables[i].index <= 0xff)
			return true;
	}
	return false;
}

int fmd_pbr_drt_get(struct fmd_switch *sw, uint8_t drt, uint16_t start,
		    unsigned int n, struct cxlmi_cmd_fmapi_drt_entry *entries,
		    uint8_t *rgt)
{
	/* the DRT Entry List is at 8h of the response (Table 7-132) */
	unsigned int fit = fmd_cci_list_fit(&sw->base, 8, sizeof(*entries), n);
	struct cxlmi_cmd_fmapi_get_drt_req req = { .drt_index = drt };
	struct cxlmi_cmd_fmapi_get_drt_rsp *rsp;
	struct cxlmi_tunnel_info tbuf;
	unsigned int done = 0;
	int rc = 0;

	rsp = calloc(1, sizeof(*rsp) + fit * sizeof(*entries));
	if (!rsp) {
		errno = ENOMEM;
		return -1;
	}
	while (done < n) {
		unsigned int ask = n - done < fit ? n - done : fit;

		req.num_entries = (uint16_t)ask;
		req.start_entry = (uint16_t)(start + done);
		rc = cxlmi_cmd_fmapi_get_drt(sw->base.ep,
					     fmd_switch_tunnel(sw, &tbuf), &req,
					     rsp);
		if (rc)
			break;
		/* other entries than those asked for say nothing of them */
		if (rsp->num_entries != ask ||
		    rsp->start_entry != req.start_entry) {
			errno = EPROTO;
			rc = -1;
			break;
		}
		memcpy(entries + done, rsp->drt_entry_list,
		       ask * sizeof(*entries));
		if (rgt)
			*rgt = rsp->rgt_index;
		done += ask;
	}
	free(rsp);
	return rc;
}

/* The RGT entry @index of RGT @rgt of @sw that cxl-fmd has, NULL if none */
static struct fmd_rgt_had *rgt_had_find(const struct fmd_switch *sw,
					uint8_t rgt, uint8_t index)
{
	for (int i = 0; i < sw->pbr.nrgt_had; i++) {
		struct fmd_rgt_had *h = &sw->pbr.rgt_had[i];

		if (h->rgt == rgt && h->index == index)
			return h;
	}
	return NULL;
}

int fmd_pbr_rgt_get(struct fmd_switch *sw, uint8_t rgt, uint16_t start,
		    unsigned int n, struct cxlmi_cmd_fmapi_rgt_entry *entries)
{
	/* the RGT Entry List is at 6h of the response (Table 7-136) */
	unsigned int fit = fmd_cci_list_fit(&sw->base, 6, sizeof(*entries), n);
	struct cxlmi_cmd_fmapi_get_rgt_req req = { .rgt_index = rgt };
	struct cxlmi_cmd_fmapi_get_rgt_rsp *rsp;
	struct cxlmi_tunnel_info tbuf;
	unsigned int done = 0;
	int rc = 0;

	rsp = calloc(1, sizeof(*rsp) + fit * sizeof(*entries));
	if (!rsp) {
		errno = ENOMEM;
		return -1;
	}
	while (done < n) {
		unsigned int ask = n - done < fit ? n - done : fit;

		req.num_entries = (uint16_t)ask;
		req.start_entry = (uint16_t)(start + done);
		rc = cxlmi_cmd_fmapi_get_rgt(sw->base.ep,
					     fmd_switch_tunnel(sw, &tbuf), &req,
					     rsp);
		if (rc)
			break;
		if (rsp->rgt_index != rgt || rsp->num_entries != ask ||
		    rsp->start_entry != req.start_entry) {
			errno = EPROTO;
			rc = -1;
			break;
		}
		memcpy(entries + done, rsp->rgt_entry_list,
		       ask * sizeof(*entries));
		done += ask;
	}
	free(rsp);
	return rc;
}

/*
 * Set DRT (5709h, Table 7-134) of @sw, along its path: the @n entries from
 * @start of its DRT @drt become @entries, and were @replaced. Each command
 * has its record, synced before it is sent and ended on what it returned
 * (fmd_journal_pbr_drt()). Returns 0 with what libcxlmi returned of the
 * last command sent in @cmd_rc, which is of the first that failed if one
 * did; and -EIO, or -ENOMEM, if a command was not sent.
 */
static int drt_set(struct fmd_ctx *ctx, struct fmd_switch *sw, uint8_t drt,
		   uint16_t start, unsigned int n,
		   const struct cxlmi_cmd_fmapi_drt_entry *entries,
		   const struct cxlmi_cmd_fmapi_drt_entry *replaced, int *cmd_rc)
{
	/* the DRT Entry List is at 6h of the request (Table 7-134) */
	unsigned int fit = fmd_cci_list_fit(&sw->base, 6, sizeof(*entries), n);
	struct cxlmi_cmd_fmapi_set_drt_req *req;
	struct cxlmi_tunnel_info tbuf;
	char id[FMD_TASK_ID_LEN];
	unsigned int done = 0;

	*cmd_rc = 0;
	req = calloc(1, sizeof(*req) + fit * sizeof(*entries));
	if (!req)
		return -ENOMEM;
	while (done < n) {
		unsigned int ask = n - done < fit ? n - done : fit;

		req->drt_index = drt;
		req->num_entries = (uint16_t)ask;
		req->start_entry = (uint16_t)(start + done);
		memcpy(req->drt_entry_list, entries + done,
		       ask * sizeof(*entries));
		fmd_op_id(ctx, id, sizeof(id));
		if (fmd_journal_pbr_drt(ctx, id, sw, drt, req->start_entry, ask,
					entries + done, replaced + done) < 0) {
			free(req);
			return -EIO;
		}
		*cmd_rc = cxlmi_cmd_fmapi_set_drt(sw->base.ep,
						  fmd_switch_tunnel(sw, &tbuf),
						  req);
		crawl_spend(ctx, 1);
		ctx->pbr.drt_sets++;
		/* no response: it may have been carried out all the same */
		fmd_journal_end(ctx, id, !*cmd_rc ? FMD_DRT_DONE :
				*cmd_rc > 0 ? FMD_DRT_FAILED : FMD_DRT_UNKNOWN);
		if (*cmd_rc)
			break;
		done += ask;
	}
	free(req);
	return 0;
}

/*
 * One entry a switch is to have for another to be reached by its PID, and
 * what each DRT of the switch has for it: see route_switch()
 */
struct route_step {
	struct fmd_switch *sw;
	uint16_t pid;		/* the entry: a DPID */
	bool ours;		/* the PID is this FM's alone */
	uint8_t want;		/* the port fmd_route_compute() gives */
	uint8_t port;		/* the port it is to have: that, or the adopted */
	bool adopted;
	int first, n;		/* its cells: one for each DRT of sw */
};

struct route_cell {
	uint8_t drt;
	struct cxlmi_cmd_fmapi_drt_entry had;	/* as last read, or written */
	bool write;
};

struct route_plan {
	struct route_step *step;
	int nsteps;
	struct route_cell *cell;
	int ncells;
};

/*
 * Whether routes are written, and PIDs assigned to ports: only with a
 * journal to record each command in
 */
static bool route_managed(struct fmd_ctx *ctx)
{
	if (!ctx->config.pbr_manage)
		return false;
	if (ctx->journal)
		return true;
	if (!ctx->pbr.no_journal_said)
		fmd_warn(ctx, "PBR fabric: no route is written, and no PID is "
			 "assigned to a port: there is no operation journal "
			 "to record a Set DRT or a Configure PID Assignment "
			 "in");
	ctx->pbr.no_journal_said = true;
	return false;
}

/*
 * Whether an ISL between switches of this FM is down, and its going down
 * not taken in (port->isl.down) if @untaken; with a switch and a port of
 * it in @sw and @port (either may be NULL)
 */
static bool isl_down_any(struct fmd_ctx *ctx, bool untaken,
			 const struct fmd_switch **sw, int *port)
{
	struct fmd_component *comp, *child;

	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		const struct fmd_switch *x = fmd_to_switch(comp);

		if (x->pbr.owner != FMD_PBR_SELF)
			continue;
		fmd_for_each_child_type(comp, child, FMD_COMPONENT_PORT) {
			const struct fmd_port *p = fmd_to_port(child);

			if (!fmd_port_isl_down(&ctx->topology, p) ||
			    (untaken && p->isl.down))
				continue;
			if (sw)
				*sw = x;
			if (port)
				*port = p->port_number;
			return true;
		}
	}
	return false;
}

/* Whether ISLs that go down are resolved: --pbr-manage and a journal */
static bool isl_managed(const struct fmd_ctx *ctx)
{
	return ctx->config.pbr_manage && ctx->journal;
}

/*
 * Whether an ISL between switches of this FM is being taken back
 * (port->isl.taking), with the first that is in @sw and @port if they are
 * not NULL
 */
static bool isl_taking(struct fmd_ctx *ctx, const struct fmd_switch **sw,
		       int *port)
{
	struct fmd_component *comp, *child;

	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		fmd_for_each_child_type(comp, child, FMD_COMPONENT_PORT) {
			const struct fmd_port *p = fmd_to_port(child);

			if (!p->isl.taking)
				continue;
			if (sw)
				*sw = fmd_to_switch(comp);
			if (port)
				*port = p->port_number;
			return true;
		}
	}
	return false;
}

bool fmd_pbr_isl_held(struct fmd_ctx *ctx, const struct fmd_switch **sw,
		      int *port)
{
	/*
	 * one not taken in yet, or any while they are not resolved; one
	 * being taken back, while the routes are neither those without it
	 * nor those with it
	 */
	if (isl_taking(ctx, sw, port))
		return true;
	if (isl_managed(ctx) && ctx->pbr.isl_resolved)
		return isl_down_any(ctx, true, sw, port);
	return isl_down_any(ctx, false, sw, port);
}

/*
 * The binding of vPPB @vppb_id of VCS @vcs_id of @hes (@hes NULL: of VCS
 * @vcs_id of the Downstream ES @des), listed as on an ISL that went down
 * with that half not unbound yet: see struct fmd_isl_user
 */
static const struct fmd_isl_user *isl_user(const struct fmd_ctx *ctx,
					   const struct fmd_switch *hes,
					   const struct fmd_switch *des,
					   uint8_t vcs_id, uint8_t vppb_id)
{
	for (int i = 0; i < ctx->pbr.nisl_users; i++) {
		const struct fmd_isl_user *u = &ctx->pbr.isl_users[i];

		if (hes && !u->vdsp_done && !strcmp(u->hes, hes->base.id) &&
		    u->vcs == vcs_id && u->vppb == vppb_id)
			return u;
		if (!hes && des && !u->vusp_done &&
		    !strcmp(u->des, des->base.id) && u->ds_vcs == vcs_id)
			return u;
	}
	return NULL;
}

/*
 * Whether the way @pid is routed in @set from @from to @to goes out a port
 * that is one end of an ISL that is down, named in @where if so
 */
static bool path_isl_down(struct fmd_ctx *ctx, const struct fmd_route_set *set,
			  const struct fmd_switch *from,
			  const struct fmd_switch *to, uint16_t pid,
			  char *where, size_t len)
{
	const struct fmd_switch *s = from;

	for (unsigned int hops = 0; s != to && hops <= FMD_PID_MASK; hops++) {
		const struct fmd_pid_route *r = fmd_route_find(set, s, pid);
		struct fmd_port *out = r ? fmd_switch_find_port(
				(struct fmd_switch *)s, r->port) : NULL;
		struct fmd_port *far;

		/* out a Routing Group: on, over a link of it that is up */
		for (int k = 1; out && r->ngroup > 1 && k < r->ngroup &&
		     fmd_port_isl_down(&ctx->topology, out); k++) {
			struct fmd_port *other = fmd_switch_find_port(
				(struct fmd_switch *)s, r->group[k]);

			if (other && !fmd_port_isl_down(&ctx->topology, other))
				out = other;
		}
		if (!out)
			return false;
		if (fmd_port_isl_down(&ctx->topology, out)) {
			snprintf(where, len, "port %d of %s", out->port_number,
				 s->base.id);
			return true;
		}
		far = fmd_port_peer(&ctx->topology, out);
		if (!far || !far->base.parent ||
		    far->base.parent->type != FMD_COMPONENT_SWITCH)
			return false;
		s = fmd_to_switch(far->base.parent);
	}
	return false;
}

bool fmd_pbr_binding_isl_down(struct fmd_ctx *ctx, const struct fmd_switch *hes,
			      const struct fmd_vcs *vcs,
			      const struct fmd_vppb *vppb, char *where,
			      size_t len)
{
	struct fmd_route_set set = { 0 };
	const struct fmd_switch *des = NULL;
	const struct fmd_isl_user *u;
	const struct fmd_vcs *w;
	bool down;

	if (vppb->binding_status != FMD_VPPB_BOUND_PBR)
		return false;
	/* listed when the ISL went down, and not unbound yet */
	u = isl_user(ctx, hes, NULL, vcs->vcs_id, vppb->vppb_id);
	if (u && vppb->bound_pbr_id == u->ds_pid) {
		snprintf(where, len, "%s", u->where);
		return true;
	}
	if (!fmd_pbr_isl_held(ctx, NULL, NULL))
		return false;
	w = fmd_pbr_resolve_binding(ctx, hes, vcs, vppb, &des);
	if (!w || !des ||
	    fmd_route_compute_written(&ctx->topology, ctx->config.fm_pid, &set))
		return false;
	/* the Host PID out of the Downstream ES, and the Downstream ES PID
	 * out of the Host ES */
	down = path_isl_down(ctx, &set, des, hes, w->pid_binding.pid, where,
			     len) ||
	       path_isl_down(ctx, &set, hes, des, vppb->bound_pbr_id, where,
			     len);
	fmd_route_set_free(&set);
	return down;
}

bool fmd_pbr_vcs_isl_down(struct fmd_ctx *ctx, const struct fmd_switch *sw,
			  const struct fmd_vcs *vcs, char *where, size_t len)
{
	const struct fmd_switch *hes = NULL, *des;
	const struct fmd_isl_user *u;
	const struct fmd_vcs *h;

	/* listed when the ISL went down, and its half not unbound yet */
	u = isl_user(ctx, NULL, sw, vcs->vcs_id, 0);
	if (u && vcs->pid_binding.read && vcs->pid_binding.pid == u->host_pid) {
		snprintf(where, len, "%s", u->where);
		return true;
	}
	if (!fmd_pbr_isl_held(ctx, NULL, NULL))
		return false;
	h = fmd_vcs_host_es(ctx, sw, vcs, &hes);
	if (!h || !hes)
		return false;
	for (int i = 0; i < h->num_vppbs; i++) {
		if (fmd_pbr_resolve_binding(ctx, hes, h, &h->vppbs[i], &des) ==
		    vcs)
			return fmd_pbr_binding_isl_down(ctx, hes, h,
							&h->vppbs[i], where,
							len);
	}
	return false;
}

/*
 * List the PID bindings of the switches of this FM whose routes, as
 * @set has them, go out an end of an ISL that is down: see struct
 * fmd_isl_user. One listed already is not listed again. 0, or -ENOMEM.
 */
static int isl_list(struct fmd_ctx *ctx, const struct fmd_route_set *set)
{
	struct fmd_component *comp;

	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		const struct fmd_switch *hes = fmd_to_switch(comp);

		if (hes->pbr.owner != FMD_PBR_SELF)
			continue;
		for (int v = 0; v < hes->num_vcs; v++) {
			const struct fmd_vcs *vcs = &hes->vcs[v];

			for (int b = 0; b < vcs->num_vppbs; b++) {
				const struct fmd_vppb *vppb = &vcs->vppbs[b];
				const struct fmd_switch *des = NULL;
				struct fmd_isl_user *more, *u;
				const struct fmd_vcs *w;
				char where[sizeof(u->where)];
				bool listed = false;

				if (vppb->binding_status != FMD_VPPB_BOUND_PBR)
					continue;
				w = fmd_pbr_resolve_binding(ctx, hes, vcs, vppb,
							    &des);
				if (!w || !des ||
				    (!path_isl_down(ctx, set, des, hes,
						    w->pid_binding.pid, where,
						    sizeof(where)) &&
				     !path_isl_down(ctx, set, hes, des,
						    vppb->bound_pbr_id, where,
						    sizeof(where))))
					continue;
				for (int i = 0; i < ctx->pbr.nisl_users; i++) {
					u = &ctx->pbr.isl_users[i];
					listed |= !strcmp(u->hes, hes->base.id) &&
						  u->vcs == vcs->vcs_id &&
						  u->vppb == vppb->vppb_id;
				}
				if (listed)
					continue;
				more = realloc(ctx->pbr.isl_users,
					       (size_t)(ctx->pbr.nisl_users + 1) *
					       sizeof(*more));
				if (!more)
					return -ENOMEM;
				ctx->pbr.isl_users = more;
				u = &more[ctx->pbr.nisl_users++];
				memset(u, 0, sizeof(*u));
				snprintf(u->hes, sizeof(u->hes), "%s",
					 hes->base.id);
				u->vcs = vcs->vcs_id;
				u->vppb = vppb->vppb_id;
				snprintf(u->des, sizeof(u->des), "%s",
					 des->base.id);
				u->ds_vcs = w->vcs_id;
				u->host_pid = w->pid_binding.pid;
				u->ds_pid = vppb->bound_pbr_id;
				snprintf(u->where, sizeof(u->where), "%s", where);
				fmd_warn(ctx, "%s: the PID binding of vPPB %d of "
					 "VCS %d (PID %03xh) and VCS %d of %s "
					 "(PID %03xh) was on the Inter-Switch "
					 "Link that is down out %s: it is to be "
					 "unbound", hes->base.id, u->vppb,
					 u->vcs, u->ds_pid, u->ds_vcs, u->des,
					 u->host_pid, u->where);
			}
		}
	}
	return 0;
}

/* re-scans an ISL that came up again after @flaps is left out for */
static uint16_t isl_damp(uint8_t flaps)
{
	unsigned int n = FMD_ISL_DAMP_FIRST;

	for (int i = 1; i < flaps && n < FMD_ISL_DAMP_MAX; i++)
		n *= 2;
	return (uint16_t)(n < FMD_ISL_DAMP_MAX ? n : FMD_ISL_DAMP_MAX);
}

/*
 * The ISLs between switches of this FM, at the start of a pass under
 * --pbr-manage (fmd_pbr_sync()). One that went down since the last pass
 * is taken in: the PID bindings on it are listed (isl_list()), as the
 * routes were last written (fmd_route_compute_written(), the link taken
 * as up), before any route is written round it; it is marked (isl.down),
 * so that the routes go round it from then on (fmd_route_compute()). It
 * is resolved again (ctx->pbr.isl_resolved). If the list cannot be made,
 * nothing is marked, and no route is written (isl_hold()).
 *
 * One that came up again is left out of the routes for a while
 * (isl.damp, isl_damp()), longer each time it went down again since: a
 * link that goes down and up again, and again, does not have the routes
 * of the whole fabric written round it and back each time ("no write
 * storm", cxl-fmd's choice). At the end of that, it is being taken
 * back (isl.taking) for a pass or more: each entry the routes with it
 * change is made Invalid (isl_break()). Once that is done on every switch
 * that is reached (ctx->pbr.isl_broken), it is taken back: each switch
 * behind another is asked whether it is still where its path leads, one
 * that is not is found out a port of another and routed far side first,
 * and the reconcile of the whole fabric writes the rest.
 */
static void isl_track(struct fmd_ctx *ctx)
{
	struct fmd_component *comp, *child;
	struct fmd_switch *made = NULL;

	if (!isl_managed(ctx))
		return;
	if (isl_down_any(ctx, true, NULL, NULL)) {
		struct fmd_route_set set = { 0 };
		int rc;

		if (fmd_route_compute_written(&ctx->topology,
					      ctx->config.fm_pid, &set))
			return;
		rc = isl_list(ctx, &set);
		fmd_route_set_free(&set);
		if (rc)
			return;
		fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
			const struct fmd_switch *sw = fmd_to_switch(comp);

			if (sw->pbr.owner != FMD_PBR_SELF)
				continue;
			fmd_for_each_child_type(comp, child,
						FMD_COMPONENT_PORT) {
				struct fmd_port *p = fmd_to_port(child);

				if (p->isl.down ||
				    !fmd_port_isl_down(&ctx->topology, p))
					continue;
				p->isl.down = true;
				p->isl.taking = false;
				p->isl.damp = 0;
				p->isl.stable = 0;
				if (p->isl.flaps < UINT8_MAX)
					p->isl.flaps++;
				fmd_info(ctx, "%s: the Inter-Switch Link out "
					 "port %d is down: the routes go round "
					 "it", sw->base.id, p->port_number);
			}
		}
		ctx->pbr.isl_resolved = false;
	}

	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		struct fmd_switch *sw = fmd_to_switch(comp);

		fmd_for_each_child_type(comp, child, FMD_COMPONENT_PORT) {
			struct fmd_port *p = fmd_to_port(child);

			if (fmd_port_isl_down(&ctx->topology, p))
				continue;
			if (p->isl.down) {
				p->isl.down = false;
				p->isl.damp = isl_damp(p->isl.flaps);
				p->isl.stable = 0;
				fmd_info(ctx, "%s: the Inter-Switch Link out "
					 "port %d is up again: the routes take "
					 "it back in %u re-scan(s)", sw->base.id,
					 p->port_number, p->isl.damp);
			} else if (p->isl.damp > 1) {
				p->isl.damp--;
			} else if (p->isl.damp && !p->isl.taking) {
				/* left out one more pass: see isl_break() */
				p->isl.taking = true;
				ctx->pbr.isl_broken = false;
				fmd_info(ctx, "%s: the Inter-Switch Link out "
					 "port %d is to be taken back into the "
					 "routes: each entry they change is "
					 "made Invalid first", sw->base.id,
					 p->port_number);
			} else if (p->isl.damp && ctx->pbr.isl_broken) {
				p->isl.damp = 0;
				p->isl.taking = false;
				made = sw;
				fmd_info(ctx, "%s: the Inter-Switch Link out "
					 "port %d is taken back into the "
					 "routes", sw->base.id, p->port_number);
			} else if (p->isl.flaps &&
				   ++p->isl.stable >= FMD_ISL_DAMP_MAX) {
				p->isl.flaps = 0;
				p->isl.stable = 0;
			}
		}
	}
	/*
	 * Taken back: a switch whose PID now has no entry on the way is
	 * found out a port of another, and its routes are written along
	 * that path first, as of one cut off by an ISL that went down
	 */
	if (made)
		fmd_pbr_isl_down(ctx, made);
}

/*
 * The end of a pass under --pbr-manage (fmd_pbr_sync()): once the routes
 * go round every ISL that is down (the reconcile of the whole fabric
 * found nothing to write, ctx->pbr.drt_quiet), the PID bindings that were
 * on one are unbound (fmd_pid_isl_unbind()). "The FM is responsible for
 * resolving the ISL Down event for all involved VHs" (CXL r4.0 Section
 * 7.7.11.4.1): it is resolved once nothing listed that a switch that is
 * reached could unbind is left, and nothing new is down.
 */
static void isl_settle(struct fmd_ctx *ctx)
{
	const struct fmd_switch *sw;
	int left, port;

	if (!isl_managed(ctx) || !ctx->pbr.drt_quiet)
		return;
	left = fmd_pid_isl_unbind(ctx);
	if (ctx->pbr.isl_resolved || left ||
	    isl_down_any(ctx, true, NULL, NULL))
		return;
	ctx->pbr.isl_resolved = true;
	if (isl_down_any(ctx, false, &sw, &port))
		fmd_info(ctx, "PBR fabric: the Inter-Switch Link out port %d "
			 "of %s is down, and resolved: the routes go round it, "
			 "and what was on it is unbound where it is reached",
			 port, sw->base.id);
}

/*
 * Whether a port of a switch of this FM is the end of an ISL whose going
 * down was taken in, or that is left out after it came up again: the
 * routes do not take it
 */
static bool isl_left_out(struct fmd_ctx *ctx)
{
	struct fmd_component *comp, *child;

	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		fmd_for_each_child_type(comp, child, FMD_COMPONENT_PORT) {
			const struct fmd_port *p = fmd_to_port(child);

			if (p->isl.down || p->isl.damp)
				return true;
		}
	}
	return false;
}

/*
 * Whether an Inter-Switch Link between switches of this FM is down, and
 * its going down is not taken in (isl_track()): the routes of the fabric
 * are then left as they are, which is said once. What is written round
 * it would hide which PID bindings were on it, and "The FM requires an
 * inventory of users of an ISL to correctly resolve an ISL Down event"
 * (CXL r4.0 Section 7.7.11.4.1). Once they are listed, the routes go round
 * it, and the bindings are unbound after that.
 */
static bool isl_hold(struct fmd_ctx *ctx)
{
	const struct fmd_switch *sw;
	int port;

	if (!isl_down_any(ctx, true, &sw, &port)) {
		ctx->pbr.isl_hold_said = false;
		return false;
	}
	if (!ctx->pbr.isl_hold_said)
		fmd_warn(ctx, "PBR fabric: the Inter-Switch Link out port %d "
			 "of %s is down, and what was on it could not be "
			 "listed: no route is written until it is", port,
			 sw->base.id);
	ctx->pbr.isl_hold_said = true;
	return true;
}

/* Whether the routes of @x, which is behind another switch, are written */
static bool route_due(struct fmd_ctx *ctx, const struct fmd_switch *x)
{
	return route_managed(ctx) && pbr_readable(x) && x->pbr.tables_valid &&
	       x->pbr.state >= FMD_PBR_STATE_READ && !isl_hold(ctx) &&
	       !isl_taking(ctx, NULL, NULL);
}

/*
 * Whether the PID of @sw is this FM's alone: its own switch has it, and
 * nothing else that is known has (fmd_pbr_pid_map()). An entry for a PID
 * that is not is never written: it may be what leads to the other.
 */
static bool route_pid_ours(struct fmd_ctx *ctx, const struct fmd_switch *sw)
{
	struct fmd_pid_map map;

	fmd_pbr_pid_map(ctx, &map, sw);
	return sw->pbr.owner == FMD_PBR_SELF &&
	       !fmd_pid_used(&map, sw->pbr.id.pid);
}

/*
 * Whether an entry of @sw out @num, which is not what cxl-fmd would write,
 * can lead to another switch of this FM: a Fabric Port whose link is up
 * and that both ends agree on (fmd_port_isl())
 */
static bool route_port_usable(struct fmd_ctx *ctx, struct fmd_switch *sw,
			      uint8_t num)
{
	const struct fmd_port *port = fmd_switch_find_port(sw, num);

	return port && port->state == FMD_PORT_FABRIC &&
	       port->link_status == FMD_LINK_UP &&
	       fmd_port_isl(&ctx->topology, port);
}

/* What keeps @x from being routed: the command, and of what */
static void route_error(struct fmd_ctx *ctx, struct fmd_switch *x,
			uint16_t opcode, int rc, const char *fmt, ...)
	__attribute__((format(printf, 5, 6)));
static void route_error(struct fmd_ctx *ctx, struct fmd_switch *x,
			uint16_t opcode, int rc, const char *fmt, ...)
{
	struct fmd_pbr_error *e = &x->pbr.last_error;
	char was[sizeof(e->msg)];
	va_list ap;

	snprintf(was, sizeof(was), "%s", e->msg);
	e->opcode = opcode;
	e->rc = rc;
	va_start(ap, fmt);
	vsnprintf(e->msg, sizeof(e->msg), fmt, ap);
	va_end(ap);
	/* said once, while it stays the same */
	if (strcmp(was, e->msg))
		fmd_warn(ctx, "%s: not routed: %s (%04xh: %d)", x->base.id,
			 e->msg, opcode, rc);
}

/* Whether @x has an error of its routing: see route_error() */
static bool route_error_set(const struct fmd_switch *x)
{
	switch (x->pbr.last_error.opcode) {
	case 0x0001:
	case 0x0700:
	case 0x5707:
	case 0x5708:
	case 0x5709:
		return x->pbr.route_cond != FMD_ROUTE_COND_NONE;
	default:
		return false;
	}
}

/*
 * One more entry for @x to be reached: @pid in each DRT of @sw, as @set
 * has it. Returns 0, 1 with why not in the last error of @x, or -ENOMEM.
 */
static int plan_add(struct fmd_ctx *ctx, struct fmd_switch *x,
		    struct route_plan *plan, const struct fmd_route_set *set,
		    const struct fmd_switch *of, uint16_t pid, bool ours)
{
	struct fmd_switch *sw = fmd_topology_find_switch(&ctx->topology,
							 of->base.id);
	const struct fmd_pid_route *r;
	struct route_step *step;
	struct route_cell *cell;
	int n = 0;

	if (!sw || !pbr_readable(sw) || !sw->pbr.tables_valid) {
		route_error(ctx, x, 0x5707, 0, "the DRTs of %s are not known",
			    of->base.id);
		return 1;
	}
	r = fmd_route_find(set, sw, pid);
	if (!r) {
		/* two of this FM's have it: fmd_route_compute() */
		route_error(ctx, x, 0x0700, 0, "the PID %03xh has no route: "
			    "more than one has it", pid);
		return 1;
	}
	for (int i = 0; i < sw->pbr.ntables; i++)
		n += sw->pbr.tables[i].type == FMD_TABLE_DRT;
	/*
	 * Every DRT of the switch gets the entry: the Active Port Mask of a
	 * descriptor says which ports use a table, and nothing says which
	 * the switch's own CCI does. They are as many as Identify PBR
	 * Switch counts, or the descriptors are not what the switch has.
	 */
	if (!n || (sw->pbr.ident_valid && n != sw->pbr.ident.num_drts)) {
		route_error(ctx, x, 0x5707, 0, "%s lists %d DRT(s), and counts "
			    "%u", sw->base.id, n, sw->pbr.ident.num_drts);
		return 1;
	}
	step = realloc(plan->step, (size_t)(plan->nsteps + 1) * sizeof(*step));
	if (!step)
		return -ENOMEM;
	plan->step = step;
	cell = realloc(plan->cell, (size_t)(plan->ncells + n) * sizeof(*cell));
	if (!cell)
		return -ENOMEM;
	plan->cell = cell;

	step += plan->nsteps;
	memset(step, 0, sizeof(*step));
	step->sw = sw;
	step->pid = pid;
	step->ours = ours;
	step->want = step->port = r->port;
	step->first = plan->ncells;
	for (int i = 0; i < sw->pbr.ntables; i++) {
		const struct fmd_table_desc *t = &sw->pbr.tables[i];

		if (t->type != FMD_TABLE_DRT)
			continue;
		/*
		 * "DRT Index" is one byte in Get DRT and Set DRT (Tables
		 * 7-131 and 7-134), and the Table Index of a descriptor two
		 * (Table 7-130)
		 */
		if (t->index > 0xff) {
			route_error(ctx, x, 0x5707, 0, "DRT %u of %s has no "
				    "index a Set DRT can name", t->index,
				    sw->base.id);
			return 1;
		}
		cell = &plan->cell[plan->ncells++];
		memset(cell, 0, sizeof(*cell));
		cell->drt = (uint8_t)t->index;
		step->n++;
	}
	plan->nsteps++;
	return 0;
}

/*
 * Read each entry of @plan, and say what is to become of it:
 *
 *  - what cxl-fmd would write: left;
 *  - Invalid: written;
 *  - another, for a PID that is this FM's alone: adopted if every DRT of
 *    the switch has it out the same port, and that port is one end of a
 *    link to another of this FM's switches (a fabric that was initialized
 *    statically, or routed before, keeps its routes); written otherwise;
 *  - for a PID that is not this FM's alone, anything but what cxl-fmd
 *    would write: never written, and @x is not routed.
 *
 * Returns 0, or 1 with the condition in @cond and the entry in the last
 * error of @x.
 */
static int plan_read(struct fmd_ctx *ctx, struct fmd_switch *x,
		     struct route_plan *plan, int *cond)
{
	for (int i = 0; i < plan->nsteps; i++) {
		struct route_step *s = &plan->step[i];
		const struct route_cell *differs = NULL;
		bool same = true;
		int port = -1;

		for (int j = 0; j < s->n; j++) {
			struct route_cell *c = &plan->cell[s->first + j];
			const struct fmd_rgt_had *g;
			uint8_t assoc = 0;
			int rc, type;

			errno = 0;
			rc = fmd_pbr_drt_get(s->sw, c->drt, s->pid, 1, &c->had,
					     &assoc);
			crawl_spend(ctx, 1);
			if (rc) {
				route_error(ctx, x, 0x5708, rc, "DRT %u of %s, "
					    "entry %03xh: not read", c->drt,
					    s->sw->base.id, s->pid);
				return 1;
			}
			/* Entry Type, Bits[1:0]: 01b, a physical port number */
			type = c->had.entry_type & 0x3;
			/*
			 * 10b, an RGT index: the Routing Group the reconcile
			 * wrote (fmd_pbr_sync()), whose first port is this
			 * one, is the route: what is routed statically goes
			 * out its first port (Section 7.7.6.3)
			 */
			g = type == 2 ? rgt_had_find(s->sw, assoc,
						     c->had.routing_target) :
					NULL;
			if (g && g->n && g->port[0] == s->want) {
				c->write = false;
				continue;
			}
			c->write = type != 1 || c->had.routing_target != s->want;
			if (c->write && !differs)
				differs = c;
			if (type != 1 || (port >= 0 &&
					  port != c->had.routing_target))
				same = false;
			else
				port = c->had.routing_target;
		}
		if (!differs)
			continue;
		if (!s->ours) {
			route_error(ctx, x, 0x5708, 0, "DRT %u of %s, entry "
				    "%03xh: the PID is not this FM's alone, "
				    "and the entry is not written",
				    differs->drt,
				    s->sw->base.id, s->pid);
			*cond = FMD_ROUTE_COND_CONFLICT;
			return 1;
		}
		if (!same || !route_port_usable(ctx, s->sw, (uint8_t)port))
			continue;
		s->adopted = true;
		s->port = (uint8_t)port;
		for (int j = 0; j < s->n; j++)
			plan->cell[s->first + j].write = false;
	}
	return 0;
}

/*
 * The entries that were adopted are written after all, as cxl-fmd would
 * have them: in @plan, and in @set. Returns whether there were any.
 */
static bool plan_unadopt(struct route_plan *plan, struct fmd_route_set *set)
{
	bool any = false;

	for (int i = 0; i < plan->nsteps; i++) {
		struct route_step *s = &plan->step[i];

		if (!s->adopted)
			continue;
		any = true;
		s->adopted = false;
		s->port = s->want;
		for (int j = 0; j < s->n; j++)
			plan->cell[s->first + j].write = true;
		/* it was there before: no allocation */
		fmd_route_put(set, s->sw, s->pid, s->want);
	}
	return any;
}

/*
 * Write what is to be written of @plan, in its order: the far side first.
 * It stops at the first Set DRT that fails: what was written stays, as
 * every entry is one the fabric is to have, and none leads anywhere before
 * the last is there. Returns 0, or 1 with the entry in the last error of
 * @x.
 */
static int plan_write(struct fmd_ctx *ctx, struct fmd_switch *x,
		      struct route_plan *plan)
{
	for (int i = 0; i < plan->nsteps; i++) {
		struct route_step *s = &plan->step[i];
		/* Table 7-133: Entry Type 01b, and the physical port number */
		struct cxlmi_cmd_fmapi_drt_entry e = { 0x1, s->want };

		for (int j = 0; j < s->n; j++) {
			struct route_cell *c = &plan->cell[s->first + j];
			int rc, cmd_rc = 0;

			if (!c->write)
				continue;
			errno = 0;
			rc = drt_set(ctx, s->sw, c->drt, s->pid, 1, &e, &c->had,
				     &cmd_rc);
			if (rc || cmd_rc) {
				route_error(ctx, x, 0x5709, rc ? -1 : cmd_rc,
					    "DRT %u of %s, entry %03xh: not %s",
					    c->drt, s->sw->base.id, s->pid,
					    rc ? "sent" : "written");
				return 1;
			}
			fmd_info(ctx, "%s: DRT %u, entry %03xh: out port %u, "
				 "for %s to be reached by its PID",
				 s->sw->base.id, c->drt, s->pid, s->want,
				 x->base.id);
			c->had = e;
			c->write = false;
		}
	}
	return 0;
}

/*
 * Whether @x answers Identify PBR Component along the path of its PID
 * alone as itself: with that PID, and this FM as its primary. What
 * libcxlmi returned is in @cmd_rc.
 */
static bool route_verify(struct fmd_ctx *ctx, struct fmd_switch *x,
			 int *cmd_rc)
{
	struct fmd_path path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID,
					  x->pbr.id.pid });
	struct cxlmi_cmd_identify_pbr_component_rsp id = { 0 };
	struct cxlmi_tunnel_info tbuf;

	errno = 0;
	*cmd_rc = cxlmi_cmd_identify_pbr_component(x->base.ep,
						   fmd_path_tunnel(&path, &tbuf),
						   &id);
	crawl_spend(ctx, 1);
	return !*cmd_rc && id.pid == x->pbr.id.pid &&
	       id.primary_fm_pid != FMD_PID_NONE &&
	       !memcmp(id.primary_fm_uuid, ctx->pbr.fm_uuid,
		       sizeof(ctx->pbr.fm_uuid));
}

/*
 * Route @x, this FM's, which is read and reached out a port of the switch
 * it is behind: write what its PID needs to lead to it and its replies to
 * lead back, and then reach it by its PID (crawl_by_pid()).
 *
 * The entries are those fmd_route_compute() gives, far side first, which
 * is the order they are written in:
 *
 *  - on @x, the PID of the FM and that of the switch on the endpoint,
 *    whose CCI its replies go back to: out the port it was found behind.
 *    It is reached out that port with no entry at all: "The FM uses the
 *    Fabric Crawl Out command [...] using switch port number as the
 *    target" (Section 7.7.12.2 step 3).
 *  - on each switch from the one it is behind back to the one on the
 *    endpoint, the PID of @x. The last is the one that makes the PID lead
 *    anywhere: before it "a PID with no valid entry in the DRT" is Invalid
 *    Input (Section 7.7.13.2), and nothing is sent to it.
 *
 * All are read first (plan_read()), and nothing is written if one of them
 * is not this FM's to write, or if the routes are not safe
 * (fmd_route_check()). Adopted entries with which they are not, or by
 * which the switch does not answer, are written as cxl-fmd would have
 * them. What fails is in
 * route_cond and last_error of @x, and is tried again with the backoff of
 * reach_retry.
 */
static void route_switch(struct fmd_ctx *ctx, struct fmd_switch *x)
{
	uint16_t fm_pid = ctx->config.fm_pid, pid = x->pbr.id.pid;
	const struct fmd_route_node *node, *up, *root;
	int cond = FMD_ROUTE_COND_UNVERIFIED, rc, cmd_rc;
	struct fmd_route_set set = { 0 };
	struct route_plan plan = { 0 };
	struct fmd_route_result res;
	bool adopted = false;

	rc = fmd_route_compute(&ctx->topology, fm_pid, &set);
	if (rc)
		goto fail;
	node = fmd_route_node(&set, x);
	if (!node || !node->parent) {
		if (x->pbr.route_cond == FMD_ROUTE_COND_NONE)
			fmd_warn(ctx, "%s: not routed: no link that both ends "
				 "agree on leads to it from a switch of this "
				 "FM's that is on an endpoint", x->base.id);
		goto fail;
	}
	for (root = node; root && root->parent;)
		root = fmd_route_node(&set, root->parent);
	/* the switch whose CCI sends what is sent to it, and gets the replies */
	if (!root || root->sw->base.ep != x->base.ep ||
	    fmd_path_len(&root->sw->path)) {
		if (x->pbr.route_cond == FMD_ROUTE_COND_NONE)
			fmd_warn(ctx, "%s: not routed: the fabric it is in is "
				 "routed from another endpoint than the one it "
				 "is reached on", x->base.id);
		goto fail;
	}

	if (fm_pid != FMD_PID_NONE)
		rc = plan_add(ctx, x, &plan, &set, x, fm_pid, true);
	if (!rc)
		rc = plan_add(ctx, x, &plan, &set, x, root->sw->pbr.id.pid,
			      route_pid_ours(ctx, root->sw));
	for (up = fmd_route_node(&set, node->parent); up && !rc;
	     up = up->parent ? fmd_route_node(&set, up->parent) : NULL)
		rc = plan_add(ctx, x, &plan, &set, up->sw, pid,
			      route_pid_ours(ctx, x));
	if (rc || plan_read(ctx, x, &plan, &cond))
		goto fail;

	/* the routes as they would be, with what the fabric has and is kept */
	for (int i = 0; i < plan.nsteps; i++) {
		const struct route_step *s = &plan.step[i];

		if (!s->adopted)
			continue;
		adopted = true;
		fmd_info(ctx, "%s: DRT entry %03xh is out port %u, where "
			 "cxl-fmd would have it out port %u: kept",
			 s->sw->base.id, s->pid, s->port, s->want);
		if (fmd_route_put(&set, s->sw, s->pid, s->port))
			goto fail;
	}
	rc = fmd_route_check(&ctx->topology, fm_pid, &set, &res);
	if (rc > 0 && adopted) {
		fmd_warn(ctx, "%s: the routes the fabric has for it are not "
			 "safe (fault %d, PID %03xh at %s): written over",
			 x->base.id, res.fault, res.pid,
			 res.sw ? res.sw->base.id : "?");
		adopted = !plan_unadopt(&plan, &set);
		rc = fmd_route_check(&ctx->topology, fm_pid, &set, &res);
	}
	if (rc) {
		if (rc > 0) {
			cond = FMD_ROUTE_COND_CYCLE;
			if (x->pbr.route_cond != cond)
				fmd_err(ctx, "%s: not routed: the routes are "
					"not safe (fault %d, PID %03xh at %s): "
					"none is written", x->base.id,
					res.fault, res.pid,
					res.sw ? res.sw->base.id : "?");
		}
		goto fail;
	}

	if (plan_write(ctx, x, &plan))
		goto fail;
	if (!route_verify(ctx, x, &cmd_rc)) {
		/* what was found does not carry it: what cxl-fmd would write */
		if (adopted && plan_unadopt(&plan, &set)) {
			fmd_warn(ctx, "%s: it does not answer by its PID %03xh "
				 "over the routes the fabric has (%d): they are "
				 "written over", x->base.id, pid, cmd_rc);
			if (plan_write(ctx, x, &plan))
				goto fail;
			if (route_verify(ctx, x, &cmd_rc))
				goto reach;
		}
		route_error(ctx, x, 0x0700, cmd_rc, "it does not answer by its "
			    "PID %03xh, as itself", pid);
		goto fail;
	}
reach:
	/* who answers there, by the Identify that says: then that is its path */
	crawl_by_pid(ctx, x);
	/*
	 * Not the first hop alone: one that is behind a switch reached by
	 * its PID has that PID as the first hop of the path out the port
	 */
	if (fmd_path_len(&x->path) != 1 ||
	    x->path.hop[0].type != CXLMI_TUNNEL_HOP_PBR_PID ||
	    x->path.hop[0].id != pid) {
		route_error(ctx, x, 0x0001, 0, "another answers Identify by "
			    "its PID %03xh, or none", pid);
		x->pbr.route_cond = cond;
		goto out;
	}
	if (route_error_set(x))
		memset(&x->pbr.last_error, 0, sizeof(x->pbr.last_error));
	x->pbr.route_cond = FMD_ROUTE_COND_NONE;
	goto out;
fail:
	x->pbr.route_cond = (uint8_t)cond;
	crawl_failed(&x->pbr.reach_retry);
out:
	fmd_route_set_free(&set);
	free(plan.step);
	free(plan.cell);
}

/*
 * The PIDs of the targets of a switch: fmd_pbr_assign_pids()
 */

/* Whether @t, a target of @sw, is one cxl-fmd assigns a PID to now */
static bool pids_due(const struct fmd_switch *sw, const struct fmd_pid_target *t)
{
	const struct fmd_pid_try *try;

	if (t->pid != FMD_PID_NONE || t->instance)
		return false;
	switch (t->type) {
	case FMD_PID_TARGET_FABRIC:
	case FMD_PID_TARGET_HOST_EDGE:
	case FMD_PID_TARGET_DS_EDGE:
		break;
	default:
		return false;	/* "All other encodings are reserved" */
	}
	try = fmd_pbr_pid_try(sw, t->target_id, t->instance);
	return !try || try->tries < FMD_PBR_PID_TRIES;
}

static unsigned int pids_due_count(const struct fmd_switch *sw)
{
	unsigned int n = 0;

	for (int i = 0; sw->pbr.targets_valid && i < sw->pbr.ntargets; i++)
		n += pids_due(sw, &sw->pbr.targets[i]);
	return n;
}

/* What is kept of a target of @sw, made if there is nothing; NULL: no memory */
static struct fmd_pid_try *pid_try_get(struct fmd_switch *sw, uint16_t target_id,
				       uint8_t instance)
{
	struct fmd_pid_try *t;

	for (int i = 0; i < sw->pbr.npid_tries; i++) {
		t = &sw->pbr.pid_tries[i];
		if (t->target_id == target_id && t->instance == instance)
			return t;
	}
	t = realloc(sw->pbr.pid_tries,
		    ((size_t)sw->pbr.npid_tries + 1) * sizeof(*t));
	if (!t)
		return NULL;
	sw->pbr.pid_tries = t;
	t += sw->pbr.npid_tries++;
	*t = (struct fmd_pid_try) {
		.target_id = target_id,
		.instance = instance,
	};
	return t;
}

/* The target @target_id, @instance of @sw as last read, NULL if it has none */
static const struct fmd_pid_target *pids_target(const struct fmd_switch *sw,
						uint16_t target_id,
						uint8_t instance)
{
	for (int i = 0; sw->pbr.targets_valid && i < sw->pbr.ntargets; i++) {
		const struct fmd_pid_target *t = &sw->pbr.targets[i];

		if (t->target_id == target_id && t->instance == instance)
			return t;
	}
	return NULL;
}

/* What was asked of @sw failed for the moment (@opcode: @rc): backoff */
static void pids_failed(struct fmd_ctx *ctx, struct fmd_switch *sw,
			uint16_t opcode, int rc)
{
	if (fmd_retry_failed(&sw->pbr.pids_retry))
		fmd_err(ctx, "%s: no PID is assigned to its targets that have "
			"none: %04xh failed in %d tries (%d), and it is not "
			"tried again until cxl-fmd is restarted", sw->base.id,
			opcode, FMD_RETRY_MAX, rc);
	else
		fmd_warn(ctx, "%s: no PID is assigned to its targets that have "
			 "none, for now: %04xh failed (%d), and it is tried "
			 "again later", sw->base.id, opcode, rc);
}

/* One Configure PID Assignment: its record, its entries, what it returned */
struct pids_cmd {
	char id[FMD_TASK_ID_LEN];
	unsigned int first, n;
	int rc;
	bool absent;		/* the switch has the command not */
};

int fmd_pbr_assign_pids(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	struct cxlmi_cmd_fmapi_configure_pid_assignment_req *req = NULL;
	struct cxlmi_cmd_fmapi_pid_assignment *list = NULL;
	unsigned int due, n = 0, fit, ncmds = 0, took = 0;
	bool unread = false, single = false, again = false, absent = false;
	struct pids_cmd *cmd = NULL;
	struct cxlmi_tunnel_info tbuf;
	struct fmd_pid_map map;
	int sent = 0, ret, rc = 0, free_pids;
	uint16_t *pids = NULL;

	if (!route_managed(ctx) || !pbr_readable(sw) || !sw->pbr.targets_valid)
		return 0;
	for (int i = 0; i < sw->pbr.npid_tries; i++)
		unread |= sw->pbr.pid_tries[i].asked;
	due = pids_due_count(sw);
	if ((!unread && !due) || !fmd_retry_due(&sw->pbr.pids_retry))
		return 0;

	/* what was asked for may have been assigned: the list says */
	if (unread) {
		crawl_spend(ctx, 1);
		sent++;
		ret = read_targets(ctx, sw);
		if (ret == -EAGAIN)
			pids_failed(ctx, sw, 0x5703, ret);
		if (ret)
			return sent;
		due = pids_due_count(sw);
		if (!due) {
			fmd_retry_reset(&sw->pbr.pids_retry);
			return sent;
		}
	}

	/*
	 * A PID that nothing has for each, in the order of the list: and
	 * that no DRT of a switch this FM reads has a valid entry for, which
	 * is the route to something cxl-fmd does not see (pid_map_routed())
	 */
	list = calloc(due, sizeof(*list));
	pids = calloc(due, sizeof(*pids));
	if (!list || !pids)
		goto no_memory;
	fmd_pbr_pid_map(ctx, &map, NULL);
	free_pids = pid_alloc_unrouted(ctx, &map, pids, due);
	if (free_pids == -ENOMEM)
		goto no_memory;
	if (free_pids < 0) {
		pids_failed(ctx, sw, 0x5708, free_pids);
		goto out;
	}
	for (int i = 0; i < sw->pbr.ntargets && n < (unsigned int)free_pids;
	     i++) {
		const struct fmd_pid_target *t = &sw->pbr.targets[i];

		if (!pids_due(sw, t))
			continue;
		list[n] = (struct cxlmi_cmd_fmapi_pid_assignment) {
			.pid = pids[n],
			.target_id = t->target_id,
			.instance_id = t->instance,
		};
		n++;
	}
	if (n < due && !sw->pbr.pids_none_said)
		fmd_warn(ctx, "%s: %u of its targets are left with no PID: no "
			 "PID of %03xh to %03xh (--pbr-pids) is free",
			 sw->base.id, due - n, ctx->config.pid_first,
			 ctx->config.pid_last);
	sw->pbr.pids_none_said = n < due;
	if (!n)
		goto out;

	/* Table 7-123: 4 bytes, then an entry of 5 for each target */
	fit = sw->pbr.pids_single ? 1 :
	      fmd_cci_list_fit(&sw->base, sizeof(*req), sizeof(*list), n);
	cmd = calloc((n + fit - 1) / fit, sizeof(*cmd));
	req = calloc(1, sizeof(*req) + fit * sizeof(*list));
	if (!cmd || !req)
		goto no_memory;
	for (unsigned int done = 0; done < n; done += cmd[ncmds++].n) {
		struct pids_cmd *c = &cmd[ncmds];

		c->first = done;
		c->n = n - done < fit ? n - done : fit;
		/* Operation 000b, Assign PID; the byte at 1h is left 0 */
		memset(req, 0, sizeof(*req));
		req->num_targets = (uint16_t)c->n;
		memcpy(req->pid_assignment_list, list + done,
		       c->n * sizeof(*list));
		fmd_op_id(ctx, c->id, sizeof(c->id));
		if (fmd_journal_pbr_pids(ctx, c->id, sw, list + done, c->n) < 0) {
			/* no record: nothing is sent */
			rc = -EIO;
			again = true;
			break;
		}
		errno = 0;	/* see fmd_probe_result() */
		c->rc = cxlmi_cmd_fmapi_configure_pid_assignment(sw->base.ep,
						fmd_switch_tunnel(sw, &tbuf),
						req);
		c->absent = c->rc &&
			    fmd_probe_result(c->rc) == FMD_PROBE_ABSENT;
		crawl_spend(ctx, 1);
		sent++;
		/*
		 * Refused, the next may still be carried out: it is for
		 * other targets. Anything else is of the switch, or of the
		 * way to it, and what is left waits.
		 */
		if (c->rc && c->rc != CXLMI_RET_INPUT) {
			rc = c->rc;
			absent = c->absent;
			ncmds++;
			break;
		}
	}
	if (!ncmds) {
		pids_failed(ctx, sw, 0x5704, rc);
		goto out;
	}

	/*
	 * What each target has now, whatever the commands returned: one
	 * whose reply was lost may have been carried out, and nothing says
	 * how much of a list that was refused was
	 */
	crawl_spend(ctx, 1);
	sent++;
	ret = read_targets(ctx, sw);
	for (unsigned int k = 0; k < ncmds; k++) {
		const struct pids_cmd *c = &cmd[k];
		bool all = true;

		for (unsigned int i = c->first; i < c->first + c->n; i++) {
			const struct cxlmi_cmd_fmapi_pid_assignment *a = &list[i];
			const struct fmd_pid_target *t;
			struct fmd_pid_try *try;

			/* incomplete from now on: nothing is kept of it */
			if (ret == -ENOTSUP)
				break;
			try = NULL;
			if (ret) {
				/* not read: the target may have the PID */
				try = pid_try_get(sw, a->target_id,
						  a->instance_id);
				if (try) {
					try->asked = true;
					try->pid_asked = a->pid;
				}
				continue;
			}
			t = pids_target(sw, a->target_id, a->instance_id);
			if (t && t->pid == a->pid) {
				took++;
				continue;
			}
			all = false;
			/* gone from the list, or it has a PID of another's */
			if (!t || t->pid != FMD_PID_NONE)
				continue;
			if (c->rc && c->rc != CXLMI_RET_INPUT) {
				again = true;
				continue;
			}
			/* which entry of several was refused is not said */
			if (c->n > 1) {
				single = true;
				continue;
			}
			try = pid_try_get(sw, a->target_id, a->instance_id);
			if (!try) {
				again = true;
				continue;
			}
			if (try->tries < FMD_PBR_PID_TRIES)
				try->refused[try->tries++] = a->pid;
			if (try->tries < FMD_PBR_PID_TRIES)
				fmd_warn(ctx, "%s: the PID %03xh is not assigned "
					 "to its target %u (port %u): refused "
					 "(%d). Another is asked for at the "
					 "next pass.", sw->base.id, a->pid,
					 t->target_id, t->port, c->rc);
			else
				fmd_err(ctx, "%s: the PID %03xh is not assigned "
					"to its target %u (port %u): refused "
					"(%d), as %d before it. The target is "
					"left with no PID until cxl-fmd is "
					"restarted.", sw->base.id, a->pid,
					t->target_id, t->port, c->rc,
					FMD_PBR_PID_TRIES - 1);
		}
		fmd_journal_end(ctx, c->id, !ret ? all ? FMD_PIDS_DONE :
							 FMD_PIDS_FAILED :
				!c->rc ? FMD_PIDS_DONE : FMD_PIDS_UNKNOWN);
	}
	if (ret == -ENOTSUP)
		goto out;
	if (took)
		fmd_info(ctx, "%s: %u of its targets assigned a PID (Configure "
			 "PID Assignment)", sw->base.id, took);

	if (absent) {
		/* "MPSW" (Table 8-397): it is not asked again */
		sw->pbr.pids_retry.failures = FMD_RETRY_MAX;
		sw->pbr.pids_retry.skip = 0;
		fmd_err(ctx, "%s: Configure PID Assignment (5704h, MPSW) not "
			"implemented (%d): its targets that have no PID are "
			"left so", sw->base.id, rc);
	} else if (ret) {
		pids_failed(ctx, sw, 0x5703, ret);
	} else if (again) {
		pids_failed(ctx, sw, 0x5704, rc);
	} else {
		fmd_retry_reset(&sw->pbr.pids_retry);
	}
	if (single && !sw->pbr.pids_single)
		fmd_warn(ctx, "%s: a Configure PID Assignment for several of "
			 "its targets was refused: each is asked for on its "
			 "own from the next pass on", sw->base.id);
	if (single)
		sw->pbr.pids_single = true;
	else if (!ret && !pids_due_count(sw))
		sw->pbr.pids_single = false;
	goto out;

no_memory:
	fmd_err(ctx, "%s: out of memory: no PID is assigned to its targets "
		"before the next pass", sw->base.id);
out:
	free(list);
	free(pids);
	free(cmd);
	free(req);
	return sent;
}

/*
 * The DRTs of a switch that is reached, brought to the routes of the whole
 * fabric: see fmd_pbr_sync()
 */

/* What a PID that has a route is, to the pass that writes it */
enum sync_pid {
	SYNC_PID_UNKNOWN,
	SYNC_PID_OURS,		/* this FM's alone */
	SYNC_PID_SHARED,	/* something else that is known has it too */
	SYNC_PID_LATER,		/* of a switch that is not reached yet */
};

struct sync_pass {
	struct fmd_route_set want;	/* fmd_route_compute() */
	struct fmd_route_set eff;	/* with what the switches keep */
	/*
	 * fmd_route_compute_linked(), while an ISL is down or left out:
	 * what a switch has of these for a PID that has no route in want is
	 * left of the link, and made invalid
	 */
	struct fmd_route_set linked;
	/*
	 * An ISL is being taken back (port->isl.taking): want is what the
	 * routes without it and with it have alike, and linked those
	 * without it. What they change is made Invalid, and nothing is
	 * written (isl_break()).
	 */
	bool breaking;
	uint8_t pid[FMD_PID_NONE + 1];	/* enum sync_pid, once asked */
};

/* What becomes of an entry */
enum sync_state {
	SYNC_SAME,		/* it is what cxl-fmd would write */
	SYNC_WRITE,
	SYNC_KEPT,		/* another, which is kept */
	SYNC_FOREIGN,		/* not this FM's to write */
};

/* One entry a switch is to have: a route of it */
struct sync_entry {
	uint16_t pid;
	uint8_t want;		/* the port fmd_route_compute() gives */
	uint8_t port;		/* the port it has, of one that is kept */
	uint8_t state;		/* enum sync_state */
	bool ours;
	/*
	 * the PID has no route now, and want is the port it had with every
	 * ISL up, or before an ISL is taken back (pass->linked): an entry
	 * that has it is made Invalid
	 */
	bool clear;
	/*
	 * its Routing Group, if it has one (2 ports or more, want first),
	 * and which of those of the switch that is (struct sync_rgt), -1
	 * for none; of one that is kept and names an RGT entry, its ports
	 */
	uint8_t ngroup;
	uint8_t ports[FMD_RGT_PORTS];
	int group;
	uint8_t nkept;
	uint8_t kept[FMD_RGT_PORTS];
};

/*
 * Whether @sw is reached as a switch is once it is routed: on an endpoint
 * of its own, or by its PID alone
 */
static bool sync_reached(const struct fmd_switch *sw)
{
	return pbr_readable(sw) &&
	       (!fmd_path_len(&sw->path) ||
		(fmd_path_len(&sw->path) == 1 &&
		 sw->path.hop[0].type == CXLMI_TUNNEL_HOP_PBR_PID &&
		 sw->path.hop[0].id == sw->pbr.id.pid));
}

/*
 * Whether @pid, of a port of @sw, is this FM's alone: nothing that is
 * known has it but targets of @sw ("A fabric port may be assigned one PID
 * that can be shared among multiple fabric ports", Section 7.7.13.4). What
 * a vPPB is bound to is not another that has it: it is bound to the port.
 */
static bool route_port_pid_ours(struct fmd_ctx *ctx,
				const struct fmd_switch *sw, uint16_t pid)
{
	const struct fmd_component *child;
	struct fmd_component *comp;
	struct fmd_pid_map map;

	if (sw->pbr.owner != FMD_PBR_SELF)
		return false;
	memset(&map, 0, sizeof(map));
	fmd_pid_use(&map, FMD_PID_NONE);
	fmd_pid_use(&map, ctx->config.fm_pid);
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		if (fmd_to_switch(comp) != sw)
			pid_map_switch(&map, fmd_to_switch(comp), true, false,
				       sw);
	}
	/* what its own ports received of the far ends of their links */
	fmd_for_each_child_type(&sw->base, child, FMD_COMPONENT_PORT) {
		const struct fmd_port *port =
			fmd_container_of(child, const struct fmd_port, base);

		if (port->lp.valid && !link_id_names(port->lp.id, sw))
			fmd_pid_use(&map, port->lp.pid);
	}
	for (int i = 0; i < ctx->pbr.npending; i++)
		fmd_pid_use(&map, ctx->pbr.pending[i].pid);
	/* its own, and that of a claim of it: fmd_route_compute() has no
	 * route for a PID that a switch and a port have */
	fmd_pid_use(&map, sw->pbr.id.pid);
	return !fmd_pid_used(&map, pid);
}

/* What @pid, which has a route, is: worked out once a pass */
static enum sync_pid sync_pid(struct fmd_ctx *ctx, struct sync_pass *pass,
			      uint16_t pid)
{
	const struct fmd_switch *of = NULL;
	enum sync_pid is = SYNC_PID_LATER;
	bool port = false;

	if (pass->pid[pid] != SYNC_PID_UNKNOWN)
		return pass->pid[pid];
	/* the one switch of a tree that has it, or a target of which has */
	for (int i = 0; !of && i < pass->want.nnodes; i++) {
		const struct fmd_switch *sw = pass->want.tree[i].sw;

		if (sw->pbr.id.pid == pid)
			of = sw;
		for (int k = 0; !of && sw->pbr.targets_valid &&
		     k < sw->pbr.ntargets; k++) {
			if (sw->pbr.targets[k].pid == pid) {
				of = sw;
				port = true;
			}
		}
	}
	if (pid == ctx->config.fm_pid)
		is = SYNC_PID_OURS;
	else if (of && sync_reached(of))
		is = (port ? route_port_pid_ours(ctx, of, pid) :
			     route_pid_ours(ctx, of)) ? SYNC_PID_OURS :
							SYNC_PID_SHARED;
	pass->pid[pid] = (uint8_t)is;
	return is;
}

static int sync_entry_cmp(const void *a, const void *b)
{
	const struct sync_entry *x = a, *y = b;

	return (int)x->pid - (int)y->pid;
}

/*
 * Whether @pid, which has no route now, is this FM's alone: of a switch
 * of this FM, or of a port of one (not the FM's own PID, which always has
 * its routes)
 */
static bool sync_stale_ours(struct fmd_ctx *ctx, uint16_t pid)
{
	struct fmd_component *comp;

	if (pid == ctx->config.fm_pid)
		return false;
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		const struct fmd_switch *sw = fmd_to_switch(comp);

		if (sw->pbr.owner != FMD_PBR_SELF)
			continue;
		if (sw->pbr.id.pid == pid)
			return route_pid_ours(ctx, sw);
		for (int k = 0; sw->pbr.targets_valid &&
		     k < sw->pbr.ntargets; k++) {
			if (sw->pbr.targets[k].pid == pid)
				return route_port_pid_ours(ctx, sw, pid);
		}
	}
	return false;
}

/*
 * Whether @pid, which a switch of this FM's had before it was given
 * another, is had by nothing now: no switch, port, FM, binding or claim
 * that is known (fmd_pbr_pid_map())
 */
static bool pid_left(struct fmd_ctx *ctx, uint16_t pid)
{
	struct fmd_pid_map map;

	if (pid == FMD_PID_NONE || pid == ctx->config.fm_pid)
		return false;
	fmd_pbr_pid_map(ctx, &map, NULL);
	return !fmd_pid_used(&map, pid);
}

/*
 * Whether an answer of @sw along its path takes its entry for @pid: the
 * PID of the FM, or of the switch on the FM's endpoint, which carries out
 * the hop by PID to @sw (a response goes back to where the request came
 * from)
 */
static bool sync_answers(struct fmd_ctx *ctx, const struct fmd_switch *sw,
			 uint16_t pid)
{
	struct fmd_component *comp;

	if (pid == ctx->config.fm_pid)
		return true;
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		const struct fmd_switch *x = fmd_to_switch(comp);

		if (comp->ep == sw->base.ep && !fmd_path_len(&x->path) &&
		    x->pbr.id.pid == pid)
			return true;
	}
	return false;
}

/* The entries @sw keeps are those of @ent that are kept: said of a new one */
static void sync_keep(struct fmd_ctx *ctx, struct fmd_switch *sw,
		      const struct sync_entry *ent, int nent)
{
	struct fmd_drt_kept *kept = NULL;
	int n = 0;

	for (int i = 0; i < nent; i++)
		n += ent[i].state == SYNC_KEPT;
	if (n)
		kept = calloc((size_t)n, sizeof(*kept));
	n = 0;
	for (int i = 0; kept && i < nent; i++) {
		bool known = false;

		if (ent[i].state != SYNC_KEPT)
			continue;
		for (int k = 0; k < sw->pbr.ndrt_kept; k++)
			known |= sw->pbr.drt_kept[k].pid == ent[i].pid &&
				 sw->pbr.drt_kept[k].port == ent[i].port &&
				 sw->pbr.drt_kept[k].ngroup ==
				 (ent[i].nkept > 1 ? ent[i].nkept : 0);
		if (!known)
			fmd_info(ctx, "%s: DRT entry %03xh is out port %u%s, "
				 "where cxl-fmd would have it out port %u%s: "
				 "kept", sw->base.id, ent[i].pid, ent[i].port,
				 ent[i].nkept > 1 ? " and others" : "",
				 ent[i].want,
				 ent[i].ngroup > 1 ? " and others" : "");
		kept[n].pid = ent[i].pid;
		kept[n].port = ent[i].port;
		if (ent[i].nkept > 1) {
			kept[n].ngroup = ent[i].nkept;
			memcpy(kept[n].group, ent[i].kept, ent[i].nkept);
		}
		n++;
	}
	/* with no memory it is as if none were: they are found again */
	free(sw->pbr.drt_kept);
	sw->pbr.drt_kept = kept;
	sw->pbr.ndrt_kept = n;
}

/*
 * Bring the DRTs of @sw to its routes of @pass: see fmd_pbr_sync().
 * Returns 0 if they are read and what is this FM's to write is written, 1
 * if that failed and is tried again later, and -1 if the switch gave no
 * answer.
 */
/*
 * Whether the last pass that brought the tables of @sw to the routes wrote
 * the entry @pid of its DRT @drt out @port, or naming the RGT entry @port
 * if @rgt
 */
static bool sync_wrote(const struct fmd_switch *sw, uint8_t drt, uint16_t pid,
		       uint8_t port, bool rgt)
{
	for (int i = 0; i < sw->pbr.ndrt_wrote; i++) {
		const struct fmd_drt_wrote *w = &sw->pbr.drt_wrote[i];

		if (w->drt == drt && w->pid == pid && w->port == port &&
		    w->rgt == rgt)
			return true;
	}
	return false;
}

/*
 * The Routing Groups of the routes of a switch, and the RGTs its DRTs are
 * associated with: what drt_sync() reads and writes of them
 */
struct sync_group {
	uint8_t n;
	uint8_t ports[FMD_RGT_PORTS];	/* as the routes have them */
	int index;			/* its RGT entry, -1 if it has none */
	uint8_t order[FMD_RGT_PORTS];	/* the ports of that entry, after */
	bool write;			/* an RGT has another entry there */
	bool skip;			/* of a break: left as it is */
};

struct sync_rgt {
	bool use;			/* fmd_pbr_rgt_usable() */
	uint8_t *assoc;			/* of each DRT: Table 7-132, 6h */
	uint8_t rgt[FMD_RGT_PORTS + 1];	/* each RGT one of them names */
	int nrgt;
	/* entries 0 to nentries - 1 of each, as read and then written */
	int nentries;
	struct cxlmi_cmd_fmapi_rgt_entry *had;
	bool *wrote;
	struct sync_group *group;
	int ngroup;
};

static void sync_rgt_free(struct sync_rgt *rg)
{
	free(rg->assoc);
	free(rg->had);
	free(rg->wrote);
	free(rg->group);
}

/*
 * The valid Egress Ports of RGT entry @e, into @ports: Highest Valid Entry,
 * Bits[2:0] of 8h, is the index of the last (Table 7-137)
 */
static int rgt_entry_ports(const struct cxlmi_cmd_fmapi_rgt_entry *e,
			   uint8_t *ports)
{
	int n = (e->highest_entry & 0x7) + 1;

	memcpy(ports, e->egress_port, (size_t)n);
	return n;
}

/* Whether each of the @n ports at @a is one of the @m at @b */
static bool ports_in(const uint8_t *a, int n, const uint8_t *b, int m)
{
	for (int i = 0; i < n; i++) {
		bool found = false;

		for (int k = 0; k < m; k++)
			found |= a[i] == b[k];
		if (!found)
			return false;
	}
	return true;
}

static bool ports_same(const uint8_t *a, int n, const uint8_t *b, int m)
{
	return n == m && ports_in(a, n, b, m);
}

/* Whether cxl-fmd wrote that entry, and it has not been read otherwise */
static bool rgt_had_wrote(const struct fmd_switch *sw, uint8_t rgt,
			  uint8_t index)
{
	const struct fmd_rgt_had *h = rgt_had_find(sw, rgt, index);

	return h && h->wrote;
}

/*
 * The Dynamic Routing Mode cxl-fmd writes (Table 7-137, Bits[2:0] of 9h):
 * the first of the three architected ones that Identify PBR Switch says
 * @sw supports (Table 7-114, Bh: Bit[0] Random, Bit[1] Congestion
 * Avoidance, Bit[2] Advanced Congestion Avoidance). The Mix Setting is 0:
 * every port is primary, and "When no secondary egress ports have been
 * specified, the mix setting shall be ignored" (Section 7.7.6.3).
 */
static uint8_t rgt_mode(const struct fmd_switch *sw)
{
	uint8_t modes = sw->pbr.ident.routing_modes_supported;

	return modes & 0x1 ? 0 : modes & 0x2 ? 1 : 2;
}

/*
 * The RGT entry of @n ports at @ports, all of them primary ("all suitable
 * egress ports should be specified as primary", Section 7.7.6.3): the
 * Highest Valid and the Highest Primary Entry are the last
 */
static void rgt_entry_make(const struct fmd_switch *sw, const uint8_t *ports,
			   int n, struct cxlmi_cmd_fmapi_rgt_entry *e)
{
	memset(e, 0, sizeof(*e));
	memcpy(e->egress_port, ports, (size_t)n);
	e->highest_entry = (uint8_t)((n - 1) | (n - 1) << 3);
	e->dynamic_routing = rgt_mode(sw);
}

/*
 * The RGTs of @sw are not used from now on: what it answered to a command
 * of them, or how it has them, is not what it said of them. Its routes are
 * each out one port again (fmd_route_compute()), until it is read again.
 */
static void rgt_fallback(struct fmd_ctx *ctx, struct fmd_switch *sw,
			 uint16_t opcode, int rc, const char *what)
{
	sw->pbr.rgt_off = true;
	route_error(ctx, sw, opcode, rc, "%s: %s; its RGTs are not used, and "
		    "its routes are each out one port", sw->base.id, what);
}

/*
 * Set RGT (570Bh, Table 7-138) of @sw, along its path: entry @index of
 * its RGT @rgt becomes @entry, and was @replaced. The command has its
 * record, synced before it is sent and ended on what it returned
 * (fmd_journal_pbr_rgt()). Returns 0 with what libcxlmi returned in
 * @cmd_rc, -EIO or -ENOMEM if it was not sent.
 */
static int rgt_set(struct fmd_ctx *ctx, struct fmd_switch *sw, uint8_t rgt,
		   uint8_t index, const struct cxlmi_cmd_fmapi_rgt_entry *entry,
		   const struct cxlmi_cmd_fmapi_rgt_entry *replaced,
		   int *cmd_rc)
{
	struct cxlmi_cmd_fmapi_set_rgt_req *req;
	struct cxlmi_tunnel_info tbuf;
	char id[FMD_TASK_ID_LEN];

	*cmd_rc = 0;
	/* the RGT Entry List is at 6h of the request (Table 7-138) */
	req = calloc(1, sizeof(*req) + sizeof(*entry));
	if (!req)
		return -ENOMEM;
	req->rgt_index = rgt;
	req->num_entries = 1;
	req->start_entry = index;
	req->rgt_entry_list[0] = *entry;
	fmd_op_id(ctx, id, sizeof(id));
	if (fmd_journal_pbr_rgt(ctx, id, sw, rgt, index, entry, replaced) < 0) {
		free(req);
		return -EIO;
	}
	*cmd_rc = cxlmi_cmd_fmapi_set_rgt(sw->base.ep,
					  fmd_switch_tunnel(sw, &tbuf), req);
	crawl_spend(ctx, 1);
	ctx->pbr.drt_sets++;
	/* no response: it may have been carried out all the same */
	fmd_journal_end(ctx, id, !*cmd_rc ? FMD_DRT_DONE :
			*cmd_rc > 0 ? FMD_DRT_FAILED : FMD_DRT_UNKNOWN);
	free(req);
	return 0;
}

/*
 * What a Set RGT of @sw that did not go returned: 1, with the RGTs of the
 * switch not used from now on if it said it cannot (Unsupported, Invalid
 * Input: it lists the command, and says how many RGTs it has, but no
 * command says how many entries one has); -1 if it gave no answer
 */
static int rgt_set_failed(struct fmd_ctx *ctx, struct fmd_switch *sw,
			  uint8_t rgt, uint8_t index, int rc, int cmd_rc)
{
	char what[96];

	snprintf(what, sizeof(what), "RGT %u, entry %u: not %s", rgt, index,
		 rc ? "sent" : "written");
	if (!rc && (cmd_rc == CXLMI_RET_UNSUPPORTED ||
		    cmd_rc == CXLMI_RET_INPUT)) {
		rgt_fallback(ctx, sw, 0x570b, cmd_rc, what);
		return 1;
	}
	route_error(ctx, sw, 0x570b, rc ? -1 : cmd_rc, "%s of %s", what,
		    sw->base.id);
	return !rc && cmd_rc < 0 ? -1 : 1;
}

/* The Routing Group of @r, into @e, if @use and it has one */
static void sync_group_of(struct sync_entry *e, const struct fmd_pid_route *r,
			  bool use)
{
	e->ngroup = 0;
	if (!use || r->ngroup < 2)
		return;
	e->ngroup = r->ngroup;
	memcpy(e->ports, r->group, r->ngroup);
}

/* The entry cxl-fmd would write for @e: Table 7-133 */
static struct cxlmi_cmd_fmapi_drt_entry sync_want(const struct sync_entry *e,
						  const struct sync_rgt *rg)
{
	/* 10b, an RGT index */
	if (e->ngroup > 1 && e->group >= 0 && rg &&
	    rg->group[e->group].index >= 0)
		return (struct cxlmi_cmd_fmapi_drt_entry) {
			0x2, (uint8_t)rg->group[e->group].index };
	/* 01b, a physical port number */
	return (struct cxlmi_cmd_fmapi_drt_entry) { 0x1, e->want };
}

static bool sync_same(const struct cxlmi_cmd_fmapi_drt_entry *a,
		      const struct cxlmi_cmd_fmapi_drt_entry *b)
{
	return (a->entry_type & 0x3) == (b->entry_type & 0x3) &&
	       a->routing_target == b->routing_target;
}

/*
 * The ports entry @h of a DRT associated with RGT @assoc sends a message
 * out, into @ports: how many, 0 for none, -1 if that is not known (an RGT
 * entry that was not read)
 */
static int sync_had_ports(const struct sync_rgt *rg,
			  const struct cxlmi_cmd_fmapi_drt_entry *h,
			  uint8_t assoc, uint8_t *ports)
{
	switch (h->entry_type & 0x3) {
	case 1:
		ports[0] = h->routing_target;
		return 1;
	case 2:
		for (int r = 0; rg->had && r < rg->nrgt; r++) {
			if (rg->rgt[r] == assoc &&
			    h->routing_target < rg->nentries)
				return rgt_entry_ports(&rg->had[r *
						rg->nentries +
						h->routing_target], ports);
		}
		return -1;
	default:
		return 0;
	}
}

/*
 * Whether the entry @h of a PID that has no route now, of a DRT associated
 * with RGT @assoc, is what is left of the route @e had: it goes out its
 * port, or some of the ports of its group
 */
static bool sync_clear_due(const struct sync_entry *e,
			   const struct sync_rgt *rg,
			   const struct cxlmi_cmd_fmapi_drt_entry *h,
			   uint8_t assoc)
{
	uint8_t ports[FMD_RGT_PORTS];
	int n = sync_had_ports(rg, h, assoc, ports);

	if (n <= 0)
		return false;
	return e->ngroup > 1 ? ports_in(ports, n, e->ports, e->ngroup) :
			       n == 1 && ports[0] == e->want;
}

/* The route of @e in pass->eff: as it is to be, or as it is kept */
static void sync_eff(struct sync_pass *pass, const struct fmd_switch *sw,
		     const struct sync_entry *e, const struct sync_rgt *rg)
{
	/* in the set before: no allocation */
	if (e->state == SYNC_KEPT && e->nkept)
		fmd_route_put_group(&pass->eff, sw, e->pid, e->kept, e->nkept);
	else if (e->ngroup > 1 && rg && e->group >= 0 &&
		 rg->group[e->group].index >= 0)
		fmd_route_put_group(&pass->eff, sw, e->pid,
				    rg->group[e->group].order, e->ngroup);
	else if (e->ngroup > 1 && !rg)
		fmd_route_put_group(&pass->eff, sw, e->pid, e->ports,
				    e->ngroup);
	else
		fmd_route_put(&pass->eff, sw, e->pid, e->want);
}

/* What @sw keeps of a route that pass->eff still has */
static void kept_eff(struct sync_pass *pass, const struct fmd_switch *sw,
		     const struct fmd_drt_kept *kept)
{
	if (!fmd_route_find(&pass->eff, sw, kept->pid))
		return;
	if (kept->ngroup > 1)
		fmd_route_put_group(&pass->eff, sw, kept->pid, kept->group,
				    kept->ngroup);
	else
		fmd_route_put(&pass->eff, sw, kept->pid, kept->port);
}

/*
 * The RGT entries the Routing Groups of the routes of @sw are to have
 * (Section 7.7.6.3): its DRTs are read in @had. Each group has one entry,
 * the same in every RGT its DRTs are associated with. It is one that the
 * DRTs name for the group's PIDs and for no other, the first: what that
 * has is kept if it has the ports of the group, in whatever order, and
 * written over otherwise (a link that came back is in the group again).
 * Failing that, the first that no entry read names. The RGTs are read from
 * entry 0 to as far as that takes: no command says how many entries an RGT
 * has. Returns 0, 1 if the routes cannot be had (the RGTs not used, or
 * not read), -1 if the switch gave no answer.
 */
static int sync_rgt_plan(struct fmd_ctx *ctx, struct fmd_switch *sw,
			 struct sync_pass *pass, struct sync_rgt *rg,
			 struct sync_entry *ent, int nent,
			 const struct cxlmi_cmd_fmapi_drt_entry *had, int ndrt)
{
	uint8_t refs[256] = { 0 }, taken[256] = { 0 };
	int maxref = -1, nref = 0, rc;
	bool need = false;
	char what[96];

	if (!rg->use)
		return 0;
	for (int i = 0; i < nent; i++) {
		need |= ent[i].ngroup > 1 && !ent[i].clear;
		for (int d = 0; d < ndrt; d++) {
			const struct cxlmi_cmd_fmapi_drt_entry *h =
				&had[i * ndrt + d];

			if ((h->entry_type & 0x3) != 2)
				continue;
			need = true;
			nref += !refs[h->routing_target];
			refs[h->routing_target] = 1;
			if (h->routing_target > maxref)
				maxref = h->routing_target;
		}
	}
	if (!need)
		return 0;
	/* the RGT each DRT is associated with, as Get Table Descriptors
	 * lists them (Table Type 01b, Table 7-130) */
	for (int d = 0; d < ndrt; d++) {
		bool listed = false, known = false;

		for (int i = 0; i < sw->pbr.ntables; i++)
			listed |= sw->pbr.tables[i].type == FMD_TABLE_RGT &&
				  sw->pbr.tables[i].index == rg->assoc[d];
		if (!listed) {
			snprintf(what, sizeof(what), "a DRT is associated with "
				 "RGT %u, which it does not list", rg->assoc[d]);
			rgt_fallback(ctx, sw, 0x5708, 0, what);
			return 1;
		}
		for (int r = 0; r < rg->nrgt; r++)
			known |= rg->rgt[r] == rg->assoc[d];
		if (!known && rg->nrgt < (int)sizeof(rg->rgt))
			rg->rgt[rg->nrgt++] = rg->assoc[d];
	}
	/* the groups, one for each list of ports */
	rg->group = calloc((size_t)nent + 1, sizeof(*rg->group));
	if (!rg->group)
		return 1;
	for (int i = 0; i < nent; i++) {
		struct sync_entry *e = &ent[i];
		int j;

		if (e->clear || e->ngroup < 2)
			continue;
		for (j = 0; j < rg->ngroup; j++) {
			if (rg->group[j].n == e->ngroup &&
			    !memcmp(rg->group[j].ports, e->ports, e->ngroup))
				break;
		}
		if (j == rg->ngroup) {
			rg->group[j].n = e->ngroup;
			memcpy(rg->group[j].ports, e->ports, e->ngroup);
			rg->group[j].index = -1;
			rg->ngroup++;
		}
		e->group = j;
	}
	/* as far as the last entry named, and one free for each group */
	rg->nentries = maxref + 1 > nref + rg->ngroup ? maxref + 1 :
						      nref + rg->ngroup;
	if (rg->nentries > 256)
		rg->nentries = 256;
	rg->had = calloc((size_t)rg->nrgt * (size_t)rg->nentries + 1,
			 sizeof(*rg->had));
	rg->wrote = calloc((size_t)rg->nrgt * (size_t)rg->nentries + 1,
			   sizeof(*rg->wrote));
	if (!rg->had || !rg->wrote)
		return 1;
	for (int r = 0; r < rg->nrgt; r++) {
		/* the RGT Entry List is at 6h of the response (Table 7-136) */
		unsigned int fit = fmd_cci_list_fit(&sw->base, 6,
						    sizeof(*rg->had),
						    (unsigned int)rg->nentries);

		errno = 0;
		rc = fmd_pbr_rgt_get(sw, rg->rgt[r], 0,
				     (unsigned int)rg->nentries,
				     &rg->had[r * rg->nentries]);
		crawl_spend(ctx, ((unsigned int)rg->nentries + fit - 1) / fit);
		/* it cannot: Unsupported, or Invalid Input (Table 8-397) */
		if (rc == CXLMI_RET_UNSUPPORTED || rc == CXLMI_RET_INPUT) {
			snprintf(what, sizeof(what), "RGT %u, entries 0 to %d: "
				 "not read", rg->rgt[r], rg->nentries - 1);
			rgt_fallback(ctx, sw, 0x570a, rc, what);
			return 1;
		}
		if (rc) {
			route_error(ctx, sw, 0x570a, rc, "RGT %u of %s, entries "
				    "0 to %d: not read", rg->rgt[r],
				    sw->base.id, rg->nentries - 1);
			return rc < 0 ? -1 : 1;
		}
	}
	/* an entry for each group */
	for (int j = 0; j < rg->ngroup; j++) {
		struct sync_group *g = &rg->group[j];

		for (int x = 0; x < rg->nentries && g->index < 0; x++) {
			bool only = refs[x] && !taken[x];

			for (int i = 0; only && i < nent; i++) {
				for (int d = 0; d < ndrt; d++) {
					const struct cxlmi_cmd_fmapi_drt_entry
						*h = &had[i * ndrt + d];

					if ((h->entry_type & 0x3) == 2 &&
					    h->routing_target == x &&
					    (ent[i].clear || ent[i].group != j))
						only = false;
				}
			}
			if (only)
				g->index = x;
		}
		for (int x = 0; x < rg->nentries && g->index < 0; x++) {
			if (!refs[x] && !taken[x])
				g->index = x;
		}
		if (g->index < 0)
			continue;
		taken[g->index] = 1;
		memcpy(g->order, g->ports, g->n);
		for (int r = 0; r < rg->nrgt; r++) {
			uint8_t ports[FMD_RGT_PORTS];
			int n = rgt_entry_ports(&rg->had[r * rg->nentries +
							 g->index], ports);

			if (!ports_same(ports, n, g->ports, g->n))
				g->write = true;
			else if (!r)
				memcpy(g->order, ports, (size_t)n);
		}
		if (g->write)
			memcpy(g->order, g->ports, g->n);
		/* a break only takes away */
		g->skip = g->write && pass->breaking;
	}
	/* a group with no entry: out its first port, for this pass */
	for (int i = 0; i < nent; i++) {
		if (ent[i].group >= 0 && rg->group[ent[i].group].index < 0)
			ent[i].ngroup = 0;
	}
	return 0;
}

/*
 * Write the RGT entries of the groups of @sw that are not what they are to
 * be, and that a DRT entry is to name: see sync_rgt_plan(). Returns 0, 1
 * if one could not be written, -1 if the switch gave no answer.
 */
static int sync_rgt_write(struct fmd_ctx *ctx, struct fmd_switch *sw,
			  struct sync_pass *pass, struct sync_rgt *rg,
			  const struct sync_entry *ent, int nent)
{
	(void)pass;
	for (int j = 0; j < rg->ngroup; j++) {
		const struct sync_group *g = &rg->group[j];
		bool used = false;

		for (int i = 0; i < nent; i++)
			used |= ent[i].group == j && ent[i].ngroup > 1 &&
				(ent[i].state == SYNC_SAME ||
				 ent[i].state == SYNC_WRITE);
		if (g->index < 0 || g->skip || !g->write || !used)
			continue;
		for (int r = 0; r < rg->nrgt; r++) {
			struct cxlmi_cmd_fmapi_rgt_entry *h =
				&rg->had[r * rg->nentries + g->index];
			struct cxlmi_cmd_fmapi_rgt_entry e;
			uint8_t ports[FMD_RGT_PORTS];
			int rc, cmd_rc, n = rgt_entry_ports(h, ports);


			if (ports_same(ports, n, g->ports, g->n))
				continue;
			rgt_entry_make(sw, g->ports, g->n, &e);
			errno = 0;
			rc = rgt_set(ctx, sw, rg->rgt[r], (uint8_t)g->index,
				     &e, h, &cmd_rc);
			if (rc || cmd_rc)
				return rgt_set_failed(ctx, sw, rg->rgt[r],
						      (uint8_t)g->index, rc,
						      cmd_rc);
			fmd_info(ctx, "%s: RGT %u, entry %d: out %u port(s), "
				 "the first %u: the routes of the fabric",
				 sw->base.id, rg->rgt[r], g->index, g->n,
				 g->ports[0]);
			*h = e;
			rg->wrote[r * rg->nentries + g->index] = true;
		}
	}
	return 0;
}

/*
 * The RGT entries of @sw that its routes name, as they are now: those of
 * its groups, and those of the entries it keeps (see struct fmd_rgt_had)
 */
static void sync_rgt_keep(struct fmd_switch *sw, const struct sync_rgt *rg,
			  const struct sync_entry *ent, int nent,
			  const struct cxlmi_cmd_fmapi_drt_entry *had, int ndrt)
{
	struct fmd_rgt_had *list = NULL;
	int n = 0, max;

	if (!rg->had) {
		if (!rg->use || !rg->group) {
			free(sw->pbr.rgt_had);
			sw->pbr.rgt_had = NULL;
			sw->pbr.nrgt_had = 0;
		}
		return;
	}
	max = rg->nrgt * (rg->ngroup + nent * ndrt);
	list = calloc((size_t)max + 1, sizeof(*list));
	if (!list)
		return;
	for (int r = 0; r < rg->nrgt; r++) {
		for (int x = 0; x < rg->nentries; x++) {
			const struct cxlmi_cmd_fmapi_rgt_entry *h =
				&rg->had[r * rg->nentries + x];
			bool named = false;

			for (int j = 0; j < rg->ngroup; j++)
				named |= rg->group[j].index == x &&
					 !rg->group[j].skip;
			for (int i = 0; !named && had && i < nent; i++) {
				for (int d = 0; d < ndrt; d++)
					named |= ent[i].state == SYNC_KEPT &&
						 rg->assoc[d] == rg->rgt[r] &&
						 (had[i * ndrt + d].entry_type &
						  0x3) == 2 &&
						 had[i * ndrt + d].
						 routing_target == x;
			}
			if (!named || n >= max)
				continue;
			list[n].rgt = rg->rgt[r];
			list[n].index = (uint8_t)x;
			list[n].n = (uint8_t)rgt_entry_ports(h, list[n].port);
			list[n].highest = h->highest_entry;
			list[n].routing = h->dynamic_routing;
			list[n].wrote = rg->wrote[r * rg->nentries + x] ||
					rgt_had_wrote(sw, rg->rgt[r],
						      (uint8_t)x);
			n++;
		}
	}
	free(sw->pbr.rgt_had);
	sw->pbr.rgt_had = n ? list : NULL;
	sw->pbr.nrgt_had = n;
	if (!n)
		free(list);
}


static int drt_sync(struct fmd_ctx *ctx, struct fmd_switch *sw,
		    struct sync_pass *pass)
{
	struct cxlmi_cmd_fmapi_drt_entry *had = NULL, *buf = NULL, *now;
	uint16_t fm_pid = ctx->config.fm_pid;
	int cond = FMD_ROUTE_COND_UNVERIFIED, foreign = -1;
	int unheld = -1, unheld_drt = 0, nwrote = 0;
	struct fmd_drt_wrote *wrote = NULL;
	struct sync_entry *ent = NULL;
	struct sync_rgt rg = { 0 };
	struct fmd_route_result res;
	int nent = 0, nmax, ndrt = 0, ret = 1, rc, cmd_rc;
	struct fmd_component *comp;
	uint8_t *drt = NULL;
	bool *due = NULL;
	bool kept = false, mute = false;

	rg.use = fmd_pbr_rgt_usable(sw);
	for (int i = 0; i < pass->want.nroutes; i++)
		nent += pass->want.routes[i].sw == sw;
	for (int i = 0; i < pass->linked.nroutes; i++)
		nent += pass->linked.routes[i].sw == sw;
	/* and one for the PID each switch had (pid_was) */
	nent += (int)ctx->topology.root->switch_count;
	nmax = nent;
	ent = calloc((size_t)nent + 1, sizeof(*ent));
	drt = calloc((size_t)sw->pbr.ntables + 1, sizeof(*drt));
	rg.assoc = calloc((size_t)sw->pbr.ntables + 1, sizeof(*rg.assoc));
	/* as many as a DRT has: "A DRT has 4096 entries" (Section 7.7.6.3) */
	buf = calloc(2 * (FMD_PID_NONE + 1), sizeof(*buf));
	if (!ent || !drt || !rg.assoc || !buf)
		goto failed;
	now = buf + FMD_PID_NONE + 1;
	nent = 0;
	for (int i = 0; i < pass->want.nroutes; i++) {
		const struct fmd_pid_route *r = &pass->want.routes[i];
		enum sync_pid is;

		if (r->sw != sw)
			continue;
		is = sync_pid(ctx, pass, r->pid);
		/* its switch is routed first, and reached by its PID */
		if (is == SYNC_PID_LATER)
			continue;
		ent[nent].pid = r->pid;
		ent[nent].want = r->port;
		ent[nent].group = -1;
		sync_group_of(&ent[nent], r, rg.use);
		ent[nent++].ours = is == SYNC_PID_OURS;
	}
	/*
	 * What is left of an ISL that went down, or a fabric cut in two: a
	 * PID that has no route now, whose entry is still the route it had
	 * with every ISL up, leads to a link that is down. It is made Invalid
	 * (Entry Type 00b, Table 7-133), if the PID is this FM's alone: a
	 * message to it is not sent on to be dropped further on ("PBR
	 * switches drop unroutable transactions", Section 7.7.12.6.3), and
	 * no switch is left to wait on one that cannot go.
	 */
	for (int i = 0; i < pass->linked.nroutes; i++) {
		const struct fmd_pid_route *r = &pass->linked.routes[i];

		if (r->sw != sw || fmd_route_find(&pass->want, sw, r->pid) ||
		    (!sync_stale_ours(ctx, r->pid) &&
		     !(pass->breaking && sync_answers(ctx, sw, r->pid))))
			continue;
		ent[nent].pid = r->pid;
		ent[nent].want = r->port;
		ent[nent].group = -1;
		sync_group_of(&ent[nent], r, true);
		ent[nent].ours = true;
		ent[nent++].clear = true;
	}
	/*
	 * And the PID that a switch of this FM's had before it was given
	 * another (pid_was): its entry, where it is still the route to that
	 * switch, leads to no one now. Made Invalid as well while nothing
	 * else has that PID.
	 */
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		const struct fmd_switch *x = fmd_to_switch(comp);
		const struct fmd_pid_route *r;

		if (!x->pbr.pid_moved || x->pbr.owner != FMD_PBR_SELF ||
		    nent >= nmax || !pid_left(ctx, x->pbr.pid_was))
			continue;
		r = fmd_route_find(&pass->want, sw, x->pbr.id.pid);
		if (!r || fmd_route_find(&pass->want, sw, x->pbr.pid_was))
			continue;
		ent[nent].pid = x->pbr.pid_was;
		ent[nent].want = r->port;
		ent[nent].group = -1;
		sync_group_of(&ent[nent], r, true);
		ent[nent].ours = true;
		ent[nent++].clear = true;
	}
	qsort(ent, (size_t)nent, sizeof(*ent), sync_entry_cmp);
	/* none to have: its tables are not looked at */
	if (!nent)
		goto done;

	/*
	 * Every DRT of the switch gets every entry, and they are as many as
	 * Identify PBR Switch counts: see plan_add()
	 */
	for (int i = 0; i < sw->pbr.ntables; i++) {
		const struct fmd_table_desc *t = &sw->pbr.tables[i];

		if (t->type != FMD_TABLE_DRT)
			continue;
		if (t->index > 0xff) {
			route_error(ctx, sw, 0x5707, 0, "DRT %u of %s has no "
				    "index a Set DRT can name", t->index,
				    sw->base.id);
			goto failed;
		}
		drt[ndrt++] = (uint8_t)t->index;
	}
	if (!ndrt || (sw->pbr.ident_valid && ndrt != sw->pbr.ident.num_drts)) {
		route_error(ctx, sw, 0x5707, 0, "%s lists %d DRT(s), and "
			    "counts %u", sw->base.id, ndrt,
			    sw->pbr.ident.num_drts);
		goto failed;
	}
	had = calloc((size_t)nent * (size_t)ndrt + 1, sizeof(*had));
	wrote = calloc((size_t)nent * (size_t)ndrt + 1, sizeof(*wrote));
	due = calloc((size_t)nent * (size_t)ndrt + 1, sizeof(*due));
	if (!had || !wrote || !due)
		goto failed;

	/*
	 * What each DRT has for them: from one PID, as many entries as one
	 * Get DRT returns (the list is at 8h of the response, Table 7-132),
	 * which takes in every PID after it that is that near; and the RGT
	 * it is associated with
	 */
	for (int d = 0; d < ndrt; d++) {
		for (int i = 0, j; i < nent; i = j) {
			uint16_t start = ent[i].pid;
			unsigned int n, fit = fmd_cci_list_fit(&sw->base, 8,
						sizeof(*buf),
						FMD_PID_NONE + 1u - start);

			for (j = i + 1; j < nent && ent[j].pid < start + fit;
			     j++)
				;
			n = ent[j - 1].pid - start + 1u;
			errno = 0;
			rc = fmd_pbr_drt_get(sw, drt[d], start, n, buf,
					     &rg.assoc[d]);
			crawl_spend(ctx, 1);
			if (rc) {
				route_error(ctx, sw, 0x5708, rc, "DRT %u of "
					    "%s, entries %03xh to %03xh: not "
					    "read", drt[d], sw->base.id, start,
					    start + n - 1);
				ret = rc < 0 ? -1 : 1;
				goto failed;
			}
			for (int k = i; k < j; k++)
				had[k * ndrt + d] = buf[ent[k].pid - start];
		}
	}

	/* the Routing Groups, and the RGT entries they are to have */
	rc = sync_rgt_plan(ctx, sw, pass, &rg, ent, nent, had, ndrt);
	if (rc) {
		ret = rc < 0 ? -1 : 1;
		goto failed;
	}

	/* what is to become of each: as plan_read() has it of one switch */
	for (int i = 0; i < nent; i++) {
		struct sync_entry *e = &ent[i];
		struct cxlmi_cmd_fmapi_drt_entry want = sync_want(e, &rg);
		uint8_t first[FMD_RGT_PORTS];
		bool differs = false, same = true;
		int nfirst = -1;

		/* of a break, a group whose RGT entry is not there yet */
		if (e->ngroup > 1 && e->group >= 0 &&
		    rg.group[e->group].skip) {
			e->state = SYNC_SAME;
			continue;
		}
		/* left of a link: made Invalid in each DRT that has it */
		if (e->clear) {
			e->state = SYNC_SAME;
			for (int d = 0; d < ndrt; d++) {
				due[i * ndrt + d] = sync_clear_due(e, &rg,
						&had[i * ndrt + d], rg.assoc[d]);
				if (due[i * ndrt + d])
					e->state = SYNC_WRITE;
			}
			continue;
		}
		for (int d = 0; d < ndrt; d++) {
			const struct cxlmi_cmd_fmapi_drt_entry *h =
				&had[i * ndrt + d];
			uint8_t ports[FMD_RGT_PORTS];
			int n = sync_had_ports(&rg, h, rg.assoc[d], ports);

			due[i * ndrt + d] = !sync_same(h, &want);
			differs |= due[i * ndrt + d];
			if (n <= 0 || (nfirst >= 0 &&
				       (n != nfirst || memcmp(ports, first, n))))
				same = false;
			if (nfirst < 0 && n > 0) {
				nfirst = n;
				memcpy(first, ports, n);
			}
			/* an RGT entry cxl-fmd wrote is not another's */
			if ((h->entry_type & 0x3) == 2 &&
			    rgt_had_wrote(sw, rg.assoc[d], h->routing_target))
				same = false;
		}
		/* a link of the group, or some of them, is not the group */
		if (same && e->ngroup > 1 &&
		    ports_in(first, nfirst, e->ports, e->ngroup) &&
		    nfirst < e->ngroup)
			same = false;
		for (int k = 0; same && k < nfirst; k++)
			same = route_port_usable(ctx, sw, first[k]);
		if (!differs) {
			e->state = SYNC_SAME;
		} else if (!e->ours) {
			e->state = SYNC_FOREIGN;
			if (foreign < 0)
				foreign = i;
		} else if (same) {
			e->state = SYNC_KEPT;
			e->port = first[0];
			e->nkept = (uint8_t)nfirst;
			memcpy(e->kept, first, (size_t)nfirst);
			kept = true;
		} else {
			e->state = SYNC_WRITE;
		}
		/*
		 * Written by the last pass, answered Success, and not what
		 * the table has: it did not hold. Written again all the
		 * same, and said (see "done").
		 */
		for (int d = 0; d < ndrt && unheld < 0 && differs && e->ours;
		     d++) {
			if (!due[i * ndrt + d] ||
			    !sync_wrote(sw, drt[d], e->pid, want.routing_target,
					(want.entry_type & 0x3) == 2))
				continue;
			unheld = i;
			unheld_drt = d;
		}
		/* in the set before: no allocation */
		sync_eff(pass, sw, e, &rg);
	}

	/*
	 * the routes as they would be, with what the fabric has and is kept;
	 * of a break, fewer routes than are safe, and nothing else
	 */
	rc = pass->breaking ? 0 :
	     fmd_route_check(&ctx->topology, fm_pid, &pass->eff, &res);
	if (rc > 0 && kept) {
		fmd_warn(ctx, "%s: the routes with the entries it has are not "
			 "safe (fault %d, PID %03xh at %s): they are written "
			 "over", sw->base.id, res.fault, res.pid,
			 res.sw ? res.sw->base.id : "?");
		for (int i = 0; i < nent; i++) {
			if (ent[i].state != SYNC_KEPT)
				continue;
			ent[i].state = SYNC_WRITE;
			ent[i].nkept = 0;
			sync_eff(pass, sw, &ent[i], &rg);
		}
		rc = fmd_route_check(&ctx->topology, fm_pid, &pass->eff, &res);
	}
	if (rc) {
		if (rc > 0) {
			cond = FMD_ROUTE_COND_CYCLE;
			if (sw->pbr.route_cond != cond)
				fmd_err(ctx, "%s: the routes of the fabric are "
					"not safe (fault %d, PID %03xh at %s): "
					"none is written to it", sw->base.id,
					res.fault, res.pid,
					res.sw ? res.sw->base.id : "?");
			/*
			 * Its tables were read, and it keeps nothing now:
			 * what it kept before is not what the switches
			 * after it are checked with. One of them that keeps
			 * the entry the fault is of then writes it over,
			 * and this switch is written by a later pass. Left
			 * as it was, each would wait for the other.
			 */
			sync_keep(ctx, sw, ent, nent);
		}
		goto failed;
	}

	/*
	 * The RGT entries of the Routing Groups first: a DRT entry that
	 * names one sends what it routes out the ports it has
	 */
	rc = sync_rgt_write(ctx, sw, pass, &rg, ent, nent);
	if (rc) {
		ret = rc < 0 ? -1 : 1;
		goto failed;
	}

	/*
	 * the entries next to one another that a DRT has not, in one
	 * command; of a break, those for the PIDs its answers go to in the
	 * last ones (sync_answers()): the switch answers no more along its
	 * path once it has none
	 */
	for (int r = 0; r < ndrt * (1 + pass->breaking); r++) {
		int d = r % ndrt, last = r / ndrt;

		for (int i = 0, j; i < nent; i = j) {
			unsigned int n = 0;

			for (j = i; j < nent &&
			     ent[j].state == SYNC_WRITE && due[j * ndrt + d] &&
			     (!pass->breaking ||
			      sync_answers(ctx, sw, ent[j].pid) == !!last) &&
			     (j == i || ent[j].pid == ent[j - 1].pid + 1);
			     j++) {
				/*
				 * Table 7-133: 01b, the physical port
				 * number; 10b, an RGT index; 00b, Invalid,
				 * with the Routing Target "00h = Reserved"
				 */
				buf[n] = ent[j].clear ?
					(struct cxlmi_cmd_fmapi_drt_entry) {
						0x0, 0 } :
					sync_want(&ent[j], &rg);
				now[n++] = had[j * ndrt + d];
			}
			if (!n) {
				j = i + 1;
				continue;
			}
			errno = 0;
			rc = drt_set(ctx, sw, drt[d], ent[i].pid, n, buf, now,
				     &cmd_rc);
			/*
			 * Of a break, an entry its answers take made
			 * Invalid: no answer is what comes back if it was,
			 * and the others are sent all the same (which DRT
			 * its answers take is the switch's). The switch is
			 * not reached along its path from then on: it is
			 * found out a port of another (fmd_pbr_path_check()).
			 */
			if (!rc && cmd_rc < 0 && last) {
				fmd_info(ctx, "%s: DRT %u, an entry its answers "
					 "take made Invalid: no answer",
					 sw->base.id, drt[d]);
				mute = true;
				continue;
			}
			if (rc || cmd_rc) {
				route_error(ctx, sw, 0x5709, rc ? -1 : cmd_rc,
					    "DRT %u of %s, entries %03xh to "
					    "%03xh: not %s", drt[d],
					    sw->base.id, ent[i].pid,
					    ent[j - 1].pid,
					    rc ? "sent" : "written");
				ret = !rc && cmd_rc < 0 ? -1 : 1;
				goto failed;
			}
			fmd_info(ctx, "%s: DRT %u, %u entr%s from %03xh: the "
				 "routes of the fabric", sw->base.id, drt[d],
				 n, n == 1 ? "y" : "ies", ent[i].pid);
			for (int k = i; k < j; k++) {
				struct cxlmi_cmd_fmapi_drt_entry w;

				if (ent[k].clear)
					continue;
				w = sync_want(&ent[k], &rg);
				wrote[nwrote++] = (struct fmd_drt_wrote) {
					ent[k].pid, drt[d], w.routing_target,
					(w.entry_type & 0x3) == 2 };
			}
		}
	}
	if (mute)
		fmd_pbr_path_check(ctx, sw);

done:
	sync_keep(ctx, sw, ent, nent);
	sync_rgt_keep(sw, &rg, ent, nent, had, ndrt);
	/* what the next pass is to find as it was written */
	free(sw->pbr.drt_wrote);
	sw->pbr.drt_wrote = nwrote ? wrote : NULL;
	sw->pbr.ndrt_wrote = nwrote;
	if (nwrote)
		wrote = NULL;
	if (unheld >= 0) {
		/*
		 * Not a pass that brought it to the routes: nothing says
		 * that what was written now holds. As a Set DRT that failed,
		 * until a pass reads the entry as it was written.
		 */
		route_error(ctx, sw, 0x5709, 0, "DRT %u of %s, entry %03xh: "
			    "written, and it did not hold", drt[unheld_drt],
			    sw->base.id, ent[unheld].pid);
		sw->pbr.route_cond = FMD_ROUTE_COND_UNVERIFIED;
		crawl_failed(&sw->pbr.drt_retry);
		ret = 0;
		goto out;
	}
	if (foreign >= 0) {
		int d = 0;

		while (d < ndrt - 1 && !due[foreign * ndrt + d])
			d++;
		route_error(ctx, sw, 0x5708, 0, "DRT %u of %s, entry %03xh: "
			    "the PID is not this FM's alone, and the entry is "
			    "not written", drt[d], sw->base.id,
			    ent[foreign].pid);
		sw->pbr.route_cond = FMD_ROUTE_COND_CONFLICT;
	} else {
		if (route_error_set(sw))
			memset(&sw->pbr.last_error, 0,
			       sizeof(sw->pbr.last_error));
		sw->pbr.route_cond = FMD_ROUTE_COND_NONE;
	}
	fmd_retry_reset(&sw->pbr.drt_retry);
	ret = 0;
	goto out;
failed:
	/*
	 * What it has is not known, or stays: to the switches after it, it
	 * is as cxl-fmd would have it, but for what it kept before
	 */
	for (int i = 0; ent && i < nent; i++) {
		if (ent[i].clear)
			continue;
		ent[i].nkept = 0;
		ent[i].state = SYNC_WRITE;
		sync_eff(pass, sw, &ent[i], NULL);
	}
	for (int k = 0; ent && k < sw->pbr.ndrt_kept; k++)
		kept_eff(pass, sw, &sw->pbr.drt_kept[k]);
	if (rg.had)
		sync_rgt_keep(sw, &rg, ent, nent, had, ndrt);
	sw->pbr.route_cond = (uint8_t)cond;
	crawl_failed(&sw->pbr.drt_retry);
out:
	sync_rgt_free(&rg);
	free(ent);
	free(drt);
	free(buf);
	free(had);
	free(wrote);
	free(due);
	return ret;
}

struct sync_sw {
	struct fmd_switch *sw;
	unsigned int depth;
};

/* far side first: the farthest from the root of its tree, then by Id */
static int sync_sw_cmp(const void *a, const void *b)
{
	const struct sync_sw *x = a, *y = b;

	if (x->depth != y->depth)
		return x->depth > y->depth ? -1 : 1;
	return strcmp(x->sw->base.id, y->sw->base.id);
}

/*
 * Whether @a and @b go the same way: out the same port, or out ports of
 * which one is of both (the links of a Routing Group all lead to one
 * switch: see fmd_route_compute())
 */
static bool route_same_way(const struct fmd_pid_route *a,
			   const struct fmd_pid_route *b)
{
	if (a->ngroup < 2 && b->ngroup < 2)
		return a->port == b->port;
	return ports_in(&a->port, 1, b->ngroup > 1 ? b->group : &b->port,
			b->ngroup > 1 ? b->ngroup : 1) ||
	       ports_in(&b->port, 1, a->ngroup > 1 ? a->group : &a->port,
			a->ngroup > 1 ? a->ngroup : 1);
}

/*
 * An ISL is being taken back (port->isl.taking): the routes of @pass are
 * those without it that it does not change, and it is the routes without
 * it that are left (pass->linked). Each switch has what they change made
 * Invalid, before any is written: the routes without it and those with it
 * are each free of a closed loop of forwarding dependencies, and so is
 * what is left of either, but a fabric with some of each may not be ("The
 * dependencies must not be allowed to form a closed loop", CXL r4.0
 * Section 7.7.5.1). A message to a PID whose entry is Invalid is dropped
 * ("PBR switches drop unroutable transactions", Section 7.7.12.6.3) until
 * the routes with the link are written (isl_track()).
 */
static int isl_break(struct fmd_ctx *ctx, struct sync_pass *pass)
{
	struct fmd_route_set with = { 0 };
	int n = 0;

	if (fmd_route_compute(&ctx->topology, ctx->config.fm_pid,
			      &pass->linked) ||
	    fmd_route_compute_taking(&ctx->topology, ctx->config.fm_pid,
				     &with))
		return -1;
	for (int i = 0; i < pass->want.nroutes; i++) {
		const struct fmd_pid_route *r = &pass->want.routes[i];
		const struct fmd_pid_route *w = fmd_route_find(&with, r->sw,
							       r->pid);

		/*
		 * the same port, or a Routing Group to the same switch: one
		 * that is of the link grows by it once it is taken back
		 */
		if (w && route_same_way(w, r))
			pass->want.routes[n++] = *r;
	}
	pass->want.nroutes = n;
	n = 0;
	for (int i = 0; i < pass->eff.nroutes; i++) {
		const struct fmd_pid_route *r = &pass->eff.routes[i];

		if (fmd_route_find(&pass->want, r->sw, r->pid))
			pass->eff.routes[n++] = *r;
	}
	pass->eff.nroutes = n;
	fmd_route_set_free(&with);
	return 0;
}

/*
 * Whether port @num of @sw is down: no link that is up, or an ISL that is
 * down (fmd_port_isl_down())
 */
static bool rgt_port_down(struct fmd_ctx *ctx, struct fmd_switch *sw,
			  uint8_t num)
{
	const struct fmd_port *port = fmd_switch_find_port(sw, num);

	return !port || port->link_status != FMD_LINK_UP ||
	       fmd_port_isl_down(&ctx->topology, port);
}

/*
 * The RGT entries of the switches of this FM that have a port that is down
 * and one that is not, written without those that are down, before any
 * route is written round them: when an ISL goes down the FM is to clear
 * "any affected multi-path in a switch's RGT" (CXL r4.0 Section
 * 7.7.11.4.1). The others of the group lead where it did, so this takes
 * nothing away but the port that is down, and needs no route check. The
 * nearest switches first (as switch_depth() has them, then by Id): one
 * behind another is then reached over what is left. A switch whose answer
 * takes such an entry may not answer (its Set RGT is then ended unknown,
 * and the entry read again by the next reconcile); one whose Set RGT is
 * lost on the way is tried again by the next pass. An entry that has no
 * port left is left to the routes, which go round it.
 */
static void rgt_shrink(struct fmd_ctx *ctx)
{
	struct fmd_component *comp;
	struct crawl_sw *list;
	int nsw = 0;

	list = calloc((size_t)ctx->topology.root->switch_count + 1,
		      sizeof(*list));
	if (!list)
		return;
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		struct fmd_switch *sw = fmd_to_switch(comp);

		if (sw->pbr.owner != FMD_PBR_SELF || !sw->pbr.nrgt_had ||
		    !pbr_readable(sw) || sw->pbr.unreachable ||
		    nsw >= (int)ctx->topology.root->switch_count)
			continue;
		list[nsw].sw = sw;
		list[nsw++].depth = switch_depth(ctx, sw);
	}
	qsort(list, (size_t)nsw, sizeof(*list), crawl_sw_cmp);
	for (int s = 0; s < nsw; s++) {
		struct fmd_switch *sw = list[s].sw;

		for (int i = 0; i < sw->pbr.nrgt_had; i++) {
			struct fmd_rgt_had *h = &sw->pbr.rgt_had[i];
			struct cxlmi_cmd_fmapi_rgt_entry e, was;
			int n = 0, primary = 0, rc, cmd_rc;
			uint8_t ports[FMD_RGT_PORTS];
			int hp = (h->highest >> 3) & 0x7;

			for (int k = 0; k < h->n; k++) {
				if (rgt_port_down(ctx, sw, h->port[k]))
					continue;
				ports[n++] = h->port[k];
				primary += k <= hp;
			}
			if (n == h->n || !n)
				continue;
			if (!ctx->pbr.pass_left)
				goto out;
			memset(&was, 0, sizeof(was));
			memcpy(was.egress_port, h->port, h->n);
			was.highest_entry = h->highest;
			was.dynamic_routing = h->routing;
			memset(&e, 0, sizeof(e));
			memcpy(e.egress_port, ports, (size_t)n);
			/* Highest Valid Entry, Bits[2:0]; Highest Primary
			 * Entry, Bits[5:3] (Table 7-137) */
			e.highest_entry = (uint8_t)((n - 1) |
					  (primary ? primary - 1 : n - 1) << 3);
			e.dynamic_routing = h->routing;
			errno = 0;
			rc = rgt_set(ctx, sw, h->rgt, h->index, &e, &was,
				     &cmd_rc);
			if (rc || cmd_rc) {
				rgt_set_failed(ctx, sw, h->rgt, h->index, rc,
					       cmd_rc);
				break;
			}
			fmd_info(ctx, "%s: RGT %u, entry %u: %d port(s) down "
				 "taken out of it, %d left", sw->base.id,
				 h->rgt, h->index, h->n - n, n);
			memcpy(h->port, ports, (size_t)n);
			h->n = (uint8_t)n;
			h->highest = e.highest_entry;
		}
	}
out:
	free(list);
}

/*
 * The DRTs of every switch that is read and reached, brought to the routes
 * of the fabric, as far as what is left of the pass goes: see
 * fmd_pbr_sync()
 */
static void drt_sync_all(struct fmd_ctx *ctx)
{
	uint16_t fm_pid = ctx->config.fm_pid;
	unsigned int sets = ctx->pbr.drt_sets;
	struct sync_pass *pass;
	struct sync_sw *list = NULL;
	int n = 0, first = 0, k, rc;
	bool done = true;

	if (!route_managed(ctx) || !ctx->pbr.pass_left || isl_hold(ctx))
		return;
	pass = calloc(1, sizeof(*pass));
	if (!pass)
		return;
	pass->breaking = isl_taking(ctx, NULL, NULL);
	if (fmd_route_compute(&ctx->topology, fm_pid, &pass->want) ||
	    fmd_route_compute(&ctx->topology, fm_pid, &pass->eff) ||
	    (pass->breaking ? isl_break(ctx, pass) :
	     isl_left_out(ctx) &&
	     fmd_route_compute_linked(&ctx->topology, fm_pid, &pass->linked)) ||
	    !pass->want.nnodes)
		goto out;
	list = calloc((size_t)pass->want.nnodes, sizeof(*list));
	if (!list)
		goto out;
	for (int i = 0; i < pass->want.nnodes; i++) {
		const struct fmd_route_node *node = &pass->want.tree[i];
		struct fmd_switch *sw = fmd_topology_find_switch(&ctx->topology,
							node->sw->base.id);

		if (!sw)
			continue;
		/* what each keeps, of the routes it still has */
		for (int j = 0; j < sw->pbr.ndrt_kept; j++)
			kept_eff(pass, sw, &sw->pbr.drt_kept[j]);
		if (!sync_reached(sw) || !sw->pbr.tables_valid ||
		    sw->pbr.state < FMD_PBR_STATE_READ)
			continue;
		list[n].sw = sw;
		list[n++].depth = node->depth;
	}
	if (!n) {
		ctx->pbr.drt_cursor[0] = '\0';
		goto out;
	}
	qsort(list, (size_t)n, sizeof(*list), sync_sw_cmp);
	/* after the switch the last pass stopped at, if it is still there */
	for (int i = 0; ctx->pbr.drt_cursor[0] && i < n; i++) {
		if (!strcmp(list[i].sw->base.id, ctx->pbr.drt_cursor))
			first = (i + 1) % n;
	}
	for (k = 0; k < n && ctx->pbr.pass_left; k++) {
		struct fmd_switch *sw = list[(first + k) % n].sw;

		snprintf(ctx->pbr.drt_cursor, sizeof(ctx->pbr.drt_cursor), "%s",
			 sw->base.id);
		if (!fmd_retry_due(&sw->pbr.drt_retry)) {
			done = false;
			continue;
		}
		rc = drt_sync(ctx, sw, pass);
		done &= !rc;
		/* no answer: each of the others may take as long for none */
		if (rc < 0)
			break;
	}
	/*
	 * Every switch of the routes is reached and brought to them, and
	 * nothing was written: the routes are those of the fabric as it is
	 */
	ctx->pbr.drt_quiet = k == n && done && n == pass->want.nnodes &&
			     ctx->pbr.drt_sets == sets && !pass->breaking;
	/* nothing left of a PID a switch had: see drt_sync() */
	if (ctx->pbr.drt_quiet) {
		struct fmd_component *comp;

		fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH)
			fmd_to_switch(comp)->pbr.pid_moved = false;
	}
	/* of a break, each switch reached has nothing left to make Invalid */
	ctx->pbr.isl_broken = pass->breaking && k == n && done &&
			      ctx->pbr.drt_sets == sets;
	/* all of them: the next pass begins with the farthest */
	if (k == n)
		ctx->pbr.drt_cursor[0] = '\0';
	else
		fmd_dbg(ctx, "PBR fabric: the DRTs of %d of %d switch(es) were "
			"brought to the routes of the fabric, and the next "
			"pass goes on after %s", k, n, ctx->pbr.drt_cursor);
out:
	fmd_route_set_free(&pass->want);
	fmd_route_set_free(&pass->eff);
	fmd_route_set_free(&pass->linked);
	free(pass);
	free(list);
}

/*
 * @x, behind another switch and reached out a port of it, by its PID from
 * now on if it can be: with its routes written first where cxl-fmd writes
 * routes and @x is read, and as the fabric has them otherwise
 */
static void crawl_reach(struct fmd_ctx *ctx, struct fmd_switch *x)
{
	if (route_due(ctx, x))
		route_switch(ctx, x);
	else
		crawl_by_pid(ctx, x);
}

/*
 * fmd_pbr_path_check(); with @by_pid false the path of the PID of @sw is
 * not asked, and the switch is reached out the port it was found behind
 * if it is not on an endpoint of its own
 */
static bool path_check(struct fmd_ctx *ctx, struct fmd_switch *sw, bool by_pid)
{
	const struct fmd_switch *root = NULL, *via, *up;
	struct cxlmi_cmd_identify_rsp ident;
	const struct fmd_port *port = NULL;
	struct fmd_component *comp;
	struct fmd_path path;
	char text[64], was[64];
	const char *why;
	uint8_t id[16];
	int cmd_rc, n = 0;

	if (!fmd_path_len(&sw->path))
		return true;

	/* the switch on its endpoint carries out the first hop of any path */
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		if (comp->ep == sw->base.ep &&
		    !fmd_path_len(&fmd_to_switch(comp)->path))
			root = fmd_to_switch(comp);
	}
	via = fmd_topology_find_switch(&ctx->topology, sw->pbr.parent);
	if (via)
		port = fmd_switch_find_port((struct fmd_switch *)via,
					    sw->pbr.parent_port);
	fmd_switch_link_id(sw, id);
	fmd_path_format(&sw->path, was, sizeof(was));

	if (!root || !pbr_readable(root)) {
		why = "the switch on its endpoint is not read as a PBR switch";
		goto unreachable;
	}
	/*
	 * Nothing through a switch that is not this FM's, which the switches
	 * it was found behind, one behind the other, are each said to be
	 * before it at a re-scan (fmd_pbr_recheck()): "All other commands
	 * shall fail" there (Section 7.7.12.2 step 1), and its DRTs are its
	 * primary FM's to write
	 */
	/*
	 * One that was reset routes nothing it is known to: what is behind
	 * it is reached out the ports, until it is routed by its PID again
	 * (crawl_by_pid())
	 */
	for (up = via; up && n < ctx->topology.root->switch_count; n++) {
		sw->pbr.reset |= up->pbr.reset;
		up = up->pbr.parent[0] ?
		     fmd_topology_find_switch(&ctx->topology,
					      up->pbr.parent) : NULL;
	}
	if (sw->pbr.reset)
		by_pid = false;
	for (up = via, n = 0; up && n < ctx->topology.root->switch_count;
	     n++) {
		if (up->pbr.owner != FMD_PBR_SELF) {
			why = "it is reached through a switch that is not this "
			      "FM's";
			goto unreachable;
		}
		up = up->pbr.parent[0] ?
		     fmd_topology_find_switch(&ctx->topology,
					      up->pbr.parent) : NULL;
	}
	/*
	 * By its PID, wherever the DRTs lead that PID now: what answers
	 * there is asked who it is, as when the path was taken
	 * (crawl_by_pid()). If it is not this switch, out the port again.
	 */
	if (by_pid && sw->path.hop[0].type == CXLMI_TUNNEL_HOP_PBR_PID &&
	    fmd_path_len(&sw->path) == 1) {
		if (!crawl_identify(ctx, sw->base.ep, &sw->path, id, &ident,
				    &cmd_rc))
			goto reachable;
		crawl_failed(&sw->pbr.reach_retry);
	}
	/*
	 * Out a port of the switch it was found behind: that switch is read
	 * (it is before this one in a re-scan), and says what the port has
	 * received since. Its path may be another by now.
	 */
	if (!via || !pbr_readable(via)) {
		why = "the switch it was found behind is not read";
		goto unreachable;
	}
	if (!crawl_link(port) || memcmp(port->lp.id, id, sizeof(id))) {
		why = "the port it was found behind has another link partner "
		      "now, or none";
		goto unreachable;
	}
	path = via->path;
	if (fmd_path_append(&path, CXLMI_TUNNEL_HOP_PBR_PORT,
			    port->port_number) || !fmd_path_ok(&path)) {
		why = "too many layers of tunnelling away";
		goto unreachable;
	}
	if (!fmd_path_equal(&path, &sw->path)) {
		fmd_path_format(&path, text, sizeof(text));
		fmd_info(ctx, "%s: no longer reached along %s: along %s from "
			 "now on", sw->base.id, was, text);
		fmd_switch_reached(ctx, sw, via->base.ep, &path, 0);
	}
reachable:
	sw->pbr.unreachable = false;
	return true;
unreachable:
	/* said once */
	if (!sw->pbr.unreachable)
		fmd_warn(ctx, "%s: it is not where it was found, behind port "
			 "%d of %s along %s (%s): nothing is sent to it before "
			 "it is found again", sw->base.id, sw->pbr.parent_port,
			 sw->pbr.parent, was, why);
	sw->pbr.unreachable = true;
	return false;
}

bool fmd_pbr_path_check(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	return path_check(ctx, sw, true);
}

int fmd_pbr_switch_depth(struct fmd_ctx *ctx, const struct fmd_switch *sw)
{
	return switch_depth(ctx, sw);
}

/* @sw, this FM's, had the PID @was before the one it has: see pid_was */
static void pid_moved(struct fmd_switch *sw, uint16_t was)
{
	if (was == FMD_PID_NONE || was == sw->pbr.id.pid)
		return;
	sw->pbr.pid_was = was;
	sw->pbr.pid_moved = true;
}

/* Whether @sw is this FM's by the answer @id to Identify PBR Component */
static bool pbr_id_ours(const struct fmd_ctx *ctx,
			const struct cxlmi_cmd_identify_pbr_component_rsp *id)
{
	/* FFFh "indicates no primary FM is registered" (Table 8-303) */
	return id->primary_fm_pid != FMD_PID_NONE && ctx->pbr.fm_uuid_valid &&
	       !memcmp(id->primary_fm_uuid, ctx->pbr.fm_uuid,
		       sizeof(ctx->pbr.fm_uuid));
}

int fmd_pbr_recheck(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	struct cxlmi_cmd_identify_pbr_component_rsp id = { 0 };
	uint16_t was = sw->pbr.id.pid;
	struct cxlmi_tunnel_info tbuf;
	int rc;

	if (!ctx->config.pbr_probe || !sw->base.ep ||
	    sw->pbr.owner != FMD_PBR_SELF || sw->pbr.refused)
		return 0;
	errno = 0;	/* see fmd_probe_result() */
	rc = cxlmi_cmd_identify_pbr_component(sw->base.ep,
					      fmd_switch_tunnel(sw, &tbuf),
					      &id);
	switch (fmd_probe_result(rc)) {
	case FMD_PROBE_OK:
		break;
	case FMD_PROBE_TRANSIENT:
		fmd_warn(ctx, "%s: Identify PBR Component failed for now (%d): "
			 "it is not read again in this re-scan", sw->base.id,
			 rc);
		return -EAGAIN;
	case FMD_PROBE_ABSENT:
		/* "MP = Mandatory for PBR Components" (Table 8-215) */
		fmd_dbg(ctx, "%s: a PBR switch does not answer Identify PBR "
			"Component (%d): kept as it was", sw->base.id, rc);
		return 0;
	}

	if (pbr_id_ours(ctx, &id)) {
		sw->pbr.id = id;
		/* what it says now is what it has, a PID an update gave too */
		sw->pbr.claim_made = false;
		if (id.pid == was)
			return 0;
		fmd_info(ctx, "%s: its PID is %03xh now, not %03xh: it is "
			 "routed by that PID", sw->base.id, id.pid, was);
		fmd_retry_reset(&sw->pbr.reach_retry);
		pid_moved(sw, was);
		/* not by the PID it had, which leads elsewhere or nowhere */
		if (fmd_path_len(&sw->path) == 1 &&
		    sw->path.hop[0].type == CXLMI_TUNNEL_HOP_PBR_PID &&
		    sw->path.hop[0].id == was && !path_check(ctx, sw, false))
			return 1;
		return 0;
	}
	/*
	 * Nothing tells an FM that a switch of its own was reset, or taken
	 * by another FM: what the switch says now is what it is. One with
	 * no primary FM was reset, as far as cxl-fmd can tell, and is
	 * claimed again with the PID it had if that is free: the routes the
	 * fabric has for that PID lead to it.
	 */
	if (id.primary_fm_pid == FMD_PID_NONE) {
		fmd_warn(ctx, "%s: it was this FM's, and has no primary FM now "
			 "(PID %03xh), as after a reset: %s", sw->base.id,
			 id.pid, ctx->config.pbr_manage ?
			 "claimed again, with the PID it had if that is free" :
			 "only observed");
		sw->pbr.reclaim = true;
		sw->pbr.reclaim_pid = was;
		sw->pbr.reset = true;
	}
	/* another FM's: said by fmd_pbr_probe(), which takes it as such */
	rc = pbr_probe(ctx, sw, false, &id);
	if (rc < 0)
		return rc;
	return rc ? 1 : 2;
}

/* The switches the path of the other goes through first */
static int isl_sw_cmp(const void *a, const void *b)
{
	const struct crawl_sw *x = a, *y = b;
	int lx = fmd_path_len(&x->sw->path), ly = fmd_path_len(&y->sw->path);

	if (x->depth != y->depth)
		return x->depth < y->depth ? -1 : 1;
	if (lx != ly)
		return lx < ly ? -1 : 1;
	return strcmp(x->sw->base.id, y->sw->base.id);
}

void fmd_pbr_isl_down(struct fmd_ctx *ctx, struct fmd_switch *sw)
{
	struct fmd_component *comp;
	struct crawl_sw *list;
	int n = 0;

	fmd_dbg(ctx, "%s: an Inter-Switch Link is down: is each switch behind "
		"another still where its path leads?", sw->base.id);
	list = calloc(ctx->topology.root->switch_count ?
		      ctx->topology.root->switch_count : 1, sizeof(*list));
	if (!list)
		return;
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		struct fmd_switch *x = fmd_to_switch(comp);

		if (x->base.ep && fmd_path_len(&x->path) &&
		    n < ctx->topology.root->switch_count) {
			list[n].sw = x;
			list[n++].depth = switch_depth(ctx, x);
		}
	}
	qsort(list, (size_t)n, sizeof(*list), isl_sw_cmp);
	for (int i = 0; i < n; i++)
		fmd_pbr_path_check(ctx, list[i].sw);
	free(list);
}

/*
 * The switch at the far end of the link of @port of @s, which @port
 * received the Link Partner Info of: see fmd_pbr_sync(). Returns 0, with
 * the switch in @found if it was added and is one whose ports are to be
 * gone through in turn, and -ENOSPC if nothing was done as nothing is
 * left of the pass.
 */
static int crawl_port(struct fmd_ctx *ctx, struct fmd_switch *s,
		      struct fmd_port *port, struct fmd_switch **found)
{
	struct fmd_switch *x = switch_by_link_id(ctx, port->lp.id);
	struct cxlmi_cmd_identify_rsp ident;
	struct fmd_path path = s->path;
	char text[64];
	int rc, cmd_rc;

	*found = NULL;
	/*
	 * One that is known, unless it is no longer where it was found
	 * (fmd_pbr_path_check()): that one is looked for as one that is not
	 * known, and is behind this port from now on if it answers here.
	 */
	if (x && !x->pbr.unreachable) {
		/* a loop ends here: a switch is found once */
		if (!crawl_by_pid_due(s, port, x))
			return 0;
		if (!ctx->pbr.pass_left)
			return -ENOSPC;
		if (fmd_retry_due(&x->pbr.reach_retry))
			crawl_reach(ctx, x);
		return 0;
	}

	/*
	 * Out the port, from the switch: "Tunneled command is sent to the
	 * PBR switch to which the PBR device is attached with a target
	 * specifying the PBR switch port to which the PBR device is
	 * connected" (Fabric Crawl Out, Section 7.7.13.2). No more than two
	 * layers: "Components shall terminate the processing of a request
	 * that includes more than two layers of tunneling".
	 */
	if (fmd_path_append(&path, CXLMI_TUNNEL_HOP_PBR_PORT,
			    port->port_number) || !fmd_path_ok(&path)) {
		if (!port->lp_far)
			fmd_info(ctx, "%s: the PBR switch on port %d is more "
				 "than %d layers of tunnelling away: not found "
				 "before %s is reached by its PID", s->base.id,
				 port->port_number, FMD_PBR_MAX_LAYERS,
				 s->base.id);
		port->lp_far = true;
		return 0;
	}
	port->lp_far = false;
	if (!ctx->pbr.pass_left)
		return -ENOSPC;
	if (!fmd_retry_due(&port->lp_retry))
		return 0;

	fmd_path_format(&path, text, sizeof(text));
	errno = 0;
	rc = crawl_identify(ctx, s->base.ep, &path, port->lp.id, &ident,
			    &cmd_rc);
	if (rc) {
		/* said once of a link partner */
		if (port->lp_retry.failures) {
			/* as before */
		} else if (rc > 0) {
			fmd_warn(ctx, "%s: link partner ID mismatch on port "
				 "%d: what answers Identify there (%s) is not "
				 "the PBR switch the port received the Link "
				 "Partner Info of (serial %016llx, not "
				 "%016llx): no switch is made of it",
				 s->base.id, port->port_number, text,
				 (unsigned long long)ident.serial_num,
				 (unsigned long long)get_le64(port->lp.id + 8));
		} else {
			fmd_warn(ctx, "%s: the PBR switch on port %d does not "
				 "answer Identify (%s: %d): looked for again "
				 "later", s->base.id, port->port_number, text,
				 cmd_rc);
		}
		crawl_failed(&port->lp_retry);
		return 0;
	}

	if (x) {
		snprintf(x->pbr.parent, sizeof(x->pbr.parent), "%s",
			 s->base.id);
		x->pbr.parent_port = port->port_number;
		fmd_switch_reached(ctx, x, s->base.ep, &path, 0);
		fmd_retry_reset(&port->lp_retry);
		fmd_retry_reset(&x->pbr.reach_retry);
		fmd_info(ctx, "%s: found again, behind port %d of %s (%s): "
			 "read at the next re-scan", x->base.id,
			 port->port_number, s->base.id, text);
		return 0;
	}

	rc = fmd_switch_remote_add(ctx, s, port->port_number, &path, &ident,
				   &x);
	crawl_spend(ctx, FMD_PBR_COST_PROBE);
	if (rc == -ECANCELED || rc == -EEXIST) {
		/*
		 * It was claimed, and the claim could not be kept: found
		 * again it would be claimed a second time. Or it has the
		 * name of another component, and that does not change. These
		 * are the tries that are the last, for as long as the port
		 * has this link partner.
		 */
		port->lp_retry.failures = FMD_RETRY_MAX;
		port->lp_retry.skip = 0;
		return 0;
	}
	if (rc < 0) {
		crawl_failed(&port->lp_retry);
		return 0;
	}
	fmd_retry_reset(&port->lp_retry);
	ctx->pbr.pass_added++;
	/*
	 * Only observed: who it is and whose is all that is read of it. One
	 * that is to be assigned a PID is claimed, and read, when the pass
	 * ends: that is of this pass too.
	 */
	if (rc) {
		if (x->pbr.assign_due)
			crawl_spend(ctx, FMD_PBR_COST_READ);
		return 0;
	}

	/*
	 * By its PID if the fabric routes it. Where cxl-fmd writes routes it
	 * is read first, out the port: its routes are made of what it says of
	 * its ports and its tables, and no PID is asked before it is routed.
	 */
	if (!route_managed(ctx) && crawl_by_pid_due(s, port, x))
		crawl_by_pid(ctx, x);
	fmd_switch_set_up(ctx, x);
	crawl_spend(ctx, FMD_PBR_COST_READ);
	if (route_managed(ctx) && crawl_by_pid_due(s, port, x) &&
	    ctx->pbr.pass_left)
		crawl_reach(ctx, x);
	if (pbr_readable(x))
		*found = x;
	return 0;
}

/*
 * Whether a try that failed is still one to wait for: until it is made
 * every 16th pass only (crawl_failed()), which is what a link partner that
 * never answers comes to
 */
static bool crawl_waited(const struct fmd_retry *r)
{
	return r->failures < FMD_RETRY_MAX - 1;
}

/*
 * Whether a later pass may still find a switch, or reach one by its PID:
 * a port of one of the @n switches of @list has a link partner that is no
 * switch of the topology yet, or one that is not where it was found, and is
 * asked for again with backoff; or the switch behind it is this FM's and
 * is not reached by its PID yet, with what is behind that one too many
 * layers away until it is. A pass that had nothing to send can be one
 * between two such tries.
 *
 * Not waited for: a link partner that is not asked for again (crawl_port()),
 * and one that has not answered in FMD_RETRY_MAX - 1 tries. What such a
 * switch has is not known to be in use, as what is behind a switch of
 * another FM is not.
 */
static bool crawl_pending(struct fmd_ctx *ctx, const struct crawl_sw *list,
			  int n)
{
	for (int i = 0; i < n; i++) {
		struct fmd_switch *s = list[i].sw;

		if (!pbr_readable(s))
			continue;
		for (int p = 0; p < 256; p++) {
			struct fmd_port *port = fmd_switch_find_port(s, p);
			const struct fmd_switch *x;

			if (!crawl_link(port))
				continue;
			x = switch_by_link_id(ctx, port->lp.id);
			if (x && !x->pbr.unreachable) {
				if (crawl_by_pid_due(s, port, x) &&
				    crawl_waited(&x->pbr.reach_retry))
					return true;
				continue;
			}
			/* behind @s, which is waited for where it was found */
			if (port->lp_far)
				continue;
			if (port->lp_retry.failures < FMD_RETRY_MAX &&
			    crawl_waited(&port->lp_retry))
				return true;
		}
	}
	return false;
}

int fmd_pbr_sync(struct fmd_ctx *ctx)
{
	struct fmd_pbr_cursor cur = ctx->pbr.cursor, last = cur;
	struct crawl_sw *list = NULL, *more;
	struct fmd_component *comp;
	struct fmd_switch *found;
	int n = 0, cap = 0, cur_depth = 0;
	unsigned int budget;
	bool resume = false;

	ctx->pbr.pass_added = 0;
	ctx->pbr.drt_quiet = false;
	if (!ctx->config.pbr_probe || fmd_is_mock(ctx))
		return 0;
	/* an ISL that went down, or came up again, since the last pass */
	isl_track(ctx);

	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		struct fmd_switch *sw = fmd_to_switch(comp);

		/* through a switch that is read as its primary FM only */
		if (!pbr_readable(sw))
			continue;
		if (n == cap) {
			cap = cap ? 2 * cap : 8;
			more = realloc(list, (size_t)cap * sizeof(*list));
			if (!more)
				goto out;
			list = more;
		}
		list[n].sw = sw;
		list[n++].depth = switch_depth(ctx, sw);
	}
	if (!n) {
		memset(&ctx->pbr.cursor, 0, sizeof(ctx->pbr.cursor));
		goto out;
	}
	qsort(list, (size_t)n, sizeof(*list), crawl_sw_cmp);

	/* where the last pass stopped, if that switch is still there */
	if (cur.sw[0]) {
		struct fmd_switch *sw = fmd_topology_find_switch(&ctx->topology,
								 cur.sw);

		if (sw) {
			resume = true;
			cur_depth = switch_depth(ctx, sw);
		}
	}
	ctx->pbr.pass_left = budget = ctx->pbr.budget ? ctx->pbr.budget :
							FMD_PBR_PASS_BUDGET;
	/* a link of a Routing Group that is down, out of it first */
	if (route_managed(ctx))
		rgt_shrink(ctx);
	budget = ctx->pbr.pass_left;

	/* the ports after the one the last pass stopped at, then the others */
	for (int part = resume ? 0 : 1; part < 2; part++) {
		for (int i = 0; i < n; i++) {
			struct fmd_switch *s = list[i].sw;

			for (int p = 0; p < 256; p++) {
				struct fmd_port *port = fmd_switch_find_port(s, p);

				if (!crawl_link(port))
					continue;
				if (resume &&
				    crawl_after(list[i].depth, s->base.id, p,
						cur_depth, &cur) != (part == 0))
					continue;
				if (crawl_port(ctx, s, port, &found) == -ENOSPC) {
					ctx->pbr.cursor = last;
					fmd_dbg(ctx, "PBR fabric: the pass has "
						"spent what it may, and the "
						"next goes on after port %d of "
						"%s", last.port, last.sw);
					goto out;
				}
				snprintf(last.sw, sizeof(last.sw), "%s",
					 s->base.id);
				last.port = p;
				if (!found)
					continue;
				/* its ports too, after those of the switches
				 * before it */
				if (n == cap) {
					cap *= 2;
					more = realloc(list, (size_t)cap *
						       sizeof(*list));
					if (!more)
						goto out;
					list = more;
				}
				list[n].sw = found;
				list[n++].depth = list[i].depth + 1;
				qsort(list + i + 1, (size_t)(n - i - 1),
				      sizeof(*list), crawl_sw_cmp);
			}
		}
	}
	/* the pass ended: the next begins at the first port */
	memset(&ctx->pbr.cursor, 0, sizeof(ctx->pbr.cursor));

	/*
	 * The PIDs of the targets that have none, by a pass that had
	 * nothing else to do: no switch to look for, to read or to route.
	 * The switches come first. One needs its PID to be managed at all,
	 * and the PID of one that is not found yet is not known to be in
	 * use: it would be free to assign to a target here. A pass that
	 * sent nothing has not for that found all there is to find: a
	 * try that failed is made again some passes later, and none is
	 * assigned while one is waited for (crawl_pending()).
	 */
	if (!ctx->pbr.pass_added && ctx->pbr.pass_left == budget) {
		bool pending = crawl_pending(ctx, list, n);

		for (int i = 0; !pending && i < n && ctx->pbr.pass_left; i++)
			fmd_pbr_assign_pids(ctx, list[i].sw);
		/*
		 * And then the routes of the whole fabric, in the DRTs of
		 * each switch that is reached: the PIDs of the ports are
		 * read back by now, and have their routes with the rest.
		 * This takes no PID, and waits for no switch.
		 */
		drt_sync_all(ctx);
	}
out:
	/* and once the routes go round an ISL that is down, what was on it */
	isl_settle(ctx);
	free(list);
	return ctx->pbr.pass_added;
}


/*
 * A PID two of this FM's have: fmd_pbr_pid_update()
 */

/* Whether @pid is that of a PID target of a switch of this FM's */
static bool pid_of_own_target(struct fmd_ctx *ctx, uint16_t pid)
{
	struct fmd_component *comp;

	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		const struct fmd_switch *sw = fmd_to_switch(comp);

		if (sw->pbr.owner != FMD_PBR_SELF || !sw->pbr.targets_valid)
			continue;
		for (int i = 0; i < sw->pbr.ntargets; i++) {
			if (sw->pbr.targets[i].pid == pid)
				return true;
		}
	}
	return false;
}

/* Whether the Link Partner ID @id names a switch of this FM's */
static bool link_id_ours(struct fmd_ctx *ctx, const uint8_t id[16])
{
	const struct fmd_switch *sw = switch_by_link_id(ctx, id);

	return sw && sw->pbr.owner == FMD_PBR_SELF;
}

/*
 * The PIDs that something has that is not known to be this FM's, @x but:
 * a switch that is not this FM's, and the FMs it names; the secondary FM
 * of a switch of this FM's; what a port received from a link partner that
 * is not a switch of this FM's; and a claim whose switch is not in the
 * topology. Not what a vPPB is bound to, which is the PID of what it is
 * bound to.
 */
static void pid_map_foreign(struct fmd_ctx *ctx, struct fmd_pid_map *map,
			    const struct fmd_switch *x)
{
	struct fmd_component *comp, *child;

	memset(map, 0, sizeof(*map));
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		const struct fmd_switch *sw = fmd_to_switch(comp);

		if (sw->pbr.owner == FMD_PBR_NOT)
			continue;
		if (sw->pbr.owner != FMD_PBR_SELF) {
			pid_map_switch(map, sw, true, false, x);
			continue;
		}
		fmd_pid_use(map, sw->pbr.id.secondary_fm_pid);
		fmd_for_each_child_type(comp, child, FMD_COMPONENT_PORT) {
			const struct fmd_link_partner *lp =
				&fmd_to_port(child)->lp;

			if (lp->valid && !link_id_names(lp->id, x) &&
			    !link_id_ours(ctx, lp->id))
				fmd_pid_use(map, lp->pid);
		}
	}
	for (int i = 0; i < ctx->pbr.npending; i++)
		fmd_pid_use(map, ctx->pbr.pending[i].pid);
	/* FFFh is no PID */
	map->used[FMD_PID_NONE / 64] &= ~(1ULL << (FMD_PID_NONE % 64));
}

/*
 * Which of two switches of this FM's with one PID keeps it: 0 for one on
 * an endpoint of its own, 1 for one reached by that PID, 2 for another
 */
static int pid_keep_rank(const struct fmd_switch *sw)
{
	if (!fmd_path_len(&sw->path))
		return 0;
	if (fmd_path_len(&sw->path) == 1 &&
	    sw->path.hop[0].type == CXLMI_TUNNEL_HOP_PBR_PID &&
	    sw->path.hop[0].id == sw->pbr.id.pid)
		return 1;
	return 2;
}

/* Whether @a keeps a PID it has with @b, rather than @b */
static bool pid_keeps(struct fmd_ctx *ctx, const struct fmd_switch *a,
		      const struct fmd_switch *b)
{
	int ra = pid_keep_rank(a), rb = pid_keep_rank(b), da, db;

	if (ra != rb)
		return ra < rb;
	da = switch_depth(ctx, a);
	db = switch_depth(ctx, b);
	if (da != db)
		return da < db;
	return strcmp(a->base.id, b->base.id) < 0;
}

/*
 * Whether @x is to be given another PID: every other thing that has its
 * PID is this FM's (the FM, a target of a switch of its own, or such a
 * switch, which keeps it rather than @x), and one does
 */
static bool pid_update_due(struct fmd_ctx *ctx, const struct fmd_switch *x)
{
	uint16_t pid = x->pbr.id.pid;
	struct fmd_component *comp;
	struct fmd_pid_map foreign;
	bool shared = pid == ctx->config.fm_pid || pid_of_own_target(ctx, pid);

	pid_map_foreign(ctx, &foreign, x);
	if (fmd_pid_used(&foreign, pid))
		return false;
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		const struct fmd_switch *sw = fmd_to_switch(comp);

		if (sw == x || sw->pbr.owner != FMD_PBR_SELF ||
		    sw->pbr.id.pid != pid)
			continue;
		if (pid_keeps(ctx, x, sw))
			return false;
		shared = true;
	}
	return shared;
}

/*
 * Update PID of @x: its record, Claim Ownership Operation 02h, and
 * Identify PBR Component after it. Returns 1 if it has @pid now, 0 if not.
 */
static int pid_update(struct fmd_ctx *ctx, struct fmd_switch *x, uint16_t pid)
{
	struct cxlmi_cmd_identify_pbr_component_rsp id = { 0 };
	struct cxlmi_cmd_claim_ownership_req req = { 0 };
	struct cxlmi_cmd_claim_ownership_rsp rsp;
	uint16_t was = x->pbr.id.pid;
	struct cxlmi_tunnel_info tbuf;
	char op[FMD_TASK_ID_LEN];
	int cmd_rc, rc;

	fmd_op_id(ctx, op, sizeof(op));
	if (fmd_journal_pbr_update_pid(ctx, op, x, pid) < 0)
		return 0;
	/*
	 * Table 8-304: Operation 02h, Update PID, and the Assigned PID,
	 * "Valid only if Operation is 00h or 02h"; the FM PID and UUID are
	 * "Valid only if Operation is cleared to 00h or set to 01h", and
	 * sent as zeros
	 */
	req.operation = 0x02;
	req.assigned_pid = pid;
	fmd_info(ctx, "%s: Update PID: its PID %03xh is another's of this "
		 "FM's as well; it is given %03xh (%s)", x->base.id, was, pid,
		 op);
	cmd_rc = cxlmi_cmd_claim_ownership(x->base.ep,
					   fmd_switch_tunnel(x, &tbuf), &req,
					   &rsp);
	/* whatever it returned: no response is no word on what it did */
	errno = 0;
	rc = cxlmi_cmd_identify_pbr_component(x->base.ep,
					      fmd_switch_tunnel(x, &tbuf), &id);
	if (rc) {
		fmd_warn(ctx, "%s: Update PID returned %d, and Identify PBR "
			 "Component after it %d: which PID it has is read at "
			 "the next re-scan (%s)", x->base.id, cmd_rc, rc, op);
		fmd_journal_end(ctx, op, FMD_UPDATE_PID_UNKNOWN);
		/* the PID it may have now is in use until it says */
		x->pbr.claim_pid = pid;
		x->pbr.claim_made = true;
		fmd_retry_failed(&x->pbr.update_retry);
		return 0;
	}
	/* another FM's by now: fmd_pbr_recheck() takes it so at the next */
	if (pbr_id_ours(ctx, &id))
		x->pbr.id = id;
	if (!pbr_id_ours(ctx, &id) || id.pid != pid) {
		fmd_warn(ctx, "%s: Update PID returned %d, and it has the PID "
			 "%03xh (%s)", x->base.id, cmd_rc, id.pid, op);
		fmd_journal_end(ctx, op, FMD_UPDATE_PID_FAILED);
		fmd_retry_failed(&x->pbr.update_retry);
		return 0;
	}
	fmd_info(ctx, "%s: it has the PID %03xh: routed by it from now on "
		 "(%s)", x->base.id, pid, op);
	fmd_journal_end(ctx, op, FMD_UPDATE_PID_DONE);
	fmd_retry_reset(&x->pbr.update_retry);
	pid_moved(x, was);
	/* routed by it at the next pass, whatever kept it from the last */
	fmd_retry_reset(&x->pbr.reach_retry);
	x->pbr.route_cond = FMD_ROUTE_COND_NONE;
	return 1;
}

int fmd_pbr_pid_update(struct fmd_ctx *ctx)
{
	struct fmd_component *comp;
	int n = 0;

	/*
	 * Not before a pass has found what it finds: the PID of a switch
	 * not found yet is not known to be in use (assign_remote_pids())
	 */
	if (!ctx->config.pbr_manage || !ctx->journal || ctx->pbr.cursor.sw[0])
		return 0;
	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
		struct fmd_switch *x = fmd_to_switch(comp);
		struct fmd_pid_map map;
		uint16_t pid;
		int got;

		if (!x->pbr.pid_conflict || !pbr_readable(x) ||
		    x->pbr.id.pid == FMD_PID_NONE || claim_held(x) ||
		    !pid_update_due(ctx, x))
			continue;
		/*
		 * Not the switch on the endpoint, which every route back
		 * uses, nor one reached by the PID: the Update would cut the
		 * path it is sent along
		 */
		if (pid_keep_rank(x) < 2) {
			if (fmd_retry_due(&x->pbr.update_retry)) {
				fmd_warn(ctx, "%s: its PID %03xh is another's "
					 "of this FM's as well, and it is %s: "
					 "it keeps it", x->base.id,
					 x->pbr.id.pid, fmd_path_len(&x->path) ?
					 "reached by that PID" :
					 "on an endpoint of its own");
				fmd_retry_failed(&x->pbr.update_retry);
			}
			continue;
		}
		if (!fmd_retry_due(&x->pbr.update_retry))
			continue;
		fmd_pbr_pid_map(ctx, &map, x);
		fmd_pid_use(&map, x->pbr.id.pid);
		got = pid_alloc_unrouted(ctx, &map, &pid, 1);
		if (got <= 0) {
			fmd_warn(ctx, "%s: its PID %03xh is another's of this "
				 "FM's as well, and %s", x->base.id,
				 x->pbr.id.pid, got < 0 ?
				 "which PIDs the DRTs route is not known for "
				 "now: given another later" :
				 "none of --pbr-pids is free to give it");
			fmd_retry_failed(&x->pbr.update_retry);
			continue;
		}
		n += pid_update(ctx, x, pid);
	}
	/* the switches that had a PID with another have it alone now */
	if (n)
		fmd_pbr_pid_conflicts(ctx);
	return n;
}

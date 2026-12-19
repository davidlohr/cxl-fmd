/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * CXL Fabric Manager Daemon - PBR fabric management
 *
 * What cxl-fmd is to a PBR fabric: the FM UUID.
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
 * The @len bytes of the file as a UUID: the 36 characters of RFC 4122
 * Section 3 (8-4-4-4-12 hexadecimal digits, of either case), and then
 * nothing, or one newline. The nil UUID (Section 4.1.7) is none: it names
 * no FM.
 */
static bool uuid_parse(const char *text, size_t len, uint8_t uuid[16])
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
	if (!uuid_parse(text, len, uuid)) {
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

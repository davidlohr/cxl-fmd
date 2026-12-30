// SPDX-License-Identifier: BSD-3-Clause
/*
 * The operation journal: what a restart needs to know of the commands
 * that change the fabric
 *
 * A Bind vPPB (5201h), Unbind vPPB (5202h), Set LD Allocations (5402h),
 * Set Partition Info (4101h), Initiate Dynamic Capacity Add (5604h) or
 * Release (5605h) whose operation is under way when cxl-fmd stops leaves
 * nothing behind in the process: the task a client follows, the vPPB's
 * op, the LD's or SLD's fence and the host's hold on its Tag are all in
 * memory. Discovery reads again what the devices have, but not what was
 * asked of them, nor under which Task. None of the commands carries an
 * identifier that the device would report back (Tables 7-35, 7-36, 7-72,
 * 7-73), so the record has to be the FM's own.
 *
 * A Claim Ownership (0701h) has a record as well, though the switch does
 * report back the UUID it was claimed with (Identify PBR Component, 0700h,
 * Table 8-303): no operation of Table 8-304 gives a registration up, so
 * that one was asked for, of which switch and with which PID, is kept
 * where an operator can read it, whatever became of it. So has an Update
 * PID (Claim Ownership, Operation 02h), with the PID the switch had and the
 * one it is given. So has a Set DRT
 * (5709h), with the entries it writes and those it writes over: Get DRT
 * (5708h) gives a table back as it is, not who wrote what in it, nor what
 * an entry was before.
 *
 * With --state-dir (src/main.c), each such command has a record written to
 * DIR/journal.jsonl, one JSON object a line, and synced (fdatasync) before
 * it is sent: an "op" record with the Task's Id (or an Id of the same form
 * for an operation with no task), the device by its Id and serial number,
 * what is asked, the baseline it is judged against and what it holds. If
 * the record cannot be written and synced, nothing is sent and the request
 * is answered 503 (FMD_JOURNAL_UNAVAILABLE): a command without its record
 * is what the journal is there to prevent. An "end" record follows when
 * the operation is over (the device refused it, its task ended, a read
 * showed what it did); it is not synced, as one that is lost only has the
 * next start look again at an operation that is over, which ends on what
 * the device shows. The first line is a "boot" record with the format's
 * version.
 *
 * At start-up the file is read (fmd_journal_open()), before discovery, and
 * once discovery is done each "op" with no "end" is made again
 * (fmd_journal_recover()):
 *  - a bind or unbind: its task, under its Id, Interrupted, and its op,
 *    lost, holding the vPPB; the switch's VCSs are read, and the first
 *    read that sees the vPPB settled ends it (fmd_tasks_reconcile()),
 *    judged against the vPPB as recorded before the command;
 *  - a Set LD Allocations: the LD is read (5401h); until it is, it is
 *    fenced (alloc_unknown), as after a lost response;
 *  - a Set Partition Info: the SLD's partition is read (4100h), fenced
 *    until it is (partition_unknown); a chunk POSTed is made again, staged,
 *    under its Id, if the device has the Next Volatile Capacity it asked
 *    for, and a chunk DELETEd is deleted if the device has the decrease;
 *  - a DC add or release: its task, under its Id, with its hold on the
 *    host and Tag. Its record is written again, with "accepted", once the
 *    device answers the command with Success (fmd_journal_dc_accepted()).
 *    Without "accepted" the task is in the shape of one whose response
 *    could not be read (dc->unknown_send): what the host's lists show ends
 *    it, or FMD_DC_QUIET_READS reads that show nothing, or a DELETE of its
 *    monitor (5603h and 5608h cannot tell an add not sent from one not yet
 *    answered). With "accepted" the device had the command, and the task
 *    is held as in the run that sent it: the host's lists end it, or that
 *    DELETE. The record is written once more, with "pend_seen", when an
 *    add's host is first seen in the Pending Reference Bitmap of its tag
 *    (fmd_journal_dc_pend_seen()).
 *    The record of an add is also written again when a read drops from
 *    its baseline what the host no longer has, or has its LD out of the
 *    Tag's Reference Bitmap (fmd_journal_dc_baseline()), when the
 *    handle of an event record kept with it is dropped
 *    (fmd_journal_dc_pre_handles()), and when a read shows capacity of
 *    it, or its host's LD in the Tag's Reference Bitmap, and does not end
 *    it (fmd_journal_dc_seen()).
 *  - a Claim Ownership: the switch is asked who its primary FM is
 *    (Identify PBR Component, 0700h), and the record ends on the answer:
 *    this FM ("done"), another ("lost"), or none ("failed"). It holds
 *    nothing, and is never sent again from its record: Table 8-304 has no
 *    operation that gives a registration up.
 *  - an Update PID (Claim Ownership, Operation 02h): the switch is asked
 *    which PID it has (0700h), and the record ends on whether that is the
 *    one it was to have ("done") or not ("failed"). It is never sent
 *    again from its record.
 *  - a Set DRT: the entries it was to write are read (Get DRT, 5708h), and
 *    the record ends on whether the table has them ("done") or not
 *    ("failed"). It is never sent again from its record: what a table is
 *    to hold is worked out again of what the fabric is then.
 * A task made again is served Interrupted, with Oem.Cxl.OperatorDecision
 * "Required", until it ends, and a DELETE of its monitor ends it. One whose
 * switch or device is not found keeps its hold until it is, or until that
 * DELETE. The file is then written again with only the records that are
 * not ended (fmd_journal_compact()), and so again when it grows past
 * FMD_JOURNAL_COMPACT_BYTES.
 *
 * A line that a crash cut short is the last: it is cut off, with a
 * warning. A line before it that cannot be read cannot be from a crash in
 * an append, nor can a record of another version be read as this one: the
 * start is refused, and the operator moves the file away.
 *
 * What could not be allocated is not what the file says, nor what a record
 * is to say. A start with no memory to read a record, to keep it, or to
 * make again the task of a bind, an unbind or a DC add or release is
 * refused, with the file as it is: one that went on would take requests
 * with that operation held by nothing, and write the file again without
 * what it did not read. A record that cannot be built whole is not
 * written, and nothing is sent.
 *
 * The journal has its own lock (DIR/journal.lock, never renamed), so that
 * two cxl-fmd with different --lock-file cannot share a state directory.
 * Records are written with fabric_lock held exclusively (or dcd_lock, for
 * the end of a DC task), under the journal's own mutex.
 *
 * The format, the file's place and every rule here are cxl-fmd's.
 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>

#include <jansson.h>

#include "cxl-fmd.h"
#include "killpoint.h"

#define JOURNAL_TMP "journal.tmp"

struct fmd_journal {
	pthread_mutex_t lock;
	char dir[PATH_MAX];
	int dir_fd;
	int lock_fd;
	int fd;			/* FMD_JOURNAL_FILE, appended to */
	off_t size;
	/* a sync failed: what reached the disk is not known, nothing more */
	bool broken;
	json_t *live;		/* Id -> its last "op" record, not ended */
	json_t *replay;		/* those of the earlier runs, to recover */
};

int (*fmd_journal_sync)(int fd) = fdatasync;

/* 64-bit values as hex strings: JSON integers are not that wide everywhere */
static json_t *hex64(uint64_t v)
{
	char buf[24];

	snprintf(buf, sizeof(buf), "0x%" PRIx64, v);
	return json_string(buf);
}

static uint64_t get_hex64(const json_t *o, const char *key)
{
	const char *s = json_string_value(json_object_get(o, key));

	return s ? strtoull(s, NULL, 16) : 0;
}

static int get_int(const json_t *o, const char *key, int dflt)
{
	const json_t *v = json_object_get(o, key);

	return json_is_integer(v) ? (int)json_integer_value(v) : dflt;
}

static const char *get_str(const json_t *o, const char *key)
{
	const char *s = json_string_value(json_object_get(o, key));

	return s ? s : "";
}

static const char *comp_type(const struct fmd_component *c)
{
	switch (c->type) {
	case FMD_COMPONENT_SWITCH:
		return "switch";
	case FMD_COMPONENT_SLD:
		return "sld";
	case FMD_COMPONENT_MLD:
		return "mld";
	case FMD_COMPONENT_MHD:
		return "mhd";
	default:
		return "other";
	}
}

/*
 * The device: its Id, which discovery makes from the serial number
 * (cxl_{serial}) for a switch and a device alike, and the serial number,
 * checked against what is found under the Id after a restart. The route is
 * only a hint for the operator: how a device is reached can change.
 */
static json_t *dev_json(const struct fmd_component *c)
{
	return json_pack("{s:s, s:o, s:s, s:{s:s?, s:b}}",
			 "type", comp_type(c),
			 "serial", hex64(fmd_component_serial(c)),
			 "id", c->id,
			 "route", "parent", c->parent ? c->parent->id : NULL,
			 "endpoint", c->ep != NULL);
}

/*
 * The device a record names, as discovery found it after the restart: the
 * component of its Id, if its serial number is the one recorded. A device
 * whose serial number is 0 is named after its endpoint (cxl_ep{N}), which
 * need not be the same device after a restart: it is taken as not found
 * (cxl-fmd's choice).
 */
static struct fmd_component *find_dev(struct fmd_ctx *ctx, const json_t *rec)
{
	const json_t *dev = json_object_get(rec, "dev");
	uint64_t serial = get_hex64(dev, "serial");
	struct fmd_component *c;

	c = fmd_topology_find(&ctx->topology, get_str(dev, "id"));
	if (!c || strcmp(comp_type(c), get_str(dev, "type")))
		return NULL;
	if (serial && fmd_component_serial(c) != serial)
		return NULL;
	if (!serial && !fmd_is_mock(ctx))
		return NULL;
	return c;
}

static json_t *ranges_json(const struct fmd_dc_range *r, int n)
{
	json_t *a = json_array();
	char tag[40];

	for (int i = 0; a && i < n; i++) {
		fmd_dc_tag_to_str(r[i].tag, tag, sizeof(tag));
		/* a list that is short would be read as all of it */
		if (json_array_append_new(a, json_pack("{s:o, s:o, s:s, s:i}",
						       "dpa", hex64(r[i].dpa),
						       "len", hex64(r[i].len),
						       "tag", tag,
						       "region", r[i].region_id))) {
			json_decref(a);
			return NULL;
		}
	}
	return a;
}

/* the ranges of @a, allocated (NULL for none); -1 if out of memory */
static int ranges_from(const json_t *a, struct fmd_dc_range **out)
{
	size_t n = json_array_size(a), i;
	const json_t *e;

	*out = NULL;
	if (!n)
		return 0;
	*out = calloc(n, sizeof(**out));
	if (!*out)
		return -1;
	json_array_foreach(a, i, e) {
		(*out)[i].dpa = get_hex64(e, "dpa");
		(*out)[i].len = get_hex64(e, "len");
		(*out)[i].region_id = (uint8_t)get_int(e, "region", 0);
		fmd_dc_tag_from_str(get_str(e, "tag"), (*out)[i].tag);
	}
	return (int)n;
}

/*
 * One line, appended: on a write that fails the file is cut back to what
 * it was. @sync: synced before this returns 0, and on a sync that fails the
 * journal takes nothing more (what reached the disk is not known; a later
 * fdatasync can return 0 without it).
 *
 * The text is the record or nothing is written. json_dumps() is not used:
 * it grows its buffer as it goes, and jansson 2.14 can return text with a
 * key left out when one of those allocations fails, which the next start
 * would refuse as a line that cannot be read. json_dumpb() writes into the
 * buffer it is given, whose size it is asked for first, and returns 0 for
 * a record it could not dump; the two lengths are the same or the text is
 * not the record's.
 *
 * The kill points (include/killpoint.h) are named after the record: "boot",
 * "op" or "end", and "compact" for a line of the file written again.
 */
static int write_line(struct fmd_journal *j, int fd, off_t *size,
		      const json_t *rec, bool sync)
{
	size_t len = json_dumpb(rec, NULL, 0, JSON_COMPACT), done = 0;
	char *line;
	int rc = 0;

	if (!len)
		return -ENOMEM;
	line = malloc(len + 2);
	if (!line)
		return -ENOMEM;
	if (json_dumpb(rec, line, len, JSON_COMPACT) != len) {
		free(line);
		return -ENOMEM;
	}
	line[len++] = '\n';
	line[len] = '\0';
	FMD_KILL_POINT("journal:%s-record:before-write",
		       fd == j->fd ? get_str(rec, "t") : "compact");
	FMD_KILL_POINT_TORN(fd, line, len, "journal:%s-record:half-written",
			    fd == j->fd ? get_str(rec, "t") : "compact");
	while (done < len) {
		ssize_t n = write(fd, line + done, len - done);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			rc = n < 0 ? -errno : -EIO;
			break;
		}
		done += (size_t)n;
	}
	free(line);
	if (rc) {
		if (ftruncate(fd, *size) < 0)
			j->broken = true;
		return rc;
	}
	*size += (off_t)len;
	FMD_KILL_POINT("journal:%s-record:written-%s",
		       fd == j->fd ? get_str(rec, "t") : "compact",
		       sync ? "before-sync" : "not-synced");
	if (sync && fmd_journal_sync(fd) < 0) {
		j->broken = true;
		return -EIO;
	}
	if (sync)
		FMD_KILL_POINT("journal:%s-record:synced",
			       fd == j->fd ? get_str(rec, "t") : "compact");
	return 0;
}

static json_t *boot_record(struct fmd_ctx *ctx)
{
	return json_pack("{s:s, s:i, s:s, s:i, s:I}", "t", "boot",
			 "v", FMD_JOURNAL_VERSION, "boot", ctx->topology.boot_id,
			 "pid", (int)getpid(), "ts", (json_int_t)time(NULL));
}

/*
 * The journal written again: the boot record and the records not ended,
 * to journal.tmp, synced, renamed over the file, and the directory
 * synced. The lock is on another file, so the rename does not let it go.
 */
static int compact_locked(struct fmd_ctx *ctx, struct fmd_journal *j)
{
	const char *id;
	json_t *rec, *boot;
	off_t size = 0;
	int fd, rc = 0, nfd;

	FMD_KILL_POINT("journal:compact:before-tmp-file");
	fd = openat(j->dir_fd, JOURNAL_TMP, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
		    0600);
	if (fd < 0) {
		fmd_err(ctx, "journal: cannot write %s/%s: %s", j->dir, JOURNAL_TMP,
			strerror(errno));
		return -EIO;
	}
	boot = boot_record(ctx);
	rc = write_line(j, fd, &size, boot, false);
	json_decref(boot);
	json_object_foreach(j->live, id, rec) {
		if (rc)
			break;
		rc = write_line(j, fd, &size, rec, false);
	}
	if (!rc && fmd_journal_sync(fd) < 0)
		rc = -EIO;
	close(fd);
	if (rc) {
		/* the old file stands, as it was */
		unlinkat(j->dir_fd, JOURNAL_TMP, 0);
		fmd_err(ctx, "journal: %s/%s not compacted", j->dir, FMD_JOURNAL_FILE);
		return -EIO;
	}
	FMD_KILL_POINT("journal:compact:tmp-synced-before-rename");
	if (renameat(j->dir_fd, JOURNAL_TMP, j->dir_fd, FMD_JOURNAL_FILE) < 0) {
		unlinkat(j->dir_fd, JOURNAL_TMP, 0);
		fmd_err(ctx, "journal: cannot rename %s/%s: %s", j->dir, JOURNAL_TMP,
			strerror(errno));
		return -EIO;
	}
	FMD_KILL_POINT("journal:compact:renamed-before-dir-sync");
	nfd = openat(j->dir_fd, FMD_JOURNAL_FILE, O_WRONLY | O_APPEND | O_CLOEXEC);
	if (fsync(j->dir_fd) < 0 || nfd < 0) {
		fmd_err(ctx, "journal: %s/%s replaced and not synced: no more "
			"records are written", j->dir, FMD_JOURNAL_FILE);
		if (nfd >= 0)
			close(nfd);
		j->broken = true;
		return -EIO;
	}
	close(j->fd);
	j->fd = nfd;
	j->size = size;
	FMD_KILL_POINT("journal:compact:dir-synced");
	fmd_info(ctx, "journal: %s/%s compacted: %zu operation(s) not ended",
		 j->dir, FMD_JOURNAL_FILE, json_object_size(j->live));
	return 0;
}

int fmd_journal_compact(struct fmd_ctx *ctx)
{
	struct fmd_journal *j = ctx->journal;
	int rc;

	if (!j)
		return 0;
	pthread_mutex_lock(&j->lock);
	rc = j->broken ? -EIO : compact_locked(ctx, j);
	pthread_mutex_unlock(&j->lock);
	return rc;
}

/*
 * A line (@len bytes) as a record; NULL, and @nomem set or not, for one
 * that is not read. An allocation that fails in json_loadb() need not fail
 * it: jansson 2.14 can return a record with a string a byte short, the Id
 * of another device. So the line is read twice, and is a record only if
 * both read the same: what could not be allocated is not what the file
 * says, and the start is refused, the file left as it is.
 */
static json_t *load_line(const char *line, size_t len, bool *nomem)
{
	json_t *rec = json_loadb(line, len, 0, NULL);
	json_t *again = json_loadb(line, len, 0, NULL);

	*nomem = (rec || again) && !json_equal(rec, again);
	json_decref(again);
	if (*nomem) {
		json_decref(rec);
		return NULL;
	}
	return rec;
}

/*
 * The lines of @buf (@len bytes): each a record, applied to j->live. A
 * last line with no newline is a crash's: its offset is set in @cut.
 * -ENOMEM for a record that could not be kept: a journal opened with fewer
 * records than it has would be written again without them.
 */
static int journal_replay(struct fmd_ctx *ctx, struct fmd_journal *j,
			  const char *buf, size_t len, size_t *cut,
			  json_t *boots)
{
	size_t start = 0;
	int lineno = 0;

	*cut = len;
	while (start < len) {
		const char *nl = memchr(buf + start, '\n', len - start);
		const char *t, *id;
		bool nomem;
		json_t *rec;

		lineno++;
		if (!nl) {
			*cut = start;
			fmd_warn(ctx, "journal: line %d of %s/%s was cut short "
				 "(%zu bytes), by a crash while it was written: "
				 "left out", lineno, j->dir, FMD_JOURNAL_FILE,
				 len - start);
			return 0;
		}
		rec = load_line(buf + start, (size_t)(nl - buf) - start, &nomem);
		if (nomem) {
			fmd_err(ctx, "journal: no memory to read line %d of %s/%s: "
				"not started", lineno, j->dir, FMD_JOURNAL_FILE);
			return -ENOMEM;
		}
		t = json_string_value(json_object_get(rec, "t"));
		id = json_string_value(json_object_get(rec, "id"));
		if (!json_is_object(rec) || !t) {
			fmd_err(ctx, "journal: line %d of %s/%s cannot be read: "
				"not started (move the file away to start without it)",
				lineno, j->dir, FMD_JOURNAL_FILE);
			json_decref(rec);
			return -EPROTO;
		}
		if (!strcmp(t, "boot")) {
			const char *b = json_string_value(json_object_get(rec, "boot"));

			/* a run not known of could have its boot id drawn again */
			if (b && json_object_set_new(boots, b, json_true())) {
				json_decref(rec);
				return -ENOMEM;
			}
			if (get_int(rec, "v", -1) != FMD_JOURNAL_VERSION) {
				fmd_err(ctx, "journal: %s/%s is of version %d, not %d: "
					"not started (move the file away to start "
					"without it)", j->dir, FMD_JOURNAL_FILE,
					get_int(rec, "v", -1), FMD_JOURNAL_VERSION);
				json_decref(rec);
				return -EPROTO;
			}
		} else if (!strcmp(t, "op") && id) {
			/* the last record of an Id is what is under way */
			if (json_object_set(j->live, id, rec)) {
				fmd_err(ctx, "journal: no memory for the record of "
					"%s, line %d of %s/%s: not started", id,
					lineno, j->dir, FMD_JOURNAL_FILE);
				json_decref(rec);
				return -ENOMEM;
			}
		} else if (!strcmp(t, "end") && id) {
			json_object_del(j->live, id);
		} else {
			fmd_err(ctx, "journal: line %d of %s/%s is not a record of "
				"version %d: not started (move the file away to start "
				"without it)", lineno, j->dir, FMD_JOURNAL_FILE,
				FMD_JOURNAL_VERSION);
			json_decref(rec);
			return -EPROTO;
		}
		json_decref(rec);
		start = (size_t)(nl - buf) + 1;
	}
	return 0;
}

/* Whether @id is taken by a run the journal names, or by a record's Id */
static bool boot_id_taken(struct fmd_journal *j, json_t *boots, const char *id)
{
	size_t n = strlen(id);
	const char *key;
	json_t *rec;

	if (json_object_get(boots, id))
		return true;
	json_object_foreach(j->live, key, rec) {
		(void)rec;
		if (!strncmp(key, id, n) && key[n] == '-')
			return true;
	}
	return false;
}

/*
 * This run's boot id is drawn again while it is one an earlier run in the
 * journal had, or the prefix of an operation recovered from it: a Task
 * "<boot>-<n>" of this run must not take the Id of a recovered one.
 * Nothing has been named after the boot id yet: the journal is read before
 * discovery, chunks or Tasks.
 */
static int boot_id_unused(struct fmd_ctx *ctx, struct fmd_journal *j,
			  json_t *boots)
{
	char *id = ctx->topology.boot_id;

	for (int tries = 0; boot_id_taken(j, boots, id); tries++) {
		if (tries == 16) {
			fmd_err(ctx, "journal: no boot id unused by %s/%s",
				j->dir, FMD_JOURNAL_FILE);
			return -EEXIST;
		}
		fmd_boot_id_draw(id, FMD_BOOT_ID_LEN);
	}
	return 0;
}

static void journal_free(struct fmd_journal *j)
{
	if (!j)
		return;
	if (j->fd >= 0)
		close(j->fd);
	if (j->lock_fd >= 0)
		close(j->lock_fd);	/* lets the lock go */
	if (j->dir_fd >= 0)
		close(j->dir_fd);
	json_decref(j->live);
	json_decref(j->replay);
	pthread_mutex_destroy(&j->lock);
	free(j);
}

/* the whole of @fd */
static char *read_all(int fd, size_t *len)
{
	size_t cap = 4096, n = 0;
	char *buf = malloc(cap);

	while (buf) {
		ssize_t r;

		if (n == cap) {
			char *b = realloc(buf, cap *= 2);

			if (!b)
				break;
			buf = b;
		}
		r = pread(fd, buf + n, cap - n, (off_t)n);
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0)
			break;
		if (r == 0) {
			*len = n;
			return buf;
		}
		n += (size_t)r;
	}
	free(buf);
	return NULL;
}

int fmd_journal_open(struct fmd_ctx *ctx, const char *dir)
{
	struct fmd_journal *j = calloc(1, sizeof(*j));
	size_t len = 0, cut;
	bool made = false;
	json_t *boot, *boots;
	char *buf;
	int rc;

	if (!j)
		return -ENOMEM;
	pthread_mutex_init(&j->lock, NULL);
	j->dir_fd = j->lock_fd = j->fd = -1;
	j->live = json_object();
	snprintf(j->dir, sizeof(j->dir), "%s", dir);
	/* with nowhere to keep its records, the journal is not read */
	if (!j->live) {
		rc = -ENOMEM;
		goto fail;
	}

	if (mkdir(dir, 0700) < 0 && errno != EEXIST) {
		rc = -errno;
		fmd_err(ctx, "journal: cannot create the state directory %s: %s; "
			"give --state-dir DIR", dir, strerror(errno));
		goto fail;
	}
	j->dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (j->dir_fd < 0) {
		rc = -errno;
		fmd_err(ctx, "journal: cannot open the state directory %s: %s; "
			"give --state-dir DIR", dir, strerror(errno));
		goto fail;
	}
	j->lock_fd = openat(j->dir_fd, FMD_JOURNAL_LOCK, O_RDWR | O_CREAT | O_CLOEXEC,
			    0600);
	if (j->lock_fd < 0 || flock(j->lock_fd, LOCK_EX | LOCK_NB) < 0) {
		rc = errno == EWOULDBLOCK ? -EBUSY : -errno;
		fmd_err(ctx, "journal: %s: %s/%s", rc == -EBUSY ?
			"another cxl-fmd uses the state directory" :
			strerror(errno), dir, FMD_JOURNAL_LOCK);
		goto fail;
	}
	j->fd = openat(j->dir_fd, FMD_JOURNAL_FILE, O_RDWR | O_APPEND | O_CLOEXEC);
	if (j->fd < 0 && errno == ENOENT) {
		j->fd = openat(j->dir_fd, FMD_JOURNAL_FILE,
			       O_RDWR | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
		made = true;
	}
	if (j->fd < 0) {
		rc = -errno;
		fmd_err(ctx, "journal: cannot open %s/%s: %s", dir, FMD_JOURNAL_FILE,
			strerror(errno));
		goto fail;
	}
	/* a file made is in the directory only once the directory is synced */
	if (made && fsync(j->dir_fd) < 0) {
		rc = -errno;
		fmd_err(ctx, "journal: cannot sync %s: %s", dir, strerror(errno));
		goto fail;
	}

	buf = read_all(j->fd, &len);
	if (!buf) {
		rc = -EIO;
		fmd_err(ctx, "journal: cannot read %s/%s", dir, FMD_JOURNAL_FILE);
		goto fail;
	}
	boots = json_object();
	rc = boots ? journal_replay(ctx, j, buf, len, &cut, boots) : -ENOMEM;
	free(buf);
	if (!rc)
		rc = boot_id_unused(ctx, j, boots);
	json_decref(boots);
	if (rc)
		goto fail;
	/* a line cut short is cut off before anything is appended to it */
	if (cut != len && (ftruncate(j->fd, (off_t)cut) < 0 ||
			   fmd_journal_sync(j->fd) < 0)) {
		rc = -EIO;
		fmd_err(ctx, "journal: cannot cut %s/%s: %s", dir, FMD_JOURNAL_FILE,
			strerror(errno));
		goto fail;
	}
	if (cut != len)
		FMD_KILL_POINT("journal:open:torn-line-cut");
	j->size = (off_t)cut;
	/*
	 * Each record read is one to take up: a copy that is short of one
	 * (json_copy() does not say so) would leave its operation unheld
	 */
	j->replay = json_copy(j->live);
	if (!j->replay || json_object_size(j->replay) != json_object_size(j->live)) {
		rc = -ENOMEM;
		fmd_err(ctx, "journal: no memory for the records of %s/%s: not "
			"started", dir, FMD_JOURNAL_FILE);
		goto fail;
	}

	FMD_KILL_POINT("journal:open:read-before-boot-record");
	boot = boot_record(ctx);
	rc = write_line(j, j->fd, &j->size, boot, true);
	json_decref(boot);
	if (rc) {
		fmd_err(ctx, "journal: cannot write %s/%s: %s", dir, FMD_JOURNAL_FILE,
			strerror(-rc));
		goto fail;
	}
	FMD_KILL_POINT("journal:open:boot-record-durable");
	ctx->journal = j;
	fmd_info(ctx, "journal: %s/%s, %zu operation(s) of an earlier run not ended",
		 dir, FMD_JOURNAL_FILE, json_object_size(j->replay));
	return 0;
fail:
	journal_free(j);
	return rc;
}

void fmd_journal_close(struct fmd_ctx *ctx)
{
	journal_free(ctx->journal);
	ctx->journal = NULL;
}

int fmd_journal_open_ops(struct fmd_ctx *ctx)
{
	int n;

	if (!ctx->journal)
		return 0;
	pthread_mutex_lock(&ctx->journal->lock);
	n = (int)json_object_size(ctx->journal->live);
	pthread_mutex_unlock(&ctx->journal->lock);
	return n;
}

/* An "op" record (@rec, taken over) of @id, written and synced */
static int journal_intent(struct fmd_ctx *ctx, const char *id, json_t *rec)
{
	struct fmd_journal *j = ctx->journal;
	json_t *prev;
	int rc;

	if (!j) {
		json_decref(rec);
		return 0;
	}
	if (!rec)
		return -EIO;
	/* a record short of one of these is one the next start refuses */
	if (json_object_set_new(rec, "t", json_string("op")) ||
	    json_object_set_new(rec, "id", json_string(id)) ||
	    json_object_set_new(rec, "ts", json_integer((json_int_t)time(NULL)))) {
		fmd_err(ctx, "journal: no memory for the record of %s: nothing is "
			"sent", id);
		json_decref(rec);
		return -EIO;
	}

	pthread_mutex_lock(&j->lock);
	if (j->broken) {
		rc = -EIO;
	} else {
		if (j->size > FMD_JOURNAL_COMPACT_BYTES)
			compact_locked(ctx, j);
		/*
		 * Among those under way before it is written: a record on
		 * the disk that is not would have no "accepted" and no end
		 * written, and be left out when the file is written again.
		 * The record the Id had, if any, is back if the write fails.
		 */
		prev = json_incref(json_object_get(j->live, id));
		if (j->broken) {
			rc = -EIO;
		} else if (json_object_set(j->live, id, rec)) {
			rc = -ENOMEM;
		} else {
			rc = write_line(j, j->fd, &j->size, rec, true);
			if (rc && prev)
				json_object_set(j->live, id, prev);
			else if (rc)
				json_object_del(j->live, id);
		}
		json_decref(prev);
	}
	pthread_mutex_unlock(&j->lock);
	if (rc)
		fmd_err(ctx, "journal: the record of %s could not be written to "
			"%s/%s (%s): nothing is sent", id, j->dir, FMD_JOURNAL_FILE,
			strerror(-rc));
	json_decref(rec);
	if (!rc)
		FMD_KILL_POINT("journal:intent:durable-before-command");
	return rc ? -EIO : 0;
}

void fmd_journal_end(struct fmd_ctx *ctx, const char *id, const char *result)
{
	struct fmd_journal *j = ctx->journal;
	json_t *rec;

	if (!j || !id || !*id)
		return;
	pthread_mutex_lock(&j->lock);
	if (json_object_get(j->live, id)) {
		rec = json_pack("{s:s, s:s, s:s, s:I}", "t", "end", "id", id,
				"result", result, "ts", (json_int_t)time(NULL));
		if (!j->broken && rec && write_line(j, j->fd, &j->size, rec, false))
			fmd_warn(ctx, "journal: the end of %s could not be written: "
				 "the next start looks at it again", id);
		json_decref(rec);
		json_object_del(j->live, id);
	}
	pthread_mutex_unlock(&j->lock);
}

static json_t *seen_json(const struct fmd_vppb_seen *seen)
{
	return json_pack("{s:b, s:i, s:i, s:i}", "read", seen->read,
			 "status", (int)seen->status, "port", seen->port_id,
			 "ld", seen->ld_id);
}

int fmd_journal_vppb(struct fmd_ctx *ctx, const struct fmd_task *task,
		     uint8_t unbind_option)
{
	struct fmd_switch *sw;
	char uri[FMD_CONN_ID_LEN + 64];

	if (!ctx->journal)
		return 0;
	sw = fmd_topology_find_switch(&ctx->topology, task->switch_id);
	if (!sw)
		return -EIO;
	snprintf(uri, sizeof(uri), "/redfish/v1/Fabrics/CXL/Connections/%s",
		 task->connection_id);
	return journal_intent(ctx, task->id, json_pack(
		"{s:s, s:o, s:{s:i, s:i, s:i, s:i, s:i}, s:o, s:{s:s, s:i, s:i}, s:s}",
		"kind", fmd_task_bind_verb(task->kind),
		"dev", dev_json(&sw->base),
		"scope", "vcs", task->vcs_id, "vppb", task->vppb_id,
			 "port", task->port_id, "ld", task->ld_id,
			 "unbind_option", unbind_option,
		"baseline", seen_json(&task->before),
		"hold", "switch", sw->base.id, "vcs", task->vcs_id,
			"vppb", task->vppb_id,
		"uri", uri));
}

int fmd_journal_ld_alloc(struct fmd_ctx *ctx, const char *id,
			 const struct fmd_component *dev, const struct fmd_ld *ld,
			 uint64_t old, uint64_t new, const char *chunk_id)
{
	if (!ctx->journal)
		return 0;
	return journal_intent(ctx, id, json_pack(
		"{s:s, s:o, s:{s:i, s:o, s:o, s:s}, s:{s:o}, s:o, s:{s:i}}",
		"kind", "ld_alloc",
		"dev", dev_json(dev),
		"scope", "ld", ld->ld_id, "old_size", hex64(old),
			 "new_size", hex64(new), "chunk_id", chunk_id ? chunk_id : "",
		"baseline", "size", hex64(old),
		"delta", hex64(new),
		"hold", "ld", ld->ld_id));
}

int fmd_journal_partition(struct fmd_ctx *ctx, const char *id,
			  const struct fmd_component *dev, const struct fmd_ld *ld,
			  const char *what, const struct fmd_mem_chunk *chunk,
			  uint64_t next,
			  const struct cxlmi_cmd_memdev_get_partition_info_rsp *before)
{
	if (!ctx->journal)
		return 0;
	return journal_intent(ctx, id, json_pack(
		"{s:s, s:o, s:{s:s, s:i, s:s, s:o, s:o, s:s}, s:{s:o, s:o, s:o, s:o}, s:o}",
		"kind", "sld_partition",
		"dev", dev_json(dev),
		"scope", "kind", what, "ld", ld ? ld->ld_id : -1,
			 "chunk_id", chunk ? chunk->base.id : "",
			 "size", hex64(chunk ? chunk->size : 0),
			 "offset", hex64(chunk ? chunk->base_address : 0),
			 "type", chunk ? chunk->address_range_type : "",
		"baseline", "active_vmem", hex64(before->active_vmem),
			    "active_pmem", hex64(before->active_pmem),
			    "next_vmem", hex64(before->next_vmem),
			    "next_pmem", hex64(before->next_pmem),
		"delta", hex64(next)));
}

int fmd_journal_dc(struct fmd_ctx *ctx, const struct fmd_task *task)
{
	const struct fmd_dc_task *dc = task->dc;
	struct fmd_component *dev;
	bool failed = false;
	char tag[40];
	json_t *rec;

	if (!ctx->journal)
		return 0;
	dev = fmd_topology_find(&ctx->topology, dc->dev_id);
	if (!dev)
		return -EIO;
	fmd_dc_tag_to_str(dc->tag, tag, sizeof(tag));
	rec = json_pack(
		"{s:s, s:o, s:{s:i, s:s, s:s, s:s, s:i, s:s, s:i, s:o, s:b, s:b, s:o},"
		" s:{s:I, s:o, s:b}, s:{s:i, s:s}}",
		"kind", task->kind == FMD_TASK_DC_ADD ? "dc_add" : "dc_release",
		"dev", dev_json(dev),
		"scope", "host_id", dc->host_id, "chassis_id", dc->chassis_id,
			 "ld_id", dc->ld_id, "ext_id", dc->ext_id,
			 "region", dc->region_id, "tag", tag, "policy", dc->policy,
			 "length", hex64(dc->length), "forced", dc->forced,
			 "sanitize", dc->sanitize,
			 "extents", ranges_json(dc->req, dc->n_req),
		"baseline", "gen", (json_int_t)dc->base_gen,
			    "extents", ranges_json(dc->base, dc->n_base),
			    "ref", dc->base_ref,
		"hold", "host_id", dc->host_id, "tag", tag);
	/* an add's: the event records read and not cleared before it */
	if (rec && dc->n_pre_handles) {
		json_t *h = json_array();

		for (int i = 0; h && i < dc->n_pre_handles; i++)
			failed |= json_array_append_new(h,
					json_integer(dc->pre_handles[i])) != 0;
		failed |= !h || json_object_set_new(json_object_get(rec, "baseline"),
						    "handles", h);
	}
	/* the body as it came, if it is not long: the Task's Payload */
	if (rec && dc->body && strlen(dc->body) <= FMD_JOURNAL_BODY_MAX)
		failed |= json_object_set_new(rec, "body", json_string(dc->body)) != 0;
	else if (rec && dc->body)
		failed |= json_object_set_new(rec, "body_omitted", json_true()) != 0;
	/* a record short of what the task had is not its record: none is */
	if (failed) {
		json_decref(rec);
		rec = NULL;
	}
	return journal_intent(ctx, task->id, rec);
}

void fmd_journal_dc_accepted(struct fmd_ctx *ctx, const char *id)
{
	struct fmd_journal *j = ctx->journal;
	json_t *rec;

	if (!j)
		return;
	pthread_mutex_lock(&j->lock);
	rec = json_object_get(j->live, id);
	/* the last record of an Id is what is under way (journal_replay()) */
	if (rec && !json_object_set_new(rec, "accepted", json_true()) &&
	    (j->broken || write_line(j, j->fd, &j->size, rec, false)))
		fmd_warn(ctx, "journal: that the device accepted %s could not be "
			 "written: the next start takes its response as not read", id);
	pthread_mutex_unlock(&j->lock);
}

void fmd_journal_dc_pend_seen(struct fmd_ctx *ctx, const char *id)
{
	struct fmd_journal *j = ctx->journal;
	json_t *rec;

	if (!j)
		return;
	pthread_mutex_lock(&j->lock);
	rec = json_object_get(j->live, id);
	if (rec && !json_object_set_new(rec, "pend_seen", json_true()) &&
	    (j->broken || write_line(j, j->fd, &j->size, rec, false)))
		fmd_warn(ctx, "journal: that the host of %s was seen pending could "
			 "not be written: the next start does not know it", id);
	pthread_mutex_unlock(&j->lock);
}

void fmd_journal_dc_pre_handles(struct fmd_ctx *ctx, const struct fmd_task *task)
{
	struct fmd_journal *j = ctx->journal;
	json_t *rec, *base, *h = NULL;
	bool failed = false;

	if (!j)
		return;
	pthread_mutex_lock(&j->lock);
	rec = json_object_get(j->live, task->id);
	base = json_object_get(rec, "baseline");
	if (base && task->dc->n_pre_handles) {
		h = json_array();
		for (int i = 0; h && i < task->dc->n_pre_handles; i++)
			failed |= json_array_append_new(h,
					json_integer(task->dc->pre_handles[i])) != 0;
		/* a list that is short is not put in the record */
		if (failed) {
			json_decref(h);
			h = NULL;
		}
		failed |= !h || json_object_set_new(base, "handles", h);
	} else if (base) {
		json_object_del(base, "handles");
	}
	if (base && (failed || j->broken || write_line(j, j->fd, &j->size, rec, false)))
		fmd_warn(ctx, "journal: the event records read before %s could not "
			 "be written: the next start may pass over a record that "
			 "answers it", task->id);
	pthread_mutex_unlock(&j->lock);
}

void fmd_journal_dc_baseline(struct fmd_ctx *ctx, const struct fmd_task *task)
{
	struct fmd_journal *j = ctx->journal;
	json_t *rec, *base;

	if (!j)
		return;
	pthread_mutex_lock(&j->lock);
	rec = json_object_get(j->live, task->id);
	base = json_object_get(rec, "baseline");
	if (base && (json_object_set_new(base, "extents",
					 ranges_json(task->dc->base, task->dc->n_base)) ||
		     json_object_set_new(base, "ref", json_boolean(task->dc->base_ref)) ||
		     j->broken || write_line(j, j->fd, &j->size, rec, false)))
		fmd_warn(ctx, "journal: the baseline of %s could not be written: "
			 "the next start may judge it against the one of before the "
			 "command", task->id);
	pthread_mutex_unlock(&j->lock);
}

/*
 * What a read showed of the add @task (dc->seen, dc->ref_seen), in its
 * record: a restart must not take for refused an add its host accepted
 * and gave back.
 */
void fmd_journal_dc_seen(struct fmd_ctx *ctx, const struct fmd_task *task)
{
	struct fmd_journal *j = ctx->journal;
	json_t *rec, *seen;

	if (!j)
		return;
	pthread_mutex_lock(&j->lock);
	rec = json_object_get(j->live, task->id);
	seen = rec ? json_pack("{s:o, s:b}", "extents",
			       ranges_json(task->dc->seen, task->dc->n_seen),
			       "ref", task->dc->ref_seen) : NULL;
	if (rec && (!seen || json_object_set_new(rec, "seen", seen) ||
		    j->broken || write_line(j, j->fd, &j->size, rec, false)))
		fmd_warn(ctx, "journal: what was seen of %s could not be written: "
			 "the next start may take it for refused if its host has "
			 "released the capacity", task->id);
	pthread_mutex_unlock(&j->lock);
}

/*
 * Who claims and what it gives the switch are the request of Table 8-304
 * (FM PID, UUID, Assigned PID); the baseline is the PID the switch had,
 * FFFh for none. The path is how the switch was reached then, as text for
 * the operator: after a restart it is reached as discovery finds it.
 */
int fmd_journal_pbr_claim(struct fmd_ctx *ctx, const char *id,
			  const struct fmd_switch *sw, uint16_t assigned_pid)
{
	char uuid[FMD_UUID_STR_LEN], path[128];

	if (!ctx->journal)
		return 0;
	fmd_uuid_format(ctx->pbr.fm_uuid, uuid, sizeof(uuid));
	fmd_path_format(&sw->path, path, sizeof(path));
	return journal_intent(ctx, id, json_pack(
		"{s:s, s:o, s:{s:s, s:i, s:s, s:i}, s:{s:i}}",
		"kind", "pbr_claim",
		"dev", dev_json(&sw->base),
		"scope", "path", path, "fm_pid", ctx->config.fm_pid,
			 "fm_uuid", uuid, "assigned_pid", assigned_pid,
		"baseline", "pid", sw->pbr.id.pid));
}

/*
 * Update PID is Claim Ownership as well (Table 8-304, Operation 02h): the
 * switch is to have @assigned_pid; the baseline is the PID it had. The
 * FM PID and UUID are not of this operation, and not recorded.
 */
int fmd_journal_pbr_update_pid(struct fmd_ctx *ctx, const char *id,
			       const struct fmd_switch *sw,
			       uint16_t assigned_pid)
{
	char path[128];

	if (!ctx->journal)
		return 0;
	fmd_path_format(&sw->path, path, sizeof(path));
	return journal_intent(ctx, id, json_pack(
		"{s:s, s:o, s:{s:s, s:i, s:i}, s:{s:i}}",
		"kind", "pbr_update_pid",
		"dev", dev_json(&sw->base),
		"scope", "path", path, "operation", 2,
			 "assigned_pid", assigned_pid,
		"baseline", "pid", sw->pbr.id.pid));
}

/* The entries of a DPID Routing Table: [Entry Type, Routing Target] each */
static json_t *drt_json(const struct cxlmi_cmd_fmapi_drt_entry *e,
			unsigned int n)
{
	json_t *a = json_array();

	for (unsigned int i = 0; a && i < n; i++) {
		/* a list that is short would be read as all of it */
		if (json_array_append_new(a, json_pack("[i, i]",
						       e[i].entry_type & 0x3,
						       e[i].routing_target))) {
			json_decref(a);
			return NULL;
		}
	}
	return a;
}

/*
 * What is asked is the request of Table 7-134 (DRT Index, Start Entry and
 * the DRT Entry List, of Table 7-133 entries); what the entries were is
 * the baseline, kept with it. The path is how the switch was reached then,
 * as text for the operator.
 */
int fmd_journal_pbr_drt(struct fmd_ctx *ctx, const char *id,
			const struct fmd_switch *sw, uint8_t drt, uint16_t start,
			unsigned int n,
			const struct cxlmi_cmd_fmapi_drt_entry *entries,
			const struct cxlmi_cmd_fmapi_drt_entry *replaced)
{
	char path[128];

	if (!ctx->journal)
		return 0;
	fmd_path_format(&sw->path, path, sizeof(path));
	return journal_intent(ctx, id, json_pack(
		"{s:s, s:o, s:{s:s, s:i, s:i, s:o, s:o}}",
		"kind", "pbr_drt",
		"dev", dev_json(&sw->base),
		"scope", "path", path, "drt", drt, "start", start,
			 "entries", drt_json(entries, n),
			 "replaced", drt_json(replaced, n)));
}

/*
 * An entry of a Routing Group Table (Table 7-137): the Egress Ports, then
 * the bytes at 8h (Highest Valid and Highest Primary Entry) and 9h
 * (Dynamic Routing Mode and Mix Setting)
 */
static json_t *rgt_json(const struct cxlmi_cmd_fmapi_rgt_entry *e)
{
	json_t *ports = json_array();

	for (int i = 0; ports && i < 8; i++) {
		/* the 8 of them, or no record */
		if (json_array_append_new(ports, json_integer(e->egress_port[i]))) {
			json_decref(ports);
			ports = NULL;
		}
	}
	return json_pack("{s:o, s:i, s:i}", "ports", ports,
			 "highest", e->highest_entry,
			 "routing", e->dynamic_routing);
}

/*
 * What is asked is the request of Table 7-138 for one entry: RGT Index,
 * Start Entry and the entry; what it was is the baseline, kept with it
 */
int fmd_journal_pbr_rgt(struct fmd_ctx *ctx, const char *id,
			const struct fmd_switch *sw, uint8_t rgt, uint8_t index,
			const struct cxlmi_cmd_fmapi_rgt_entry *entry,
			const struct cxlmi_cmd_fmapi_rgt_entry *replaced)
{
	char path[128];

	if (!ctx->journal)
		return 0;
	fmd_path_format(&sw->path, path, sizeof(path));
	return journal_intent(ctx, id, json_pack(
		"{s:s, s:o, s:{s:s, s:i, s:i, s:o, s:o}}",
		"kind", "pbr_rgt",
		"dev", dev_json(&sw->base),
		"scope", "path", path, "rgt", rgt, "start", index,
			 "entry", rgt_json(entry),
			 "replaced", rgt_json(replaced)));
}

/* A PID Assignment List: [PID, Target ID, Instance ID] each (Table 7-124) */
static json_t *pids_json(const struct cxlmi_cmd_fmapi_pid_assignment *list,
			 unsigned int n)
{
	json_t *a = json_array();

	for (unsigned int i = 0; a && i < n; i++) {
		/* a list that is short would be read as all of it */
		if (json_array_append_new(a, json_pack("[i, i, i]",
						       list[i].pid & FMD_PID_MASK,
						       list[i].target_id,
						       list[i].instance_id))) {
			json_decref(a);
			return NULL;
		}
	}
	return a;
}

/*
 * What is asked is the request of Table 7-123: the Operation, which is 0,
 * Assign PID, and the PID Assignment List. There is no baseline: a PID is
 * assigned to a target that has none. The path is how the switch was
 * reached then, as text for the operator.
 */
int fmd_journal_pbr_pids(struct fmd_ctx *ctx, const char *id,
			 const struct fmd_switch *sw,
			 const struct cxlmi_cmd_fmapi_pid_assignment *list,
			 unsigned int n)
{
	char path[128];

	if (!ctx->journal)
		return 0;
	fmd_path_format(&sw->path, path, sizeof(path));
	return journal_intent(ctx, id, json_pack(
		"{s:s, s:o, s:{s:s, s:i, s:o}}",
		"kind", "pbr_pids",
		"dev", dev_json(&sw->base),
		"scope", "path", path, "operation", 0,
			 "assignments", pids_json(list, n)));
}

static const char *const pid_steps[] = {
	[FMD_PID_STEP_FIRST] = "first",
	[FMD_PID_STEP_SECOND] = "second",
	[FMD_PID_STEP_UNDO] = "undo",
};

/*
 * What is asked is the step under way, the switch it goes to as the dev,
 * and the whole binding in the scope: the vDSP of the Host ES, the
 * Downstream ES VCS, the two PIDs (Table 7-127's PID of each command), and
 * the latency and bandwidth of the path that go to the Downstream ES. The
 * baseline is what both halves were before the task. One record a step,
 * all under the task's Id: the last is what is under way.
 */
int fmd_journal_pid(struct fmd_ctx *ctx, const struct fmd_task *task)
{
	const struct fmd_pid_task *p = task->pid;
	struct fmd_switch *hes, *des, *to;
	bool bind = task->kind == FMD_TASK_PID_BIND;
	bool ds;

	if (!ctx->journal)
		return 0;
	hes = fmd_topology_find_switch(&ctx->topology, task->switch_id);
	des = fmd_topology_find_switch(&ctx->topology, p->des_id);
	if (!hes || !des)
		return -EIO;
	/* the Downstream ES: the first step of a bind and its undo, the
	 * second of an unbind */
	ds = bind ? p->step != FMD_PID_STEP_SECOND : p->step == FMD_PID_STEP_SECOND;
	to = ds ? des : hes;
	return journal_intent(ctx, task->id, json_pack(
		"{s:s, s:o, s:{s:s, s:i, s:{s:o, s:i, s:i}, s:{s:o, s:i},"
		" s:i, s:i, s:{s:o, s:i}, s:{s:o, s:i}}}",
		"kind", bind ? "pid_bind" : "pid_unbind",
		"dev", dev_json(&to->base),
		"scope", "step", pid_steps[p->step],
			 "operation", (p->step == FMD_PID_STEP_UNDO) == bind ? 1 : 0,
			 "host_es", "dev", dev_json(&hes->base),
				    "vcs", task->vcs_id, "vppb", task->vppb_id,
			 "ds_es", "dev", dev_json(&des->base), "vcs", p->ds_vcs,
			 "host_pid", p->host_pid, "ds_pid", p->ds_pid,
			 "latency", "base", hex64(p->hmat.lat_base),
				    "entry", p->hmat.lat,
			 "bandwidth", "base", hex64(p->hmat.bw_base),
				      "entry", p->hmat.bw));
}

/* ---- start-up ---- */

/*
 * -ENOMEM if the task and its op could not be made: the vPPB would be held
 * by nothing, and the start is refused (fmd_journal_recover()).
 */
static int recover_vppb(struct fmd_ctx *ctx, const char *id, const json_t *rec,
			bool bind)
{
	const json_t *scope = json_object_get(rec, "scope");
	const json_t *base = json_object_get(rec, "baseline");
	struct fmd_component *c = find_dev(ctx, rec);
	struct fmd_vppb_seen before = { 0 };
	struct fmd_bind_key key = { 0 };
	struct fmd_task *task;

	snprintf(key.switch_id, sizeof(key.switch_id), "%s",
		 get_str(json_object_get(rec, "dev"), "id"));
	key.vcs_id = (uint8_t)get_int(scope, "vcs", 0);
	key.vppb_id = (uint8_t)get_int(scope, "vppb", 0);
	key.port_id = (uint8_t)get_int(scope, "port", 0);
	key.ld_id = (uint16_t)get_int(scope, "ld", FMD_LD_NONE);
	before.read = json_is_true(json_object_get(base, "read"));
	before.status = (enum fmd_vppb_binding_status)get_int(base, "status", 0);
	before.port_id = (uint8_t)get_int(base, "port", 0);
	before.ld_id = (uint16_t)get_int(base, "ld", FMD_LD_NONE);
	if (c && c->type != FMD_COMPONENT_SWITCH)
		c = NULL;

	task = fmd_task_recover_vppb(ctx, id, bind ? FMD_TASK_BIND : FMD_TASK_UNBIND,
				     &key, &before,
				     (uint8_t)get_int(scope, "unbind_option", 0), !c);
	if (!task) {
		fmd_err(ctx, "journal: %s: no memory for its task: not started",
			id);
		return -ENOMEM;
	}
	/*
	 * The switch's VCSs are read now: one that shows the vPPB settled
	 * ends the task (fmd_tasks_reconcile()). A mock's switch is what its
	 * file says, not what the command did: its task waits for a request
	 * that reads the VCSs.
	 */
	if (c && c->ep)
		fmd_vcs_refresh(ctx, fmd_to_switch(c));
	return 0;
}

static void recover_ld_alloc(struct fmd_ctx *ctx, const char *id, const json_t *rec)
{
	const json_t *scope = json_object_get(rec, "scope");
	struct fmd_component *dev = find_dev(ctx, rec);
	struct fmd_ld *ld;
	char result[64];

	ld = dev && (dev->type == FMD_COMPONENT_MLD || dev->type == FMD_COMPONENT_MHD) ?
	     fmd_device_find_ld(dev, get_int(scope, "ld", -1)) : NULL;
	if (!ld) {
		fmd_warn(ctx, "journal: %s: Set LD Allocations of a device or LD "
			 "not found: kept for the next start", id);
		return;
	}
	/* what the LD has is what Get LD Allocations says now */
	if (!fmd_ld_alloc_refresh_ld(ctx, dev, ld)) {
		snprintf(result, sizeof(result), "Read: %" PRIu64 " MB",
			 ld->memory_size >> 20);
		fmd_info(ctx, "journal: %s: LD %u of %s read after the restart: "
			 "%" PRIu64 " MB", id, ld->ld_id, dev->id, ld->memory_size >> 20);
		fmd_journal_end(ctx, id, result);
		return;
	}
	fmd_warn(ctx, "journal: %s: LD %u of %s could not be read: not known, "
		 "and no chunk of it changes until it is", id, ld->ld_id, dev->id);
	ld->alloc_unknown = true;
	snprintf(ld->journal_id, sizeof(ld->journal_id), "%s", id);
}

static void recover_partition(struct fmd_ctx *ctx, const char *id, const json_t *rec)
{
	const json_t *scope = json_object_get(rec, "scope");
	struct fmd_component *dev = find_dev(ctx, rec);
	const char *what = get_str(scope, "kind");
	struct fmd_sld *sld;

	if (!dev) {
		fmd_warn(ctx, "journal: %s: Set Partition Info of a device not "
			 "found: kept for the next start", id);
		return;
	}
	/*
	 * An LD's partition, and a mock's, is as discovery has just read it;
	 * nothing of it waits on the outcome
	 */
	if (dev->type != FMD_COMPONENT_SLD || !dev->ep) {
		fmd_journal_end(ctx, id, "Read");
		return;
	}
	sld = fmd_to_sld(dev);
	sld->partition_unknown = true;
	snprintf(sld->journal_id, sizeof(sld->journal_id), "%s", id);
	sld->unknown_next = get_hex64(rec, "delta");
	if (!strcmp(what, "DELETE"))
		snprintf(sld->unknown_delete, sizeof(sld->unknown_delete), "%s",
			 get_str(scope, "chunk_id"));
	if (!strcmp(what, "POST")) {
		snprintf(sld->unknown_post, sizeof(sld->unknown_post), "%s",
			 get_str(scope, "chunk_id"));
		sld->unknown_post_offset = get_hex64(scope, "offset");
		sld->unknown_post_size = get_hex64(scope, "size");
	}
	/* read now; until it is, nothing that changes it is sent */
	if (fmd_sld_partition_refresh(ctx, sld))
		fmd_warn(ctx, "journal: %s: the partition of %s could not be read: "
			 "not known until it is", id, dev->id);
}

/*
 * -ENOMEM if the task could not be made: the host and Tag would be held by
 * nothing, and the start is refused (fmd_journal_recover()).
 */
static int recover_dc(struct fmd_ctx *ctx, const char *id, const json_t *rec,
		      bool add)
{
	const json_t *scope = json_object_get(rec, "scope");
	const json_t *base = json_object_get(rec, "baseline");
	struct fmd_component *dev = find_dev(ctx, rec);
	struct fmd_dc_task *dc = calloc(1, sizeof(*dc));
	const char *body = json_string_value(json_object_get(rec, "body"));
	struct fmd_task *task;
	int n;

	if (!dc)
		goto nomem;
	snprintf(dc->dev_id, sizeof(dc->dev_id), "%s",
		 get_str(json_object_get(rec, "dev"), "id"));
	snprintf(dc->chassis_id, sizeof(dc->chassis_id), "%s",
		 get_str(scope, "chassis_id"));
	snprintf(dc->ld_id, sizeof(dc->ld_id), "%s", get_str(scope, "ld_id"));
	snprintf(dc->ext_id, sizeof(dc->ext_id), "%s", get_str(scope, "ext_id"));
	dc->host_id = get_int(scope, "host_id", -1);
	dc->policy = (uint8_t)get_int(scope, "policy", 0);
	dc->region_id = (uint8_t)get_int(scope, "region", 0);
	fmd_dc_tag_from_str(get_str(scope, "tag"), dc->tag);
	dc->length = get_hex64(scope, "length");
	dc->forced = json_is_true(json_object_get(scope, "forced"));
	dc->sanitize = json_is_true(json_object_get(scope, "sanitize"));
	dc->base_gen = (uint32_t)json_integer_value(json_object_get(base, "gen"));
	/* a record with no "ref" is of an add not held on the Reference Bitmap */
	dc->base_ref = !json_is_false(json_object_get(base, "ref"));
	dc->accepted = json_is_true(json_object_get(rec, "accepted"));
	dc->pend_seen = json_is_true(json_object_get(rec, "pend_seen"));
	for (size_t i = 0; i < json_array_size(json_object_get(base, "handles")) &&
	     dc->n_pre_handles < FMD_DC_UNCLEARED_MAX; i++)
		dc->pre_handles[dc->n_pre_handles++] = (uint16_t)json_integer_value(
			json_array_get(json_object_get(base, "handles"), i));
	if (body && !(dc->body = strdup(body)))
		goto nomem;
	n = ranges_from(json_object_get(scope, "extents"), &dc->req);
	if (n < 0)
		goto nomem;
	dc->n_req = n;
	n = ranges_from(json_object_get(base, "extents"), &dc->base);
	if (n < 0)
		goto nomem;
	dc->n_base = n;
	n = ranges_from(json_object_get(json_object_get(rec, "seen"), "extents"),
			&dc->seen);
	if (n < 0)
		goto nomem;
	dc->n_seen = n;
	dc->ref_seen = json_is_true(json_object_get(json_object_get(rec, "seen"), "ref"));

	pthread_mutex_lock(&ctx->dcd_lock);
	task = fmd_task_recover_dc(ctx, id, add ? FMD_TASK_DC_ADD : FMD_TASK_DC_RELEASE,
				   dc, !dev || !fmd_memdev_dcd(dev));
	if (!task) {
		pthread_mutex_unlock(&ctx->dcd_lock);
		goto nomem;
	}
	/* the host as discovery just read it, which was before the task */
	if (dev && fmd_memdev_dcd(dev))
		fmd_dc_task_recovered(ctx, dev, task);
	pthread_mutex_unlock(&ctx->dcd_lock);
	return 0;
nomem:
	if (dc) {
		free(dc->body);
		free(dc->req);
		free(dc->base);
		free(dc->seen);
		free(dc);
	}
	fmd_err(ctx, "journal: %s: no memory for its task: not started", id);
	return -ENOMEM;
}

/*
 * A Claim Ownership whose record has no end: sent or not, taken or not.
 * The switch says which: Identify PBR Component (0700h) gives the PID and
 * UUID of its primary FM, FFFh for none (CXL r4.0 Table 8-303), and any
 * FM is answered it (Section 7.7.12.2). It is asked once, along its path
 * as discovery found it, and the record ends on the answer, judged
 * against the UUID the record claimed with. The claim is not sent from
 * the record: what a switch with no primary FM is sent is decided as for
 * any other such switch. The switch as discovery left it is not changed.
 * A mock's switch is what its file says.
 */
static void recover_pbr_claim(struct fmd_ctx *ctx, const char *id,
			      const json_t *rec)
{
	const char *text = get_str(json_object_get(rec, "scope"), "fm_uuid");
	struct cxlmi_cmd_identify_pbr_component_rsp now = { 0 };
	struct fmd_component *c = find_dev(ctx, rec);
	uint8_t uuid[16] = { 0 };
	struct cxlmi_tunnel_info tbuf;
	char other[FMD_UUID_STR_LEN];
	struct fmd_switch *sw;
	bool ours;
	int rc;

	if (!c || c->type != FMD_COMPONENT_SWITCH) {
		fmd_warn(ctx, "journal: %s: Claim Ownership of a switch not "
			 "found: kept for the next start", id);
		return;
	}
	sw = fmd_to_switch(c);
	if (!c->ep) {
		now = sw->pbr.id;
		if (sw->pbr.owner == FMD_PBR_NOT)
			now.primary_fm_pid = FMD_PID_NONE;
	} else if (!ctx->config.pbr_probe) {
		fmd_warn(ctx, "journal: %s: Claim Ownership of %s: with --no-pbr "
			 "it is not asked who its primary FM is: kept for the "
			 "next start", id, c->id);
		return;
	} else {
		rc = cxlmi_cmd_identify_pbr_component(c->ep,
						      fmd_switch_tunnel(sw, &tbuf),
						      &now);
		if (rc) {
			fmd_warn(ctx, "journal: %s: Claim Ownership of %s: "
				 "Identify PBR Component failed (%d): kept for "
				 "the next start", id, c->id, rc);
			return;
		}
	}

	if (now.primary_fm_pid == FMD_PID_NONE) {
		fmd_warn(ctx, "journal: %s: Claim Ownership of %s: it has no "
			 "primary FM: " FMD_CLAIM_FAILED, id, c->id);
		fmd_journal_end(ctx, id, FMD_CLAIM_FAILED);
		return;
	}
	ours = fmd_uuid_parse(text, strlen(text), uuid) &&
	       !memcmp(now.primary_fm_uuid, uuid, sizeof(uuid));
	if (!ours) {
		fmd_uuid_format(now.primary_fm_uuid, other, sizeof(other));
		fmd_warn(ctx, "journal: %s: Claim Ownership of %s: its primary "
			 "FM is another (PID %03xh, UUID %s), not %s: "
			 FMD_CLAIM_LOST, id, c->id, now.primary_fm_pid, other,
			 text);
		fmd_journal_end(ctx, id, FMD_CLAIM_LOST);
		return;
	}
	fmd_info(ctx, "journal: %s: Claim Ownership of %s: its primary FM is "
		 "this one (PID %03xh), and its PID is %03xh: " FMD_CLAIM_DONE,
		 id, c->id, now.primary_fm_pid, now.pid);
	fmd_journal_end(ctx, id, FMD_CLAIM_DONE);
}

/*
 * An Update PID whose record has no end: the switch is asked which PID it
 * has (0700h), and the record ends on whether that is the one it was to
 * have ("done") or not ("failed"). It is never sent again from its
 * record: a PID that two of this FM's have is found again by discovery
 * (fmd_pbr_pid_update()). One that is not found, or cannot be asked, is
 * kept for the next start.
 */
static void recover_pbr_update_pid(struct fmd_ctx *ctx, const char *id,
				   const json_t *rec)
{
	int want = get_int(json_object_get(rec, "scope"), "assigned_pid", -1);
	struct cxlmi_cmd_identify_pbr_component_rsp now = { 0 };
	struct fmd_component *c = find_dev(ctx, rec);
	struct cxlmi_tunnel_info tbuf;
	struct fmd_switch *sw;
	int rc;

	if (!c || c->type != FMD_COMPONENT_SWITCH) {
		fmd_warn(ctx, "journal: %s: Update PID of a switch not found: "
			 "kept for the next start", id);
		return;
	}
	sw = fmd_to_switch(c);
	/* one another FM has taken is not asked: its records are kept */
	if (c->ep && (sw->pbr.owner != FMD_PBR_SELF || sw->pbr.unreachable)) {
		fmd_warn(ctx, "journal: %s: Update PID of %s: it is not read "
			 "as a PBR switch of this FM: kept for the next start",
			 id, c->id);
		return;
	}
	if (!c->ep) {
		now = sw->pbr.id;
	} else if (!ctx->config.pbr_probe) {
		fmd_warn(ctx, "journal: %s: Update PID of %s: with --no-pbr it "
			 "is not asked which PID it has: kept for the next "
			 "start", id, c->id);
		return;
	} else {
		rc = cxlmi_cmd_identify_pbr_component(c->ep,
						      fmd_switch_tunnel(sw, &tbuf),
						      &now);
		if (rc) {
			fmd_warn(ctx, "journal: %s: Update PID of %s: Identify "
				 "PBR Component failed (%d): kept for the next "
				 "start", id, c->id, rc);
			return;
		}
	}
	if (now.pid != want) {
		fmd_warn(ctx, "journal: %s: Update PID of %s: it has the PID "
			 "%03xh, not %03xh: " FMD_UPDATE_PID_FAILED, id, c->id,
			 now.pid, want);
		fmd_journal_end(ctx, id, FMD_UPDATE_PID_FAILED);
		return;
	}
	fmd_info(ctx, "journal: %s: Update PID of %s: it has the PID %03xh: "
		 FMD_UPDATE_PID_DONE, id, c->id, now.pid);
	fmd_journal_end(ctx, id, FMD_UPDATE_PID_DONE);
}

/*
 * A Set DRT whose record has no end: sent or not, carried out or not. The
 * table says which: the entries are read once (Get DRT, 5708h), along the
 * switch's path as discovery found it, and the record ends on whether they
 * are those it was to write. A switch that is not this FM's, or that
 * cannot be asked, keeps its record. Nothing is written from the record:
 * the routes of the fabric are worked out again (fmd_pbr_sync()), and what
 * is missing of them is written then, with a record of its own.
 */
static void recover_pbr_drt(struct fmd_ctx *ctx, const char *id,
			    const json_t *rec)
{
	const json_t *scope = json_object_get(rec, "scope");
	const json_t *want = json_object_get(scope, "entries"), *e;
	int drt = get_int(scope, "drt", -1), start = get_int(scope, "start", -1);
	struct fmd_component *c = find_dev(ctx, rec);
	struct cxlmi_cmd_fmapi_drt_entry *now;
	size_t n = json_array_size(want), i;
	struct fmd_switch *sw;
	bool same = true;
	int rc;

	if (!c || c->type != FMD_COMPONENT_SWITCH) {
		fmd_warn(ctx, "journal: %s: Set DRT of a switch not found: kept "
			 "for the next start", id);
		return;
	}
	sw = fmd_to_switch(c);
	if (!c->ep || sw->pbr.owner != FMD_PBR_SELF || sw->pbr.incomplete ||
	    sw->pbr.unreachable) {
		fmd_warn(ctx, "journal: %s: Set DRT of %s: it is not read as a "
			 "PBR switch of this FM, and its tables are not: kept "
			 "for the next start", id, c->id);
		return;
	}
	if (drt < 0 || drt > 0xff || start < 0 || !n ||
	    start + n > FMD_PID_MASK + 1) {
		fmd_err(ctx, "journal: %s: Set DRT of %s: the record names no "
			"entries of a DRT: " FMD_DRT_FAILED, id, c->id);
		fmd_journal_end(ctx, id, FMD_DRT_FAILED);
		return;
	}
	now = calloc(n, sizeof(*now));
	if (!now) {
		fmd_warn(ctx, "journal: %s: Set DRT of %s: out of memory: kept "
			 "for the next start", id, c->id);
		return;
	}
	rc = fmd_pbr_drt_get(sw, (uint8_t)drt, (uint16_t)start, (unsigned int)n,
			     now, NULL);
	if (rc) {
		fmd_warn(ctx, "journal: %s: Set DRT of %s: Get DRT failed (%d): "
			 "kept for the next start", id, c->id, rc);
		free(now);
		return;
	}
	json_array_foreach(want, i, e)
		same &= json_integer_value(json_array_get(e, 0)) ==
			(now[i].entry_type & 0x3) &&
			json_integer_value(json_array_get(e, 1)) ==
			now[i].routing_target;
	free(now);
	if (same) {
		fmd_info(ctx, "journal: %s: Set DRT of %s: the %zu entries from "
			 "%03xh of DRT %d are what it was to write: "
			 FMD_DRT_DONE, id, c->id, n, start, drt);
		fmd_journal_end(ctx, id, FMD_DRT_DONE);
		return;
	}
	fmd_warn(ctx, "journal: %s: Set DRT of %s: the %zu entries from %03xh "
		 "of DRT %d are not what it was to write: " FMD_DRT_FAILED, id,
		 c->id, n, start, drt);
	fmd_journal_end(ctx, id, FMD_DRT_FAILED);
}

/*
 * A Set RGT whose record has no end, as one of Set DRT (recover_pbr_drt()):
 * the entry is read once (Get RGT, 570Ah), and the record ends on whether
 * it is what it was to be. Nothing is written from the record.
 */
static void recover_pbr_rgt(struct fmd_ctx *ctx, const char *id,
			    const json_t *rec)
{
	const json_t *scope = json_object_get(rec, "scope");
	const json_t *want = json_object_get(scope, "entry");
	const json_t *ports = json_object_get(want, "ports");
	int rgt = get_int(scope, "rgt", -1), start = get_int(scope, "start", -1);
	struct fmd_component *c = find_dev(ctx, rec);
	struct cxlmi_cmd_fmapi_rgt_entry now;
	struct fmd_switch *sw;
	bool same;
	int rc;

	if (!c || c->type != FMD_COMPONENT_SWITCH) {
		fmd_warn(ctx, "journal: %s: Set RGT of a switch not found: kept "
			 "for the next start", id);
		return;
	}
	sw = fmd_to_switch(c);
	if (!c->ep || sw->pbr.owner != FMD_PBR_SELF || sw->pbr.incomplete ||
	    sw->pbr.unreachable) {
		fmd_warn(ctx, "journal: %s: Set RGT of %s: it is not read as a "
			 "PBR switch of this FM, and its tables are not: kept "
			 "for the next start", id, c->id);
		return;
	}
	if (rgt < 0 || rgt > 0xff || start < 0 || start > 0xff ||
	    json_array_size(ports) != 8) {
		fmd_err(ctx, "journal: %s: Set RGT of %s: the record names no "
			"entry of an RGT: " FMD_DRT_FAILED, id, c->id);
		fmd_journal_end(ctx, id, FMD_DRT_FAILED);
		return;
	}
	memset(&now, 0, sizeof(now));
	rc = fmd_pbr_rgt_get(sw, (uint8_t)rgt, (uint16_t)start, 1, &now);
	if (rc) {
		fmd_warn(ctx, "journal: %s: Set RGT of %s: Get RGT failed (%d): "
			 "kept for the next start", id, c->id, rc);
		return;
	}
	same = get_int(want, "highest", -1) == now.highest_entry &&
	       get_int(want, "routing", -1) == now.dynamic_routing;
	for (int i = 0; i < 8; i++)
		same &= json_integer_value(json_array_get(ports, i)) ==
			now.egress_port[i];
	if (same) {
		fmd_info(ctx, "journal: %s: Set RGT of %s: entry %d of RGT %d "
			 "is what it was to be: " FMD_DRT_DONE, id, c->id, start,
			 rgt);
		fmd_journal_end(ctx, id, FMD_DRT_DONE);
		return;
	}
	fmd_warn(ctx, "journal: %s: Set RGT of %s: entry %d of RGT %d is not "
		 "what it was to be: " FMD_DRT_FAILED, id, c->id, start, rgt);
	fmd_journal_end(ctx, id, FMD_DRT_FAILED);
}

/*
 * A Configure PID Assignment whose record has no end: sent or not, carried
 * out or not. The switch says which: its targets are read once (Get PID
 * Target List, 5703h), along its path as discovery found it, and the record
 * ends on whether each target of the record has the PID it was to be
 * assigned. A switch that is not this FM's, or that cannot be asked, keeps
 * its record. Nothing is assigned from the record: a target that has no
 * PID is assigned one as any is (fmd_pbr_assign_pids()), with a record of
 * its own.
 */
static void recover_pbr_pids(struct fmd_ctx *ctx, const char *id,
			     const json_t *rec)
{
	const json_t *scope = json_object_get(rec, "scope");
	const json_t *want = json_object_get(scope, "assignments"), *e;
	struct fmd_component *c = find_dev(ctx, rec);
	size_t n = json_array_size(want), i;
	struct fmd_switch *sw;
	bool same = true;
	int rc;

	if (!c || c->type != FMD_COMPONENT_SWITCH) {
		fmd_warn(ctx, "journal: %s: Configure PID Assignment of a "
			 "switch not found: kept for the next start", id);
		return;
	}
	sw = fmd_to_switch(c);
	if (!c->ep || sw->pbr.owner != FMD_PBR_SELF || sw->pbr.incomplete ||
	    sw->pbr.unreachable) {
		fmd_warn(ctx, "journal: %s: Configure PID Assignment of %s: it "
			 "is not read as a PBR switch of this FM, and its "
			 "targets are not: kept for the next start", id, c->id);
		return;
	}
	if (!n) {
		fmd_err(ctx, "journal: %s: Configure PID Assignment of %s: the "
			"record names no target: " FMD_PIDS_FAILED, id, c->id);
		fmd_journal_end(ctx, id, FMD_PIDS_FAILED);
		return;
	}
	rc = fmd_pbr_targets_read(ctx, sw);
	if (rc) {
		fmd_warn(ctx, "journal: %s: Configure PID Assignment of %s: Get "
			 "PID Target List failed (%d): kept for the next start",
			 id, c->id, rc);
		return;
	}
	json_array_foreach(want, i, e) {
		json_int_t pid = json_integer_value(json_array_get(e, 0));
		json_int_t target = json_integer_value(json_array_get(e, 1));
		json_int_t instance = json_integer_value(json_array_get(e, 2));
		bool has = false;

		for (int k = 0; k < sw->pbr.ntargets && !has; k++) {
			const struct fmd_pid_target *t = &sw->pbr.targets[k];

			has = t->target_id == target &&
			      t->instance == instance && t->pid == pid;
		}
		same &= has;
	}
	if (same) {
		fmd_info(ctx, "journal: %s: Configure PID Assignment of %s: its "
			 "%zu target(s) have the PIDs they were to be "
			 "assigned: " FMD_PIDS_DONE, id, c->id, n);
		fmd_journal_end(ctx, id, FMD_PIDS_DONE);
		return;
	}
	fmd_warn(ctx, "journal: %s: Configure PID Assignment of %s: not each "
		 "of its %zu target(s) has the PID it was to be assigned: "
		 FMD_PIDS_FAILED, id, c->id, n);
	fmd_journal_end(ctx, id, FMD_PIDS_FAILED);
}

/*
 * A PID binding task whose record has no end: one of its steps was under
 * way. Both switches say how far it got: the vDSP is read with Get Virtual
 * CXL Switch Info (5200h) and the Downstream ES VCS with Get PID Binding
 * (5705h), each along its switch's path as discovery found it, and the
 * record ends "done" if both show what the task was to make of them,
 * "failed" if neither does, and "partial" if one does (a bind whose second
 * step did not happen, or whose first was not undone): that is warned of,
 * for an operator to bind or unbind again. Nothing is sent from the
 * record, and no task is made again. A switch that is not found, is not
 * read as one of this FM's, or cannot be read keeps the record.
 */
#define PID_DONE	"done"
#define PID_FAILED	"failed"
#define PID_PARTIAL	"partial"

static void recover_pid(struct fmd_ctx *ctx, const char *id, const json_t *rec,
			bool bind)
{
	const json_t *scope = json_object_get(rec, "scope");
	const json_t *jh = json_object_get(scope, "host_es");
	const json_t *jd = json_object_get(scope, "ds_es");
	struct fmd_component *hc = find_dev(ctx, jh), *dc = find_dev(ctx, jd);
	int ds_pid = get_int(scope, "ds_pid", -1);
	int host_pid = get_int(scope, "host_pid", -1);
	bool hes_set, hes_clear, des_set, des_clear, done, none;
	const char *what = bind ? "PID bind" : "PID unbind";
	struct fmd_switch *hes, *des;
	struct fmd_vppb *vppb;
	struct fmd_vcs *vcs, *w;

	if (!hc || hc->type != FMD_COMPONENT_SWITCH || !dc ||
	    dc->type != FMD_COMPONENT_SWITCH) {
		fmd_warn(ctx, "journal: %s: %s of a switch not found: kept for "
			 "the next start", id, what);
		return;
	}
	hes = fmd_to_switch(hc);
	des = fmd_to_switch(dc);
	for (int i = 0; i < 2; i++) {
		struct fmd_switch *sw = i ? des : hes;

		if (sw->pbr.owner != FMD_PBR_SELF || sw->pbr.incomplete ||
		    sw->pbr.unreachable) {
			fmd_warn(ctx, "journal: %s: %s: %s is not read as a PBR "
				 "switch of this FM: kept for the next start",
				 id, what, sw->base.id);
			return;
		}
	}

	/* the vDSP */
	if (hc->ep)
		fmd_vcs_refresh(ctx, hes);
	vcs = fmd_switch_find_vcs(hes, (uint8_t)get_int(jh, "vcs", 0));
	w = fmd_switch_find_vcs(des, (uint8_t)get_int(jd, "vcs", 0));
	if (!vcs || vcs->stale || !w || fmd_pbr_binding_read(ctx, des, w)) {
		fmd_warn(ctx, "journal: %s: %s of vPPB %d of VCS %d of %s and "
			 "VCS %d of %s: they could not be read: kept for the "
			 "next start", id, what, get_int(jh, "vppb", 0),
			 get_int(jh, "vcs", 0), hc->id, get_int(jd, "vcs", 0),
			 dc->id);
		return;
	}
	vppb = fmd_vcs_find_vppb(vcs, (uint8_t)get_int(jh, "vppb", 0));
	hes_set = vppb && vppb->binding_status == FMD_VPPB_BOUND_PBR &&
		  vppb->bound_pbr_id == ds_pid;
	hes_clear = !vppb || vppb->binding_status == FMD_VPPB_UNBOUND;
	des_set = w->pid_binding.pid == host_pid;
	des_clear = w->pid_binding.pid == FMD_PID_NONE;
	done = bind ? hes_set && des_set : hes_clear && des_clear;
	none = bind ? !hes_set && !des_set : !hes_clear && !des_clear;

	if (done) {
		fmd_info(ctx, "journal: %s: %s of vPPB %d of VCS %d of %s and VCS "
			 "%d of %s: both read it done: " PID_DONE, id, what,
			 vppb ? vppb->vppb_id : -1, vcs->vcs_id, hc->id,
			 w->vcs_id, dc->id);
		fmd_journal_end(ctx, id, PID_DONE);
		return;
	}
	if (none) {
		fmd_warn(ctx, "journal: %s: %s of vPPB %d of VCS %d of %s and VCS "
			 "%d of %s: neither reads it done: " PID_FAILED, id,
			 what, get_int(jh, "vppb", 0), vcs->vcs_id, hc->id,
			 w->vcs_id, dc->id);
		fmd_journal_end(ctx, id, PID_FAILED);
		return;
	}
	fmd_warn(ctx, "journal: %s: %s of vPPB %d of VCS %d of %s and VCS %d of "
		 "%s: only the %s reads it done, and the binding is half made: "
		 "bind it again with #Cxl.BindPID, then unbind it if it is not "
		 "wanted: " PID_PARTIAL, id, what, get_int(jh, "vppb", 0),
		 vcs->vcs_id, hc->id, w->vcs_id, dc->id,
		 (bind ? hes_set : hes_clear) ? "vDSP" : "Downstream ES VCS");
	fmd_journal_end(ctx, id, PID_PARTIAL);
}

/*
 * An operation that holds something (a vPPB, a host and Tag) and cannot be
 * made again for lack of memory is not left for the next start while this
 * one takes requests: the same command could be sent a second time. The
 * start is refused instead, with the file as it is.
 */
int fmd_journal_recover(struct fmd_ctx *ctx)
{
	struct fmd_journal *j = ctx->journal;
	const char *id;
	json_t *rec;
	int rc = 0;

	if (!j)
		return 0;
	pthread_rwlock_wrlock(&ctx->fabric_lock);
	json_object_foreach(j->replay, id, rec) {
		const char *kind = get_str(rec, "kind");

		if (rc)
			break;
		fmd_warn(ctx, "journal: operation %s (%s of %s) of an earlier run "
			 "had not ended", id, kind,
			 get_str(json_object_get(rec, "dev"), "id"));
		if (!strcmp(kind, "bind") || !strcmp(kind, "unbind"))
			rc = recover_vppb(ctx, id, rec, !strcmp(kind, "bind"));
		else if (!strcmp(kind, "ld_alloc"))
			recover_ld_alloc(ctx, id, rec);
		else if (!strcmp(kind, "sld_partition"))
			recover_partition(ctx, id, rec);
		else if (!strcmp(kind, "dc_add") || !strcmp(kind, "dc_release"))
			rc = recover_dc(ctx, id, rec, !strcmp(kind, "dc_add"));
		else if (!strcmp(kind, "pbr_claim"))
			recover_pbr_claim(ctx, id, rec);
		else if (!strcmp(kind, "pbr_update_pid"))
			recover_pbr_update_pid(ctx, id, rec);
		else if (!strcmp(kind, "pbr_drt"))
			recover_pbr_drt(ctx, id, rec);
		else if (!strcmp(kind, "pbr_rgt"))
			recover_pbr_rgt(ctx, id, rec);
		else if (!strcmp(kind, "pbr_pids"))
			recover_pbr_pids(ctx, id, rec);
		else if (!strcmp(kind, "pid_bind") || !strcmp(kind, "pid_unbind"))
			recover_pid(ctx, id, rec, !strcmp(kind, "pid_bind"));
		else
			fmd_err(ctx, "journal: %s: an operation of kind \"%s\" "
				"is not known: kept", id, kind);
	}
	json_decref(j->replay);
	j->replay = NULL;
	pthread_rwlock_unlock(&ctx->fabric_lock);
	if (rc)
		return rc;

	fmd_journal_compact(ctx);
	return 0;
}

// SPDX-License-Identifier: LGPL-2.1
/*
 * Kill points (include/killpoint.h), for the executable of the tests only
 * (cxl-fmd-killpoints, tests/meson.build): the daemon's own sources built
 * with FMD_KILL_POINTS, and this file. tests/test_kill_points.py has the
 * daemon die at each point in turn and starts it again.
 *
 * The points passed are counted, in this process, from 1:
 *
 *  CXL_FMD_KILL_AT=N    the process dies at the Nth point, by SIGKILL: no
 *                       handler, no atexit(), no buffer flushed. Unset or
 *                       0: no point kills.
 *  CXL_FMD_KILL_NAME=S  the points counted for CXL_FMD_KILL_AT are those of
 *                       the name S only: the death is at the Nth of them.
 *                       Points are passed by more than one thread, and
 *                       which of two threads passes its next one first is
 *                       not the same from a run to the next; the Nth point
 *                       of a name, all of one thread, is.
 *  CXL_FMD_KILL_LOG=F   each point passed is appended to the file F, "N
 *                       name unsynced=B", in one write(), before a death
 *                       there. B is what the journal's files have that no
 *                       sync covers.
 *  CXL_FMD_KILL_LOSE=1  at the death, what was written and not synced is
 *                       lost: each of the journal's files is cut back to
 *                       the size it had at its last sync.
 *
 * SIGKILL leaves the page cache as it is, so a file has after it all that
 * was written, synced or not: of the states a power failure can leave,
 * that is the one with the most in it. CXL_FMD_KILL_LOSE gives the one
 * with the least, and a "torn" point the one in between, half a write.
 *
 * The journal's files are those a line is written to (the "torn" point
 * before each write is given the descriptor) or fmd_journal_sync is called
 * for. A file is known from the first of the two, by its device and inode
 * and through a descriptor of this file's own, so whatever name it has
 * then or later: journal.tmp is the same file once it is renamed over
 * journal.jsonl, and is cut under that name. What a file has when it is
 * first seen counts as synced: nothing for a journal.tmp, which is made
 * empty, and for journal.jsonl what an earlier run left in it, or what is
 * left of it once a line cut short is cut off. Everything this process
 * writes to either is not synced until fmd_journal_sync says so: a
 * journal.tmp that is never synced is lost whole, an empty file under
 * whichever name it has at the death, and so is a boot record written and
 * not synced. A file that has no name left (the journal.jsonl another was
 * renamed over) is no file of the journal's any more.
 *
 * What CXL_FMD_KILL_LOSE does not lose is a directory entry: a rename
 * whose directory was not synced is not undone (the state before it is
 * that of the point before the rename, with the same file contents), and
 * neither is the making of a file. Nor does it lose part of what was not
 * synced, or anything but the end of a file. At a "torn" point it loses
 * nothing: the death there is with half the line written, and what was
 * not synced before it kept.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "cxl-fmd.h"
#include "killpoint.h"

#define KP_FILES 8

/*
 * A file of the journal's: a descriptor of its own, and the size it had at
 * its last sync, or when it was first seen
 */
static struct {
	dev_t dev;
	ino_t ino;
	int fd;
	off_t synced;
} kp_files[KP_FILES];
static atomic_int kp_nfiles;
static atomic_flag kp_files_lock = ATOMIC_FLAG_INIT;

static atomic_long kp_count;
static atomic_long kp_named;
static long kp_at;
static const char *kp_name;
static int kp_log = -1;
static bool kp_lose;
static _Thread_local bool kp_handled;

/* a spin lock: a point can be passed under any lock of the daemon's */
static void kp_lock(void)
{
	while (atomic_flag_test_and_set(&kp_files_lock))
		;
}

static void kp_unlock(void)
{
	atomic_flag_clear(&kp_files_lock);
}

/*
 * The entry of the file @st is of, made if there is none: with kp_files_lock
 * held. A file with no name left gives its entry up. -1: no room, or no
 * descriptor.
 */
static int kp_file(int fd, const struct stat *st)
{
	int n = atomic_load(&kp_nfiles), i, unused = -1;
	struct stat old;

	for (i = 0; i < n; i++) {
		if (kp_files[i].fd < 0) {
			unused = i;
			continue;
		}
		if (kp_files[i].dev == st->st_dev && kp_files[i].ino == st->st_ino)
			return i;
		if (fstat(kp_files[i].fd, &old) < 0 || !old.st_nlink) {
			close(kp_files[i].fd);
			kp_files[i].fd = -1;
			unused = i;
		}
	}
	if (unused < 0) {
		if (n == KP_FILES)
			return -1;
		unused = n;
	}
	kp_files[unused].fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
	if (kp_files[unused].fd < 0)
		return -1;
	kp_files[unused].dev = st->st_dev;
	kp_files[unused].ino = st->st_ino;
	kp_files[unused].synced = st->st_size;
	if (unused == n)
		atomic_store(&kp_nfiles, n + 1);
	return unused;
}

/* @fd is about to be written to: what it has now was there before */
static void kp_seen(int fd)
{
	struct stat st;

	if (fstat(fd, &st) < 0)
		_exit(98);
	kp_lock();
	if (kp_file(fd, &st) < 0) {
		kp_unlock();
		_exit(98);	/* a test that cannot tell what is synced */
	}
	kp_unlock();
}

static int kp_sync(int fd)
{
	struct stat st;
	int rc = fdatasync(fd), i;

	if (rc < 0)
		return rc;
	if (fstat(fd, &st) < 0)
		_exit(98);
	kp_lock();
	i = kp_file(fd, &st);
	if (i < 0) {
		kp_unlock();
		_exit(98);
	}
	kp_files[i].synced = st.st_size;
	kp_unlock();
	return rc;
}

__attribute__((constructor)) static void kp_init(void)
{
	const char *at = getenv("CXL_FMD_KILL_AT");
	const char *log = getenv("CXL_FMD_KILL_LOG");
	const char *lose = getenv("CXL_FMD_KILL_LOSE");

	kp_at = at ? strtol(at, NULL, 10) : 0;
	kp_name = getenv("CXL_FMD_KILL_NAME");
	if (kp_name && !*kp_name)
		kp_name = NULL;
	kp_lose = lose && *lose && strcmp(lose, "0");
	if (log && *log)
		kp_log = open(log, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
	fmd_journal_sync = kp_sync;
}

/*
 * What the journal's files have past their last sync; @cut: cut back to it.
 * A file is cut through its own descriptor, whatever its name is by now.
 */
static off_t kp_unsynced(bool cut)
{
	struct stat st;
	off_t sum = 0;

	kp_lock();
	for (int i = 0; i < atomic_load(&kp_nfiles); i++) {
		if (kp_files[i].fd < 0 || fstat(kp_files[i].fd, &st) < 0 ||
		    !st.st_nlink || st.st_size <= kp_files[i].synced)
			continue;
		sum += st.st_size - kp_files[i].synced;
		if (cut && ftruncate(kp_files[i].fd, kp_files[i].synced) < 0)
			_exit(98);
	}
	kp_unlock();
	return sum;
}

static void kp_die(void)
{
	if (kp_lose)
		kp_unsynced(true);
	raise(SIGKILL);
	for (;;)
		pause();
}

/* The point @fmt names is passed; whether it is the one to die at */
static bool kp_pass(const char *fmt, va_list ap)
{
	long n = atomic_fetch_add(&kp_count, 1) + 1;
	char name[128], line[192];
	int len;

	vsnprintf(name, sizeof(name), fmt, ap);
	if (kp_log >= 0) {
		len = snprintf(line, sizeof(line), "%ld %s unsynced=%lld\n", n, name,
			       (long long)kp_unsynced(false));
		if (write(kp_log, line, (size_t)len) != len)
			_exit(98);	/* a test that cannot learn the points */
	}
	if (kp_name) {
		if (strcmp(name, kp_name))
			return false;
		n = atomic_fetch_add(&kp_named, 1) + 1;
	}
	return kp_at > 0 && n == kp_at;
}

void fmd_kill_point(const char *fmt, ...)
{
	va_list ap;
	bool die;

	va_start(ap, fmt);
	die = kp_pass(fmt, ap);
	va_end(ap);
	if (die)
		kp_die();
}

void fmd_kill_point_torn(int fd, const void *buf, size_t len, const char *fmt, ...)
{
	va_list ap;
	bool die;

	kp_seen(fd);
	va_start(ap, fmt);
	die = kp_pass(fmt, ap);
	va_end(ap);
	if (!die)
		return;
	/* half of it is in the file, and stays there */
	if (write(fd, buf, len / 2) < 0)
		_exit(98);
	raise(SIGKILL);
	for (;;)
		pause();
}

void fmd_kill_point_handled(const char *name)
{
	kp_handled = true;
	fmd_kill_point("%s", name);
}

void fmd_kill_point_answered(const char *name)
{
	if (!kp_handled)
		return;
	kp_handled = false;
	fmd_kill_point("%s", name);
}

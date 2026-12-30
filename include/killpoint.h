/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * Kill points: where a test has cxl-fmd die
 *
 * A kill point is a step whose interruption leaves a state of its own on
 * the disk or before a client: a record written and not synced, a request
 * carried out and not answered. FMD_KILL_POINT() names one. It is nothing
 * at all unless FMD_KILL_POINTS is defined, which only the executable of
 * the tests is built with (tests/meson.build, tests/killpoint.c, where the
 * environment variables are): the cxl-fmd that is installed has no code,
 * no string and no symbol of this, and no argument of the macros is
 * evaluated there.
 */
#ifndef FMD_KILLPOINT_H
#define FMD_KILLPOINT_H

#ifdef FMD_KILL_POINTS

#include <stddef.h>

void fmd_kill_point(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void fmd_kill_point_torn(int fd, const void *buf, size_t len, const char *fmt, ...)
	__attribute__((format(printf, 4, 5)));
void fmd_kill_point_handled(const char *name);
void fmd_kill_point_answered(const char *name);

/* A point passed: the process dies here if it is the one asked for */
#define FMD_KILL_POINT(...) fmd_kill_point(__VA_ARGS__)
/*
 * A point before @len bytes of @buf are written to @fd: a death here leaves
 * the first half of them written, as a crash in the middle of a write does.
 * It is also where @fd is first known as a file of the journal's: what it
 * has by then is taken as synced, and what is written after it is not until
 * fmd_journal_sync() is called for it (tests/killpoint.c).
 */
#define FMD_KILL_POINT_TORN(fd, buf, len, ...) \
	fmd_kill_point_torn(fd, buf, len, __VA_ARGS__)
/*
 * A request that changes something has been carried out, and its response
 * is not sent yet; and the point after that response was sent, which is
 * one only on the thread and after a request that passed the first
 */
#define FMD_KILL_POINT_HANDLED(name) fmd_kill_point_handled(name)
#define FMD_KILL_POINT_ANSWERED(name) fmd_kill_point_answered(name)

#else

#define FMD_KILL_POINT(...) do { } while (0)
#define FMD_KILL_POINT_TORN(fd, buf, len, ...) do { } while (0)
#define FMD_KILL_POINT_HANDLED(name) do { } while (0)
#define FMD_KILL_POINT_ANSWERED(name) do { } while (0)

#endif

#endif /* FMD_KILLPOINT_H */

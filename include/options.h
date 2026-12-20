/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * CXL Fabric Manager Daemon - the options
 *
 * Each option is one entry of a table (src/options.c), from which the
 * command line is parsed, and each value is checked by one function,
 * fmd_opt_apply(), whatever gave it.
 */

#ifndef FMD_OPTIONS_H
#define FMD_OPTIONS_H

#include <stdbool.h>
#include <stdint.h>

/* Where the lock file is when --lock-file does not say */
#define FMD_LOCK_DIR	"/run/cxl-fmd"
#define FMD_LOCK_NAME	"cxl-fmd.lock"

/*
 * Where the operation journal is when --state-dir does not say: the first
 * directory of $STATE_DIRECTORY (systemd's StateDirectory=), else
 * /var/lib/cxl-fmd, which a host reboot keeps, unlike /run (cxl-fmd's
 * choice). Made by fmd_journal_open() if it is not there.
 */
#define FMD_STATE_DIR	"/var/lib/cxl-fmd"

/* What the options come to; the strings are the struct's own */
struct fmd_opts {
	int port;
	bool mctp, ioctl;
	unsigned int event_poll_sec;
	unsigned int rescan_sec;
	unsigned int http_threads;
	bool allow_mctp_restricted;
	char *lock_path;		/* NULL: the default, or none */
	char *state_dir;		/* NULL: the default, or none */
	bool pbr_manage;
	bool pbr_probe;			/* cleared by --no-pbr */
	uint16_t fm_pid;		/* FMD_PID_NONE if not given */
	uint16_t pid_first, pid_last;
	char *pbr_pids;			/* the range as given, NULL if not */
	unsigned int isl_latency_ns;	/* 0 if not given */
	int verbosity;
	char *mock_path;
	bool check_only;
};

/* The defaults, with nothing given */
void fmd_opts_init(struct fmd_opts *o);
void fmd_opts_free(struct fmd_opts *o);

/*
 * The value @arg (NULL for an option that takes none) of the option @id
 * into @o, or -1, with the reason on stderr, if it is not one that option
 * takes.
 */
int fmd_opt_apply(struct fmd_opts *o, int id, const char *arg);

/*
 * The options of @argv into @o, and the checks across them. 0 to go on,
 * 1 to exit with status 0 (--help, --version), -1 to exit with status 1:
 * the reason is on stderr.
 */
int fmd_opts_parse(struct fmd_opts *o, int argc, char **argv);

#endif /* FMD_OPTIONS_H */

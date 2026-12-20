/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * CXL Fabric Manager Daemon - the options
 *
 * One table names every option. The command line is parsed from it, and
 * fmd_opt_apply() checks each value and keeps it.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>
#include <limits.h>

#include "config.h"
#include "cxl-fmd.h"
#include "options.h"

/* Long options with no short one */
enum {
	OPT_ALLOW_MCTP_RESTRICTED = 256,
	OPT_LOCK_FILE,
	OPT_STATE_DIR,
	OPT_PBR_MANAGE,
	OPT_FM_PID,
	OPT_PBR_PIDS,
	OPT_NO_PBR,
	OPT_PBR_ISL_LATENCY_NS,
};

static const struct fmd_opt {
	const char *name;
	int has_arg;		/* no_argument or required_argument */
	int id;			/* the short option, or OPT_* */
} fmd_opt_table[] = {
	{ "port",			required_argument, 'p' },
	{ "mock",			required_argument, 'M' },
	{ "check",			no_argument,	   'c' },
	{ "threads",			required_argument, 'N' },
	{ "rescan",			required_argument, 'r' },
	{ "mctp",			no_argument,	   'm' },
	{ "ioctl",			no_argument,	   'i' },
	{ "event-poll",			required_argument, 'e' },
	{ "allow-mctp-restricted",	no_argument,	   OPT_ALLOW_MCTP_RESTRICTED },
	{ "lock-file",			required_argument, OPT_LOCK_FILE },
	{ "state-dir",			required_argument, OPT_STATE_DIR },
	{ "pbr-manage",			no_argument,	   OPT_PBR_MANAGE },
	{ "fm-pid",			required_argument, OPT_FM_PID },
	{ "pbr-pids",			required_argument, OPT_PBR_PIDS },
	{ "no-pbr",			no_argument,	   OPT_NO_PBR },
	{ "pbr-isl-latency-ns",		required_argument, OPT_PBR_ISL_LATENCY_NS },
	{ "verbose",			no_argument,	   'v' },
	{ "help",			no_argument,	   'h' },
	{ "version",			no_argument,	   'V' },
};

#define FMD_NOPTS (sizeof(fmd_opt_table) / sizeof(fmd_opt_table[0]))

/*
 * getopt_long()'s view of the table: @longopts (FMD_NOPTS + 1 entries) and
 * @shortopts (3 * FMD_NOPTS + 1 characters at most)
 */
static void opt_getopt_tables(struct option *longopts, char *shortopts)
{
	char *s = shortopts;

	for (size_t i = 0; i < FMD_NOPTS; i++) {
		const struct fmd_opt *t = &fmd_opt_table[i];

		longopts[i] = (struct option){ t->name, t->has_arg, NULL, t->id };
		if (t->id < 256) {
			*s++ = (char)t->id;
			if (t->has_arg == required_argument)
				*s++ = ':';
		}
	}
	longopts[FMD_NOPTS] = (struct option){ NULL, 0, NULL, 0 };
	*s = '\0';
}

static void print_usage(const char *prog)
{
	printf("Usage: %s [OPTIONS]\n"
	       "\n"
	       "CXL Fabric Manager Daemon - Redfish API server for CXL devices\n"
	       "\n"
	       "Options:\n"
	       "  -p, --port PORT       HTTP port (default: %d)\n"
	       "  -M, --mock FILE       Use mock topology from JSON file\n"
	       "  -c, --check           Check the topology is a valid CXL fabric and exit\n"
	       "  -m, --mctp            Enable MCTP device scanning\n"
	       "  -i, --ioctl           Enable ioctl device scanning\n"
	       "  -e, --event-poll SECS Read the event logs every SECS seconds\n"
	       "                        (default: %d, 0 disables)\n"
	       "  -r, --rescan SECS     Look for new devices every SECS seconds\n"
	       "                        (default: %d, 0 disables)\n"
	       "  -N, --threads N       Serve requests on N threads, 1 to %d\n"
	       "                        (default: %d). Requests that only read\n"
	       "                        run together; a change runs alone.\n"
	       "      --allow-mctp-restricted\n"
	       "                        Send Set Partition Info, Scan Media and the\n"
	       "                        security commands as MCTP messages, tunnelled\n"
	       "                        ones too. Only when no host drives the devices:\n"
	       "                        CXL r4.0 Table 8-308 note 4. Refused (409)\n"
	       "                        without it.\n"
	       "      --lock-file PATH  Exit if another cxl-fmd holds PATH, else hold\n"
	       "                        it (default: cxl-fmd.lock in $RUNTIME_DIRECTORY,\n"
	       "                        or in %s; none with --mock)\n"
	       "      --state-dir DIR   Keep the operation journal in DIR, so that\n"
	       "                        operations under way survive a restart\n"
	       "                        (default: $STATE_DIRECTORY, or %s;\n"
	       "                        none with --mock unless given)\n"
	       "      --pbr-manage      Manage PBR switches: register as their primary\n"
	       "                        FM, which cannot be undone (CXL r4.0 Table\n"
	       "                        8-304), and write to them. Without it they are\n"
	       "                        only read. Needs --fm-pid, but for --mock;\n"
	       "                        ignored with --check. The UUID registered is\n"
	       "                        drawn once and kept in fm-uuid of the state\n"
	       "                        directory.\n"
	       "      --fm-pid PID      The PID of this Fabric Manager, 0x000 to 0xffe\n"
	       "                        (decimal, or hexadecimal after 0x)\n"
	       "      --pbr-pids FIRST-LAST\n"
	       "                        Assign PIDs of FIRST to LAST only (default:\n"
	       "                        0x%03x-0x%03x); the range cannot hold the FM PID\n"
	       "      --no-pbr          Send no PBR command at all, not even to see\n"
	       "                        whether a switch is a PBR switch\n"
	       "      --pbr-isl-latency-ns N\n"
	       "                        The latency of an Inter-Switch Link, 1 to\n"
	       "                        1000000 ns, for the latency of a PID binding\n"
	       "                        that is not given\n"
	       "  -v, --verbose         Log debug messages too\n"
	       "  -h, --help            Show this help\n"
	       "  -V, --version         Show version\n"
	       "\n"
	       "Mock Mode:\n"
	       "  When --mock is specified, cxl-fmd uses simulated devices from\n"
	       "  the JSON topology file instead of scanning for real hardware.\n"
	       "  This is useful for testing and development.\n"
	       "\n",
	       prog, FMD_DEFAULT_PORT, FMD_DEFAULT_EVENT_POLL_SEC,
	       FMD_DEFAULT_RESCAN_SEC,
	       FMD_MAX_HTTP_THREADS, FMD_DEFAULT_HTTP_THREADS, FMD_LOCK_DIR,
	       FMD_STATE_DIR, FMD_PBR_PID_FIRST, FMD_PBR_PID_LAST);
}

static void print_version(void)
{
	printf("%s version %s\n", FMD_NAME, FMD_VERSION);
}

void fmd_opts_init(struct fmd_opts *o)
{
	*o = (struct fmd_opts){
		.port = FMD_DEFAULT_PORT,
		.event_poll_sec = FMD_DEFAULT_EVENT_POLL_SEC,
		.rescan_sec = FMD_DEFAULT_RESCAN_SEC,
		.http_threads = FMD_DEFAULT_HTTP_THREADS,
		.pbr_probe = true,
		.fm_pid = FMD_PID_NONE,
		.pid_first = FMD_PBR_PID_FIRST,
		.pid_last = FMD_PBR_PID_LAST,
	};
}

void fmd_opts_free(struct fmd_opts *o)
{
	free(o->lock_path);
	free(o->state_dir);
	free(o->pbr_pids);
	free(o->mock_path);
	o->lock_path = o->state_dir = o->pbr_pids = o->mock_path = NULL;
}

/* *@field set to a copy of @str, in place of what it held */
static int set_string(char **field, const char *str)
{
	char *copy = strdup(str);

	if (!copy) {
		fprintf(stderr, "cxl-fmd: out of memory\n");
		return -1;
	}
	free(*field);
	*field = copy;
	return 0;
}

/* Whether @str is a whole decimal number from @min to @max, into @val */
static bool parse_long(const char *str, long min, long max, long *val)
{
	char *endptr;

	*val = strtol(str, &endptr, 10);
	return endptr != str && *endptr == '\0' && *val >= min && *val <= max;
}

/*
 * Whether the @len characters at @str are a PID that can be assigned, into
 * @pid: a whole number, decimal, or hexadecimal after "0x", of 12 bits and
 * not FFFh, which is reserved (CXL r4.0 Section 7.7.6.5) and which a PBR
 * component refuses to be assigned or to register an FM by ("Attempting to
 * register or assign a PID of FFFh shall result in an Invalid Input failure
 * return code", Section 8.2.10.8.2).
 */
static bool parse_pid(const char *str, size_t len, uint16_t *pid)
{
	bool hex = len > 2 && str[0] == '0' && (str[1] == 'x' || str[1] == 'X');
	unsigned int val = 0;

	if (!len)
		return false;
	for (size_t i = hex ? 2 : 0; i < len; i++) {
		char c = str[i];
		unsigned int d;

		if (c >= '0' && c <= '9')
			d = (unsigned int)(c - '0');
		else if (hex && c >= 'a' && c <= 'f')
			d = (unsigned int)(c - 'a') + 10;
		else if (hex && c >= 'A' && c <= 'F')
			d = (unsigned int)(c - 'A') + 10;
		else
			return false;
		val = val * (hex ? 16 : 10) + d;
		if (val >= FMD_PID_NONE)
			return false;
	}
	*pid = (uint16_t)val;
	return true;
}

/* Whether @str is FIRST-LAST, two such PIDs with FIRST not above LAST */
static bool parse_pid_range(const char *str, uint16_t *first, uint16_t *last)
{
	const char *dash = strchr(str, '-');

	return dash && parse_pid(str, (size_t)(dash - str), first) &&
	       parse_pid(dash + 1, strlen(dash + 1), last) && *first <= *last;
}

int fmd_opt_apply(struct fmd_opts *o, int id, const char *arg)
{
	uint16_t first, last;
	long val;

	switch (id) {
	case 'p':
		if (!parse_long(arg, 1, 65535, &val)) {
			fprintf(stderr, "Invalid port: %s\n", arg);
			return -1;
		}
		o->port = (int)val;
		break;
	case 'M':
		return set_string(&o->mock_path, arg);
	case 'c':
		o->check_only = true;
		break;
	case 'r':
		if (!parse_long(arg, 0, 86400, &val)) {
			fprintf(stderr, "Invalid re-scan interval: %s\n", arg);
			return -1;
		}
		o->rescan_sec = (unsigned int)val;
		break;
	case 'N':
		if (!parse_long(arg, 1, FMD_MAX_HTTP_THREADS, &val)) {
			fprintf(stderr, "Invalid number of threads: %s "
				"(1 to %d)\n", arg, FMD_MAX_HTTP_THREADS);
			return -1;
		}
		o->http_threads = (unsigned int)val;
		break;
	case 'm':
		o->mctp = true;
		break;
	case 'i':
		o->ioctl = true;
		break;
	case 'e':
		if (!parse_long(arg, 0, LONG_MAX, &val)) {
			fprintf(stderr, "Invalid event poll interval: %s\n", arg);
			return -1;
		}
		o->event_poll_sec = (unsigned int)val;
		break;
	case OPT_ALLOW_MCTP_RESTRICTED:
		o->allow_mctp_restricted = true;
		break;
	case OPT_LOCK_FILE:
		if (!*arg) {
			fprintf(stderr, "Invalid lock file: an empty path\n");
			return -1;
		}
		return set_string(&o->lock_path, arg);
	case OPT_STATE_DIR:
		if (!*arg) {
			fprintf(stderr, "Invalid state directory: an empty path\n");
			return -1;
		}
		return set_string(&o->state_dir, arg);
	case OPT_PBR_MANAGE:
		o->pbr_manage = true;
		break;
	case OPT_FM_PID:
		if (!parse_pid(arg, strlen(arg), &o->fm_pid)) {
			fprintf(stderr, "Invalid FM PID: %s (0x000 to 0xffe; "
				"0xfff is reserved)\n", arg);
			return -1;
		}
		break;
	case OPT_PBR_PIDS:
		if (!parse_pid_range(arg, &first, &last)) {
			fprintf(stderr, "Invalid PID range: %s (FIRST-LAST, "
				"each 0x000 to 0xffe)\n", arg);
			return -1;
		}
		o->pid_first = first;
		o->pid_last = last;
		return set_string(&o->pbr_pids, arg);
	case OPT_NO_PBR:
		o->pbr_probe = false;
		break;
	case OPT_PBR_ISL_LATENCY_NS:
		if (!parse_long(arg, 1, 1000000, &val)) {
			fprintf(stderr, "Invalid ISL latency: %s (1 to "
				"1000000 ns)\n", arg);
			return -1;
		}
		o->isl_latency_ns = (unsigned int)val;
		break;
	case 'v':
		o->verbosity++;
		break;
	default:
		return -1;
	}
	return 0;
}

/* The checks across options, once all are in */
static int fmd_opts_finish(struct fmd_opts *o)
{
	/* Default to MCTP if no transport specified */
	if (!o->mctp && !o->ioctl)
		o->mctp = true;

	/*
	 * The PBR options, before anything is done. The PIDs of --pbr-pids
	 * are for cxl-fmd to assign to components, and the FM's own is not
	 * one of them; of the default range it is only left out.
	 */
	if (o->pbr_manage && !o->pbr_probe) {
		fprintf(stderr, "cxl-fmd: --pbr-manage and --no-pbr cannot both "
			"be given\n");
		return -1;
	}
	if (o->pbr_pids && o->fm_pid >= o->pid_first &&
	    o->fm_pid <= o->pid_last) {
		fprintf(stderr, "cxl-fmd: --pbr-pids %s holds the FM PID 0x%03x\n",
			o->pbr_pids, o->fm_pid);
		return -1;
	}
	/*
	 * A Fabric Manager registers by its PID (CXL r4.0 Table 8-304), so
	 * it cannot manage without one. A mock topology says what its FM is
	 * itself, and --check manages nothing (main()).
	 */
	if (o->pbr_manage && !o->check_only && !o->mock_path &&
	    o->fm_pid == FMD_PID_NONE) {
		fprintf(stderr, "cxl-fmd: --pbr-manage needs --fm-pid PID\n");
		return -1;
	}
	return 0;
}

int fmd_opts_parse(struct fmd_opts *o, int argc, char **argv)
{
	struct option longopts[FMD_NOPTS + 1];
	char shortopts[3 * FMD_NOPTS + 1];
	int opt;

	opt_getopt_tables(longopts, shortopts);

	while ((opt = getopt_long(argc, argv, shortopts, longopts, NULL)) != -1) {
		switch (opt) {
		case 'h':
			print_usage(argv[0]);
			return 1;
		case 'V':
			print_version();
			return 1;
		case '?':
		case ':':
			print_usage(argv[0]);
			return -1;
		default:
			if (fmd_opt_apply(o, opt, optarg) < 0)
				return -1;
		}
	}
	return fmd_opts_finish(o);
}

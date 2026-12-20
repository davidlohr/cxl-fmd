/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * CXL Fabric Manager Daemon - the options
 *
 * One table names every option. The command line is parsed from it, the
 * configuration file takes the settings it marks, by the same names, and
 * fmd_opt_apply() checks each value and keeps it, whichever gave it.
 *
 * The configuration file is read first, and the command line after it,
 * so that the command line wins: getopt_long() goes over the command line
 * twice, the first time only for the file to read.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>
#include <limits.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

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

/* What a setting of the configuration file is in JSON */
enum fmd_opt_kind {
	FMD_OPT_FLAG,		/* true or false */
	FMD_OPT_NUMBER,		/* an integer, or a string as on the command line */
	FMD_OPT_STRING,		/* a string */
};

static const struct fmd_opt {
	const char *name;
	int has_arg;		/* no_argument or required_argument */
	int id;			/* the short option, or OPT_* */
	bool in_file;		/* a setting of the configuration file */
	enum fmd_opt_kind kind;
} fmd_opt_table[] = {
	{ "port",		required_argument, 'p', true, FMD_OPT_NUMBER },
	/*
	 * Not in the file: a fake fabric served from /etc is a hazard, and
	 * --mock decides whether the default file is read at all
	 */
	{ "mock",		required_argument, 'M', false, FMD_OPT_STRING },
	{ "check",		no_argument,	   'c', false, FMD_OPT_FLAG },
	{ "config",		required_argument, 'C', false, FMD_OPT_STRING },
	{ "threads",		required_argument, 'N', true, FMD_OPT_NUMBER },
	{ "rescan",		required_argument, 'r', true, FMD_OPT_NUMBER },
	{ "mctp",		no_argument,	   'm', true, FMD_OPT_FLAG },
	{ "ioctl",		no_argument,	   'i', true, FMD_OPT_FLAG },
	{ "event-poll",		required_argument, 'e', true, FMD_OPT_NUMBER },
	{ "allow-mctp-restricted", no_argument,	   OPT_ALLOW_MCTP_RESTRICTED,
	  true, FMD_OPT_FLAG },
	{ "lock-file",		required_argument, OPT_LOCK_FILE,
	  true, FMD_OPT_STRING },
	{ "state-dir",		required_argument, OPT_STATE_DIR,
	  true, FMD_OPT_STRING },
	{ "pbr-manage",		no_argument,	   OPT_PBR_MANAGE,
	  true, FMD_OPT_FLAG },
	{ "fm-pid",		required_argument, OPT_FM_PID,
	  true, FMD_OPT_NUMBER },
	{ "pbr-pids",		required_argument, OPT_PBR_PIDS,
	  true, FMD_OPT_STRING },
	{ "no-pbr",		no_argument,	   OPT_NO_PBR, true, FMD_OPT_FLAG },
	{ "pbr-isl-latency-ns",	required_argument, OPT_PBR_ISL_LATENCY_NS,
	  true, FMD_OPT_NUMBER },
	{ "verbose",		no_argument,	   'v', true, FMD_OPT_FLAG },
	{ "help",		no_argument,	   'h', false, FMD_OPT_FLAG },
	{ "version",		no_argument,	   'V', false, FMD_OPT_FLAG },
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
	       "  -C, --config FILE     Read the settings of the JSON file FILE, which\n"
	       "                        the command line overrides (default:\n"
	       "                        %s; none with --mock)\n"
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
	       prog, FMD_DEFAULT_PORT, FMD_CONFIG_PATH, FMD_DEFAULT_EVENT_POLL_SEC,
	       FMD_DEFAULT_RESCAN_SEC,
	       FMD_MAX_HTTP_THREADS, FMD_DEFAULT_HTTP_THREADS, FMD_LOCK_DIR,
	       FMD_STATE_DIR, FMD_PBR_PID_FIRST, FMD_PBR_PID_LAST);
}

static void print_version(void)
{
	printf("%s version %s\n", FMD_NAME, FMD_VERSION);
}

const char *fmd_config_default = FMD_CONFIG_PATH;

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
	free(o->config_path);
	o->lock_path = o->state_dir = o->pbr_pids = o->mock_path = NULL;
	o->config_path = NULL;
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

/*
 * Why a value is refused: as it is on the command line, after
 * "cxl-fmd: FILE: \"key\": " for one of the configuration file (@where)
 */
__attribute__((format(printf, 2, 3)))
static void opt_error(const char *where, const char *fmt, ...)
{
	va_list ap;

	if (where)
		fprintf(stderr, "cxl-fmd: %s", where);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
}

/*
 * A path of the configuration file is absolute: relative to the working
 * directory, it would mean nothing for a file in /etc (a service's is /)
 */
static int opt_path(char **field, const char *what, const char *arg,
		    const char *where)
{
	if (!*arg) {
		opt_error(where, "Invalid %s: an empty path\n", what);
		return -1;
	}
	if (where && *arg != '/') {
		opt_error(where, "an absolute path is expected\n");
		return -1;
	}
	return set_string(field, arg);
}

/*
 * Whether @str is a whole decimal number from @min to @max, into @val. One
 * a long cannot hold is not taken as the long it is clamped to.
 */
static bool parse_long(const char *str, long min, long max, long *val)
{
	char *endptr;

	errno = 0;
	*val = strtol(str, &endptr, 10);
	return endptr != str && *endptr == '\0' && errno != ERANGE &&
	       *val >= min && *val <= max;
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

int fmd_opt_apply(struct fmd_opts *o, int id, const char *arg,
		  const char *where)
{
	uint16_t first, last;
	long val;

	switch (id) {
	case 'p':
		if (!parse_long(arg, 1, 65535, &val)) {
			opt_error(where, "Invalid port: %s\n", arg);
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
		if (!parse_long(arg, 0, FMD_MAX_INTERVAL_SEC, &val)) {
			opt_error(where, "Invalid re-scan interval: %s\n", arg);
			return -1;
		}
		o->rescan_sec = (unsigned int)val;
		break;
	case 'N':
		if (!parse_long(arg, 1, FMD_MAX_HTTP_THREADS, &val)) {
			opt_error(where, "Invalid number of threads: %s "
				"(1 to %d)\n", arg, FMD_MAX_HTTP_THREADS);
			return -1;
		}
		o->http_threads = (unsigned int)val;
		break;
	case 'm':
	case 'i':
		/*
		 * The transports of the command line replace those of the
		 * configuration file, rather than being added to them
		 */
		if (!where && !o->transport_cli) {
			o->mctp = o->ioctl = false;
			o->transport_cli = true;
		}
		if (id == 'm')
			o->mctp = true;
		else
			o->ioctl = true;
		break;
	case 'e':
		if (!parse_long(arg, 0, FMD_MAX_INTERVAL_SEC, &val)) {
			opt_error(where, "Invalid event poll interval: %s\n", arg);
			return -1;
		}
		o->event_poll_sec = (unsigned int)val;
		break;
	case OPT_ALLOW_MCTP_RESTRICTED:
		o->allow_mctp_restricted = true;
		break;
	case OPT_LOCK_FILE:
		return opt_path(&o->lock_path, "lock file", arg, where);
	case OPT_STATE_DIR:
		return opt_path(&o->state_dir, "state directory", arg, where);
	case OPT_PBR_MANAGE:
		o->pbr_manage = true;
		break;
	case OPT_FM_PID:
		if (!parse_pid(arg, strlen(arg), &o->fm_pid)) {
			opt_error(where, "Invalid FM PID: %s (0x000 to 0xffe; "
				"0xfff is reserved)\n", arg);
			return -1;
		}
		break;
	case OPT_PBR_PIDS:
		if (!parse_pid_range(arg, &first, &last)) {
			opt_error(where, "Invalid PID range: %s (FIRST-LAST, "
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
			opt_error(where, "Invalid ISL latency: %s (1 to "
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

/* The entry of the table whose long option is @name, or NULL */
static const struct fmd_opt *opt_by_name(const char *name)
{
	for (size_t i = 0; i < FMD_NOPTS; i++) {
		if (!strcmp(fmd_opt_table[i].name, name))
			return &fmd_opt_table[i];
	}
	return NULL;
}

/*
 * One setting, @key: @value, of the configuration file @path. The value
 * is given to fmd_opt_apply() as the command line's would be: a string as
 * it is, an integer written in decimal (so one out of range is refused by
 * the same check), and true as the flag given. false is a flag not given.
 */
static int config_setting(struct fmd_opts *o, const char *path,
			  const char *key, json_t *value)
{
	const struct fmd_opt *t = opt_by_name(key);
	char where[PATH_MAX + 128];
	char num[32];
	const char *arg;

	if (!t) {
		fprintf(stderr, "cxl-fmd: %s: \"%s\" is not a setting\n",
			path, key);
		return -1;
	}
	if (!t->in_file) {
		fprintf(stderr, "cxl-fmd: %s: \"%s\" is not a setting: it is a "
			"command-line option only\n", path, key);
		return -1;
	}
	snprintf(where, sizeof(where), "%s: \"%s\": ", path, key);

	switch (t->kind) {
	case FMD_OPT_FLAG:
		if (!json_is_boolean(value)) {
			opt_error(where, "true or false is expected\n");
			return -1;
		}
		return json_is_true(value) ?
			fmd_opt_apply(o, t->id, NULL, where) : 0;
	case FMD_OPT_NUMBER:
		if (json_is_integer(value)) {
			snprintf(num, sizeof(num), "%" JSON_INTEGER_FORMAT,
				 json_integer_value(value));
			arg = num;
		} else if (json_is_string(value)) {
			arg = json_string_value(value);
		} else {
			opt_error(where, "a number is expected\n");
			return -1;
		}
		break;
	case FMD_OPT_STRING:
	default:
		if (!json_is_string(value)) {
			opt_error(where, "a string is expected\n");
			return -1;
		}
		arg = json_string_value(value);
		break;
	}
	return fmd_opt_apply(o, t->id, arg, where);
}

int fmd_config_apply(struct fmd_opts *o, json_t *root, const char *path)
{
	const char *key;
	json_t *value;

	if (!json_is_object(root)) {
		fprintf(stderr, "cxl-fmd: %s: the configuration is a JSON "
			"object of settings\n", path);
		return -1;
	}
	/* every one, even one the command line overrides: --check says so */
	json_object_foreach(root, key, value) {
		if (config_setting(o, path, key, value) < 0)
			return -1;
	}
	return 0;
}

int fmd_config_load(struct fmd_opts *o, const char *path, bool explicit_)
{
	struct stat st, fst;
	json_error_t err;
	json_t *root;
	int fd, rc;

	/*
	 * Not a regular file is refused before it is opened: opening a
	 * device can be enough to act on it (a watchdog, a tape, a tty).
	 */
	if (stat(path, &st) < 0) {
		if (errno == ENOENT && !explicit_)
			return 0;
		fprintf(stderr, "cxl-fmd: cannot open the configuration file "
			"%s: %s\n", path, strerror(errno));
		return -1;
	}
	if (!S_ISREG(st.st_mode)) {
		fprintf(stderr, "cxl-fmd: %s: not a regular file\n", path);
		return -1;
	}
	/* not blocking on a FIFO that took the file's place since */
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) {
		fprintf(stderr, "cxl-fmd: cannot open the configuration file "
			"%s: %s\n", path, strerror(errno));
		return -1;
	}
	/*
	 * What is checked is what is read: the file open, whatever a link
	 * to it is, and the one looked at above. The file can turn on
	 * --pbr-manage, which cannot be undone, and names the lock file,
	 * which is truncated as the user cxl-fmd runs as: one that another
	 * user can write would let that user empty any file root can. So,
	 * as sshd's StrictModes, only root or that user may own it, and
	 * only its owner write it.
	 */
	if (fstat(fd, &fst) < 0) {
		fprintf(stderr, "cxl-fmd: %s: %s\n", path, strerror(errno));
		close(fd);
		return -1;
	}
	if (fst.st_dev != st.st_dev || fst.st_ino != st.st_ino) {
		fprintf(stderr, "cxl-fmd: %s: replaced while it was opened\n",
			path);
		close(fd);
		return -1;
	}
	st = fst;
	if (st.st_uid != 0 && st.st_uid != geteuid()) {
		fprintf(stderr, "cxl-fmd: %s: owned by uid %u, not by root or "
			"the user cxl-fmd runs as\n", path, (unsigned int)st.st_uid);
		close(fd);
		return -1;
	}
	if (st.st_mode & (S_IWGRP | S_IWOTH)) {
		fprintf(stderr, "cxl-fmd: %s: refused: writable by group or "
			"others\n", path);
		close(fd);
		return -1;
	}

	/* any value, so that one that is not an object is said to be none */
	root = json_loadfd(fd, JSON_REJECT_DUPLICATES | JSON_DECODE_ANY, &err);
	close(fd);
	if (!root) {
		fprintf(stderr, "cxl-fmd: %s:%d:%d: %s\n", path, err.line,
			err.column, err.text);
		return -1;
	}
	rc = fmd_config_apply(o, root, path);
	json_decref(root);
	if (rc < 0)
		return -1;
	return set_string(&o->config_path, path);
}

/* The checks across options, once all are in */
static int fmd_opts_finish(struct fmd_opts *o)
{
	/*
	 * Where an option was given matters only to the operator: these
	 * name the options, which are the settings' names too, and the
	 * file, if one was read, so that it is looked at as well.
	 */
	char from[PATH_MAX + 32] = "";

	if (o->config_path)
		snprintf(from, sizeof(from), " (configuration: %s)",
			 o->config_path);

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
			"be given%s\n", from);
		return -1;
	}
	if (o->pbr_pids && o->fm_pid >= o->pid_first &&
	    o->fm_pid <= o->pid_last) {
		fprintf(stderr, "cxl-fmd: --pbr-pids %s holds the FM PID "
			"0x%03x%s\n", o->pbr_pids, o->fm_pid, from);
		return -1;
	}
	/*
	 * A Fabric Manager registers by its PID (CXL r4.0 Table 8-304), so
	 * it cannot manage without one. A mock topology says what its FM is
	 * itself, and --check manages nothing (main()).
	 */
	if (o->pbr_manage && !o->check_only && !o->mock_path &&
	    o->fm_pid == FMD_PID_NONE) {
		fprintf(stderr, "cxl-fmd: --pbr-manage needs --fm-pid PID%s\n",
			from);
		return -1;
	}
	return 0;
}

int fmd_opts_parse(struct fmd_opts *o, int argc, char **argv)
{
	struct option longopts[FMD_NOPTS + 1];
	char shortopts[3 * FMD_NOPTS + 1];
	const char *config = NULL;
	bool mock = false, info = false;
	int opt;

	opt_getopt_tables(longopts, shortopts);

	/*
	 * First, only which file to read: the one --config names, else the
	 * default, but not with --mock (as with the lock file and the
	 * state directory, a host's is kept out of test suites), and none
	 * for --help or --version, which a broken file must not stop. What
	 * is wrong with the command line is said the second time.
	 */
	opterr = 0;
	optind = 0;
	while ((opt = getopt_long(argc, argv, shortopts, longopts, NULL)) != -1) {
		if (opt == 'C')
			config = optarg;
		else if (opt == 'M')
			mock = true;
		else if (opt == 'h' || opt == 'V')
			info = true;
	}
	if (!info) {
		if (config && fmd_config_load(o, config, true) < 0)
			return -1;
		if (!config && !mock &&
		    fmd_config_load(o, fmd_config_default, false) < 0)
			return -1;
	}

	/* Then the command line, over what the file gave */
	opterr = 1;
	optind = 0;
	while ((opt = getopt_long(argc, argv, shortopts, longopts, NULL)) != -1) {
		switch (opt) {
		case 'h':
			print_usage(argv[0]);
			return 1;
		case 'V':
			print_version();
			return 1;
		case 'C':
			break;		/* read already */
		case '?':
		case ':':
			print_usage(argv[0]);
			return -1;
		default:
			if (fmd_opt_apply(o, opt, optarg, NULL) < 0)
				return -1;
		}
	}
	/* no operand is taken: one left over is not ignored */
	if (optind < argc) {
		fprintf(stderr, "cxl-fmd: unexpected argument: %s\n",
			argv[optind]);
		print_usage(argv[0]);
		return -1;
	}
	return fmd_opts_finish(o);
}

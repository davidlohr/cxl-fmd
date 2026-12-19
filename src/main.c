/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * CXL Fabric Manager Daemon - Main Entry Point
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <stdatomic.h>
#include <getopt.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/file.h>
#include <sys/stat.h>

#include "config.h"
#include "cxl-fmd.h"
#include "mock.h"

/*
 * Set by signal handlers, read by the main loop. A signal is taken by any
 * thread that does not block it, an HTTP server thread as well, so these
 * are atomics, which are lock-free and safe in a handler, rather than
 * volatile sig_atomic_t, which is only for a handler on the same thread.
 */
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "a signal handler needs lock-free atomics");
static atomic_int g_running = 1;

/* SIGUSR1 in mock mode: pull out the next device of the topology's list */
static atomic_uint g_unplug;

static void unplug_handler(int sig)
{
	(void)sig;
	atomic_fetch_add(&g_unplug, 1);
}

/* SIGUSR2 in mock mode: make the next bind or unbind of the "external" list */
static atomic_uint g_external;

static void external_handler(int sig)
{
	(void)sig;
	atomic_fetch_add(&g_external, 1);
}

static void signal_handler(int sig)
{
	(void)sig;
	atomic_store(&g_running, 0);
}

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

/*
 * The first directory of $@env, a list separated by colons as systemd sets
 * it, else @def
 */
static void systemd_dir(char *path, size_t len, const char *env,
			const char *def)
{
	const char *dirs = getenv(env);

	if (dirs && *dirs)
		snprintf(path, len, "%.*s", (int)strcspn(dirs, ":"), dirs);
	else
		snprintf(path, len, "%s", def);
}

static void state_default_path(char *path, size_t len)
{
	systemd_dir(path, len, "STATE_DIRECTORY", FMD_STATE_DIR);
}

/*
 * The lock file's path when none is given: in the first directory of
 * $RUNTIME_DIRECTORY (systemd's RuntimeDirectory=, a list separated by
 * colons), else in /run/cxl-fmd. The directory is made if it is not there.
 */
static int lock_default_path(char *path, size_t len)
{
	char dir[PATH_MAX];

	systemd_dir(dir, sizeof(dir), "RUNTIME_DIRECTORY", FMD_LOCK_DIR);

	if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
		fprintf(stderr, "cxl-fmd: cannot create %s for the lock file: %s; "
			"give --lock-file PATH\n", dir, strerror(errno));
		return -1;
	}
	if ((size_t)snprintf(path, len, "%s/%s", dir, FMD_LOCK_NAME) >= len) {
		fprintf(stderr, "cxl-fmd: lock file path too long: %s/%s\n",
			dir, FMD_LOCK_NAME);
		return -1;
	}
	return 0;
}

/*
 * One cxl-fmd on a host drives the devices: a second would act on what
 * the first does, and unbind what it bound. Each takes an exclusive flock
 * on the lock file and keeps it until it exits; the file holds the PID of
 * the one that has it. It is never removed: one that was could be locked
 * again by a third, while the second still holds the old one.
 *
 * This fences one host only. Another host, or another Fabric Manager,
 * driving the same switch is not seen (see Known Gaps in Redfish-API.md).
 */
static int lock_take(const char *path)
{
	char holder[32] = "";
	ssize_t n;
	int fd;

	fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
	if (fd < 0) {
		fprintf(stderr, "cxl-fmd: cannot open the lock file %s: %s; "
			"give --lock-file PATH\n", path, strerror(errno));
		return -1;
	}
	if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
		int err = errno;

		if (err != EWOULDBLOCK) {
			fprintf(stderr, "cxl-fmd: cannot lock %s: %s\n", path,
				strerror(err));
			close(fd);
			return -1;
		}
		n = pread(fd, holder, sizeof(holder) - 1, 0);
		holder[n > 0 ? n : 0] = '\0';
		holder[strcspn(holder, "\n")] = '\0';
		fprintf(stderr, "cxl-fmd: another cxl-fmd%s%s%s holds the lock "
			"file %s: it drives these devices already\n",
			*holder ? " (PID " : "", holder, *holder ? ")" : "", path);
		close(fd);
		return -1;
	}

	n = snprintf(holder, sizeof(holder), "%d\n", (int)getpid());
	if (ftruncate(fd, 0) < 0 || pwrite(fd, holder, n, 0) != n)
		fprintf(stderr, "cxl-fmd: could not write the PID to %s: %s\n",
			path, strerror(errno));
	return fd;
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

struct fmd_ctx *fmd_ctx_new(void)
{
	struct fmd_ctx *ctx;
	pthread_rwlockattr_t attr;

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx)
		return NULL;

	/* Defaults */
	ctx->config.port = FMD_DEFAULT_PORT;
	ctx->config.scan_mctp = true;
	ctx->config.scan_ioctl = false;
	ctx->config.fm_pid = FMD_PID_NONE;
	ctx->config.pid_first = FMD_PBR_PID_FIRST;
	ctx->config.pid_last = FMD_PBR_PID_LAST;
	ctx->config.pbr_probe = true;
	ctx->log_level = FMD_LOG_INFO;
	ctx->notify_sd[0] = ctx->notify_sd[1] = -1;
	pthread_mutex_init(&ctx->dcd_lock, NULL);
	pthread_rwlockattr_init(&attr);
	pthread_rwlockattr_setkind_np(&attr,
		PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
	pthread_rwlock_init(&ctx->fabric_lock, &attr);
	pthread_rwlockattr_destroy(&attr);

	/* Initialize topology */
	if (fmd_topology_init(&ctx->topology) < 0) {
		free(ctx);
		return NULL;
	}

	/* Create libcxlmi context */
	ctx->cxlmi = cxlmi_new_ctx(stderr, LOG_WARNING);
	if (!ctx->cxlmi) {
		fmd_topology_cleanup(&ctx->topology);
		free(ctx);
		return NULL;
	}

	return ctx;
}

void fmd_ctx_free(struct fmd_ctx *ctx)
{
	if (!ctx)
		return;

	fmd_redfish_stop(ctx);
	fmd_events_cleanup(ctx);

	/* what is under way is not ended: the next start looks at it */
	fmd_tasks_free(ctx);
	fmd_journal_close(ctx);
	free(ctx->known_eps);
	free(ctx->retry_eps);
	fmd_pbr_cleanup(ctx);
	free(ctx->ioctl_eps);
	for (int i = 0; i < ctx->nioctl_nodes; i++)
		free(ctx->ioctl_nodes[i].sysfs_dir);
	free(ctx->ioctl_nodes);

	fmd_binding_state_free(ctx);

	fmd_topology_cleanup(&ctx->topology);
	pthread_mutex_destroy(&ctx->dcd_lock);
	pthread_rwlock_destroy(&ctx->fabric_lock);

	if (ctx->mock_fabric)
		fmd_mock_free(ctx->mock_fabric);

	if (ctx->config.mock_topology_path)
		free(ctx->config.mock_topology_path);
	free(ctx->config.state_dir);

	if (ctx->cxlmi)
		cxlmi_free_ctx(ctx->cxlmi);

	free(ctx);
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

int main(int argc, char *argv[])
{
	struct fmd_ctx *ctx = NULL;
	int ret = EXIT_FAILURE;
	int opt;

	static const struct option long_opts[] = {
		{"port",    required_argument, NULL, 'p'},
		{"mock",    required_argument, NULL, 'M'},
		{"check",   no_argument,       NULL, 'c'},
		{"threads", required_argument, NULL, 'N'},
		{"rescan",  required_argument, NULL, 'r'},
		{"mctp",    no_argument,       NULL, 'm'},
		{"ioctl",   no_argument,       NULL, 'i'},
		{"event-poll", required_argument, NULL, 'e'},
		{"allow-mctp-restricted", no_argument, NULL, OPT_ALLOW_MCTP_RESTRICTED},
		{"lock-file", required_argument, NULL, OPT_LOCK_FILE},
		{"state-dir", required_argument, NULL, OPT_STATE_DIR},
		{"pbr-manage", no_argument,     NULL, OPT_PBR_MANAGE},
		{"fm-pid",  required_argument, NULL, OPT_FM_PID},
		{"pbr-pids", required_argument, NULL, OPT_PBR_PIDS},
		{"no-pbr",  no_argument,       NULL, OPT_NO_PBR},
		{"pbr-isl-latency-ns", required_argument, NULL,
		 OPT_PBR_ISL_LATENCY_NS},
		{"verbose", no_argument,       NULL, 'v'},
		{"help",    no_argument,       NULL, 'h'},
		{"version", no_argument,       NULL, 'V'},
		{NULL, 0, NULL, 0}
	};

	int verbosity = 0;
	int port = FMD_DEFAULT_PORT;
	bool use_mctp = false;
	bool use_ioctl = false;
	bool transport_specified = false;
	unsigned int event_poll_sec = FMD_DEFAULT_EVENT_POLL_SEC;
	unsigned int http_threads = FMD_DEFAULT_HTTP_THREADS;
	unsigned int rescan_sec = FMD_DEFAULT_RESCAN_SEC;
	const char *mock_path = NULL;
	bool check_only = false;
	bool allow_mctp_restricted = false;
	const char *lock_path = NULL;
	char lock_default[PATH_MAX];
	const char *state_dir = NULL;
	char state_default[PATH_MAX];
	bool pbr_manage = false;
	bool pbr_probe = true;
	uint16_t fm_pid = FMD_PID_NONE;
	uint16_t pid_first = FMD_PBR_PID_FIRST;
	uint16_t pid_last = FMD_PBR_PID_LAST;
	const char *pbr_pids = NULL;
	unsigned int isl_latency_ns = 0;
	int lock_fd = -1;
	int invalid;
	long val;

	while ((opt = getopt_long(argc, argv, "p:M:cN:r:mie:vhV", long_opts, NULL)) != -1) {
		switch (opt) {
		case 'p':
			if (!parse_long(optarg, 1, 65535, &val)) {
				fprintf(stderr, "Invalid port: %s\n", optarg);
				return EXIT_FAILURE;
			}
			port = (int)val;
			break;
		case 'M':
			mock_path = optarg;
			break;
		case 'c':
			check_only = true;
			break;
		case 'r':
			if (!parse_long(optarg, 0, 86400, &val)) {
				fprintf(stderr, "Invalid re-scan interval: %s\n", optarg);
				return EXIT_FAILURE;
			}
			rescan_sec = (unsigned int)val;
			break;
		case 'N':
			if (!parse_long(optarg, 1, FMD_MAX_HTTP_THREADS, &val)) {
				fprintf(stderr, "Invalid number of threads: %s "
					"(1 to %d)\n", optarg, FMD_MAX_HTTP_THREADS);
				return EXIT_FAILURE;
			}
			http_threads = (unsigned int)val;
			break;
		case 'm':
			use_mctp = true;
			transport_specified = true;
			break;
		case 'i':
			use_ioctl = true;
			transport_specified = true;
			break;
		case 'e':
			if (!parse_long(optarg, 0, LONG_MAX, &val)) {
				fprintf(stderr, "Invalid event poll interval: %s\n", optarg);
				return EXIT_FAILURE;
			}
			event_poll_sec = (unsigned int)val;
			break;
		case OPT_ALLOW_MCTP_RESTRICTED:
			allow_mctp_restricted = true;
			break;
		case OPT_LOCK_FILE:
			if (!*optarg) {
				fprintf(stderr, "Invalid lock file: an empty path\n");
				return EXIT_FAILURE;
			}
			lock_path = optarg;
			break;
		case OPT_STATE_DIR:
			if (!*optarg) {
				fprintf(stderr, "Invalid state directory: an empty path\n");
				return EXIT_FAILURE;
			}
			state_dir = optarg;
			break;
		case OPT_PBR_MANAGE:
			pbr_manage = true;
			break;
		case OPT_FM_PID:
			if (!parse_pid(optarg, strlen(optarg), &fm_pid)) {
				fprintf(stderr, "Invalid FM PID: %s (0x000 to 0xffe; "
					"0xfff is reserved)\n", optarg);
				return EXIT_FAILURE;
			}
			break;
		case OPT_PBR_PIDS:
			if (!parse_pid_range(optarg, &pid_first, &pid_last)) {
				fprintf(stderr, "Invalid PID range: %s (FIRST-LAST, "
					"each 0x000 to 0xffe)\n", optarg);
				return EXIT_FAILURE;
			}
			pbr_pids = optarg;
			break;
		case OPT_NO_PBR:
			pbr_probe = false;
			break;
		case OPT_PBR_ISL_LATENCY_NS:
			if (!parse_long(optarg, 1, 1000000, &val)) {
				fprintf(stderr, "Invalid ISL latency: %s (1 to "
					"1000000 ns)\n", optarg);
				return EXIT_FAILURE;
			}
			isl_latency_ns = (unsigned int)val;
			break;
		case 'v':
			verbosity++;
			break;
		case 'h':
			print_usage(argv[0]);
			return EXIT_SUCCESS;
		case 'V':
			print_version();
			return EXIT_SUCCESS;
		default:
			print_usage(argv[0]);
			return EXIT_FAILURE;
		}
	}

	/* Default to MCTP if no transport specified */
	if (!transport_specified)
		use_mctp = true;

	/*
	 * The PBR options, before anything is done. The PIDs of --pbr-pids
	 * are for cxl-fmd to assign to components, and the FM's own is not
	 * one of them; of the default range it is only left out.
	 */
	if (pbr_manage && !pbr_probe) {
		fprintf(stderr, "cxl-fmd: --pbr-manage and --no-pbr cannot both "
			"be given\n");
		return EXIT_FAILURE;
	}
	if (pbr_pids && fm_pid >= pid_first && fm_pid <= pid_last) {
		fprintf(stderr, "cxl-fmd: --pbr-pids %s holds the FM PID 0x%03x\n",
			pbr_pids, fm_pid);
		return EXIT_FAILURE;
	}
	/*
	 * A Fabric Manager registers by its PID (CXL r4.0 Table 8-304), so
	 * it cannot manage without one. A mock topology says what its FM is
	 * itself, and --check manages nothing (below).
	 */
	if (pbr_manage && !check_only && !mock_path && fm_pid == FMD_PID_NONE) {
		fprintf(stderr, "cxl-fmd: --pbr-manage needs --fm-pid PID\n");
		return EXIT_FAILURE;
	}

	/*
	 * Before anything is sent to a device, discovery included (and so
	 * with --check too). A mock topology drives no device, so it takes
	 * no lock unless one is named: test suites run many at once.
	 */
	if (!lock_path && !mock_path) {
		if (lock_default_path(lock_default, sizeof(lock_default)) < 0)
			return EXIT_FAILURE;
		lock_path = lock_default;
	}
	if (lock_path) {
		lock_fd = lock_take(lock_path);
		if (lock_fd < 0)
			return EXIT_FAILURE;
	}

	/* Create context */
	ctx = fmd_ctx_new();
	if (!ctx) {
		fprintf(stderr, "Failed to create context\n");
		goto out;
	}

	ctx->config.port = port;
	ctx->config.scan_mctp = use_mctp;
	ctx->config.scan_ioctl = use_ioctl;
	ctx->config.allow_mctp_restricted = allow_mctp_restricted;
	ctx->config.event_poll_sec = event_poll_sec;
	ctx->config.http_threads = http_threads;
	ctx->config.rescan_sec = rescan_sec;
	ctx->config.mock_topology_path = mock_path ? strdup(mock_path) : NULL;
	/* --check changes nothing, so it manages nothing */
	ctx->config.pbr_manage = pbr_manage && !check_only;
	ctx->config.pbr_probe = pbr_probe;
	ctx->config.fm_pid = fm_pid;
	ctx->config.pbr_isl_latency_ns = isl_latency_ns;
	ctx->config.pid_first = pid_first;
	ctx->config.pid_last = pid_last;

	if (verbosity >= 1)
		ctx->log_level = FMD_LOG_DEBUG;

	/* Setup signal handlers */
	signal(SIGINT, signal_handler);
	signal(SIGTERM, signal_handler);
	signal(SIGPIPE, SIG_IGN);

	fmd_info(ctx, "%s version %s starting", FMD_NAME, FMD_VERSION);
	if (lock_path)
		fmd_info(ctx, "holding the lock file %s", lock_path);
	if (allow_mctp_restricted)
		fmd_warn(ctx, "--allow-mctp-restricted: Set Partition Info, Scan "
			 "Media and the security commands are sent as MCTP "
			 "messages; no host may be driving these devices "
			 "(CXL r4.0 Table 8-308 note 4)");
	if (pbr_manage && check_only)
		fmd_warn(ctx, "--pbr-manage is ignored with --check: nothing "
			 "is registered with or written to");
	/* what the options come to */
	fmd_dbg(ctx, "PBR switches: %s", !ctx->config.pbr_probe ?
		"not looked for (--no-pbr)" : ctx->config.pbr_manage ?
		"managed (--pbr-manage)" : "only observed");

	/*
	 * The journal, before anything is sent: it is locked, so that two
	 * cxl-fmd cannot share it, and what it holds of an earlier run is
	 * read. A mock topology keeps none unless one is named; --check
	 * changes nothing, and keeps none.
	 */
	if (!state_dir && !mock_path) {
		state_default_path(state_default, sizeof(state_default));
		state_dir = state_default;
	}
	if (state_dir && !check_only) {
		ctx->config.state_dir = strdup(state_dir);
		if (fmd_journal_open(ctx, state_dir) < 0) {
			fmd_err(ctx, "Cannot use the operation journal in %s",
				state_dir);
			goto out;
		}
		/*
		 * The FM UUID, in the same directory and under the journal's
		 * lock: read if it is there, whatever the options, so that
		 * switches registered by an earlier run are known as this
		 * FM's; drawn only to manage. --check has no state directory,
		 * and draws none.
		 */
		if (fmd_fm_identity_load(ctx, state_dir,
					 ctx->config.pbr_manage) < 0) {
			fmd_err(ctx, "Cannot use the FM UUID in %s", state_dir);
			goto out;
		}
	}

	/* Load mock topology or discover real devices */
	if (mock_path) {
		fmd_info(ctx, "Running in MOCK mode");
		if (fmd_mock_load(ctx, mock_path) < 0) {
			fmd_err(ctx, "Failed to load mock topology");
			goto out;
		}
		fmd_info(ctx, "Mock discovery: %d device(s) already in topology",
			 ctx->topology.root->device_count);
	} else {
		fmd_info(ctx, "Discovering CXL devices...");
		if (fmd_discover(ctx) < 0) {
			fmd_err(ctx, "Discovery failed");
			goto out;
		}
	}

	fmd_info(ctx, "Discovered %d CXL device(s)",
		 ctx->topology.root ? ctx->topology.root->device_count : 0);

	/*
	 * A mock topology that could not be a CXL fabric is refused: nothing
	 * learnt from it would hold on a real one. A discovered topology is
	 * what the hardware said, so there it is only reported.
	 */
	invalid = fmd_topology_validate(ctx);
	if (invalid && mock_path) {
		fmd_err(ctx, "%s is not a valid CXL topology: %d error(s)",
			mock_path, invalid);
		goto out;
	}
	if (invalid)
		fmd_warn(ctx, "the discovered topology breaks %d rule(s) "
			 "of the CXL specification", invalid);
	if (check_only) {
		if (!invalid)
			printf("%s: valid\n", mock_path ? mock_path : "topology");
		ret = invalid ? EXIT_FAILURE : EXIT_SUCCESS;
		goto out;
	}

	/*
	 * What the journal holds of an earlier run is made again on what
	 * discovery found, before any request is taken
	 */
	fmd_journal_recover(ctx);

	if (!mock_path && use_mctp)
		fmd_events_init(ctx);

	/*
	 * Read the event logs once now: a log that already has records when
	 * notifications are enabled sends none until it has been emptied, and
	 * the timer, if there is one, is not due for an interval.
	 */
	if (!mock_path) {
		fmd_dcd_poll_events(ctx);
		fmd_switch_events_poll(ctx);
	}

	/* Start Redfish server */
	if (fmd_redfish_start(ctx) < 0) {
		fmd_err(ctx, "Failed to start Redfish server");
		goto out;
	}

	fmd_info(ctx, "Redfish API available at http://localhost:%d/redfish/v1",
		 ctx->config.port);

	/*
	 * Main loop: drain the DC event log on a timer and on notification,
	 * and follow the binds and unbinds the switches have under way, more
	 * often while there are any.
	 */
	if (mock_path) {
		signal(SIGUSR1, unplug_handler);
		signal(SIGUSR2, external_handler);
	}

	while (atomic_load(&g_running)) {
		static unsigned int unplugged, externals;

		fmd_events_poll(ctx, fmd_tasks_running(ctx) ? 100 : 1000);
		fmd_tasks_poll(ctx);

		for (; unplugged != atomic_load(&g_unplug); unplugged++) {
			if (fmd_mock_unplug_next(ctx) < 0)
				fmd_warn(ctx, "mock: there is no device left to unplug");
		}
		for (; externals != atomic_load(&g_external); externals++) {
			if (fmd_mock_external_next(ctx) < 0)
				fmd_warn(ctx, "mock: there is no external bind or "
					 "unbind left");
		}
	}

	fmd_info(ctx, "Shutting down...");
	ret = EXIT_SUCCESS;

out:
	fmd_ctx_free(ctx);
	/* closing it lets the lock go; the file stays */
	if (lock_fd >= 0)
		close(lock_fd);
	return ret;
}

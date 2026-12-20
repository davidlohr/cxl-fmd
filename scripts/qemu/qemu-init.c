// SPDX-License-Identifier: LGPL-2.1
/*
 * Minimal init for QEMU CXL Redfish testing
 *
 * It brings the devices up, starts cxl-fmd and waits. The tests run on the
 * host, against the guest's port 8080 forwarded by QEMU: the guest only says
 * when cxl-fmd is ready (CXL_FMD_READY), and when told to stop on its second
 * serial port, stops it and says how it exited (CXL_FMD_STATUS=n). Told to
 * restart there instead, it stops cxl-fmd (CXL_FMD_RESTART_STATUS=n),
 * starts it again with the same state directory, and says when it is ready
 * (CXL_FMD_RESTARTED).
 *
 * Supports two modes:
 * - ioctl mode (default): cxl-fmd reaches the devices through /dev/cxl/memX
 * - MCTP mode (MCTP_TEST defined): cxl-fmd reaches them by MCTP over I2C,
 *   or over USB with cxlfmd_test.mctp_usb=<number of endpoints>
 *
 * With cxlfmd_test.pbr_manage=1, cxl-fmd manages the PBR switches it finds
 * (--pbr-manage), as the Fabric Manager of PID PBR_FM_PID.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <termios.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <linux/reboot.h>
#include <net/if.h>
#include <sys/ioctl.h>

#define CXL_DEV_PATH "/dev/cxl"
#define CXL_FMD_BIN "/bin/cxl-fmd"
#define MAX_WAIT_SECS 30
#define REDFISH_PORT 8080
#define CMDLINE_PATH "/proc/cmdline"
/* the host's control channel: the second serial port */
#define CONTROL_TTY "/dev/ttyS1"
/* QEMU's user network forwards the host port to this address */
#define GUEST_ADDR "10.0.2.15"
#define GUEST_MASK "255.255.255.0"
/* how long cxl-fmd has to exit after SIGTERM, as the pytest fixture allows */
#define STOP_WAIT_SECS 10

static int verbose = 0;
static pid_t fmd_pid = 0;
/* cxl-fmd's wait status, once it has exited */
static int fmd_status = 0;
/* the number of /dev/cxl/mem devices the host started (ioctl mode) */
static int expected_devices = 1;

#ifdef MCTP_TEST
static int mctp_mode = 0;
static int mctp_net = 11;
static int mctp_local_eid = 50;
static int switch_eid = 8;
static int type3_1_eid = 9;
static int type3_2_eid = 10;
static int switch_i2c_addr = 0x4;
static int type3_1_i2c_addr = 0x5;
static int type3_2_i2c_addr = 0x6;
/* MCTP over USB: the number of endpoints, one per interface; 0 for I2C */
static int mctp_usb = 0;
static int pbr_manage = 0;
#define PBR_FM_PID "0x001"
#endif

static int mount_filesystems(void)
{
	if (mount("proc", "/proc", "proc", 0, NULL) < 0 ||
	    mount("sysfs", "/sys", "sysfs", 0, NULL) < 0 ||
	    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) < 0 ||
	    mount("tmpfs", "/tmp", "tmpfs", 0, NULL) < 0) {
		perror("mount");
		return -1;
	}
	return 0;
}

static int set_addr(int fd, const char *ifname, unsigned long req, const char *addr)
{
	struct ifreq ifr;
	struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;

	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);
	sin->sin_family = AF_INET;
	if (inet_pton(AF_INET, addr, &sin->sin_addr) != 1)
		return -1;
	return ioctl(fd, req, &ifr);
}

static int link_up(int fd, const char *ifname)
{
	struct ifreq ifr;

	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);
	if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0)
		return -1;
	ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
	return ioctl(fd, SIOCSIFFLAGS, &ifr);
}

/*
 * Loopback, and the first Ethernet interface at the address QEMU's user
 * network forwards the host's port to. An MCTP interface has no ARP type of
 * Ethernet (1), and is left to the MCTP setup.
 */
static int setup_network(void)
{
	char path[300], type[16];
	struct dirent *entry;
	int fd, rc = -1;
	DIR *dir;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("socket");
		return -1;
	}
	if (link_up(fd, "lo") < 0)
		perror("lo");

	dir = opendir("/sys/class/net");
	while (dir && (entry = readdir(dir)) != NULL) {
		FILE *f;

		if (entry->d_name[0] == '.' || strcmp(entry->d_name, "lo") == 0)
			continue;
		snprintf(path, sizeof(path), "/sys/class/net/%s/type", entry->d_name);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (!fgets(type, sizeof(type), f) || atoi(type) != 1) {
			fclose(f);
			continue;
		}
		fclose(f);

		if (set_addr(fd, entry->d_name, SIOCSIFADDR, GUEST_ADDR) < 0 ||
		    set_addr(fd, entry->d_name, SIOCSIFNETMASK, GUEST_MASK) < 0 ||
		    link_up(fd, entry->d_name) < 0) {
			perror(entry->d_name);
			break;
		}
		printf("Network: %s at %s\n", entry->d_name, GUEST_ADDR);
		rc = 0;
		break;
	}
	if (dir)
		closedir(dir);
	close(fd);
	if (rc < 0)
		printf("No Ethernet interface (is CONFIG_VIRTIO_NET built in?)\n");
	return rc;
}

static int parse_int_param(const char *buf, const char *param, int min, int max)
{
	const char *p = strstr(buf, param);
	char *endptr;
	long val;

	if (!p)
		return -1;

	p += strlen(param);
	errno = 0;
	val = strtol(p, &endptr, 0);

	if (errno != 0 || endptr == p || val < min || val > max)
		return -1;

	return (int)val;
}

static void parse_cmdline(void)
{
	FILE *f;
	char buf[2048];
	int val;

	f = fopen(CMDLINE_PATH, "r");
	if (!f)
		return;

	if (fgets(buf, sizeof(buf), f)) {
		if (strstr(buf, "cxlfmd_test.verbose=1"))
			verbose = 1;
		if ((val = parse_int_param(buf, "cxlfmd_test.devices=", 1, 64)) > 0)
			expected_devices = val;
#ifdef MCTP_TEST
		if (strstr(buf, "cxlfmd_test.mctp=1"))
			mctp_mode = 1;
		if ((val = parse_int_param(buf, "cxlfmd_test.mctp_net=", 1, 255)) > 0)
			mctp_net = val;
		if ((val = parse_int_param(buf, "cxlfmd_test.switch_eid=", 1, 254)) > 0)
			switch_eid = val;
		if ((val = parse_int_param(buf, "cxlfmd_test.type3_1_eid=", 1, 254)) > 0)
			type3_1_eid = val;
		if ((val = parse_int_param(buf, "cxlfmd_test.type3_2_eid=", 1, 254)) > 0)
			type3_2_eid = val;
		if ((val = parse_int_param(buf, "cxlfmd_test.switch_i2c_addr=", 0x01, 0x7F)) > 0)
			switch_i2c_addr = val;
		if ((val = parse_int_param(buf, "cxlfmd_test.type3_1_i2c_addr=", 0x01, 0x7F)) > 0)
			type3_1_i2c_addr = val;
		if ((val = parse_int_param(buf, "cxlfmd_test.type3_2_i2c_addr=", 0x01, 0x7F)) > 0)
			type3_2_i2c_addr = val;
		if ((val = parse_int_param(buf, "cxlfmd_test.mctp_usb=", 1, 64)) > 0)
			mctp_usb = val;
		if (strstr(buf, "cxlfmd_test.pbr_manage=1"))
			pbr_manage = 1;
#endif
	}
	fclose(f);
}

/*
 * Wait for every memory device the host started: cxl-fmd discovers once, at
 * start, and one that probes late would be missing from it.
 */
static int wait_for_cxl_devices(void)
{
	DIR *dir;
	struct dirent *entry;
	int count = 0;

	printf("Waiting for %d CXL device(s)...\n", expected_devices);

	for (int i = 0; i < MAX_WAIT_SECS * 10; i++) {
		dir = opendir(CXL_DEV_PATH);
		if (dir) {
			count = 0;
			while ((entry = readdir(dir)) != NULL) {
				if (strncmp(entry->d_name, "mem", 3) == 0)
					count++;
			}
			closedir(dir);
			if (count >= expected_devices) {
				printf("Found %d CXL device(s)\n", count);
				return count;
			}
		}
		usleep(100000);
	}
	printf("Found %d CXL device(s) of %d\n", count, expected_devices);
	return 0;
}

#ifdef MCTP_TEST
static int run_cmd_quiet(const char *cmd)
{
	pid_t pid;
	int status;

	pid = fork();
	if (pid < 0)
		return -1;

	if (pid == 0) {
		execl("/bin/sh", "sh", "-c", cmd, NULL);
		_exit(127);
	}

	waitpid(pid, &status, 0);
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int run_cmd(const char *cmd)
{
	if (verbose)
		printf("Running: %s\n", cmd);
	return run_cmd_quiet(cmd);
}

static int wait_for_mctp_i2c(void)
{
	struct stat st;

	printf("Waiting for MCTP I2C device...\n");

	for (int i = 0; i < MAX_WAIT_SECS * 10; i++) {
		DIR *dir = opendir("/sys/bus/mctp/devices");
		if (dir) {
			struct dirent *entry;
			while ((entry = readdir(dir)) != NULL) {
				if (strncmp(entry->d_name, "mctpi2c", 7) == 0) {
					closedir(dir);
					printf("Found MCTP device: %s\n", entry->d_name);
					usleep(500000);
					return 0;
				}
			}
			closedir(dir);
		}

		if (stat("/sys/class/net/mctpi2c0", &st) == 0) {
			printf("Found MCTP network interface: mctpi2c0\n");
			usleep(500000);
			return 0;
		}

		usleep(100000);
	}

	printf("Timeout waiting for MCTP I2C device\n");
	return -1;
}

static int assign_mctp_endpoint(int i2c_addr, int expected_eid)
{
	char cmd[512];
	int rc;

	snprintf(cmd, sizeof(cmd),
		 "busctl call au.com.codeconstruct.MCTP1 "
		 "/au/com/codeconstruct/mctp1/interfaces/mctpi2c0 "
		 "au.com.codeconstruct.MCTP.BusOwner1 "
		 "AssignEndpoint ay 1 0x%x",
		 i2c_addr);

	rc = run_cmd(cmd);
	if (rc != 0) {
		printf("Warning: Failed to assign EID to I2C addr 0x%x\n", i2c_addr);
		return rc;
	}

	printf("Assigned EID to device at I2C addr 0x%x (expected EID %d)\n",
	       i2c_addr, expected_eid);
	return 0;
}

/* the names of the MCTP-over-USB interfaces, mctpusb0 and on */
static int mctp_usb_links(char names[][IFNAMSIZ], int max)
{
	struct dirent *entry;
	int n = 0;
	DIR *dir;

	dir = opendir("/sys/class/net");
	while (dir && (entry = readdir(dir)) != NULL && n < max) {
		if (strncmp(entry->d_name, "mctpusb", 7) == 0 &&
		    strlen(entry->d_name) < IFNAMSIZ)
			strcpy(names[n++], entry->d_name);
	}
	if (dir)
		closedir(dir);
	return n;
}

/* every MCTP-over-USB interface: the USB devices are enumerated late */
static int wait_for_mctp_usb(void)
{
	char names[64][IFNAMSIZ];
	int n = 0;

	printf("Waiting for %d MCTP-over-USB interface(s)...\n", mctp_usb);
	for (int i = 0; i < MAX_WAIT_SECS * 10; i++) {
		n = mctp_usb_links(names, 64);
		if (n >= mctp_usb) {
			printf("Found %d MCTP-over-USB interface(s)\n", n);
			return 0;
		}
		usleep(100000);
	}
	printf("Found %d MCTP-over-USB interface(s) of %d\n", n, mctp_usb);
	return -1;
}

/*
 * Each MCTP-over-USB interface up, with a local EID of its own, and its
 * endpoint set up by mctpd, which assigns it an EID: USB has no physical
 * address to give it.
 */
static void setup_mctp_usb_links(int up)
{
	char names[64][IFNAMSIZ], cmd[512];
	int n = mctp_usb_links(names, 64);

	for (int i = 0; i < n; i++) {
		if (up) {
			snprintf(cmd, sizeof(cmd), "mctp link set %s up", names[i]);
			if (run_cmd(cmd) != 0)
				printf("Warning: Failed to bring up %s\n", names[i]);
			snprintf(cmd, sizeof(cmd), "mctp addr add %d dev %s",
				 mctp_local_eid + i, names[i]);
			if (run_cmd(cmd) != 0)
				printf("Warning: Failed to set a local EID on %s\n",
				       names[i]);
			continue;
		}
		snprintf(cmd, sizeof(cmd),
			 "busctl call au.com.codeconstruct.MCTP1 "
			 "/au/com/codeconstruct/mctp1/interfaces/%.*s "
			 "au.com.codeconstruct.MCTP.BusOwner1 "
			 "SetupEndpoint ay 0", IFNAMSIZ - 1, names[i]);
		/* a device may not answer the first query after its link is up */
		for (int try = 0; try < 5; try++) {
			if (run_cmd(cmd) == 0) {
				printf("Set up the endpoint on %s\n", names[i]);
				break;
			}
			printf("Warning: SetupEndpoint on %s failed%s\n", names[i],
			       try < 4 ? ", retrying" : "");
			sleep(1);
		}
	}
}

static void setup_mctp_network(void)
{
	char cmd[512];
	int rc;

	printf("Setting up MCTP network...\n");

	if (mctp_usb) {
		setup_mctp_usb_links(1);
		sleep(1);
		goto daemons;
	}

	/* Bring up the MCTP I2C link */
	rc = run_cmd("mctp link set mctpi2c0 up 2>/dev/null || "
		     "ip link set mctpi2c0 up 2>/dev/null");
	if (rc != 0)
		printf("Warning: Failed to bring up mctpi2c0\n");

	/* Set local EID */
	snprintf(cmd, sizeof(cmd), "mctp addr add %d dev mctpi2c0", mctp_local_eid);
	rc = run_cmd(cmd);
	if (rc != 0)
		printf("Warning: Failed to set local EID\n");

	/* Set network ID */
	snprintf(cmd, sizeof(cmd), "mctp link set mctpi2c0 net %d", mctp_net);
	rc = run_cmd(cmd);
	if (rc != 0)
		printf("Warning: Failed to set MCTP network ID\n");

daemons:
	/* Create directories for dbus and mctpd */
	mkdir("/run", 0755);
	mkdir("/run/dbus", 0755);
	mkdir("/var", 0755);
	mkdir("/var/run", 0755);
	mkdir("/var/lib", 0755);
	mkdir("/var/lib/dbus", 0755);

	/* Create machine-id for dbus */
	FILE *mid = fopen("/var/lib/dbus/machine-id", "w");
	if (mid) {
		fprintf(mid, "00000000000000000000000000000001\n");
		fclose(mid);
	}
	mkdir("/etc", 0755);
	mid = fopen("/etc/machine-id", "w");
	if (mid) {
		fprintf(mid, "00000000000000000000000000000001\n");
		fclose(mid);
	}

	if (verbose) {
		printf("\nMCTP Link Configuration:\n");
		run_cmd("mctp link 2>/dev/null || ip -d link show mctpi2c0 2>/dev/null");
		run_cmd("mctp addr 2>/dev/null");
	}

	/* Start dbus-daemon */
	if (access("/bin/dbus-daemon", X_OK) == 0) {
		printf("Starting dbus-daemon...\n");
		rc = run_cmd("dbus-daemon --system --fork --print-pid");
		if (rc != 0) {
			printf("Warning: Failed to start dbus-daemon (rc=%d)\n", rc);
			run_cmd("dbus-daemon --system --fork --print-address 2>&1 || true");
		}
		usleep(500000);
	}

	/* Start mctpd */
	if (access("/bin/mctpd", X_OK) == 0) {
		printf("Starting mctpd...\n");
		pid_t pid = fork();
		if (pid < 0) {
			printf("Warning: Failed to fork for mctpd\n");
		} else if (pid == 0) {
			setsid();
			execl("/bin/mctpd", "mctpd", "-v", NULL);
			_exit(127);
		} else {
			sleep(3);

			if (verbose) {
				printf("Checking D-Bus services...\n");
				run_cmd("busctl list 2>&1 | head -20 || true");
			}

			printf("Assigning MCTP endpoints...\n");
			if (mctp_usb) {
				setup_mctp_usb_links(0);
				goto assigned;
			}
			assign_mctp_endpoint(switch_i2c_addr, switch_eid);
			usleep(500000);
			assign_mctp_endpoint(type3_1_i2c_addr, type3_1_eid);
			usleep(500000);
			assign_mctp_endpoint(type3_2_i2c_addr, type3_2_eid);
assigned:
			;
		}
	} else {
		printf("Warning: mctpd not found\n");
	}

	if (verbose) {
		printf("\nFinal MCTP Configuration:\n");
		run_cmd("mctp link 2>/dev/null");
		run_cmd("mctp addr 2>/dev/null");
		run_cmd("mctp route 2>/dev/null");
	}
}
#endif /* MCTP_TEST */

static int start_cxl_fmd(void)
{
	printf("Starting cxl-fmd...\n");

	/* where cxl-fmd makes /run/cxl-fmd for its lock file */
	mkdir("/run", 0755);
	/* and /var/lib/cxl-fmd for its operation journal, by default */
	mkdir("/var", 0755);
	mkdir("/var/lib", 0755);

	fmd_pid = fork();
	if (fmd_pid < 0) {
		perror("fork");
		return -1;
	}

	if (fmd_pid == 0) {
		/* Child: exec cxl-fmd */
		setenv("LD_LIBRARY_PATH", "/lib:/lib64", 1);
#ifdef MCTP_TEST
		if (mctp_mode) {
			const char *argv[8];
			int argc = 0;

			argv[argc++] = "cxl-fmd";
			argv[argc++] = "-m";
			if (pbr_manage) {
				argv[argc++] = "--pbr-manage";
				argv[argc++] = "--fm-pid";
				argv[argc++] = PBR_FM_PID;
			}
			if (verbose)
				argv[argc++] = "-v";
			argv[argc] = NULL;
			execv(CXL_FMD_BIN, (char *const *)argv);
		} else
#endif
		{
			if (verbose)
				execl(CXL_FMD_BIN, "cxl-fmd", "-i", "-v", NULL);
			else
				execl(CXL_FMD_BIN, "cxl-fmd", "-i", NULL);
		}
		perror("execl cxl-fmd");
		_exit(127);
	}

	return 0;
}

/*
 * Whether cxl-fmd has exited; its status is then in *status. Only cxl-fmd
 * is waited for: a handler reaping every child would take the status of a
 * command run_cmd() waits for, and of cxl-fmd.
 */
static int fmd_exited(int *status)
{
	if (fmd_pid > 0 && waitpid(fmd_pid, &fmd_status, WNOHANG) == fmd_pid)
		fmd_pid = 0;
	*status = fmd_status;
	return fmd_pid <= 0;
}

/* cxl-fmd's exit as a shell would give it: its code, or 128 + its signal */
static int exit_code(int status)
{
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	if (WIFSIGNALED(status))
		return 128 + WTERMSIG(status);
	return 255;
}

/* SIGTERM, as the pytest fixture stops cxl-fmd, then SIGKILL */
static int stop_cxl_fmd(void)
{
	int status = 0;

	if (fmd_exited(&status))
		return exit_code(status);

	kill(fmd_pid, SIGTERM);
	for (int i = 0; i < STOP_WAIT_SECS * 10; i++) {
		if (fmd_exited(&status))
			return exit_code(status);
		usleep(100000);
	}
	printf("cxl-fmd did not exit within %d seconds of SIGTERM\n", STOP_WAIT_SECS);
	kill(fmd_pid, SIGKILL);
	waitpid(fmd_pid, NULL, 0);
	fmd_pid = 0;
	return 255;
}

/*
 * cxl-fmd discovers before it listens: a connection taken on the Redfish
 * port means discovery is over.
 */
static int wait_for_redfish(void)
{
	struct sockaddr_in addr;
	int status, sock;

	printf("Waiting for Redfish service...\n");

	for (int i = 0; i < MAX_WAIT_SECS * 10; i++) {
		if (fmd_exited(&status)) {
			printf("cxl-fmd exited before it listened (status %d)\n",
			       exit_code(status));
			return -1;
		}

		sock = socket(AF_INET, SOCK_STREAM, 0);
		if (sock < 0) {
			usleep(100000);
			continue;
		}

		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_port = htons(REDFISH_PORT);
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

		if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
			close(sock);
			printf("Redfish service ready on port %d\n", REDFISH_PORT);
			return 0;
		}
		close(sock);
		usleep(100000);
	}

	printf("Timeout waiting for Redfish service (could not connect to port %d)\n",
	       REDFISH_PORT);
	return -1;
}

/*
 * Wait for the host to finish its tests: a line "stop" on the control
 * port, or "restart". Returns 0 for stop, 1 for restart, -1 when cxl-fmd
 * exits first, with its status in *status, and -2 when there is no control
 * port to wait on.
 */
static int wait_for_stop(int *status)
{
	char buf[64];
	size_t len = 0;
	struct termios t;
	int fd, rc = 0;

	fd = open(CONTROL_TTY, O_RDWR | O_NOCTTY);
	if (fd < 0) {
		perror(CONTROL_TTY);
		return -2;
	}
	if (tcgetattr(fd, &t) == 0) {
		cfmakeraw(&t);
		tcsetattr(fd, TCSANOW, &t);
	}

	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		ssize_t n;

		if (fmd_exited(status)) {
			close(fd);
			return -1;
		}
		if (poll(&pfd, 1, 200) <= 0)
			continue;
		n = read(fd, buf + len, sizeof(buf) - 1 - len);
		if (n <= 0)
			continue;
		len += n;
		buf[len] = '\0';
		if (strstr(buf, "restart")) {
			rc = 1;
			break;
		}
		if (strstr(buf, "stop"))
			break;
		if (len == sizeof(buf) - 1)
			len = 0;
	}
	close(fd);
	return rc;
}

int main(void)
{
	int status = 0, rc;

	/* the host reads the console as it goes: nothing waits in a buffer */
	setvbuf(stdout, NULL, _IONBF, 0);

	printf("\n========================================\n");
#ifdef MCTP_TEST
	printf("  cxl-fmd QEMU Redfish Tests (MCTP)\n");
#else
	printf("  cxl-fmd QEMU Redfish Tests\n");
#endif
	printf("========================================\n\n");

	if (mount_filesystems() < 0) {
		printf("CXL_FMD_SETUP_FAILED mount\n");
		goto out;
	}

	parse_cmdline();
	if (verbose)
		printf("Verbose mode enabled\n");
#ifdef MCTP_TEST
	if (mctp_mode)
		printf("MCTP transport mode enabled%s%s\n",
		       mctp_usb ? " (USB)" : "",
		       pbr_manage ? ", PBR switches managed" : "");
#endif
	printf("\n");

	if (setup_network() < 0) {
		printf("CXL_FMD_SETUP_FAILED network\n");
		goto out;
	}

#ifdef MCTP_TEST
	if (mctp_mode) {
		/* MCTP mode: wait for MCTP I2C or USB and setup network */
		if (mctp_usb && wait_for_mctp_usb() < 0) {
			printf("CXL_FMD_SETUP_FAILED no MCTP USB interfaces\n");
			goto out;
		}
		if (!mctp_usb && wait_for_mctp_i2c() < 0) {
			printf("CXL_FMD_SETUP_FAILED no MCTP I2C device\n");
			goto out;
		}

		setup_mctp_network();
	} else
#endif
	{
		/* ioctl mode: wait for CXL devices */
		if (wait_for_cxl_devices() == 0) {
			printf("CXL_FMD_SETUP_FAILED CXL devices missing\n");
			goto out;
		}
	}

	if (start_cxl_fmd() < 0) {
		printf("CXL_FMD_SETUP_FAILED fork\n");
		goto out;
	}

	if (wait_for_redfish() < 0) {
		printf("CXL_FMD_SETUP_FAILED Redfish service not available\n");
		goto stop;
	}

	printf("CXL_FMD_READY\n");

	/* a restart keeps the state directory: the FM UUID and the journal */
	while ((rc = wait_for_stop(&status)) == 1) {
		printf("CXL_FMD_RESTART_STATUS=%d\n", stop_cxl_fmd());
		if (start_cxl_fmd() < 0 || wait_for_redfish() < 0) {
			printf("CXL_FMD_SETUP_FAILED restart\n");
			goto stop;
		}
		printf("CXL_FMD_RESTARTED\n");
	}
	if (rc == -2) {
		printf("CXL_FMD_SETUP_FAILED no control port\n");
		goto stop;
	}
	if (rc < 0) {
		printf("CXL_FMD_EXITED\n");
		printf("CXL_FMD_STATUS=%d\n", exit_code(status));
		goto out;
	}

stop:
	printf("CXL_FMD_STATUS=%d\n", stop_cxl_fmd());

out:
	sync();
	reboot(LINUX_REBOOT_CMD_POWER_OFF);
	return 0;
}

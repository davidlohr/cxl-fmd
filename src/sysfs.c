/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * CXL Fabric Manager Daemon - What the kernel says of a /dev/cxl node
 *
 * Identify (0001h) and Get Response Message Limit (0003h) are "PMB =
 * Prohibited on the primary and secondary mailboxes" of a Type 1/2/3
 * device (CXL r4.0 Table 8-215), which are what /dev/cxl/memN is. What
 * Identify would say of such a device the kernel has without it, and
 * shows in sysfs: the fields of Table 8-216 at 00h-0Bh are "as defined in
 * the PCIe Base Specification", which the kernel reads from the PCI
 * function's configuration space, and the memory device's payload_max is
 * the size of the mailbox's payload.
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/sysmacros.h>

#include "cxl-fmd.h"

int fmd_sysfs_parse_u64(const char *s, uint64_t *v)
{
	unsigned long long n;
	char *end;

	/* strtoull() takes leading blanks and a sign: sysfs prints neither */
	if (!s || !isdigit((unsigned char)s[0]))
		return -1;
	errno = 0;
	n = strtoull(s, &end, 0);
	if (errno || end == s)
		return -1;
	if (*end == '\n')
		end++;
	if (*end)
		return -1;
	*v = n;
	return 0;
}

/*
 * @dir/@file into @buf of @size bytes, NUL-terminated: how many bytes were
 * read, 0 if it could not be read, or -1 if it could not be opened
 */
static ssize_t sysfs_read(const char *dir, const char *file, char *buf,
			  size_t size)
{
	char path[PATH_MAX];
	ssize_t len;
	int fd;

	if (snprintf(path, sizeof(path), "%s/%s", dir, file) >= (int)sizeof(path))
		return -1;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	len = read(fd, buf, size - 1);
	close(fd);
	if (len < 0)
		len = 0;
	buf[len] = '\0';
	return len;
}

/* @dir/@file, a number as sysfs prints it: 0, or -1 if missing or not one */
static int sysfs_read_u64(const char *dir, const char *file, uint64_t *v)
{
	char buf[32];

	if (sysfs_read(dir, file, buf, sizeof(buf)) <= 0)
		return -1;
	return fmd_sysfs_parse_u64(buf, v);
}

char *fmd_sysfs_char_dir(const char *root, dev_t rdev)
{
	char path[PATH_MAX], want[32], buf[32];
	char *dir;

	/*
	 * The driver core links /sys/dev/char/MAJ:MIN to every character
	 * device it adds. Found by the number of the node, not by its name,
	 * the device is that node's, whatever udev named it and whatever
	 * memN number has been given again since. (The number is the one
	 * stat() saw: see scan_ioctl_nodes() for a node replaced before it
	 * is opened.)
	 */
	if (snprintf(path, sizeof(path), "%s/dev/char/%u:%u", root ? root : "/sys",
		     major(rdev), minor(rdev)) >= (int)sizeof(path))
		return NULL;
	dir = realpath(path, NULL);
	if (!dir)
		return NULL;

	/* and the device says so, in its dev file, where it has one */
	(void)snprintf(want, sizeof(want), "%u:%u\n", major(rdev), minor(rdev));
	if (sysfs_read(dir, "dev", buf, sizeof(buf)) >= 0 && strcmp(buf, want)) {
		free(dir);
		return NULL;
	}
	return dir;
}

/* mem<digits>: the name the kernel gives a memory device ("mem%d") */
static bool memdev_name(const char *name)
{
	if (strncmp(name, "mem", 3) || !name[3])
		return false;
	for (const char *p = name + 3; *p; p++) {
		if (!isdigit((unsigned char)*p))
			return false;
	}
	return true;
}

/*
 * Maximum Supported Message Size, "expressed as 2^n. The minimum supported
 * size is 256 bytes (n=8) and the maximum supported size is 1024 bytes
 * (n=10)" (Table 8-216). cxl-fmd's reading: the kernel's payload_max, in
 * bytes, bounds what is sent to the mailbox, so n is the largest of 8 to
 * 10 whose 2^n is no more than it; 8 if it says nothing.
 */
static uint8_t payload_max_n(const char *dir)
{
	uint64_t payload_max;
	uint8_t n = 8;

	if (sysfs_read_u64(dir, "payload_max", &payload_max))
		return 8;
	while (n < 10 && payload_max >> (n + 1))
		n++;
	return n;
}

enum fmd_sysfs_kind fmd_sysfs_identify(const struct fmd_ioctl_node *n,
				       struct cxlmi_cmd_identify_rsp *id)
{
	char pci[PATH_MAX];
	uint64_t class = 0, serial, v;
	bool has_class, has_serial;

	/* Component Type 00h is a switch: a zeroed identity is not a Type 3 */
	*id = (struct cxlmi_cmd_identify_rsp){
		.component_type = CXL_COMPONENT_TYPE3,
		.max_msg_size = 8,
	};

	/*
	 * No sysfs, or not this node's device in it: the name the kernel
	 * gives a memory device is all there is to go on. Nothing else
	 * is known of it, the serial number least of all.
	 */
	if (!n->sysfs_dir)
		return memdev_name(n->name) ? FMD_SYSFS_TYPE3 : FMD_SYSFS_IDENTIFY;

	/*
	 * A memory device is a child of its PCI function, of class 050210h
	 * for a CXL memory device (Base Class 05h, Sub Class 02h, Prog
	 * Interface 10h), which is what the kernel's cxl_pci binds. Under
	 * cxl_test it is a child of a platform device, of no class, and
	 * only a memory device of that class has a serial file, which it
	 * does. 0C0B00h is a "CXL Fabric Management Host Interface
	 * controller" (Section 8.1.13.1: a switch's or an FM's mailbox
	 * CCI), where Identify is not prohibited, whatever files it has.
	 * Anything else, such as a Type 2 device's memory device, cxl-fmd
	 * does not discover.
	 */
	if (snprintf(pci, sizeof(pci), "%s/..", n->sysfs_dir) >= (int)sizeof(pci))
		return FMD_SYSFS_SKIP;
	has_class = sysfs_read_u64(pci, "class", &class) == 0;
	if (has_class && class == 0x0c0b00)
		return FMD_SYSFS_IDENTIFY;
	has_serial = sysfs_read_u64(n->sysfs_dir, "serial", &serial) == 0;
	if (!(has_class && class == 0x050210) && !has_serial)
		return FMD_SYSFS_SKIP;

	/* the Device Serial Number, "%#llx": 0 is "0x0" */
	if (has_serial)
		id->serial_num = serial;
	if (sysfs_read_u64(pci, "vendor", &v) == 0)
		id->vendor_id = v;
	if (sysfs_read_u64(pci, "device", &v) == 0)
		id->device_id = v;
	if (sysfs_read_u64(pci, "subsystem_vendor", &v) == 0)
		id->subsys_vendor_id = v;
	if (sysfs_read_u64(pci, "subsystem_device", &v) == 0)
		id->subsys_id = v;
	id->max_msg_size = payload_max_n(n->sysfs_dir);

	return FMD_SYSFS_TYPE3;
}

// SPDX-License-Identifier: LGPL-2.1
/*
 * Tests for discovery, without hardware.
 *
 * The daemon's --mock mode builds the topology straight from JSON and never
 * runs src/discovery.c. These tests run it: each device is a libcxlmi mock
 * endpoint that answers CCI commands with what the test queued for it, and
 * fmd_discover() and the functions that act on the result are the real ones.
 *
 * Responses are built here byte by byte from the payload tables of the CXL
 * specification (r4.0 table numbers are given), not with libcxlmi's
 * structures, so that the decoding is tested against the specification.
 *
 * Limits of the mock endpoint: it matches on the opcode alone, and it only
 * keeps the last command it received, so the tunnel a command is sent
 * through can be checked for that last command only.
 *
 * Run with the argument "pbr-sim", the tests are instead those on a PBR
 * fabric of several switches that the simulator of pbr-sim.c answers for:
 * see main().
 */
#define _GNU_SOURCE	/* nftw() */
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ftw.h>
#include <limits.h>

#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <microhttpd.h>
#include <linux/mctp.h>

#include <libcxlmi.h>
#include <cxlmi/test.h>

#include "cxl-fmd.h"
#include "mock.h"
#ifdef FMD_HAVE_MOCK_HANDLER
#include "pbr-sim.h"
#endif

static int failures, checks;

#define CHECK(cond, fmt, ...) do {					\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		printf("FAIL  %s: " fmt "\n", __func__, ##__VA_ARGS__);	\
	}								\
} while (0)

static void report(const char *test, int before)
{
	printf("%s %s\n", failures == before ? "ok   " : "FAIL ", test);
}

/* little-endian fields of a payload */

static void put16(uint8_t *p, uint16_t v)
{
	p[0] = v;
	p[1] = v >> 8;
}

static void put64(uint8_t *p, uint64_t v)
{
	for (int i = 0; i < 8; i++)
		p[i] = v >> (8 * i);
}

/* a context with nothing to scan: the tests open the endpoints */

static struct fmd_ctx *new_ctx(void)
{
	struct fmd_ctx *ctx = fmd_ctx_new();

	if (!ctx) {
		printf("FAIL  cannot create a context\n");
		exit(1);
	}
	ctx->config.scan_mctp = false;
	ctx->config.scan_ioctl = false;
	ctx->log_level = FMD_LOG_ERROR;

	return ctx;
}

/*
 * A context as --mock has it: a switch built by hand, with no endpoint, is
 * then all there is of it, and nothing is sent to bind, unbind or read it.
 */
static struct fmd_ctx *new_mock_ctx(void)
{
	struct fmd_ctx *ctx = new_ctx();

	ctx->config.mock_topology_path = strdup("built by the test");
	if (!ctx->config.mock_topology_path) {
		printf("FAIL  cannot create a mock context\n");
		exit(1);
	}
	return ctx;
}

static struct cxlmi_endpoint *new_device(struct fmd_ctx *ctx)
{
	struct cxlmi_endpoint *ep = cxlmi_open_mock(ctx->cxlmi);

	if (!ep) {
		printf("FAIL  cannot open a mock endpoint\n");
		exit(1);
	}

	return ep;
}

/* queue a successful response to @opcode */
static void answer(struct cxlmi_endpoint *ep, uint16_t opcode, void *payload,
		   size_t size)
{
	cxlmi_mock_set_response(ep, opcode >> 8, opcode & 0xff,
				CXLMI_RET_SUCCESS, payload, size);
}

/* queue a response with no payload and return code @rc */
static void answer_rc(struct cxlmi_endpoint *ep, uint16_t opcode, uint16_t rc)
{
	cxlmi_mock_set_response(ep, opcode >> 8, opcode & 0xff, rc, NULL, 0);
}

static uint16_t last_opcode(struct cxlmi_endpoint *ep)
{
	uint8_t set = 0, cmd = 0, payload[256];
	size_t size = sizeof(payload);

	cxlmi_mock_get_last_command(ep, &set, &cmd, payload, &size);
	return set << 8 | cmd;
}

/*
 * Whether the last command @ep was sent went through the tunnel @want,
 * CXLMI_NO_TUNNEL for none. A libcxlmi tunnel has no padding, so it is
 * compared whole, with none of its fields read.
 */
static bool last_tunnel_is(struct cxlmi_endpoint *ep,
			   const struct cxlmi_tunnel_info *want)
{
	struct cxlmi_tunnel_info ti, none;

	memset(&none, 0, sizeof(none));
	if (cxlmi_mock_get_last_tunnel(ep, &ti))
		return false;
	return !memcmp(&ti, want ? want : &none, sizeof(ti));
}

/* the last command sent to @ep and its payload; returns the payload size */
static size_t last_payload(struct cxlmi_endpoint *ep, uint16_t *opcode,
			   uint8_t *payload, size_t size)
{
	uint8_t set = 0, cmd = 0;

	cxlmi_mock_get_last_command(ep, &set, &cmd, payload, &size);
	if (opcode)
		*opcode = set << 8 | cmd;
	return size;
}

static uint64_t get64(const uint8_t *p)
{
	uint64_t v = 0;

	for (int i = 7; i >= 0; i--)
		v = v << 8 | p[i];
	return v;
}

static unsigned int commands_sent(struct cxlmi_endpoint *ep)
{
	unsigned int sent = 0;

	cxlmi_mock_get_stats(ep, &sent, NULL);
	return sent;
}

/* Identify (0001h), Table 8-216. Component type: 00h switch, 03h type 3. */
static void answer_identify(struct cxlmi_endpoint *ep, uint64_t serial,
			    uint8_t component_type)
{
	uint8_t pl[0x12] = { 0 };

	put16(pl + 0x00, 0x8086);		/* PCIe Vendor ID */
	put16(pl + 0x02, 0x0d93);		/* PCIe Device ID */
	put64(pl + 0x08, serial);		/* Device Serial Number */
	pl[0x10] = 9;				/* Maximum Supported Message Size */
	pl[0x11] = component_type;
	answer(ep, 0x0001, pl, sizeof(pl));
}

static void device_id(char *id, size_t size, uint64_t serial)
{
	snprintf(id, size, "cxl_%016" PRIx64, serial);
}

/* Identify Memory Device (4000h), Table 8-309. Capacities in 256 MB. */
static void answer_memdev_identify(struct cxlmi_endpoint *ep,
				   uint64_t total, uint64_t vol, uint64_t pers)
{
	uint8_t pl[0x45] = { 0 };

	memcpy(pl, "TEST-1.0", 8);		/* FW Revision */
	put64(pl + 0x10, total);		/* Total Capacity */
	put64(pl + 0x18, vol);			/* Volatile Only Capacity */
	put64(pl + 0x20, pers);			/* Persistent Only Capacity */
	answer(ep, 0x4000, pl, sizeof(pl));
}

/* Get LD Info (5400h), Table 7-46 */
static void answer_ld_info(struct cxlmi_endpoint *ep, uint64_t memory_size,
			   uint16_t ld_count)
{
	uint8_t pl[0x0b] = { 0 };

	put64(pl + 0x00, memory_size);		/* Memory Size */
	put16(pl + 0x08, ld_count);		/* LD Count: LDs supported */
	answer(ep, 0x5400, pl, sizeof(pl));
}

/*
 * Get LD Allocations (5401h), Tables 7-48 and 7-49: @nr LDs, each with
 * Range 1 Allocation Multiplier @mult. Granularity: 0h 256 MB, 1h 512 MB,
 * 2h 1 GB.
 */
static void answer_ld_allocations(struct cxlmi_endpoint *ep, uint8_t nr,
				  uint8_t granularity, uint64_t mult)
{
	uint8_t pl[4 + 16 * 16] = { 0 };

	/*
	 * Asked twice: for one LD, to learn how many are enabled, then for
	 * the rest. The list is min(limit, Number of LDs) entries long.
	 */
	pl[0] = nr;				/* Number of LDs: enabled */
	pl[1] = granularity;			/* Memory Granularity */
	pl[2] = 0;				/* Start LD ID */
	pl[3] = 1;				/* LD Allocation List Length */
	for (int i = 0; i < nr; i++)
		put64(pl + 4 + 16 * i, mult);	/* Range 1 Allocation Multiplier */
	answer(ep, 0x5401, pl, 4 + 16);
	if (nr > 1) {
		pl[2] = 1;
		pl[3] = nr - 1;
		answer(ep, 0x5401, pl, 4 + 16 * (nr - 1));
	}
}

/*
 * A directly attached MLD with @nr LDs of @mult allocation units each, of
 * a Memory Size (Get LD Info) of @memory_size bytes.
 */
static struct cxlmi_endpoint *new_mld_sized(struct fmd_ctx *ctx, uint64_t serial,
					    uint8_t nr, uint8_t granularity,
					    uint64_t mult, uint64_t memory_size)
{
	struct cxlmi_endpoint *ep = new_device(ctx);

	answer_identify(ep, serial, 0x03);
	/* asked twice: to tell an MLD from an SLD, then to discover the MLD */
	answer_ld_info(ep, memory_size, nr);
	answer_ld_info(ep, memory_size, nr);
	answer_ld_allocations(ep, nr, granularity, mult);

	return ep;
}

/* as new_mld_sized(), all of whose Memory Size the LDs have */
static struct cxlmi_endpoint *new_mld(struct fmd_ctx *ctx, uint64_t serial,
				      uint8_t nr, uint8_t granularity,
				      uint64_t mult)
{
	return new_mld_sized(ctx, serial, nr, granularity, mult,
			     (uint64_t)nr * mult * (256ULL << 20 << granularity));
}

/*
 * A directly attached SLD: Identify, then Identify Memory Device. It does
 * not implement the MLD or Multi-Headed command sets, which are prohibited
 * for an SLD (Table 8-397), so those return Unsupported.
 */
static void test_sld(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	int before = failures, rc;
	struct fmd_sld *sld;
	char id[FMD_MAX_ID_LEN];

	answer_identify(ep, 0x1001, 0x03);
	answer_memdev_identify(ep, 64, 64, 0);		/* 16 GiB, volatile */

	rc = fmd_discover(ctx);
	CHECK(rc == 1, "fmd_discover: %d", rc);

	device_id(id, sizeof(id), 0x1001);
	sld = fmd_topology_find_sld(&ctx->topology, id);
	CHECK(sld, "no SLD %s", id);
	if (sld) {
		CHECK(sld->base.ep == ep, "SLD is not on its endpoint");
		CHECK(sld->memory_size == 64ULL << 28,
		      "total capacity %" PRIu64, sld->memory_size);
		CHECK(sld->volatile_size == 64ULL << 28 &&
		      sld->persistent_size == 0, "volatile %" PRIu64
		      ", persistent %" PRIu64, sld->volatile_size,
		      sld->persistent_size);
		CHECK(sld->identify.serial_num == 0x1001, "serial %" PRIx64,
		      (uint64_t)sld->identify.serial_num);
	}
	CHECK(ctx->topology.root->device_count == 1, "%d devices",
	      ctx->topology.root->device_count);
	CHECK(fmd_topology_find_host(&ctx->topology, "local"),
	      "no local host for a directly attached device");

	fmd_ctx_free(ctx);
	report("directly attached SLD", before);
}

/*
 * Two directly attached MLDs, each on its own endpoint. Every component has
 * to be reached through the endpoint it was discovered on, and a command for
 * one device must not go to the other.
 */
static void test_two_mlds(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep[2];
	struct fmd_mld *mld[2];
	int before = failures, rc;
	char id[FMD_MAX_ID_LEN];
	unsigned int sent[2];

	ep[0] = new_mld(ctx, 0xa, 2, 0, 4);
	ep[1] = new_mld(ctx, 0xb, 2, 0, 4);

	rc = fmd_discover(ctx);
	CHECK(rc == 2, "fmd_discover: %d", rc);

	for (int i = 0; i < 2; i++) {
		struct fmd_ld *ld;

		device_id(id, sizeof(id), 0xa + i);
		mld[i] = fmd_topology_find_mld(&ctx->topology, id);
		CHECK(mld[i], "no MLD %s", id);
		if (!mld[i])
			goto out;
		CHECK(mld[i]->base.ep == ep[i], "MLD %d is not on its endpoint",
		      i);
		CHECK(mld[i]->ld_count == 2, "MLD %d: %d LDs", i,
		      mld[i]->ld_count);

		ld = fmd_topology_find_ld(&ctx->topology, id, 1);
		CHECK(ld, "MLD %d: no LD 1", i);
		if (ld) {
			CHECK(ld->base.ep == ep[i],
			      "LD 1 of MLD %d is not on its endpoint", i);
			/* 4 units of 256 MB (granularity 0h) */
			CHECK(ld->memory_size == 4ULL << 28,
			      "LD 1 of MLD %d: %" PRIu64 " bytes", i,
			      ld->memory_size);
			/*
			 * One Tunnel Management Command (5300h) from an MLD
			 * of 256 bytes: less the 4 bytes of its tunnel
			 * header (Table 7-39) and a 12-byte message header
			 */
			CHECK(mld[i]->base.msg_limit == 256 &&
			      ld->base.msg_limit == 240,
			      "msg_limit of MLD %d %u, of its LD 1 %u", i,
			      mld[i]->base.msg_limit, ld->base.msg_limit);
		}
	}

	/* Set LD Allocations (5402h) for the second MLD goes to it alone */
	sent[0] = commands_sent(ep[0]);
	sent[1] = commands_sent(ep[1]);
	answer_ld_allocations(ep[1], 2, 0, 8);
	cxlmi_mock_set_response(ep[1], 0x54, 0x02, CXLMI_RET_SUCCESS,
				(uint8_t[4 + 16]){ 1, 0, 0, 0, 8 }, 4 + 16);

	fmd_mld_set_ld_allocation(ctx, mld[1], 0, 8ULL << 28);

	CHECK(commands_sent(ep[0]) == sent[0],
	      "%u commands went to the other MLD",
	      commands_sent(ep[0]) - sent[0]);
	CHECK(commands_sent(ep[1]) > sent[1], "nothing sent to the MLD");
	CHECK(last_opcode(ep[1]) == 0x5402 || last_opcode(ep[1]) == 0x5401,
	      "last command to the MLD: %04xh", last_opcode(ep[1]));
out:
	fmd_ctx_free(ctx);
	report("two MLDs on separate endpoints", before);
}

/*
 * Memory Granularity (Table 7-48): the allocation multipliers of
 * Table 7-49 are in units of 256 MB, 512 MB or 1 GB.
 */
static void test_mld_granularity(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	int before = failures;
	char id[FMD_MAX_ID_LEN];
	struct fmd_mld *mld;
	struct fmd_ld *ld;

	ep = new_mld(ctx, 0xc, 2, 1, 4);	/* 4 units of 512 MB */
	fmd_discover(ctx);

	device_id(id, sizeof(id), 0xc);
	ld = fmd_topology_find_ld(&ctx->topology, id, 0);
	CHECK(ld, "no LD 0");
	if (ld)
		CHECK(ld->memory_size == 4ULL << 29, "LD size %" PRIu64,
		      ld->memory_size);

	/* and back: 4 GiB in units of 512 MB is a multiplier of 8 */
	mld = fmd_topology_find_mld(&ctx->topology, id);
	CHECK(mld, "no MLD");
	if (mld) {
		uint8_t set = 0, cmd = 0, pl[64] = { 0 };
		size_t size = sizeof(pl);

		CHECK(mld->memory_granularity == 2,
		      "granularity %d units of 256 MB",
		      mld->memory_granularity);

		/* the allocation as it is now, which Set LD Allocations keeps */
		answer(ep, 0x5401, (uint8_t[4 + 16]){ 2, 1, 0, 1, 4 }, 4 + 16);
		cxlmi_mock_set_response(ep, 0x54, 0x02, CXLMI_RET_SUCCESS,
					(uint8_t[4 + 16]){ 1, 0, 0, 0, 8 },
					4 + 16);
		fmd_mld_set_ld_allocation(ctx, mld, 0, 4ULL << 30);
		cxlmi_mock_get_last_command(ep, &set, &cmd, pl, &size);
		CHECK(set == 0x54 && cmd == 0x02,
		      "last command %02x%02xh", set, cmd);
		/* Table 7-50: multiplier of the first LD at offset 4h */
		CHECK(pl[4] == 8 && pl[5] == 0,
		      "Range 1 Allocation Multiplier %d", pl[4]);
		if (ld)
			CHECK(ld->memory_size == 4ULL << 30,
			      "LD size after set %" PRIu64, ld->memory_size);
	}

	fmd_ctx_free(ctx);
	report("MLD with 512 MB granularity", before);
}

/*
 * Set LD Allocations (5402h) rewrites both ranges of an LD (Tables 7-49
 * and 7-50), each a multiplier of the Memory Granularity. Range 2 stays as
 * Get LD Allocations reads it, and the size must be a whole number of
 * granules.
 */
static void test_ld_allocation_ranges(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_mld(ctx, 0xd, 2, 1, 4);
	int before = failures, rc;
	char id[FMD_MAX_ID_LEN];
	struct fmd_mld *mld;
	struct fmd_ld *ld;
	uint8_t pl[64] = { 0 }, get[4 + 16] = { 2, 1, 0, 1 };
	uint8_t set_rsp[4 + 16] = { 1, 0 };
	uint16_t opcode = 0;
	unsigned int sent;

	fmd_discover(ctx);
	device_id(id, sizeof(id), 0xd);
	mld = fmd_topology_find_mld(&ctx->topology, id);
	ld = fmd_topology_find_ld(&ctx->topology, id, 0);
	CHECK(mld && ld, "no MLD or LD 0");
	if (!mld || !ld)
		goto out;

	/* LD 0: Range 1 of 2 and Range 2 of 2 units of 512 MB */
	put64(get + 4, 2);
	put64(get + 12, 2);

	/* to 4 GiB, 8 units: Range 1 becomes 6, Range 2 stays 2 */
	answer(ep, 0x5401, get, sizeof(get));
	put64(set_rsp + 4, 6);
	put64(set_rsp + 12, 2);
	answer(ep, 0x5402, set_rsp, sizeof(set_rsp));
	rc = fmd_mld_set_ld_allocation(ctx, mld, 0, 4ULL << 30);
	last_payload(ep, &opcode, pl, sizeof(pl));
	CHECK(rc == 0 && opcode == 0x5402, "set: %d, last command %04xh", rc,
	      opcode);
	CHECK(get64(pl + 4) == 6 && get64(pl + 12) == 2,
	      "Range 1 %" PRIu64 ", Range 2 %" PRIu64, get64(pl + 4),
	      get64(pl + 12));
	CHECK(ld->memory_size == 4ULL << 30, "LD size after set %" PRIu64,
	      ld->memory_size);

	/* not a whole number of 512 MB, or less than Range 2: not sent */
	put64(get + 4, 6);			/* as the set left it */
	answer(ep, 0x5401, get, sizeof(get));
	sent = commands_sent(ep);
	rc = fmd_mld_set_ld_allocation(ctx, mld, 0, (4ULL << 30) + (256 << 20));
	CHECK(rc == -EINVAL && commands_sent(ep) == sent + 1 &&
	      last_opcode(ep) == 0x5401, "4.25 GiB: %d, last command %04xh",
	      rc, last_opcode(ep));
	answer(ep, 0x5401, get, sizeof(get));
	rc = fmd_mld_set_ld_allocation(ctx, mld, 0, 512 << 20);
	CHECK(rc == -EINVAL && last_opcode(ep) == 0x5401,
	      "below Range 2: %d, last command %04xh", rc, last_opcode(ep));
	CHECK(ld->memory_size == 4ULL << 30, "LD size after refusals %" PRIu64,
	      ld->memory_size);
out:
	fmd_ctx_free(ctx);
	report("Set LD Allocations keeps Range 2", before);
}

/* one port information block of Get Physical Port State, Table 7-21 */
static void port_block(uint8_t *b, uint8_t port, uint8_t state, uint8_t mode,
		       uint8_t dev_type, uint8_t ltssm, uint16_t flags)
{
	memset(b, 0, 16);
	b[0x0] = port;				/* Port ID */
	b[0x1] = state;				/* Bits[3:0] config state, Bit[4] GAE */
	b[0x2] = mode;				/* Connected Device Mode */
	b[0x4] = dev_type;			/* Connected Device Type */
	b[0x5] = 0x06;				/* Supported CXL Modes: 68B, 256B */
	b[0x6] = 16;				/* Maximum Link Width */
	b[0x7] = 8;				/* Negotiated Link Width */
	b[0x8] = 0x1f;				/* Supported Link Speeds Vector */
	b[0x9] = 5;				/* Max Link Speed */
	b[0xa] = 5;				/* Current Link Speed */
	b[0xb] = ltssm;				/* LTSSM State: 04h is L0 */
	put16(b + 0xd, flags);			/* Link State Flags */
	b[0xf] = 0;				/* Supported LD Count */
}

/*
 * A switch with four ports and two VCSs, nothing attached that needs
 * commands of its own:
 *
 *   port 0  USP of VCS 0, link up
 *   port 1  USP of VCS 1, link up, GAE Support bit set
 *   port 2  DSP, link up, PCIe device, bound to vPPB 1 of VCS 0
 *   port 3  disabled
 */
/*
 * Get Virtual CXL Switch Info (5200h) for one VCS of three vPPBs, Tables 7-33
 * and 7-34: vPPB 0 bound to the USP, then vPPBs 1 and 2 as given, each
 * { Binding Status, Bound Port ID, Bound LD ID }.
 */
static const uint8_t unbound[3] = { 0x00, 0x00, 0xff };

static void answer_vcs_state(struct cxlmi_endpoint *ep, uint8_t vcs_id,
			     uint8_t state, uint8_t usp,
			     const uint8_t *vppb1, const uint8_t *vppb2)
{
	uint8_t pl[4 + 4 + 3 * 4] = { 0 }, *b = pl + 4;

	pl[0] = 1;				/* Number of VCSs */
	b[0] = vcs_id;				/* Virtual CXL Switch ID */
	b[1] = state;				/* VCS State: 00h, 01h enabled */
	b[2] = usp;				/* USP ID */
	b[3] = 3;				/* Number of vPPBs */
	b[4] = 0x02;				/* vPPB 0: bound physical port */
	b[5] = usp;
	b[6] = 0xff;
	memcpy(b + 8, vppb1, 3);
	memcpy(b + 12, vppb2, 3);
	answer(ep, 0x5200, pl, sizeof(pl));
}

static void answer_vcs(struct cxlmi_endpoint *ep, uint8_t vcs_id, uint8_t usp,
		       const uint8_t *vppb1, const uint8_t *vppb2)
{
	answer_vcs_state(ep, vcs_id, 0x01, usp, vppb1, vppb2);
}

/*
 * A switch with six ports and two VCSs, whose IDs are 0 and 2:
 *
 *   port 0  USP of VCS 0             port 3  disabled
 *   port 1  USP of VCS 2             port 4  DSP, nothing attached
 *   port 2  DSP, PCIe device,        port 5  DSP, MLD, LD-IDs 0 and 1
 *           bound to VCS 0 vPPB 1
 */
static const uint8_t port2[3] = { 0x02, 2, 0xff };

/*
 * Identify Switch Device and Get Physical Port State of that switch, with
 * port 4 as given: its Connected Device Type and LTSSM State.
 */
static void answer_switch_ports(struct cxlmi_endpoint *ep, uint8_t claimed_ports,
				uint8_t port4_type, uint8_t port4_ltssm)
{
	uint8_t id[0x49] = { 0 }, ports[4 + 6 * 16] = { 0 };

	/* Identify Switch Device (5100h), Table 7-18 */
	id[0x02] = 6;				/* Number of Physical Ports */
	id[0x03] = 3;				/* Number of VCSs */
	id[0x04] = 0x3f;			/* Active Port Bitmask */
	id[0x24] = 0x05;			/* Active VCS Bitmask: 0 and 2 */
	put16(id + 0x44, 6);			/* Total Number of vPPBs */
	put16(id + 0x46, 3);			/* Number of Bound vPPBs */
	id[0x48] = 2;				/* Number of HDM Decoders */
	answer(ep, 0x5100, id, sizeof(id));

	/* Get Physical Port State (5101h), Table 7-20 */
	ports[0] = claimed_ports;		/* Number of Ports */
	port_block(ports + 4 + 0 * 16, 0, 0x04, 0, 0x00, 0x04, 0x0004);
	port_block(ports + 4 + 1 * 16, 1, 0x14, 0, 0x00, 0x04, 0x0000);
	port_block(ports + 4 + 2 * 16, 2, 0x03, 0x02, 0x01, 0x04, 0x0004);
	port_block(ports + 4 + 3 * 16, 3, 0x00, 0, 0x00, 0x00, 0x0004);
	port_block(ports + 4 + 4 * 16, 4, 0x03, port4_type ? 0x02 : 0,
		   port4_type, port4_ltssm, port4_type ? 0x0004 : 0x0000);
	port_block(ports + 4 + 5 * 16, 5, 0x03, 0x02, 0x05, 0x04, 0x0004);
	ports[4 + 5 * 16 + 0xf] = 1;		/* Supported LD Count: 1 more */
	answer(ep, 0x5101, ports, sizeof(ports));
}

static struct cxlmi_endpoint *new_switch_claiming(struct fmd_ctx *ctx,
						  uint64_t serial,
						  uint8_t claimed_ports)
{
	struct cxlmi_endpoint *ep = new_device(ctx);

	answer_identify(ep, serial, 0x00);
	answer_switch_ports(ep, claimed_ports, 0x00, 0x00);

	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);

	return ep;
}

static struct cxlmi_endpoint *new_switch(struct fmd_ctx *ctx, uint64_t serial)
{
	return new_switch_claiming(ctx, serial, 6);
}

static void test_switch(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5000);
	int before = failures, rc;
	struct fmd_switch *sw;
	struct fmd_port *port;
	char id[FMD_MAX_ID_LEN];

	rc = fmd_discover(ctx);
	CHECK(rc == 1, "fmd_discover: %d", rc);

	device_id(id, sizeof(id), 0x5000);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(sw, "no switch %s", id);
	if (!sw)
		goto out;

	CHECK(sw->base.ep == ep, "switch is not on its endpoint");
	CHECK(ctx->topology.root->port_count == 6, "%d ports",
	      ctx->topology.root->port_count);
	CHECK(sw->num_vcs == 2, "%d VCSs", sw->num_vcs);
	CHECK(sw->num_usps == 2 && sw->num_dsps == 3, "%d USPs, %d DSPs",
	      sw->num_usps, sw->num_dsps);
	CHECK(sw->vcs[0].vcs_id == 0 && sw->vcs[0].upstream_port_id == 0 &&
	      sw->vcs[0].num_vppbs == 3, "VCS 0: id %d, USP %d, %d vPPBs",
	      sw->vcs[0].vcs_id, sw->vcs[0].upstream_port_id,
	      sw->vcs[0].num_vppbs);
	CHECK(sw->vcs[0].vppbs[1].bound_port_id == 2,
	      "vPPB 1 of VCS 0 bound to port %d",
	      sw->vcs[0].vppbs[1].bound_port_id);
	CHECK(ctx->topology.root->host_count == 2, "%d hosts",
	      ctx->topology.root->host_count);

	/* a DSP with a PCIe device, in L0 */
	port = fmd_topology_find_port(&ctx->topology, id, 2);
	CHECK(port, "no port 2");
	if (port) {
		CHECK(port->base.ep == ep, "port is not on the switch endpoint");
		CHECK(port->state == FMD_PORT_DSP, "port 2 state %d",
		      port->state);
		CHECK(port->conn_dev_type == FMD_CONN_PCIE,
		      "port 2 device type %d", port->conn_dev_type);
		CHECK(port->link_status == FMD_LINK_UP, "port 2 link %d",
		      port->link_status);
		CHECK(port->max_link_width == 16 &&
		      port->negotiated_link_width == 8,
		      "port 2 widths %d/%d", port->max_link_width,
		      port->negotiated_link_width);
	}

	/* a USP */
	port = fmd_topology_find_port(&ctx->topology, id, 0);
	CHECK(port, "no port 0");
	if (port)
		CHECK(port->state == FMD_PORT_USP, "port 0 state %d",
		      port->state);

	/*
	 * Current Port Configuration State is Bits[3:0] of byte 1h; Bit[4] is
	 * GAE Support (Table 7-21). Port 1 reports 14h: a USP.
	 */
	port = fmd_topology_find_port(&ctx->topology, id, 1);
	CHECK(port, "no port 1");
	if (port) {
		CHECK(port->state == FMD_PORT_USP, "port 1 state %d",
		      port->state);
		/*
		 * The link state is the LTSSM State, 04h for L0. Link State
		 * Flags are lane reversal, PERST#, PRSNT# and power, and are
		 * all 0 for this port.
		 */
		CHECK(port->link_status == FMD_LINK_UP, "port 1 link %d",
		      port->link_status);
	}

	/*
	 * A disabled port is not a DSP. It is in Detect (00h) with PRSNT#
	 * set in Link State Flags: present, but the link is down.
	 */
	port = fmd_topology_find_port(&ctx->topology, id, 3);
	CHECK(port, "no port 3");
	if (port)
		CHECK(port->link_status == FMD_LINK_DOWN, "port 3 link %d",
		      port->link_status);
	if (port)
		CHECK(port->state == FMD_PORT_DISABLED, "port 3 state %d",
		      port->state);

out:
	fmd_ctx_free(ctx);
	report("switch with two VCSs", before);
}

/*
 * The Port resource of a discovered switch. DSP0288 maps Get Physical Port
 * State to it: Max Link Speed to MaxSpeedGbps, Current Link Speed to
 * CurrentSpeedGbps, the Supported Link Speeds Vector to
 * LinkConfiguration/CapableLinkSpeedGbps, and the widths.
 */
static void test_port_resource(void)
{
	struct fmd_ctx *ctx = new_ctx();
	int before = failures;
	char sw_id[FMD_MAX_ID_LEN], port_id[FMD_MAX_ID_LEN + 8];
	json_t *port, *cxl, *speeds;
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5006);
	struct fmd_port *p2;
	unsigned int sent;
	int rc;

	fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x5006);

	/* port 1 is a USP: named as one, and an UpstreamPort */
	snprintf(port_id, sizeof(port_id), "%s_usp1", sw_id);
	port = fmd_redfish_port(ctx, "CXL", sw_id, port_id);
	CHECK(port, "no Port resource %s", port_id);
	if (port) {
		const char *type = json_string_value(json_object_get(port, "PortType"));

		cxl = json_object_get(port, "CXL");
		CHECK(type && !strcmp(type, "UpstreamPort"), "USP PortType %s",
		      type ? type : "(none)");
		/* reserved unless the port is a DSP */
		CHECK(!json_object_get(cxl, "ConnectedDeviceMode"),
		      "a USP reports a Connected Device Mode");
		/*
		 * Physical Port Control "is used by the FM to control unbound
		 * ports and MLD ports" (Section 7.6.7.1.3). cxl-fmd offers Reset
		 * PPB only on a DSP: not on a USP, and it sends nothing there.
		 */
		CHECK(!json_object_get(port, "Actions"), "a USP offers Reset PPB");
		json_decref(port);
	}
	sent = commands_sent(ep);
	rc = fmd_redfish_action_reset_ppb(ctx, sw_id, port_id);
	CHECK(rc == -2 && commands_sent(ep) == sent,
	      "Reset PPB of a USP: %d, %u commands sent", rc,
	      commands_sent(ep) - sent);

	/* port 2: a DSP in L0, x16 trained to x8, 32 GT/s of 2.5 to 32 */
	snprintf(port_id, sizeof(port_id), "%s_dsp2", sw_id);
	port = fmd_redfish_port(ctx, "CXL", sw_id, port_id);
	CHECK(port, "no Port resource %s", port_id);
	if (port) {
		const char *type = json_string_value(json_object_get(port, "PortType"));

		CHECK(type && !strcmp(type, "DownstreamPort"), "DSP PortType %s",
		      type ? type : "(none)");
		CHECK(json_number_value(json_object_get(port, "MaxSpeedGbps")) == 32 &&
		      json_number_value(json_object_get(port, "CurrentSpeedGbps")) == 32,
		      "speeds %g/%g",
		      json_number_value(json_object_get(port, "MaxSpeedGbps")),
		      json_number_value(json_object_get(port, "CurrentSpeedGbps")));
		CHECK(json_integer_value(json_object_get(port, "Width")) == 16 &&
		      json_integer_value(json_object_get(port, "ActiveWidth")) == 8,
		      "widths");
		speeds = json_object_get(json_array_get(
				json_object_get(port, "LinkConfiguration"), 0),
				"CapableLinkSpeedGbps");
		CHECK(json_array_size(speeds) == 5 &&
		      json_number_value(json_array_get(speeds, 0)) == 2.5 &&
		      json_number_value(json_array_get(speeds, 4)) == 32,
		      "%d capable speeds from %g", (int)json_array_size(speeds),
		      json_number_value(json_array_get(speeds, 0)));
		CHECK(json_object_get(json_object_get(port, "Actions"),
				      "#Port.ResetPPB"), "a DSP offers no Reset PPB");
		json_decref(port);
	}
	/* Physical Port Control (5102h), Port Opcode 02h: Reset PPB */
	answer_rc(ep, 0x5102, CXLMI_RET_SUCCESS);
	rc = fmd_redfish_action_reset_ppb(ctx, sw_id, port_id);
	CHECK(rc == 0 && last_opcode(ep) == 0x5102,
	      "Reset PPB of a DSP: %d, last command %04xh", rc, last_opcode(ep));

	/*
	 * 128 GT/s, Max and Current Link Speed encoding 7 as in PCIe 7.0
	 * (CXL 4.0 "doubles the data rate to 128 GT/s", Section 1.4.1). The
	 * Supported Link Speeds Vector is Bits[5:0], Bits[7:6] Reserved
	 * (Table 7-21): bit 6 is not a speed.
	 */
	p2 = fmd_topology_find_port(&ctx->topology, sw_id, 2);
	CHECK(p2, "no port 2");
	if (p2) {
		p2->max_link_speed = 7;
		p2->current_link_speed = 7;
		p2->supported_link_speeds = 0x7f;
	}
	snprintf(port_id, sizeof(port_id), "%s_dsp2", sw_id);
	port = fmd_redfish_port(ctx, "CXL", sw_id, port_id);
	CHECK(port, "no Port resource %s", port_id);
	if (port) {
		speeds = json_object_get(json_array_get(
				json_object_get(port, "LinkConfiguration"), 0),
				"CapableLinkSpeedGbps");
		CHECK(json_number_value(json_object_get(port, "MaxSpeedGbps")) == 128 &&
		      json_number_value(json_object_get(port, "CurrentSpeedGbps")) == 128,
		      "128 GT/s: speeds %g/%g",
		      json_number_value(json_object_get(port, "MaxSpeedGbps")),
		      json_number_value(json_object_get(port, "CurrentSpeedGbps")));
		CHECK(json_array_size(speeds) == 6,
		      "%d capable speeds from a vector of 7Fh",
		      (int)json_array_size(speeds));
		json_decref(port);
	}

	/* port 3 is disabled: it has no direction, and its link is down */
	snprintf(port_id, sizeof(port_id), "%s_dsp3", sw_id);
	port = fmd_redfish_port(ctx, "CXL", sw_id, port_id);
	CHECK(port, "no Port resource %s", port_id);
	if (port) {
		CHECK(!json_object_get(port, "PortType"),
		      "a disabled port has a PortType");
		CHECK(json_number_value(json_object_get(port, "CurrentSpeedGbps")) == 0,
		      "a port that is down has a current speed");
		json_decref(port);
	}

	fmd_ctx_free(ctx);
	report("Port resource of a discovered switch", before);
}

/*
 * bind, and say whether Bind vPPB (5201h) went to the switch. The VCSs are
 * read first: VCS 0 as new_switch() has it, and VCS 2 with vPPB 1 @vppb1
 * (NULL: the caller queued what they read).
 */
static int try_bind(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
		    struct fmd_switch *sw, uint8_t vcs_id, uint8_t vppb_id,
		    uint8_t port_id, uint16_t ld_id, const uint8_t *vppb1,
		    bool *sent)
{
	int rc;

	if (vppb1) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, vppb1, unbound);
	}
	rc = fmd_vppb_bind(ctx, sw, vcs_id, vppb_id, port_id, ld_id);

	*sent = (last_opcode(ep) == 0x5201);
	return rc;
}

/*
 * Bind vPPB (5201h), Section 7.6.7.2.2 and Table 7-35, and what Section
 * 7.2.3.1 says may be bound: "The Fabric Manager can bind any unused physical
 * port to the unbound vPPB". An SLD port is bound to only one VCS, and each
 * LD of an MLD is bound to one host or is unbound (Section 7.3.4).
 */
static void test_switch_bind(void)
{
	static const uint8_t ld1[3] = { 0x03, 5, 1 }, ld0_of_5[3] = { 0x03, 5, 0 };
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5003);
	int before = failures, rc;
	struct fmd_switch *sw;
	struct fmd_vcs *vcs;
	char id[FMD_MAX_ID_LEN];
	bool sent;

	fmd_discover(ctx);
	device_id(id, sizeof(id), 0x5003);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(sw, "no switch %s", id);
	if (!sw)
		goto out;

	/* the VCS IDs are 0 and 2: 2 is a VCS, 1 is not */
	CHECK(sw->num_vcs == 2 && fmd_switch_find_vcs(sw, 2) &&
	      !fmd_switch_find_vcs(sw, 1), "%d VCSs", sw->num_vcs);
	rc = try_bind(ctx, ep, sw, 1, 1, 4, 0xffff, unbound, &sent);
	CHECK(rc == -EINVAL && !sent, "bind in VCS 1, which is no VCS: %d", rc);

	/* port 2 is bound to VCS 0: it is not an unused port */
	rc = try_bind(ctx, ep, sw, 2, 1, 2, 0xffff, unbound, &sent);
	CHECK(rc == -EBUSY && !sent, "bind of a port bound to another VCS: %d",
	      rc);

	/* nor is port 0, the USP of VCS 0 */
	rc = try_bind(ctx, ep, sw, 2, 1, 0, 0xffff, unbound, &sent);
	CHECK(rc == -EBUSY && !sent, "bind of a USP: %d", rc);

	/*
	 * A vPPB that is bound is not an unbound vPPB. That is told apart
	 * from a target in use: a vPPB taken since it was chosen is not the
	 * client's conflict.
	 */
	rc = try_bind(ctx, ep, sw, 0, 1, 4, 0xffff, unbound, &sent);
	CHECK(rc == -EALREADY && !sent, "bind of a bound vPPB: %d", rc);

	/*
	 * LD ID: the LD-ID if the target port is an MLD port, FFFFh for
	 * other EP types (Table 7-35). Port 5 has Supported LD Count 1, the
	 * number of additional LDs: LD-IDs 0 and 1.
	 */
	rc = try_bind(ctx, ep, sw, 2, 1, 5, 0xffff, unbound, &sent);
	CHECK(rc == -EINVAL && !sent, "bind of an MLD port without an LD: %d",
	      rc);
	rc = try_bind(ctx, ep, sw, 2, 1, 4, 0, unbound, &sent);
	CHECK(rc == -EINVAL && !sent, "bind of an LD of a port with no MLD: %d",
	      rc);
	rc = try_bind(ctx, ep, sw, 2, 1, 5, 2, unbound, &sent);
	CHECK(rc == -EINVAL && !sent, "bind of LD 2 of an MLD with LDs 0 and 1: %d",
	      rc);

	/*
	 * LD 1 of port 5 to vPPB 1 of VCS 2. The switch starts the bind in
	 * the background, and then reports the vPPB bound. The VCSs are read
	 * before the bind and after it.
	 */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	answer_rc(ep, 0x5201, CXLMI_RET_BACKGROUND);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld1, unbound);
	rc = try_bind(ctx, ep, sw, 2, 1, 5, 1, NULL, &sent);
	CHECK(rc == FMD_OP_STARTED, "bind of LD 1 of port 5: %d", rc);

	vcs = fmd_switch_find_vcs(sw, 2);
	CHECK(vcs, "VCS 2 is gone after a bind");
	if (vcs) {
		struct fmd_vppb *vppb = fmd_vcs_find_vppb(vcs, 1);

		CHECK(vppb && vppb->binding_status == FMD_VPPB_BOUND_LD &&
		      vppb->bound_port_id == 5 && vppb->bound_ld_id == 1,
		      "vPPB 1 of VCS 2 after the bind: status %d",
		      vppb ? (int)vppb->binding_status : -1);
		/* and it points at the port it is now bound to */
		CHECK(vppb && vppb->port ==
		      fmd_topology_find_port(&ctx->topology, id, 5),
		      "vPPB 1 of VCS 2 does not point at port 5");
	}

	/* LD 1 is now bound to a host; LD 0 of the same MLD is not */
	rc = try_bind(ctx, ep, sw, 0, 2, 5, 1, ld1, &sent);
	CHECK(rc == -EBUSY && !sent, "bind of an LD bound to another VCS: %d",
	      rc);
	/* Success: done once the read after it shows VCS 0 vPPB 2 bound */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld1, unbound);
	answer_rc(ep, 0x5201, CXLMI_RET_SUCCESS);
	answer_vcs(ep, 0, 0, port2, ld0_of_5);
	answer_vcs(ep, 2, 1, ld1, unbound);
	rc = try_bind(ctx, ep, sw, 0, 2, 5, 0, NULL, &sent);
	CHECK(rc == 0, "bind of the other LD of the MLD: %d", rc);

	/*
	 * A switch that cannot be asked about its VCSs has not unbound
	 * anything: what was last known stays.
	 */
	fmd_vcs_refresh(ctx, sw);
	vcs = fmd_switch_find_vcs(sw, 2);
	CHECK(sw->num_vcs == 2 && vcs &&
	      vcs->vppbs[1].binding_status == FMD_VPPB_BOUND_LD,
	      "bindings lost when Get Virtual CXL Switch Info failed");

	/*
	 * Unbind vPPB (5202h) takes the VCS ID as well (Table 7-36). The
	 * VCSs are read first: the stale table is not taken for what the
	 * switch has.
	 */
	answer_rc(ep, 0x5202, CXLMI_RET_BACKGROUND);
	rc = fmd_vppb_unbind(ctx, sw, 2, 1, 5, 1, FMD_UNBIND_MANAGED_HOT_REMOVE);
	CHECK(rc == -ESTALE && last_opcode(ep) == 0x5200,
	      "unbind in an unread VCS 2: %d, last %04xh", rc, last_opcode(ep));
	cxlmi_mock_clear_responses(ep);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld1, unbound);
	answer_rc(ep, 0x5202, CXLMI_RET_BACKGROUND);
	rc = fmd_vppb_unbind(ctx, sw, 2, 1, 5, 1, FMD_UNBIND_MANAGED_HOT_REMOVE);
	CHECK(rc == FMD_OP_STARTED, "unbind in VCS 2: %d", rc);
	/* all other encodings of the Unbind Option are reserved */
	rc = fmd_vppb_unbind(ctx, sw, 2, 1, 5, 1, (enum fmd_unbind_option)3);
	CHECK(rc == -EINVAL, "unbind with a reserved option: %d", rc);
out:
	fmd_ctx_free(ctx);
	report("binding on a switch", before);
}

/* Unbind vPPB (5202h) runs in the background too (Section 7.6.7.2.3) */
static void test_switch_unbind(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5001);
	int before = failures, rc;
	struct fmd_switch *sw;
	char id[FMD_MAX_ID_LEN];

	fmd_discover(ctx);
	device_id(id, sizeof(id), 0x5001);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(sw, "no switch %s", id);
	if (!sw)
		goto out;

	/* a refusal by the switch is an error */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	answer_rc(ep, 0x5202, CXLMI_RET_INPUT);
	rc = fmd_vppb_unbind(ctx, sw, 0, 1, 2, FMD_LD_NONE,
			     FMD_UNBIND_WAIT_FOR_CLEAN);
	CHECK(last_opcode(ep) == 0x5202, "unbind not sent: last command %04xh",
	      last_opcode(ep));
	CHECK(rc != 0, "unbind returns %d for Invalid Input", rc);

	/* its starting the unbind is not */
	cxlmi_mock_clear_responses(ep);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	answer_rc(ep, 0x5202, CXLMI_RET_BACKGROUND);
	rc = fmd_vppb_unbind(ctx, sw, 0, 1, 2, FMD_LD_NONE,
			     FMD_UNBIND_WAIT_FOR_CLEAN);
	CHECK(rc == FMD_OP_STARTED,
	      "unbind returns %d for Background Command Started", rc);
out:
	fmd_ctx_free(ctx);
	report("unbind on a switch", before);
}

/*
 * A device that is not ready answers Identify with Retry Required
 * (Section 7.6.6.1). It is not discovered, and nothing else is sent to it.
 */
/*
 * Devices that say they returned more list entries than were asked for.
 * The count is the device's to choose; what was asked for is all there is
 * room for. Run under ASan, these are overflows unless the count is bounded.
 *
 * A libcxlmi that bounds the count itself fails the command, so what is
 * checked is that nothing past what was asked for is used, not that the
 * rest of the response is.
 */
static void test_overcount_switch(void)
{
	struct fmd_ctx *ctx = new_ctx();
	int before = failures, ports = 0;
	char id[FMD_MAX_ID_LEN];

	new_switch_claiming(ctx, 0x5002, 255);	/* 6 ports asked for */
	fmd_discover(ctx);

	device_id(id, sizeof(id), 0x5002);
	CHECK(fmd_topology_find_switch(&ctx->topology, id), "no switch %s", id);
	for (int i = 0; i < 256; i++)
		if (fmd_topology_find_port(&ctx->topology, id, i))
			ports++;
	CHECK(ports <= 6, "%d ports from a response to a request for 6", ports);

	fmd_ctx_free(ctx);
	report("switch returning more ports than asked", before);
}

static void test_overcount_mld(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	uint8_t alloc[4 + 2 * 16] = { 0 }, bw[4 + 2] = { 0 };
	int before = failures;
	char id[FMD_MAX_ID_LEN];
	struct fmd_mld *mld;
	struct fmd_ld *ld;

	answer_identify(ep, 0xd, 0x03);
	answer_ld_info(ep, 2ULL << 30, 2);
	answer_ld_info(ep, 2ULL << 30, 2);

	/* Get LD Allocations (5401h): 2 LDs asked for, 200 "returned" */
	alloc[0] = 2;
	alloc[3] = 200;				/* LD Allocation List Length */
	put64(alloc + 4, 4);
	put64(alloc + 4 + 16, 4);
	answer(ep, 0x5401, alloc, sizeof(alloc));

	/* Get QoS Allocated BW (5406h) and BW Limit (5408h), likewise */
	bw[0] = 255;				/* Number of LDs */
	bw[2] = 50;
	bw[3] = 50;
	answer(ep, 0x5406, bw, sizeof(bw));
	answer(ep, 0x5408, bw, sizeof(bw));

	fmd_discover(ctx);

	device_id(id, sizeof(id), 0xd);
	mld = fmd_topology_find_mld(&ctx->topology, id);
	CHECK(mld, "no MLD %s", id);
	ld = fmd_topology_find_ld(&ctx->topology, id, 1);
	CHECK(ld, "no LD 1");
	if (ld) {
		CHECK(ld->memory_size == 4ULL << 28 || ld->memory_size == 0,
		      "LD 1: %" PRIu64 " bytes", ld->memory_size);
		CHECK(ld->qos_allocated_bw == 50 || ld->qos_allocated_bw == 0,
		      "LD 1 allocated BW %d", ld->qos_allocated_bw);
	}
	CHECK(!fmd_topology_find_ld(&ctx->topology, id, 2),
	      "an LD past the 2 the MLD has");

	fmd_ctx_free(ctx);
	report("MLD returning more LDs than asked", before);
}

/*
 * A Multi-Headed device: Get Multi-Headed Info (5500h) on the LD Pool CCI,
 * Tables 7-60 and 7-61, asked once to tell what the device is and once to
 * discover it, then Get Head Info (5501h).
 */
static void test_mhd(bool overcount)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	uint8_t probe[8 + 1] = { 0 }, info[8 + 4] = { 0 };
	uint8_t heads[4 + 2 * 9] = { 0 };
	int before = failures;
	char id[FMD_MAX_ID_LEN];
	struct fmd_mhd *mhd;

	answer_identify(ep, 0xe, 0x03);

	probe[0] = 4;				/* Number of LDs */
	probe[1] = 2;				/* Number of Heads */
	probe[5] = 1;				/* LD Map Length */
	answer(ep, 0x5500, probe, sizeof(probe));

	info[0] = 4;
	info[1] = 2;
	info[5] = overcount ? 200 : 4;		/* LD Map Length: 64 asked for */
	/* the LD Map names a head by its port number, not by its index */
	info[8] = 1;				/* LD 0: port 1, head 0 */
	info[9] = 1;				/* LD 1: port 1, head 0 */
	info[10] = 2;				/* LD 2: port 2, head 1 */
	info[11] = 0xff;			/* LD 3: unassigned */
	answer(ep, 0x5500, info, sizeof(info));

	/* Identify Memory Device (4000h), tunnelled to each LD of the pool */
	for (int i = 0; i < 4; i++)
		answer_memdev_identify(ep, 4 * (i + 1), 4 * (i + 1), 0);

	heads[0] = overcount ? 255 : 2;		/* Number of Heads: 2 asked for */
	heads[4 + 0] = 1;			/* head 0: port 1 */
	heads[4 + 6] = 0x04;			/*   LTSSM State: L0 */
	heads[4 + 9 + 0] = 2;			/* head 1: port 2 */
	heads[4 + 9 + 6] = 0x00;		/*   LTSSM State: Detect */
	answer(ep, 0x5501, heads, sizeof(heads));

	fmd_discover(ctx);

	device_id(id, sizeof(id), 0xe);
	mhd = fmd_topology_find_mhd(&ctx->topology, id);
	CHECK(mhd, "no MHD %s: the probe did not find a multi-headed device",
	      id);
	if (mhd) {
		struct fmd_component *child;
		int nheads = 0, nlds = 0;

		fmd_for_each_child_type(&mhd->base, child, FMD_COMPONENT_HEAD)
			nheads++;
		fmd_for_each_child_type(&mhd->base, child, FMD_COMPONENT_LD)
			nlds++;
		CHECK(nheads <= 2 && nlds <= 4, "%d heads, %d LDs", nheads,
		      nlds);
	}
	if (mhd && !overcount) {
		struct fmd_component *child;
		int nheads = 0, nlds = 0, up = 0;

		CHECK(mhd->num_heads == 2 && mhd->total_lds == 4,
		      "%d heads, %d LDs", mhd->num_heads, mhd->total_lds);
		fmd_for_each_child_type(&mhd->base, child, FMD_COMPONENT_HEAD) {
			nheads++;
			if (fmd_to_head(child)->state == FMD_HEAD_ENABLED)
				up++;
		}
		fmd_for_each_child_type(&mhd->base, child, FMD_COMPONENT_LD)
			nlds++;
		CHECK(nheads == 2, "%d head components", nheads);
		CHECK(nlds == 4, "%d LD components", nlds);
		/* head 0 is in L0 (04h), head 1 is not */
		CHECK(up == 1, "%d heads enabled", up);

		fmd_for_each_child_type(&mhd->base, child, FMD_COMPONENT_LD) {
			struct fmd_ld *ld = fmd_to_ld(child);
			/* LDs 0 and 1 on head 0, LD 2 on head 1, LD 3 on none */
			int want = ld->ld_id < 2 ? 0 : ld->ld_id == 2 ? 1 : 0xff;

			CHECK(ld->binding_point_id == want,
			      "pool LD %d on head %d", ld->ld_id,
			      ld->binding_point_id);
			/* 4, 8, 12 and 16 units of 256 MB */
			CHECK(ld->memory_size ==
			      (uint64_t)4 * (ld->ld_id + 1) << 28,
			      "pool LD %d: %" PRIu64 " bytes", ld->ld_id,
			      ld->memory_size);
			/*
			 * The LD-ID its head gives it is not reported
			 * (Section 2.5.1): not known, not the pool index
			 */
			CHECK(ld->visible_ld_id == FMD_LD_NONE,
			      "pool LD %d: head-local LD-ID %d", ld->ld_id,
			      ld->visible_ld_id);
		}
		fmd_for_each_child_type(&mhd->base, child, FMD_COMPONENT_HEAD) {
			struct fmd_head *head = fmd_to_head(child);

			CHECK(head->ld_count == (head->head_id == 0 ? 2 : 1),
			      "head %d has %d LDs", head->head_id,
			      head->ld_count);
		}
	}

	fmd_ctx_free(ctx);
	report(overcount ? "multi-headed device returning more than asked" :
			   "multi-headed device", before);
}

/*
 * A Multi-Headed device with more heads, or a larger LD pool, than cxl-fmd
 * keeps (FMD_MAX_HEADS, FMD_MAX_LD_POOL). The specification sets no such
 * limit, so a device past them is not invalid: discovery keeps part of it,
 * and the checks that would need the rest are not made.
 *
 * @heads: 9 heads, each with one LD; head 8 and its LD are not kept.
 * Otherwise: 2 heads and 70 LDs, LD 0 on head 0 and LDs 64 to 69 on head
 * 1; of the pool, LDs 0 to 63 are kept, so head 1 has none of its own. The
 * whole LD Map is read all the same (70 entries fit a response), and
 * counts head 1's six: it presents an MLD (Section 2.5).
 */
static void test_mhd_past_limits(bool heads)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	uint8_t probe[8 + 1] = { 0 }, info[8 + 70] = { 0 };
	uint8_t head_info[4 + 8 * 9] = { 0 };
	int before = failures, nheads = heads ? 9 : 2, nlds = heads ? 9 : 70;
	int kept_heads = heads ? 8 : 2, kept_lds = heads ? 9 : 64, invalid;
	char id[FMD_MAX_ID_LEN];
	struct fmd_mhd *mhd;

	answer_identify(ep, 0xf, 0x03);

	probe[0] = nlds;			/* Number of LDs */
	probe[1] = nheads;			/* Number of Heads */
	probe[5] = 1;				/* LD Map Length */
	answer(ep, 0x5500, probe, sizeof(probe));

	info[0] = nlds;
	info[1] = nheads;
	info[5] = nlds;				/* LD Map Length: 248 asked for */
	for (int i = 0; i < nlds; i++)
		info[8 + i] = heads ? i + 1 : i == 0 ? 1 : i >= 64 ? 2 : 0xff;
	answer(ep, 0x5500, info, 8 + info[5]);

	for (int i = 0; i < kept_lds; i++)
		answer_memdev_identify(ep, 4, 4, 0);

	head_info[0] = kept_heads;		/* Number of Heads: 8 asked for */
	for (int h = 0; h < kept_heads; h++) {
		head_info[4 + 9 * h] = h + 1;	/* head h: port h + 1 */
		head_info[4 + 9 * h + 6] = 0x04;	/*   LTSSM State: L0 */
	}
	answer(ep, 0x5501, head_info, 4 + 9 * kept_heads);

	fmd_discover(ctx);

	device_id(id, sizeof(id), 0xf);
	mhd = fmd_topology_find_mhd(&ctx->topology, id);
	CHECK(mhd, "no MHD %s", id);
	if (mhd) {
		struct fmd_component *child;
		int h = 0, l = 0;

		fmd_for_each_child_type(&mhd->base, child, FMD_COMPONENT_HEAD)
			h++;
		fmd_for_each_child_type(&mhd->base, child, FMD_COMPONENT_LD)
			l++;
		CHECK(mhd->num_heads == nheads && mhd->total_lds == nlds,
		      "reports %d heads, %d LDs", mhd->num_heads,
		      mhd->total_lds);
		CHECK(h == kept_heads && l == kept_lds, "%d heads, %d LDs kept",
		      h, l);
		CHECK(mhd->ld_map_complete, "the LD Map is not read whole");
		fmd_for_each_child_type(&mhd->base, child, FMD_COMPONENT_HEAD) {
			const struct fmd_head *head = fmd_to_head(child);
			int lds = heads || head->head_id == 0 ? 1 : 6;

			CHECK(head->ld_count == lds && head->presentation ==
			      (lds > 1 ? FMD_HEAD_MLD : FMD_HEAD_SLD),
			      "head %d: %d LDs, presents %s", head->head_id,
			      head->ld_count,
			      fmd_head_presentation_name(head->presentation));
		}
	}

	invalid = fmd_topology_validate(ctx);
	CHECK(invalid == 0, "%d rule(s) broken by a device past cxl-fmd's "
	      "limits", invalid);

	fmd_ctx_free(ctx);
	report(heads ? "multi-headed device with more heads than are kept" :
		       "multi-headed device with more pool LDs than are kept",
	       before);
}

/*
 * Message sizes, Section 8.2.10.1. A component takes requests of up to its
 * Maximum Supported Message Size (Identify) and limits its responses to its
 * Response Message Limit (0003h): 256 bytes unless it says otherwise. A list
 * that does not fit is asked for a part at a time.
 */
static void test_paging_ports(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	uint8_t id[0x49] = { 0 }, ports[4 + 15 * 16] = { 0 };
	uint8_t set = 0, cmd = 0, pl[64] = { 0 };
	size_t size = sizeof(pl);
	int before = failures, found = 0;
	char name[FMD_MAX_ID_LEN];

	answer_identify(ep, 0x5004, 0x00);

	/* 20 ports and no VCS; a block is 16 bytes, so 15 fit 256 */
	id[0x02] = 20;				/* Number of Physical Ports */
	id[0x04] = 0xff;			/* Active Port Bitmask: 0 to 19 */
	id[0x05] = 0xff;
	id[0x06] = 0x0f;
	answer(ep, 0x5100, id, sizeof(id));

	ports[0] = 15;
	for (int i = 0; i < 15; i++)
		port_block(ports + 4 + i * 16, i, 0x03, 0, 0x00, 0x00, 0);
	answer(ep, 0x5101, ports, 4 + 15 * 16);
	ports[0] = 5;
	for (int i = 0; i < 5; i++)
		port_block(ports + 4 + i * 16, 15 + i, 0x03, 0, 0x00, 0x00, 0);
	answer(ep, 0x5101, ports, 4 + 5 * 16);

	fmd_discover(ctx);

	device_id(name, sizeof(name), 0x5004);
	for (int i = 0; i < 20; i++)
		if (fmd_topology_find_port(&ctx->topology, name, i))
			found++;
	CHECK(found == 20, "%d of 20 ports", found);

	/* the second request is for the 5 ports the first had no room for */
	cxlmi_mock_get_last_command(ep, &set, &cmd, pl, &size);
	CHECK(set == 0x51 && cmd == 0x01, "last command %02x%02xh", set, cmd);
	CHECK(pl[0] == 5 && pl[1] == 15 && pl[5] == 19,
	      "last request: %d ports from port %d", pl[0], pl[1]);

	fmd_ctx_free(ctx);
	report("more ports than fit a response", before);
}

static void test_paging_lds(bool large)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	uint8_t id[0x12] = { 0 }, alloc[4 + 16 * 16] = { 0 };
	int before = failures;
	char name[FMD_MAX_ID_LEN];
	uint64_t serial = large ? 0xf1 : 0xf0;
	struct fmd_ld *ld;

	put64(id + 0x08, serial);
	id[0x10] = large ? 10 : 8;		/* Maximum Supported Message Size */
	id[0x11] = 0x03;
	answer(ep, 0x0001, id, sizeof(id));
	if (large)				/* Response Message Limit: 2^10 */
		answer(ep, 0x0003, (uint8_t[1]){ 10 }, 1);

	answer_ld_info(ep, 136ULL << 28, 16);
	answer_ld_info(ep, 136ULL << 28, 16);

	/*
	 * 16 LDs of 1 to 16 units. The first request is for one LD; an
	 * entry is 16 bytes, so the other 15 fit a response of 256 bytes.
	 */
	alloc[0] = 16;				/* Number of LDs */
	alloc[3] = 1;				/* LD Allocation List Length */
	put64(alloc + 4, 1);
	answer(ep, 0x5401, alloc, 4 + 16);
	alloc[2] = 1;				/* Start LD ID */
	alloc[3] = 15;
	for (int i = 0; i < 15; i++)
		put64(alloc + 4 + 16 * i, i + 2);
	answer(ep, 0x5401, alloc, 4 + 15 * 16);

	fmd_discover(ctx);

	device_id(name, sizeof(name), serial);
	ld = fmd_topology_find_ld(&ctx->topology, name, 0);
	CHECK(ld && ld->memory_size == 1ULL << 28, "LD 0: %" PRIu64 " bytes",
	      ld ? ld->memory_size : 0);
	ld = fmd_topology_find_ld(&ctx->topology, name, 15);
	CHECK(ld && ld->memory_size == 16ULL << 28, "LD 15: %" PRIu64 " bytes",
	      ld ? ld->memory_size : 0);

	fmd_ctx_free(ctx);
	report(large ? "16 LDs in one response of 1024 bytes" :
		       "more LDs than fit a response", before);
}

/*
 * One device, reached two ways. The Device Serial Number of Identify is
 * the "unique identifier for this device" (Table 8-216): the same serial
 * number is the same device.
 */
static void test_same_device_twice(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep[2] = { new_device(ctx), new_device(ctx) };
	int before = failures, rc;
	char id[FMD_MAX_ID_LEN];

	for (int i = 0; i < 2; i++) {
		answer_identify(ep[i], 0x1002, 0x03);
		answer_memdev_identify(ep[i], 64, 64, 0);
	}

	rc = fmd_discover(ctx);
	CHECK(rc == 1, "fmd_discover: %d components from one device", rc);

	device_id(id, sizeof(id), 0x1002);
	CHECK(fmd_topology_find_sld(&ctx->topology, id), "no SLD %s", id);
	CHECK(ctx->topology.root->device_count == 1, "%d devices",
	      ctx->topology.root->device_count);

	fmd_ctx_free(ctx);
	report("one device on two endpoints", before);
}

/* a serial number of 0 identifies nothing: two such devices are two */
static void test_no_serial(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep[2] = { new_device(ctx), new_device(ctx) };
	int before = failures, rc;

	for (int i = 0; i < 2; i++) {
		answer_identify(ep[i], 0, 0x03);
		answer_memdev_identify(ep[i], 64, 64, 0);
	}

	rc = fmd_discover(ctx);
	CHECK(rc == 2, "fmd_discover: %d", rc);
	CHECK(ctx->topology.root->device_count == 2, "%d devices",
	      ctx->topology.root->device_count);
	CHECK(fmd_topology_find_sld(&ctx->topology, "cxl_ep0") &&
	      fmd_topology_find_sld(&ctx->topology, "cxl_ep1"),
	      "devices without a serial number are not named by endpoint");

	fmd_ctx_free(ctx);
	report("two devices without a serial number", before);
}

/*
 * An MLD on a switch port that also has an MCTP interconnect of its own. A
 * command tunnelled to the port is processed by the FM-owned LD of the MLD
 * (Section 7.6.7.3.1), whose Identify has the same serial number as the
 * device's own endpoint. The device is found first here, and is still
 * placed where the switch has it.
 */
static void test_mld_on_switch_and_alone(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *dev = new_device(ctx), *sw;
	struct fmd_component *comp;
	int before = failures;
	char id[FMD_MAX_ID_LEN], sw_id[FMD_MAX_ID_LEN];

	answer_identify(dev, 0x3001, 0x03);

	sw = new_switch(ctx, 0x5005);
	answer_identify(sw, 0x3001, 0x03);	/* tunnelled to port 5 */

	fmd_discover(ctx);

	device_id(id, sizeof(id), 0x3001);
	device_id(sw_id, sizeof(sw_id), 0x5005);
	comp = fmd_topology_find(&ctx->topology, id);
	CHECK(comp && comp->type == FMD_COMPONENT_MLD, "no MLD %s", id);
	if (comp) {
		CHECK(comp->parent == (struct fmd_component *)
		      fmd_topology_find_port(&ctx->topology, sw_id, 5),
		      "the MLD is not on port 5 of the switch");
		CHECK(comp->ep == sw, "the MLD is not reached through the switch");
		CHECK(fmd_to_mld(comp)->switch_port == 5, "tunnel port %d",
		      fmd_to_mld(comp)->switch_port);
		/* one 5300h from a switch of 256 bytes, as an LD of an MLD */
		CHECK(comp->parent && comp->parent->parent &&
		      comp->parent->parent->msg_limit == 256 &&
		      comp->msg_limit == 240,
		      "msg_limit of the MLD on port 5 %u", comp->msg_limit);
	}
	CHECK(ctx->topology.root->device_count == 1, "%d devices",
	      ctx->topology.root->device_count);

	fmd_ctx_free(ctx);
	report("MLD on a switch port and on its own endpoint", before);
}

/*
 * What an MLD is, and how many LDs it has.
 *
 * Get LD Info is mandatory for an MLD and prohibited for an SLD (Table
 * 8-397): a device that answers it is an MLD, even with a single LD. Its LD
 * Count is the number of LDs supported (Table 7-46); the number that exist
 * is the Number of LDs enabled, from Get LD Allocations (Table 7-48).
 */
static void test_mld_ld_counts(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *one = new_device(ctx), *some = new_device(ctx);
	uint8_t info[0x0b] = { 0 }, qos[7] = { 0 };
	int before = failures;
	char id[FMD_MAX_ID_LEN];
	struct fmd_mld *mld;

	/* an MLD that supports one LD */
	answer_identify(one, 0xa1, 0x03);
	answer_ld_info(one, 4ULL << 28, 1);
	answer_ld_info(one, 4ULL << 28, 1);
	answer_ld_allocations(one, 1, 0, 4);

	/* an MLD that supports 8 LDs and has 2 enabled */
	answer_identify(some, 0xa2, 0x03);
	for (int i = 0; i < 2; i++) {
		put64(info + 0x00, 32ULL << 28);	/* Memory Size */
		put16(info + 0x08, 8);			/* LD Count: supported */
		info[0x0a] = 0x03;			/* QoS Telemetry Capability */
		answer(some, 0x5400, info, sizeof(info));
	}
	answer_ld_allocations(some, 2, 0, 4);

	/* Get QoS Control (5403h), Table 7-52 */
	qos[0] = 0x03;				/* both mechanisms enabled */
	qos[1] = 10;				/* Egress Moderate Percentage */
	qos[2] = 25;				/* Egress Severe Percentage */
	qos[3] = 8;				/* Backpressure Sample Interval */
	put16(qos + 4, 1000);			/* ReqCmpBasis */
	qos[6] = 64;				/* Completion Collection Interval */
	answer(some, 0x5403, qos, sizeof(qos));

	fmd_discover(ctx);

	device_id(id, sizeof(id), 0xa1);
	mld = fmd_topology_find_mld(&ctx->topology, id);
	CHECK(mld, "a device with one LD that answers Get LD Info is not an MLD");
	CHECK(!fmd_topology_find_sld(&ctx->topology, id),
	      "an MLD with one LD was taken for an SLD");
	if (mld)
		CHECK(mld->ld_count == 1 && mld->max_ld_count == 1,
		      "%d LDs of %d", mld->ld_count, mld->max_ld_count);

	device_id(id, sizeof(id), 0xa2);
	mld = fmd_topology_find_mld(&ctx->topology, id);
	CHECK(mld, "no MLD %s", id);
	if (mld) {
		CHECK(mld->ld_count == 2 && mld->max_ld_count == 8,
		      "%d LDs enabled of %d supported", mld->ld_count,
		      mld->max_ld_count);
		CHECK(fmd_topology_find_ld(&ctx->topology, id, 1) &&
		      !fmd_topology_find_ld(&ctx->topology, id, 2),
		      "an LD that is supported and not enabled was created");
		CHECK(mld->qos_telemetry_capability == 0x03,
		      "QoS Telemetry Capability %#x",
		      mld->qos_telemetry_capability);
		CHECK(mld->qos_control.enabled &&
		      mld->qos_control.temp_throughput_reduction_enabled,
		      "QoS Telemetry Control bits");
		CHECK(mld->qos_control.reqcmp_basis == 1000 &&
		      mld->qos_control.completion_collection_interval == 64,
		      "ReqCmpBasis %d, Completion Collection Interval %d",
		      mld->qos_control.reqcmp_basis,
		      mld->qos_control.completion_collection_interval);
	}

	fmd_ctx_free(ctx);
	report("MLD LD counts and QoS control", before);
}

/*
 * Get Health Info to Redfish Status (Table 8-315). Health Status is a
 * bitmask of four conditions; Media Status is an enumeration of ten values.
 */
static void test_health_mapping(void)
{
	int before = failures;

	CHECK(fmd_map_health_status(0x00) == HEALTH_OK, "no condition");
	CHECK(fmd_map_health_status(0x01) == HEALTH_WARNING, "Maintenance Needed");
	CHECK(fmd_map_health_status(0x02) == HEALTH_WARNING, "Performance Degraded");
	CHECK(fmd_map_health_status(0x04) == HEALTH_CRITICAL,
	      "Hardware Replacement Needed");
	CHECK(fmd_map_health_status(0x08) == HEALTH_WARNING,
	      "Memory Capacity Degraded is reported as healthy");

	CHECK(fmd_map_media_status(0x00) == STATE_ENABLED, "Normal");
	CHECK(fmd_map_media_status(0x01) == STATE_STARTING, "Not Ready");
	CHECK(fmd_map_media_status(0x03) == STATE_UNAVAILABLE_OFFLINE,
	      "All data lost");
	for (int media = 0x04; media <= 0x09; media++)
		CHECK(fmd_map_media_status(media) == STATE_DEGRADED,
		      "Media Status %02xh is reported as normal", media);
	/* "All other encodings are reserved": not Normal either */
	CHECK(fmd_map_media_status(0x0a) == STATE_DEGRADED &&
	      fmd_map_media_status(0xff) == STATE_DEGRADED,
	      "a reserved Media Status is reported as normal");
	CHECK(fmd_worse_media_status(0x00, 0x0a) == 0x0a,
	      "worse of 00h and reserved 0Ah");

	/* the worse of two is by meaning: 03h (all data lost) over 09h */
	CHECK(fmd_worse_media_status(0x03, 0x09) == 0x03 &&
	      fmd_worse_media_status(0x09, 0x03) == 0x03, "worse of 03h and 09h");
	CHECK(fmd_worse_media_status(0x00, 0x02) == 0x02, "worse of 00h and 02h");

	report("health and media status", before);
}

/*
 * Status of @j as JSON text, without its Conditions (test_conditions()
 * checks them), for the checks below; the caller frees it
 */
static char *status_text(json_t *j)
{
	json_t *st = j ? json_object_get(j, "Status") : NULL;
	json_t *copy;
	char *text;

	if (!st)
		return strdup("(none)");
	copy = json_copy(st);
	json_object_del(copy, "Conditions");
	text = json_dumps(copy, JSON_COMPACT | JSON_SORT_KEYS);
	json_decref(copy);
	return text;
}

/* The MessageKeys of the Status.Conditions of @j, space separated */
static void condition_keys(json_t *j, char *buf, size_t len)
{
	json_t *st = j ? json_object_get(j, "Status") : NULL;
	json_t *conds = st ? json_object_get(st, "Conditions") : NULL;
	json_t *c;
	size_t i;

	buf[0] = '\0';
	json_array_foreach(conds, i, c) {
		const char *id = json_string_value(json_object_get(c, "MessageId"));
		const char *key = id ? strrchr(id, '.') : NULL;

		snprintf(buf + strlen(buf), len - strlen(buf), "%s%s",
			 i ? " " : "", key ? key + 1 : "?");
	}
}

/*
 * The Status of what Get Health Info said, added up (fmd_rollup_status()):
 * the Health Status bits OR-ed then mapped, never compared as a number,
 * and a read that failed is not OK. Review F17.
 */
static void test_health_rollup(void)
{
	struct cxlmi_cmd_memdev_get_health_info_rsp h = { 0 };
	struct fmd_status_rollup r;
	enum rf_health health;
	enum rf_state state;
	int before = failures;
	bool known;

	/* Maintenance Needed and Performance Degraded: Warning, Enabled */
	memset(&r, 0, sizeof(r));
	h.health_status = 0x01;
	fmd_rollup_add(&r, &h, true);
	h.health_status = 0x02;
	fmd_rollup_add(&r, &h, true);
	known = fmd_rollup_status(&r, &health, &state);
	CHECK(known && health == HEALTH_WARNING && state == STATE_ENABLED,
	      "01h and 02h: known %d health %d state %d", known, health, state);

	/* Memory Capacity Degraded alone was Critical, UnavailableOffline */
	memset(&r, 0, sizeof(r));
	h.health_status = 0x08;
	fmd_rollup_add(&r, &h, true);
	known = fmd_rollup_status(&r, &health, &state);
	CHECK(known && health == HEALTH_WARNING && state == STATE_ENABLED,
	      "08h: health %d state %d", health, state);

	/* Media Status: only 03h is Critical and UnavailableOffline */
	h.health_status = 0;
	for (int media = 0; media <= 0x0a; media++) {
		memset(&r, 0, sizeof(r));
		h.media_status = media;
		fmd_rollup_add(&r, &h, true);
		known = fmd_rollup_status(&r, &health, &state);
		CHECK(known && health == (media == 3 ? HEALTH_CRITICAL :
					  media <= 1 ? HEALTH_OK : HEALTH_WARNING) &&
		      state == fmd_map_media_status(media),
		      "media %02xh: health %d state %d", media, health, state);
	}

	/* not read: no Health, unless one read is known to be worse than OK */
	memset(&r, 0, sizeof(r));
	fmd_rollup_add(&r, &h, false);
	known = fmd_rollup_status(&r, &health, &state);
	CHECK(!known && state == STATE_ENABLED, "nothing read: known %d", known);
	h.media_status = 0;
	fmd_rollup_add(&r, &h, true);
	CHECK(!fmd_rollup_status(&r, &health, &state),
	      "one OK and one not read is known");
	h.health_status = 0x04;
	fmd_rollup_add(&r, &h, true);
	known = fmd_rollup_status(&r, &health, &state);
	CHECK(known && health == HEALTH_CRITICAL,
	      "a Critical one and one not read: known %d health %d", known, health);

	report("health rollup", before);
}

/*
 * Get Health Info answered Internal Error at discovery: the SLD's views
 * have no Health. They reported Enabled, OK, from the zeroed response.
 * Review F17 claim 4 (from its case A).
 */
static void test_health_read_failed(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_sld *sld;
	char id[FMD_MAX_ID_LEN];
	json_t *views[4];
	uint8_t pl[0x12] = { 0 };
	char *text;
	int before = failures, rc;

	answer_identify(ep, 0x1701, 0x03);
	answer_memdev_identify(ep, 64, 64, 0);
	answer_rc(ep, 0x4200, CXLMI_RET_INTERNAL);
	rc = fmd_discover(ctx);
	CHECK(rc == 1, "fmd_discover: %d", rc);
	device_id(id, sizeof(id), 0x1701);
	sld = fmd_topology_find_sld(&ctx->topology, id);
	CHECK(sld && !sld->health_valid, "the health read is taken to be valid");

	views[0] = fmd_redfish_chassis(ctx, id);
	views[1] = fmd_redfish_memory(ctx, id, id);
	views[2] = fmd_redfish_pcie_device(ctx, id, id);
	views[3] = fmd_redfish_cxl_logical_device(ctx, id, id, "0");
	for (int i = 0; i < 4; i++) {
		text = status_text(views[i]);
		CHECK(!strcmp(text, "{\"State\":\"Enabled\"}"),
		      "view %d Status %s", i, text);
		free(text);
		json_decref(views[i]);
	}

	/* and when it is read, Health is there */
	fmd_ctx_free(ctx);
	ctx = new_ctx();
	ep = new_device(ctx);
	answer_identify(ep, 0x1702, 0x03);
	answer_memdev_identify(ep, 64, 64, 0);
	pl[0] = 0x03;		/* Maintenance Needed, Performance Degraded */
	answer(ep, 0x4200, pl, sizeof(pl));
	fmd_discover(ctx);
	device_id(id, sizeof(id), 0x1702);
	views[0] = fmd_redfish_chassis(ctx, id);
	text = status_text(views[0]);
	CHECK(!strcmp(text, "{\"Health\":\"Warning\",\"HealthRollup\":\"Warning\","
		      "\"State\":\"Enabled\"}"), "Chassis Status %s", text);
	free(text);
	json_decref(views[0]);
	fmd_ctx_free(ctx);
	report("a failed health read is not OK", before);
}

/*
 * Status.Conditions from Get Health Info (CXL r4.0 Table 8-315). DSP0288
 * 1.4.0 Table 1, Comment 3: "The Conditions property within the Status
 * property is used to show why the Health property contains a value other
 * than OK"; Comment 4: "The Conditions property within the Status property
 * of the Memory resource shall contain messages to indicate either the
 * Corrected Volatile Error Count or Corrected Persistent Error Count flags
 * are set". There were none: Additional Status 30h was read and stored,
 * and the Memory was {Enabled, OK}. Review F17 claim 2 (its case C).
 */
static json_t *health_sld_view(struct fmd_ctx **ctxp, uint16_t serial, uint8_t health,
			       uint8_t media, uint8_t additional, int view)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	uint8_t pl[0x12] = { 0 };
	char id[FMD_MAX_ID_LEN];
	json_t *j = NULL;

	answer_identify(ep, serial, 0x03);
	answer_memdev_identify(ep, 64, 64, 0);
	pl[0] = health;
	pl[1] = media;
	pl[2] = additional;
	answer(ep, 0x4200, pl, sizeof(pl));
	fmd_discover(ctx);
	device_id(id, sizeof(id), serial);
	switch (view) {
	case 0:
		j = fmd_redfish_memory(ctx, id, id);
		break;
	case 1:
		j = fmd_redfish_chassis(ctx, id);
		break;
	case 2:
		j = fmd_redfish_pcie_device(ctx, id, id);
		break;
	case 3:
		j = fmd_redfish_cxl_logical_device(ctx, id, id, "0");
		break;
	}
	*ctxp = ctx;
	return j;
}

static void test_conditions(void)
{
	static const char *const media_keys[] = {
		"", "", "WritePersistencyLost", "AllDataLost",
		"WritePersistencyLossOnPowerLoss", "WritePersistencyLossOnShutdown",
		"WritePersistencyLossImminent", "AllDataLossOnPowerLoss",
		"AllDataLossOnShutdown", "AllDataLossImminent",
	};
	struct fmd_ctx *ctx;
	struct cxlmi_endpoint *ep;
	char id[FMD_MAX_ID_LEN];
	char keys[512];
	int before = failures;
	json_t *j, *c, *args;
	char *text;

	/* case C: Additional Status Bit[4] and Bit[5], Health OK */
	j = health_sld_view(&ctx, 0x1711, 0, 0, 0x30, 0);
	condition_keys(j, keys, sizeof(keys));
	CHECK(!strcmp(keys, "CorrectedVolatileErrorCount CorrectedPersistentErrorCount"),
	      "Memory Conditions for Additional Status 30h: \"%s\"", keys);
	text = status_text(j);
	CHECK(!strcmp(text, "{\"Health\":\"OK\",\"State\":\"Enabled\"}"),
	      "Memory Status %s", text);
	free(text);
	c = json_array_get(json_object_get(json_object_get(j, "Status"), "Conditions"), 0);
	CHECK(c && !strcmp(json_string_value(json_object_get(c, "MessageId")) ?: "",
			   "CxlHealth.1.0.CorrectedVolatileErrorCount") &&
	      !strcmp(json_string_value(json_object_get(c, "Severity")) ?: "", "Warning") &&
	      json_object_get(c, "Message") && !json_object_get(c, "MessageArgs") &&
	      !json_object_get(c, "Timestamp"), "the Condition's properties");
	json_decref(j);
	fmd_ctx_free(ctx);

	/* only Bit[5]; Bits[3:0] (Life Used, Device Temperature) give none */
	j = health_sld_view(&ctx, 0x1712, 0, 0, 0x2f, 0);
	condition_keys(j, keys, sizeof(keys));
	CHECK(!strcmp(keys, "CorrectedPersistentErrorCount"), "Additional Status 2Fh: \"%s\"", keys);
	json_decref(j);
	fmd_ctx_free(ctx);

	/* Comment 4 is the Memory's: the other views have none for them */
	for (int view = 1; view <= 3; view++) {
		j = health_sld_view(&ctx, 0x1713, 0, 0, 0x30, view);
		CHECK(j && !json_object_get(json_object_get(j, "Status"), "Conditions"),
		      "view %d has Conditions for Additional Status", view);
		json_decref(j);
		fmd_ctx_free(ctx);
	}

	/* Comment 3: every Health Status bit, in every view */
	for (int view = 0; view <= 3; view++) {
		j = health_sld_view(&ctx, 0x1714, 0x0f, 0, 0, view);
		condition_keys(j, keys, sizeof(keys));
		CHECK(!strcmp(keys, "MaintenanceNeeded PerformanceDegraded "
			      "HardwareReplacementNeeded MemoryCapacityDegraded"),
		      "view %d, Health Status 0Fh: \"%s\"", view, keys);
		json_decref(j);
		fmd_ctx_free(ctx);
	}

	/* each Media Status: none for 00h and 01h, which leave Health OK */
	for (int media = 0; media <= 9; media++) {
		j = health_sld_view(&ctx, 0x1715, 0, media, 0, 0);
		condition_keys(j, keys, sizeof(keys));
		CHECK(!strcmp(keys, media_keys[media]),
		      "Media Status %02xh: \"%s\"", media, keys);
		json_decref(j);
		fmd_ctx_free(ctx);
	}

	/* a reserved Media Status, with its value as the argument */
	j = health_sld_view(&ctx, 0x1716, 0x04, 0x0a, 0, 1);
	condition_keys(j, keys, sizeof(keys));
	CHECK(!strcmp(keys, "HardwareReplacementNeeded MediaStatusReserved"),
	      "Health Status 04h, Media Status 0Ah: \"%s\"", keys);
	c = json_array_get(json_object_get(json_object_get(j, "Status"), "Conditions"), 1);
	args = json_pack("[s]", "0Ah");
	CHECK(c && json_equal(json_object_get(c, "MessageArgs"), args) &&
	      !strcmp(json_string_value(json_object_get(c, "Message")) ?: "",
		      "The device reported the reserved Media Status 0Ah."),
	      "the reserved Media Status's argument");
	json_decref(args);
	json_decref(j);
	fmd_ctx_free(ctx);

	/* nothing to show: no Conditions */
	j = health_sld_view(&ctx, 0x1717, 0, 0, 0, 0);
	CHECK(j && !json_object_get(json_object_get(j, "Status"), "Conditions"),
	      "a healthy device has Conditions");
	json_decref(j);
	fmd_ctx_free(ctx);

	/* not read: no Health and no Conditions */
	ctx = new_ctx();
	ep = new_device(ctx);
	answer_identify(ep, 0x1718, 0x03);
	answer_memdev_identify(ep, 64, 64, 0);
	answer_rc(ep, 0x4200, CXLMI_RET_INTERNAL);
	fmd_discover(ctx);
	device_id(id, sizeof(id), 0x1718);
	j = fmd_redfish_memory(ctx, id, id);
	CHECK(j && !json_object_get(json_object_get(j, "Status"), "Conditions"),
	      "a device not read has Conditions");
	json_decref(j);
	fmd_ctx_free(ctx);

	report("Status.Conditions from Get Health Info", before);
}

/*
 * A directly attached SLD of @total, Volatile Only @vol and Persistent Only
 * @pers, with Partition Alignment @align, all in units of 256 MB, and
 * @active_vol of it volatile now (Get Partition Info, Table 8-310).
 */
/* direct_sld() on @ep, a device made by new_device() */
static struct fmd_sld *direct_sld_on(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
				     uint64_t serial, uint64_t total, uint64_t vol,
				     uint64_t pers, uint64_t align, uint64_t active_vol)
{
	char id[FMD_MAX_ID_LEN];
	uint8_t pl[0x45] = { 0 }, part[0x20] = { 0 };

	put64(part + 0x00, active_vol);		/* Active Volatile Capacity */
	put64(part + 0x08, total - active_vol);	/* Active Persistent Capacity */
	answer(ep, 0x4100, part, sizeof(part));

	answer_identify(ep, serial, 0x03);
	/* Identify Memory Device (4000h), Table 8-309 */
	memcpy(pl, "TEST-1.0", 8);
	put64(pl + 0x10, total);		/* Total Capacity */
	put64(pl + 0x18, vol);			/* Volatile Only Capacity */
	put64(pl + 0x20, pers);			/* Persistent Only Capacity */
	put64(pl + 0x28, align);		/* Partition Alignment */
	answer(ep, 0x4000, pl, sizeof(pl));
	fmd_discover(ctx);

	device_id(id, sizeof(id), serial);
	return fmd_topology_find_sld(&ctx->topology, id);
}

static struct fmd_sld *direct_sld(struct fmd_ctx *ctx,
				  struct cxlmi_endpoint **epp, uint64_t serial,
				  uint64_t total, uint64_t vol, uint64_t pers,
				  uint64_t align, uint64_t active_vol)
{
	*epp = new_device(ctx);
	return direct_sld_on(ctx, *epp, serial, total, vol, pers, align, active_vol);
}

/*
 * Scan Media (4304h), Table 8-327: "Scan Media Physical Address Length:
 * The range of physical addresses to scan. This length shall be in units
 * of 64 bytes", and Bits[5:0] of the address are Reserved. The Redfish
 * Length is in bytes.
 */
static void test_scan_media(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_sld *sld = direct_sld(ctx, &ep, 0x1101, 64, 64, 0, 0, 64);
	int before = failures, rc;
	uint8_t pl[64];
	uint16_t opcode;
	unsigned int sent;
	char id[FMD_MAX_ID_LEN];
	static const char *const bad[] = {
		"{\"PhysicalAddress\": \"0x1000\", \"Length\": 100}",
		"{\"PhysicalAddress\": \"0x1001\", \"Length\": 4096}",
		"{\"PhysicalAddress\": \"0x1000\", \"Length\": 0}",
		"{\"PhysicalAddress\": \"0x1000\", \"Length\": -64}",
	};
	const char *ok = "{\"PhysicalAddress\": \"0x1000\", \"Length\": 4096}";

	/* an SLD on an MCTP endpoint: Scan Media only when allowed */
	ctx->config.allow_mctp_restricted = true;
	CHECK(sld, "no SLD");
	if (!sld)
		goto out;
	snprintf(id, sizeof(id), "%s", sld->base.id);

	answer(ep, 0x4304, NULL, 0);
	rc = fmd_redfish_action_scan_media(ctx, id, id, ok, strlen(ok));
	CHECK(rc == 0, "Scan Media of 4096 bytes: %d", rc);
	last_payload(ep, &opcode, pl, sizeof(pl));
	CHECK(opcode == 0x4304, "last command %04xh", opcode);
	CHECK(get64(pl) == 0x1000, "Scan Media Physical Address %" PRIx64,
	      get64(pl));
	CHECK(get64(pl + 8) == 4096 / 64,
	      "Scan Media Physical Address Length %" PRIu64 " for 4096 bytes",
	      get64(pl + 8));

	/* not in whole 64-byte lines, or empty: refused, nothing sent */
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		sent = commands_sent(ep);
		rc = fmd_redfish_action_scan_media(ctx, id, id, bad[i],
						   strlen(bad[i]));
		CHECK(rc != 0 && commands_sent(ep) == sent,
		      "%s: %d, %u commands sent", bad[i], rc,
		      commands_sent(ep) - sent);
	}
out:
	fmd_ctx_free(ctx);
	report("Scan Media length in 64-byte units", before);
}

/*
 * Life Used (Table 8-315): "The device's used life as a percentage value
 * (0 to 100) of factory-expected life span. ... Returns FFh if not
 * implemented." Only a percentage gives a PredictedMediaLifeLeftPercent.
 */
static void test_life_used(void)
{
	static const uint8_t life[] = { 0, 30, 100, 101, 0xff };
	int before = failures;

	for (size_t i = 0; i < sizeof(life); i++) {
		struct fmd_ctx *ctx = new_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		uint8_t health[0x12] = { 0 };
		char id[FMD_MAX_ID_LEN];
		json_t *m, *left;

		answer_identify(ep, 0x1201, 0x03);
		answer_memdev_identify(ep, 64, 64, 0);
		health[0x03] = life[i];			/* Life Used */
		answer(ep, 0x4200, health, sizeof(health));
		fmd_discover(ctx);

		device_id(id, sizeof(id), 0x1201);
		m = fmd_redfish_memory_metrics(ctx, id, id);
		CHECK(m, "no MemoryMetrics");
		left = json_object_get(json_object_get(m, "HealthData"),
				       "PredictedMediaLifeLeftPercent");
		if (life[i] <= 100)
			CHECK(left && json_integer_value(left) == 100 - life[i],
			      "Life Used %u: %" JSON_INTEGER_FORMAT " left",
			      life[i], left ? json_integer_value(left) : -1);
		else
			CHECK(!left, "Life Used %02xh: %" JSON_INTEGER_FORMAT
			      " left", life[i], json_integer_value(left));
		json_decref(m);
		fmd_ctx_free(ctx);
	}
	report("PredictedMediaLifeLeftPercent from Life Used", before);
}

/* PATCH Memory with @body, and what it sent as Volatile Capacity, or -1 */
static int64_t patch_partition(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
			       const char *id, const char *body, int *rc)
{
	unsigned int sent = commands_sent(ep);
	uint8_t pl[16] = { 0 };
	uint16_t opcode;

	answer(ep, 0x4101, NULL, 0);
	*rc = fmd_redfish_patch_memory(ctx, id, id, body, strlen(body));
	if (commands_sent(ep) == sent)
		return -1;
	if (last_payload(ep, &opcode, pl, sizeof(pl)) < 9 || opcode != 0x4101)
		return -2;
	return (int64_t)get64(pl);
}

/* The chunks the direct-attached Connection of @dev has: how many */
struct direct_chunks {
	const struct fmd_component *dev;
	int conns, chunks;
};

static int count_one_chunk(const struct fmd_mem_chunk *chunk, void *arg)
{
	(void)chunk;
	(*(int *)arg)++;
	return 0;
}

static int direct_conn_chunks(const struct fmd_conn_view *v, void *arg)
{
	struct direct_chunks *d = arg;

	if (v->kind != FMD_CONN_DIRECT || v->device != d->dev)
		return 0;
	d->conns++;
	fmd_conn_for_each_chunk(v, count_one_chunk, &d->chunks);
	return 0;
}

/* Get Partition Info (4100h), Table 8-310, in units of 256 MB */
static void answer_partition(struct cxlmi_endpoint *ep, uint64_t active_vol,
			     uint64_t active_pers, uint64_t next_vol,
			     uint64_t next_pers)
{
	uint8_t part[0x20] = { 0 };

	put64(part + 0x00, active_vol);
	put64(part + 0x08, active_pers);
	put64(part + 0x10, next_vol);
	put64(part + 0x18, next_pers);
	answer(ep, 0x4100, part, sizeof(part));
}

/* The State of the Status of chunk @chunk_id, as served; "" if none */
static void chunk_state(struct fmd_ctx *ctx, const char *id, const char *dom,
			const char *chunk_id, char *state, size_t size,
			char *type, size_t tsize)
{
	json_t *j = fmd_redfish_memory_chunk(ctx, id, dom, chunk_id);
	const char *s = json_string_value(json_object_get(
				json_object_get(j, "Status"), "State"));
	const char *t = json_string_value(json_object_get(j, "AddressRangeType"));

	snprintf(state, size, "%s", s ? s : "");
	snprintf(type, tsize, "%s", t ? t : "");
	json_decref(j);
}

/* The commands 4501h to 4505h, as a CEL that lists them gives them */
static uint64_t security_cmds(void)
{
	uint64_t cmds = 0;

	for (uint16_t op = 0x4501; op <= 0x4505; op++)
		cmds |= fmd_cmd_bit(op);
	return cmds;
}

/* Put @ep among the endpoints opened through the kernel's mailbox */
static void mark_ioctl(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep)
{
	struct cxlmi_endpoint **eps = realloc(ctx->ioctl_eps,
			(ctx->nioctl_eps + 1) * sizeof(*eps));

	if (!eps) {
		printf("FAIL  out of memory\n");
		exit(1);
	}
	ctx->ioctl_eps = eps;
	ctx->ioctl_eps[ctx->nioctl_eps++] = ep;
}

/* The Memory actions served for @mem of @id: how many */
static size_t memory_actions(struct fmd_ctx *ctx, const char *id, const char *mem)
{
	json_t *m = fmd_redfish_memory(ctx, id, mem);
	size_t n = json_object_size(json_object_get(m, "Actions"));

	CHECK(m && json_object_get(m, "SecurityStates"),
	      "%s: no SecurityStates", mem);
	json_decref(m);
	return n;
}

/*
 * Review F15. CXL r4.0 Table 8-308 marks Set Partition Info, Scan Media
 * and the security commands, among others, "O4" for MCTP. Note 4:
 * "Systems capable of management from Mailbox registers and an MCTP-based
 * CCI shall ensure that these commands are not issued as MCTP messages
 * while a device's mailboxes are operational." Each was sent whenever a
 * client asked. Now, unless the operator started cxl-fmd with
 * --allow-mctp-restricted, they are refused (FMD_MCTP_RESTRICTED, 409)
 * with nothing sent or changed, and their action targets are left out;
 * an SLD on a kernel mailbox (ioctl) endpoint is not on MCTP, and an LD
 * of an MLD, reached through a tunnel, is (cxl-fmd's reading).
 */
static void test_o4_gate(void)
{
	static const uint16_t o4[] = {
		0x4101, 0x4103, 0x4302, 0x4304, 0x4400, 0x4401, 0x4501,
		0x4502, 0x4503, 0x4504, 0x4505, 0x4600, 0x4701,
	};
	static const uint16_t not_o4[] = {
		0x4000, 0x4100, 0x4102, 0x4200, 0x4300, 0x4301, 0x4303,
		0x4402, 0x4500, 0x4601, 0x4700, 0x4800, 0x5402,
	};
	static const char vol[] =
		"{\"MemoryChunkSizeMiB\": 1024, \"AddressRangeType\": \"Volatile\"}";
	static const char pmem[] =
		"{\"MemoryChunkSizeMiB\": 1024, \"AddressRangeType\": \"PMEM\"}";
	static const char scan[] = "{\"PhysicalAddress\": \"0x1000\", \"Length\": 4096}";
	static const char set[] = "{\"Passphrase\": \"a\", \"NewPassphrase\": \"b\"}";
	static const char pass[] = "{\"Passphrase\": \"a\"}";
	static const char erase[] = "{\"PassphraseType\": \"User\", \"Passphrase\": \"a\"}";
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_sld *sld = direct_sld(ctx, &ep, 0x1104, 64, 8, 16, 4, 24);
	char id[FMD_MAX_ID_LEN], mld_id[FMD_MAX_ID_LEN], mem[FMD_MAX_ID_LEN + 8];
	char dom_id[FMD_MAX_ID_LEN + 16], vchunk[FMD_MAX_ID_LEN + 16];
	struct fmd_component *dom, *c;
	unsigned int sent;
	json_t *rsp = NULL;
	const char *msg;
	int before = failures, rc, n;

	for (size_t i = 0; i < sizeof(o4) / sizeof(o4[0]); i++)
		CHECK(fmd_mctp_restricted(o4[i]), "%04xh is O4", o4[i]);
	for (size_t i = 0; i < sizeof(not_o4) / sizeof(not_o4[0]); i++)
		CHECK(!fmd_mctp_restricted(not_o4[i]), "%04xh is not O4", not_o4[i]);

	CHECK(sld, "no SLD");
	if (!sld)
		goto out;
	snprintf(id, sizeof(id), "%s", sld->base.id);
	sld->supported_cmds |= security_cmds();
	dom = fmd_first_child_type(&sld->base, FMD_COMPONENT_DOMAIN);
	c = dom ? fmd_first_child_type(dom, FMD_COMPONENT_CHUNK) : NULL;
	CHECK(dom && c, "no domain or chunk");
	if (!dom || !c)
		goto out;
	snprintf(dom_id, sizeof(dom_id), "%s", dom->id);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom_id, c->id);
	CHECK(rc == 0, "delete of the chunk found at discovery: %d", rc);

	/* an SLD on an MCTP endpoint: each one refused, nothing sent */
	CHECK(!fmd_mctp_restricted_allowed(ctx, &sld->base, 0x4101),
	      "Set Partition Info is allowed on MCTP");
	CHECK(fmd_mctp_restricted_allowed(ctx, &sld->base, 0x4100),
	      "Get Partition Info is not allowed");
	sent = commands_sent(ep);
	rc = fmd_redfish_patch_memory(ctx, id, id,
		"{\"CXL\": {\"StagedVolatileSizeMiB\": 10240}}",
		strlen("{\"CXL\": {\"StagedVolatileSizeMiB\": 10240}}"));
	CHECK(rc == FMD_MCTP_RESTRICTED, "PATCH Memory: %d", rc);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom_id, vol, strlen(vol), &rsp);
	CHECK(rc == FMD_MCTP_RESTRICTED && !rsp && !fmd_first_child_type(dom, FMD_COMPONENT_CHUNK),
	      "Volatile chunk POST: %d", rc);
	json_decref(rsp);
	rsp = NULL;
	CHECK(fmd_redfish_action_scan_media(ctx, id, id, scan, strlen(scan)) ==
	      FMD_MCTP_RESTRICTED, "Scan Media");
	CHECK(fmd_redfish_action_set_passphrase(ctx, id, id, set, strlen(set), &msg) ==
	      FMD_MCTP_RESTRICTED, "SetPassphrase");
	CHECK(fmd_redfish_action_set_master_passphrase(ctx, id, id, set, strlen(set), &msg) ==
	      FMD_MCTP_RESTRICTED, "SetMasterPassphrase");
	CHECK(fmd_redfish_action_disable_passphrase(ctx, id, id, pass, strlen(pass), &msg) ==
	      FMD_MCTP_RESTRICTED, "DisablePassphrase");
	CHECK(fmd_redfish_action_disable_master_passphrase(ctx, id, id, pass, strlen(pass), &msg) ==
	      FMD_MCTP_RESTRICTED, "DisableMasterPassphrase");
	CHECK(fmd_redfish_action_freeze_security_state(ctx, id, id, &msg) ==
	      FMD_MCTP_RESTRICTED, "FreezeSecurityState");
	CHECK(fmd_redfish_action_secure_erase_unit(ctx, id, id, erase, strlen(erase), &msg) ==
	      FMD_MCTP_RESTRICTED, "SecureEraseUnit");
	CHECK(commands_sent(ep) == sent, "%u commands sent", commands_sent(ep) - sent);
	CHECK(fmd_redfish_action_freeze_security_state(ctx, id, "nonesuch", &msg) == -ENOENT,
	      "an action on a Memory that is not there");
	n = (int)memory_actions(ctx, id, id);
	CHECK(n == 0, "%d actions served", n);

	/* a PMEM chunk sends nothing, and is made */
	sent = commands_sent(ep);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom_id, pmem, strlen(pmem), &rsp);
	CHECK(rc == 0 && commands_sent(ep) == sent, "PMEM chunk POST: %d", rc);
	json_decref(rsp);
	rsp = NULL;

	/* allowed: a Volatile chunk, which a DELETE without it cannot undo */
	ctx->config.allow_mctp_restricted = true;
	n = (int)memory_actions(ctx, id, id);
	CHECK(n == 7, "%d actions served when allowed", n);
	answer(ep, 0x4101, NULL, 0);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom_id, vol, strlen(vol), &rsp);
	CHECK(rc == 0 && last_opcode(ep) == 0x4101, "allowed Volatile chunk POST: %d", rc);
	snprintf(vchunk, sizeof(vchunk), "%s",
		 json_string_value(json_object_get(rsp, "Id")) ?: "");
	json_decref(rsp);
	rsp = NULL;
	ctx->config.allow_mctp_restricted = false;
	sent = commands_sent(ep);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom_id, vchunk);
	CHECK(rc == FMD_MCTP_RESTRICTED && commands_sent(ep) == sent &&
	      fmd_topology_find_chunk(&ctx->topology, vchunk),
	      "DELETE of a Volatile chunk %s: %d", vchunk, rc);

	/* the same SLD on the kernel's mailbox: sent */
	mark_ioctl(ctx, ep);
	n = (int)memory_actions(ctx, id, id);
	CHECK(n == 7, "%d actions served on a kernel mailbox", n);
	answer(ep, 0x4504, NULL, 0);
	rc = fmd_redfish_action_freeze_security_state(ctx, id, id, &msg);
	CHECK(rc == 0 && last_opcode(ep) == 0x4504,
	      "FreezeSecurityState on a kernel mailbox: %d, %04xh", rc, last_opcode(ep));
	answer(ep, 0x4101, NULL, 0);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom_id, vchunk);
	CHECK(rc == 0 && last_opcode(ep) == 0x4101,
	      "DELETE of the Volatile chunk on a kernel mailbox: %d", rc);

	/* an LD of an MLD: tunnelled, so MCTP, on a kernel mailbox too */
	ep = new_mld(ctx, 0x1105, 2, 0, 4);
	fmd_discover(ctx);
	mark_ioctl(ctx, ep);
	device_id(mld_id, sizeof(mld_id), 0x1105);
	snprintf(mem, sizeof(mem), "%s_ld1", mld_id);
	CHECK(fmd_topology_find_ld(&ctx->topology, mld_id, 1), "no MLD");
	if (fmd_topology_find_ld(&ctx->topology, mld_id, 1))
		fmd_topology_find_ld(&ctx->topology, mld_id, 1)->supported_cmds |=
			security_cmds();
	sent = commands_sent(ep);
	rc = fmd_redfish_action_freeze_security_state(ctx, mld_id, mem, &msg);
	CHECK(rc == FMD_MCTP_RESTRICTED && commands_sent(ep) == sent,
	      "FreezeSecurityState of an MLD's LD: %d", rc);
	rc = fmd_redfish_action_scan_media(ctx, mld_id, mem, scan, strlen(scan));
	CHECK(rc == FMD_MCTP_RESTRICTED && commands_sent(ep) == sent,
	      "Scan Media of an MLD's LD: %d", rc);
	n = (int)memory_actions(ctx, mld_id, mem);
	CHECK(n == 0, "%d actions served for an MLD's LD", n);

	ctx->config.allow_mctp_restricted = true;
	answer(ep, 0x4504, NULL, 0);
	rc = fmd_redfish_action_freeze_security_state(ctx, mld_id, mem, &msg);
	CHECK(rc == 0 && last_opcode(ep) == 0x4504 &&
	      last_tunnel_is(ep, CXLMI_TUNNEL_MLD(1)),
	      "allowed FreezeSecurityState of LD 1: %d, %04xh, to LD 1 %d",
	      rc, last_opcode(ep), last_tunnel_is(ep, CXLMI_TUNNEL_MLD(1)));
out:
	fmd_ctx_free(ctx);
	report("O4 commands are not sent as MCTP messages unless allowed", before);
}

/* POST CXLLogicalDevice.@action of LD @ld of @id with @body: what it returns */
static int ld_sec(struct fmd_ctx *ctx, const char *id, const char *ld,
		  const char *action, const char *body)
{
	const char *msg;

	return fmd_redfish_ld_security_action(ctx, id, id, ld, action, body,
					      body ? strlen(body) : 0, &msg);
}

/* The security actions served on CXLLogicalDevice @ld of @id: a bit each */
static unsigned int ld_sec_served(struct fmd_ctx *ctx, const char *id, const char *ld)
{
	static const char *const names[] = {
		"SetPassphrase", "DisablePassphrase", "Unlock",
		"FreezeSecurityState", "PassphraseSecureErase",
	};
	json_t *r = fmd_redfish_cxl_logical_device(ctx, id, id, ld);
	json_t *acts = json_object_get(r, "Actions");
	unsigned int served = 0;

	for (size_t i = 0; i < 5; i++) {
		char key[64], target[512];
		json_t *a;

		snprintf(key, sizeof(key), "#CXLLogicalDevice.%s", names[i]);
		snprintf(target, sizeof(target),
			 "/redfish/v1/Chassis/%s/PCIeDevices/%s/CXLLogicalDevices/%s"
			 "/Actions/CXLLogicalDevice.%s", id, id, ld, names[i]);
		a = json_object_get(acts, key);
		if (!a)
			continue;
		CHECK(json_string_value(json_object_get(a, "target")) &&
		      !strcmp(json_string_value(json_object_get(a, "target")), target),
		      "%s target", key);
		served |= 1u << i;
	}
	CHECK(r && (served || !acts), "an empty Actions on LD %s", ld);
	json_decref(r);
	return served;
}

/*
 * The payload of the last command sent to @ep is @want (@len bytes):
 * Passphrase Type, 1Fh reserved bytes, and the passphrases, each 20h
 * bytes zero-padded (Tables 8-336 to 8-339)
 */
static bool sent_payload(struct cxlmi_endpoint *ep, uint16_t opcode,
			 const uint8_t *want, size_t len)
{
	uint8_t pl[0x80];
	uint16_t op = 0;
	size_t n = last_payload(ep, &op, pl, sizeof(pl));

	return op == opcode && n == len && !memcmp(pl, want, len);
}

/*
 * Review F17. DSP0288 1.4.0 Table 1 maps Set Passphrase, Disable
 * Passphrase, Freeze Security State, Passphrase Secure Erase and Unlock to
 * the SetPassphrase, DisablePassphrase, FreezeSecurityState,
 * PassphraseSecureErase and Unlock actions of CXLLogicalDevice; cxl-fmd
 * served the first four on Memory, as DSP0288 1.2.0 had them, unless the
 * CEL listed them or not, and no Unlock. They are now served on
 * CXLLogicalDevice, each when the LD's CEL lists its command and it may be
 * sent (review F15), with the parameters of CXLLogicalDevice_v1, and the
 * Memory actions are aliases of them.
 */
static void test_ld_security(void)
{
	static const char user[] = "{\"PassphraseType\": \"User\", \"Passphrase\": \"old\"}";
	static const char master[] = "{\"PassphraseType\": \"Master\", \"Passphrase\": \"old\"}";
	static const char set[] = "{\"PassphraseType\": \"Master\", \"Passphrase\": \"old\","
				  " \"NewPassphrase\": \"new\"}";
	static const char p32[] = "{\"PassphraseType\": \"User\", \"Passphrase\":"
				  " \"0123456789abcdef0123456789abcdef\"}";
	static const char p33[] = "{\"PassphraseType\": \"User\", \"Passphrase\":"
				  " \"0123456789abcdef0123456789abcdefX\"}";
	static const char *const bad[] = {
		"{\"Passphrase\": \"old\"}",					/* no type */
		"{\"PassphraseType\": \"Admin\", \"Passphrase\": \"old\"}",
		"{\"PassphraseType\": \"User\"}",				/* no passphrase */
		"{\"PassphraseType\": \"User\", \"Passphrase\": 7}",
		"not json",
	};
	static const struct {
		uint16_t rc;
		int want;
	} answers[] = {
		{ CXLMI_RET_PASSPHRASE, -EINVAL },
		{ CXLMI_RET_INPUT, -EINVAL },
		{ CXLMI_RET_SECURITY, -EBUSY },
		{ CXLMI_RET_UNSUPPORTED, -EOPNOTSUPP },
		{ CXLMI_RET_BUSY, -EAGAIN },
		{ CXLMI_RET_RETRY, -EAGAIN },
		{ CXLMI_RET_INTERNAL, -EIO },
	};
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_sld *sld = direct_sld(ctx, &ep, 0x1106, 64, 8, 16, 4, 24);
	char id[FMD_MAX_ID_LEN], mld_id[FMD_MAX_ID_LEN], mem[FMD_MAX_ID_LEN + 8];
	uint8_t want[0x60];
	struct fmd_ld *ld;
	const char *msg;
	unsigned int sent;
	int before = failures, rc;

	for (uint16_t op = 0x4500; op <= 0x4505; op++) {
		CHECK(fmd_cmd_bit(op), "no CEL bit for %04xh", op);
		for (uint16_t o = 0x4500; o < op; o++)
			CHECK(fmd_cmd_bit(o) != fmd_cmd_bit(op), "%04xh and %04xh", o, op);
	}

	CHECK(sld, "no SLD");
	if (!sld)
		goto out;
	snprintf(id, sizeof(id), "%s", sld->base.id);
	ctx->config.allow_mctp_restricted = true;

	/* its CEL could not be read: none of them */
	CHECK(!(sld->supported_cmds & security_cmds()), "a CEL not read lists them");
	CHECK(ld_sec_served(ctx, id, "0") == 0, "served with no CEL");
	sent = commands_sent(ep);
	rc = ld_sec(ctx, id, "0", "FreezeSecurityState", "{}");
	CHECK(rc == -EOPNOTSUPP && commands_sent(ep) == sent, "Freeze with no CEL: %d", rc);

	sld->supported_cmds |= security_cmds();
	CHECK(ld_sec_served(ctx, id, "0") == 0x1f, "not all five served");

	/* Set Passphrase (Table 8-336): Master is 00h */
	memset(want, 0, sizeof(want));
	want[0] = 0x00;
	memcpy(want + 0x20, "old", 3);
	memcpy(want + 0x40, "new", 3);
	answer(ep, 0x4501, NULL, 0);
	rc = ld_sec(ctx, id, "0", "SetPassphrase", set);
	CHECK(rc == 0 && sent_payload(ep, 0x4501, want, 0x60), "SetPassphrase Master: %d", rc);
	sent = commands_sent(ep);
	rc = ld_sec(ctx, id, "0", "SetPassphrase", user);	/* no NewPassphrase */
	CHECK(rc == -EINVAL && commands_sent(ep) == sent, "SetPassphrase with no NewPassphrase: %d", rc);

	/* Disable Passphrase (Table 8-337): User is 01h */
	memset(want, 0, sizeof(want));
	want[0] = 0x01;
	memcpy(want + 0x20, "old", 3);
	answer(ep, 0x4502, NULL, 0);
	rc = ld_sec(ctx, id, "0", "DisablePassphrase", user);
	CHECK(rc == 0 && sent_payload(ep, 0x4502, want, 0x40), "DisablePassphrase User: %d", rc);

	/* Unlock (Table 8-338): the user passphrase, and nothing else */
	memset(want, 0, sizeof(want));
	memcpy(want, "old", 3);
	answer(ep, 0x4503, NULL, 0);
	rc = ld_sec(ctx, id, "0", "Unlock", user);
	CHECK(rc == 0 && sent_payload(ep, 0x4503, want, 0x20), "Unlock: %d", rc);
	sent = commands_sent(ep);
	rc = ld_sec(ctx, id, "0", "Unlock", master);
	CHECK(rc == -EINVAL && commands_sent(ep) == sent, "Unlock with Master: %d", rc);

	/* Freeze Security State: no payload; an empty object, or no body */
	answer(ep, 0x4504, NULL, 0);
	rc = ld_sec(ctx, id, "0", "FreezeSecurityState", "{}");
	CHECK(rc == 0 && sent_payload(ep, 0x4504, want, 0), "FreezeSecurityState {}: %d", rc);
	answer(ep, 0x4504, NULL, 0);
	rc = ld_sec(ctx, id, "0", "FreezeSecurityState", NULL);
	CHECK(rc == 0 && sent_payload(ep, 0x4504, want, 0), "FreezeSecurityState: %d", rc);

	/* Passphrase Secure Erase (Table 8-339) */
	memset(want, 0, sizeof(want));
	want[0] = 0x00;
	memcpy(want + 0x20, "old", 3);
	answer(ep, 0x4505, NULL, 0);
	rc = ld_sec(ctx, id, "0", "PassphraseSecureErase", master);
	CHECK(rc == 0 && sent_payload(ep, 0x4505, want, 0x40), "PassphraseSecureErase: %d", rc);

	/* 32 bytes fill the field; 33 are refused, not cut */
	memset(want, 0, sizeof(want));
	want[0] = 0x01;
	memcpy(want + 0x20, "0123456789abcdef0123456789abcdef", 32);
	answer(ep, 0x4502, NULL, 0);
	rc = ld_sec(ctx, id, "0", "DisablePassphrase", p32);
	CHECK(rc == 0 && sent_payload(ep, 0x4502, want, 0x40), "a passphrase of 32 bytes: %d", rc);
	sent = commands_sent(ep);
	rc = ld_sec(ctx, id, "0", "DisablePassphrase", p33);
	CHECK(rc == -EINVAL && commands_sent(ep) == sent, "a passphrase of 33 bytes: %d", rc);
	rc = fmd_redfish_action_disable_passphrase(ctx, id, id,
		"{\"Passphrase\": \"0123456789abcdef0123456789abcdefX\"}",
		strlen("{\"Passphrase\": \"0123456789abcdef0123456789abcdefX\"}"), &msg);
	CHECK(rc == -EINVAL && commands_sent(ep) == sent,
	      "a passphrase of 33 bytes on Memory: %d", rc);

	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		rc = ld_sec(ctx, id, "0", "PassphraseSecureErase", bad[i]);
		CHECK(rc == -EINVAL && commands_sent(ep) == sent, "%s: %d", bad[i], rc);
	}
	CHECK(ld_sec(ctx, id, "1", "Unlock", user) == -ENOENT, "LD 1 of an SLD");
	CHECK(ld_sec(ctx, id, "0", "UnlockUnit", user) == -ENOENT, "an action that is not there");
	CHECK(fmd_redfish_ld_security_action(ctx, id, "other", "0", "Unlock", user,
					     strlen(user), &msg) == -ENOENT,
	      "a PCIeDevice that is not the Chassis'");
	CHECK(commands_sent(ep) == sent, "%u sent for requests refused",
	      commands_sent(ep) - sent);

	/* what the device answers */
	for (size_t i = 0; i < sizeof(answers) / sizeof(answers[0]); i++) {
		answer_rc(ep, 0x4502, answers[i].rc);
		rc = ld_sec(ctx, id, "0", "DisablePassphrase", user);
		CHECK(rc == answers[i].want, "answered %u: %d", answers[i].rc, rc);
	}

	/* the Memory aliases are the same actions: Master is 00h */
	memset(want, 0, sizeof(want));
	want[0] = 0x00;
	memcpy(want + 0x20, "old", 3);
	memcpy(want + 0x40, "new", 3);
	answer(ep, 0x4501, NULL, 0);
	rc = fmd_redfish_action_set_master_passphrase(ctx, id, id,
		"{\"Passphrase\": \"old\", \"NewPassphrase\": \"new\"}",
		strlen("{\"Passphrase\": \"old\", \"NewPassphrase\": \"new\"}"), &msg);
	CHECK(rc == 0 && sent_payload(ep, 0x4501, want, 0x60), "SetMasterPassphrase: %d", rc);
	want[0] = 0x01;
	answer(ep, 0x4501, NULL, 0);
	rc = fmd_redfish_action_set_passphrase(ctx, id, id,
		"{\"Passphrase\": \"old\", \"NewPassphrase\": \"new\"}",
		strlen("{\"Passphrase\": \"old\", \"NewPassphrase\": \"new\"}"), &msg);
	CHECK(rc == 0 && sent_payload(ep, 0x4501, want, 0x60), "Memory SetPassphrase: %d", rc);
	want[0] = 0x00;
	answer(ep, 0x4505, NULL, 0);
	rc = fmd_redfish_action_secure_erase_unit(ctx, id, id, master, strlen(master), &msg);
	CHECK(rc == 0 && sent_payload(ep, 0x4505, want, 0x40), "SecureEraseUnit Master: %d", rc);

	/* a command the CEL does not list: neither served nor sent */
	sld->supported_cmds &= ~fmd_cmd_bit(0x4503);
	CHECK(ld_sec_served(ctx, id, "0") == (0x1f & ~(1u << 2)), "Unlock served with no CEL entry");
	sent = commands_sent(ep);
	rc = ld_sec(ctx, id, "0", "Unlock", user);
	CHECK(rc == -EOPNOTSUPP && commands_sent(ep) == sent, "Unlock with no CEL entry: %d", rc);
	sld->supported_cmds &= ~fmd_cmd_bit(0x4504);
	rc = fmd_redfish_action_freeze_security_state(ctx, id, id, &msg);
	CHECK(rc == -EOPNOTSUPP && commands_sent(ep) == sent,
	      "Memory FreezeSecurityState with no CEL entry: %d", rc);
	sld->supported_cmds |= security_cmds();

	/* and none of them unless they may be sent */
	ctx->config.allow_mctp_restricted = false;
	CHECK(ld_sec_served(ctx, id, "0") == 0, "served on MCTP");
	rc = ld_sec(ctx, id, "0", "Unlock", user);
	CHECK(rc == FMD_MCTP_RESTRICTED && commands_sent(ep) == sent, "Unlock on MCTP: %d", rc);

	/* an LD of an MLD: through the tunnel to it */
	ctx->config.allow_mctp_restricted = true;
	ep = new_mld(ctx, 0x1107, 2, 0, 4);
	fmd_discover(ctx);
	device_id(mld_id, sizeof(mld_id), 0x1107);
	ld = fmd_topology_find_ld(&ctx->topology, mld_id, 1);
	CHECK(ld, "no LD 1");
	if (!ld)
		goto out;
	ld->supported_cmds |= security_cmds();
	CHECK(ld_sec_served(ctx, mld_id, "1") == 0x1f, "LD 1 not served");
	CHECK(ld_sec_served(ctx, mld_id, "0") == 0, "LD 0, whose CEL lists none, served");
	memset(want, 0, sizeof(want));
	memcpy(want, "old", 3);
	answer(ep, 0x4503, NULL, 0);
	rc = ld_sec(ctx, mld_id, "1", "Unlock", user);
	CHECK(rc == 0 && sent_payload(ep, 0x4503, want, 0x20) &&
	      last_tunnel_is(ep, CXLMI_TUNNEL_MLD(1)),
	      "Unlock of LD 1: %d, to LD 1 %d", rc,
	      last_tunnel_is(ep, CXLMI_TUNNEL_MLD(1)));
	snprintf(mem, sizeof(mem), "%s_ld1", mld_id);
	answer(ep, 0x4504, NULL, 0);
	rc = fmd_redfish_action_freeze_security_state(ctx, mld_id, mem, &msg);
	CHECK(rc == 0 && last_opcode(ep) == 0x4504 &&
	      last_tunnel_is(ep, CXLMI_TUNNEL_MLD(1)),
	      "Memory FreezeSecurityState of LD 1: %d, to LD 1 %d", rc,
	      last_tunnel_is(ep, CXLMI_TUNNEL_MLD(1)));
	CHECK(ld_sec(ctx, mld_id, "7", "Unlock", user) == -ENOENT, "an LD that is not there");
out:
	fmd_ctx_free(ctx);
	report("security actions on CXLLogicalDevice", before);
}

/*
 * The CEL of an SLD (Get Supported Logs, then Get Log of the CEL, Table
 * 8-229 ff.) says which security commands it supports: what is served.
 */
static void test_security_cel(void)
{
	static const uint8_t cel_uuid[16] = {
		0x0d, 0xa9, 0xc0, 0xb5, 0xbf, 0x41, 0x4b, 0x78,
		0x8f, 0x79, 0x96, 0xb1, 0x62, 0x3b, 0x3f, 0x17
	};
	static const uint16_t listed[] = { 0x4000, 0x4500, 0x4501, 0x4503, 0x4505 };
	uint8_t logs[8 + 20] = { 0 }, cel[4 * 5] = { 0 };
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	char id[FMD_MAX_ID_LEN];
	struct fmd_sld *sld;
	unsigned int served;
	int before = failures;

	logs[0] = 1;					/* one log */
	memcpy(logs + 8, cel_uuid, 16);
	logs[8 + 16] = sizeof(cel);			/* its Log Size */
	for (size_t i = 0; i < 5; i++) {
		cel[4 * i] = listed[i] & 0xff;
		cel[4 * i + 1] = listed[i] >> 8;
	}
	answer(ep, 0x0400, logs, sizeof(logs));
	answer(ep, 0x0401, cel, sizeof(cel));
	answer_identify(ep, 0x1108, 0x03);
	answer_memdev_identify(ep, 64, 0, 64);
	fmd_discover(ctx);
	device_id(id, sizeof(id), 0x1108);
	sld = fmd_topology_find_sld(&ctx->topology, id);
	CHECK(sld, "no SLD");
	if (sld) {
		ctx->config.allow_mctp_restricted = true;
		CHECK((sld->supported_cmds & security_cmds()) ==
		      (fmd_cmd_bit(0x4501) | fmd_cmd_bit(0x4503) | fmd_cmd_bit(0x4505)),
		      "supported %" PRIx64, sld->supported_cmds);
		served = ld_sec_served(ctx, id, "0");
		/* SetPassphrase, Unlock, PassphraseSecureErase */
		CHECK(served == (1u << 0 | 1u << 2 | 1u << 4), "served %#x", served);
		CHECK(memory_actions(ctx, id, id) == 4,
		      "Memory: ScanMedia, SetPassphrase, SetMasterPassphrase, SecureEraseUnit");
	}
	fmd_ctx_free(ctx);
	report("the CEL says which security actions are served", before);
}

/*
 * Review F15: a Volatile chunk whose Set Partition Info is not Immediate
 * is "the "next" configuration, to become active on the next reset"
 * (Table 8-311), and was published Enabled, in the direct-attached
 * Connection, at once. It is StandbyOffline and in no Connection until
 * Get Partition Info, read again on a re-scan, shows it active; with no
 * change pending and less volatile capacity active, it goes. @dom has
 * the chunk test_set_partition() staged, of 1 GiB, with Next Volatile
 * Capacity 11 GiB (44).
 */
static void test_staged_chunk(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
			      struct fmd_sld *sld, const char *id,
			      struct fmd_component *dom, const char *dom_id)
{
	struct fmd_mem_domain *domain = fmd_to_domain(dom);
	struct fmd_component *c = fmd_first_child_type(dom, FMD_COMPONENT_CHUNK);
	struct fmd_mem_chunk *chunk = c ? fmd_to_chunk(c) : NULL;
	struct direct_chunks d = { .dev = &sld->base };
	char chunk_id[FMD_MAX_ID_LEN], second[FMD_MAX_ID_LEN];
	char state[32], type[16], body[512];
	json_t *rsp = NULL;
	unsigned int sent;
	int rc;

	CHECK(chunk && !c->next_sibling && chunk->staged &&
	      chunk->staged_vmem == 44, "not one chunk staged for 44");
	if (!chunk)
		return;
	snprintf(chunk_id, sizeof(chunk_id), "%s", c->id);

	/* its range is the chunk's: no other chunk is given it */
	CHECK(domain->remaining == domain->capacity - (1024ULL << 20),
	      "%" PRIu64 " MiB remaining of %" PRIu64, domain->remaining >> 20,
	      domain->capacity >> 20);
	chunk_state(ctx, id, dom_id, chunk_id, state, sizeof(state), type, sizeof(type));
	CHECK(!strcmp(state, "StandbyOffline") && !strcmp(type, "Volatile"),
	      "staged chunk: %s, %s", state, type);
	fmd_conn_for_each(ctx, direct_conn_chunks, &d);
	CHECK(d.conns == 1 && d.chunks == 0,
	      "%d direct Connections of the SLD, with %d chunks", d.conns, d.chunks);

	/* a Connection naming it is refused, and nothing is sent */
	snprintf(body, sizeof(body),
		 "{\"Links\": {\"InitiatorEndpoints\": [{\"@odata.id\": "
		 "\"/redfish/v1/Fabrics/CXL/Endpoints/local\"}], "
		 "\"TargetEndpoints\": [{\"@odata.id\": "
		 "\"/redfish/v1/Fabrics/CXL/Endpoints/%s\"}]}, "
		 "\"MemoryChunkInfo\": [{\"MemoryChunk\": {\"@odata.id\": "
		 "\"/redfish/v1/Chassis/%s/MemoryDomains/%s/MemoryChunks/%s\"}}]}",
		 id, id, dom_id, chunk_id);
	sent = commands_sent(ep);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &rsp);
	CHECK(rc == -23 && !rsp && commands_sent(ep) == sent,
	      "Connection to a staged chunk: %d, %u sent", rc,
	      commands_sent(ep) - sent);
	json_decref(rsp);
	rsp = NULL;

	/*
	 * a re-scan while the change is pending: it stays staged (the re-scan
	 * reads Get Health Info and Get Partition Info)
	 */
	answer_partition(ep, 24, 40, 44, 20);
	sent = commands_sent(ep);
	fmd_rescan(ctx);
	CHECK(commands_sent(ep) == sent + 2 && last_opcode(ep) == 0x4100 &&
	      chunk->staged,
	      "pending: %u sent, staged %d", commands_sent(ep) - sent, chunk->staged);

	/* the reset has come: Enabled, and in the Connection */
	answer_partition(ep, 44, 20, 0, 0);
	fmd_rescan(ctx);
	CHECK(!chunk->staged && sld->partition.active_vmem == 44,
	      "active: staged %d, active %" PRIu64, chunk->staged,
	      (uint64_t)sld->partition.active_vmem);
	chunk_state(ctx, id, dom_id, chunk_id, state, sizeof(state), type, sizeof(type));
	CHECK(strcmp(state, "StandbyOffline") && !strcmp(type, "Volatile"),
	      "active chunk: %s, %s", state, type);
	d.conns = d.chunks = 0;
	fmd_conn_for_each(ctx, direct_conn_chunks, &d);
	CHECK(d.conns == 1 && d.chunks == 1, "%d direct Connections, %d chunks",
	      d.conns, d.chunks);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &rsp);
	CHECK(rc == FMD_CONN_EXISTS, "Connection to the active chunk: %d", rc);
	json_decref(rsp);
	rsp = NULL;

	/* with nothing staged, a re-scan sends the SLD only Get Health Info */
	sent = commands_sent(ep);
	fmd_rescan(ctx);
	CHECK(commands_sent(ep) == sent + 1 && last_opcode(ep) == 0x4200,
	      "%u sent with nothing staged", commands_sent(ep) - sent);

	/* another, and the reset leaves it out: it goes, and its room is free */
	answer(ep, 0x4101, NULL, 0);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom_id,
		"{\"MemoryChunkSizeMiB\": 1024, \"AddressRangeType\": \"Volatile\"}",
		strlen("{\"MemoryChunkSizeMiB\": 1024, \"AddressRangeType\": \"Volatile\"}"),
		&rsp);
	snprintf(second, sizeof(second), "%s",
		 rsp ? json_string_value(json_object_get(rsp, "Id")) : "");
	json_decref(rsp);
	rsp = NULL;
	CHECK(rc == 0 && fmd_topology_find_chunk(&ctx->topology, second) &&
	      fmd_topology_find_chunk(&ctx->topology, second)->staged_vmem == 48,
	      "second Volatile chunk: %d", rc);
	CHECK(domain->remaining == domain->capacity - (2048ULL << 20),
	      "%" PRIu64 " MiB remaining", domain->remaining >> 20);
	answer_partition(ep, 44, 20, 0, 0);
	fmd_rescan(ctx);
	CHECK(!fmd_topology_find_chunk(&ctx->topology, second) &&
	      fmd_topology_find_chunk(&ctx->topology, chunk_id) &&
	      domain->remaining == domain->capacity - (1024ULL << 20),
	      "not made active: %s is there %d, %" PRIu64 " MiB remaining", second,
	      fmd_topology_find_chunk(&ctx->topology, second) != NULL,
	      domain->remaining >> 20);

	/* a read that fails keeps what is staged */
	answer(ep, 0x4101, NULL, 0);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom_id,
		"{\"MemoryChunkSizeMiB\": 1024, \"AddressRangeType\": \"Volatile\"}",
		strlen("{\"MemoryChunkSizeMiB\": 1024, \"AddressRangeType\": \"Volatile\"}"),
		&rsp);
	snprintf(second, sizeof(second), "%s",
		 rsp ? json_string_value(json_object_get(rsp, "Id")) : "");
	json_decref(rsp);
	answer_rc(ep, 0x4100, CXLMI_RET_INTERNAL);
	fmd_rescan(ctx);
	CHECK(rc == 0 && fmd_topology_find_chunk(&ctx->topology, second) &&
	      fmd_topology_find_chunk(&ctx->topology, second)->staged,
	      "after a failed read: %d", rc);
}

/*
 * Set Partition Info (4101h). Its Volatile Capacity is "The amount of
 * partitionable capacity that shall be allocated to volatile capacity, in
 * multiples of 256 MB aligned to the partition alignment requirement"
 * (Table 8-311), where "Partitionable capacity is equal to (Total Capacity
 * - Volatile Only Capacity - Persistent Only Capacity)". The Redfish
 * StagedVolatileSizeMiB and StagedNonVolatileSizeMiB are totals, as Get
 * Partition Info's Next capacities are (Table 8-310).
 *
 * The device: 16 GiB, 2 GiB Volatile Only, 4 GiB Persistent Only, so 10 GiB
 * partitionable in steps of 1 GiB; 6 GiB volatile now.
 */
static void test_set_partition(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_sld *sld = direct_sld(ctx, &ep, 0x1102, 64, 8, 16, 4, 24);
	struct fmd_component *dom, *chunk;
	int before = failures, rc;
	int64_t sent;
	char id[FMD_MAX_ID_LEN], dom_id[FMD_MAX_ID_LEN + 16];
	json_t *rsp = NULL;
	const char *st;
	uint8_t pl[16] = { 0 };
	uint16_t opcode = 0;
	static const char *const bad[] = {
		"{\"CXL\": {\"StagedVolatileSizeMiB\": 3000}}",	/* not 256 MB */
		"{\"CXL\": {\"StagedVolatileSizeMiB\": 1024}}",	/* < Volatile Only */
		"{\"CXL\": {\"StagedVolatileSizeMiB\": 13312}}",	/* > partitionable */
		"{\"CXL\": {\"StagedVolatileSizeMiB\": 6656}}",	/* not aligned */
		"{\"CXL\": {\"StagedNonVolatileSizeMiB\": 512}}",	/* < Persistent Only */
	};

	/* Set Partition Info on an MCTP endpoint: only when allowed */
	ctx->config.allow_mctp_restricted = true;
	CHECK(sld, "no SLD");
	if (!sld)
		goto out;
	snprintf(id, sizeof(id), "%s", sld->base.id);

	/* 10 GiB volatile in all: 8 GiB of the partitionable capacity */
	sent = patch_partition(ctx, ep, id,
			       "{\"CXL\": {\"StagedVolatileSizeMiB\": 10240}}", &rc);
	CHECK(rc == 0 && sent == 32, "StagedVolatileSizeMiB 10240: %d, "
	      "Volatile Capacity %" PRId64, rc, sent);
	CHECK(sld->partition.next_vmem == 40 && sld->partition.next_pmem == 24,
	      "next %" PRIu64 "/%" PRIu64, (uint64_t)sld->partition.next_vmem,
	      (uint64_t)sld->partition.next_pmem);

	/* 6 GiB persistent in all: 10 GiB volatile, as above */
	sent = patch_partition(ctx, ep, id,
			       "{\"CXL\": {\"StagedNonVolatileSizeMiB\": 6144}}", &rc);
	CHECK(rc == 0 && sent == 32, "StagedNonVolatileSizeMiB 6144: %d, "
	      "Volatile Capacity %" PRId64, rc, sent);

	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		sent = patch_partition(ctx, ep, id, bad[i], &rc);
		CHECK(rc == -2 && sent == -1, "%s: %d, Volatile Capacity %" PRId64,
		      bad[i], rc, sent);
	}

	/*
	 * A Volatile chunk of 1 GiB adds to the volatile capacity staged:
	 * 10 GiB, so 11 GiB in all, 9 of them partitionable. The chunk of
	 * the whole device is deleted first to make room; it is PMEM, and
	 * sends nothing.
	 */
	dom = fmd_first_child_type(&sld->base, FMD_COMPONENT_DOMAIN);
	chunk = dom ? fmd_first_child_type(dom, FMD_COMPONENT_CHUNK) : NULL;
	CHECK(dom && chunk, "no domain or chunk");
	if (!dom || !chunk)
		goto out;
	snprintf(dom_id, sizeof(dom_id), "%s", dom->id);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom_id, chunk->id);
	CHECK(rc == 0, "delete %s: %d", dom_id, rc);
	answer(ep, 0x4101, NULL, 0);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom_id,
		"{\"MemoryChunkSizeMiB\": 1024, \"AddressRangeType\": \"Volatile\"}",
		strlen("{\"MemoryChunkSizeMiB\": 1024, \"AddressRangeType\": \"Volatile\"}"),
		&rsp);
	st = json_string_value(json_object_get(json_object_get(rsp, "Status"),
					       "State"));
	CHECK(st && !strcmp(st, "StandbyOffline"),
	      "the POST answers a staged chunk as %s", st ? st : "(none)");
	json_decref(rsp);
	last_payload(ep, &opcode, pl, sizeof(pl));
	CHECK(rc == 0 && opcode == 0x4101 && get64(pl) == 36,
	      "Volatile chunk: %d, %04xh, Volatile Capacity %" PRIu64,
	      rc, opcode, get64(pl));
	test_staged_chunk(ctx, ep, sld, id, dom, dom_id);
out:
	fmd_ctx_free(ctx);

	/* Partition Alignment 0: "shall fail with an Unsupported error" */
	ctx = new_ctx();
	ctx->config.allow_mctp_restricted = true;
	sld = direct_sld(ctx, &ep, 0x1103, 64, 32, 32, 0, 32);
	if (sld) {
		snprintf(id, sizeof(id), "%s", sld->base.id);
		sent = patch_partition(ctx, ep, id,
			"{\"CXL\": {\"StagedVolatileSizeMiB\": 8192}}", &rc);
		CHECK(rc == -5 && sent == -1,
		      "no partitionable capacity: %d, Volatile Capacity %" PRId64,
		      rc, sent);
	}
	fmd_ctx_free(ctx);
	report("Set Partition Info of partitionable capacity", before);
}

/*
 * An SLD on a switch port has the switch's endpoint and cannot be reached
 * through it: "Valid targets for the tunneled commands include switch MLD
 * Ports, valid LDs within an MLD, and the LD Pool CCI in a Multi-Headed
 * device" (Section 7.6.7.3.1), and "It is prohibited for switches to
 * support any commands from the Memory Device Command Set" (Table 8-308, note 1).
 * Nothing is sent for it. An MLD on a switch port is reached through the
 * port.
 */
static void test_switch_sld_placeholder(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	char sw_id[FMD_MAX_ID_LEN], id[FMD_MAX_ID_LEN + 16];
	struct fmd_component *sld, *mld;
	int before = failures, rc;
	unsigned int sent;
	const char *scan = "{\"PhysicalAddress\": \"0x0\", \"Length\": 64}";
	const char *ts = "{\"CXLDevice\": {\"Timestamp\": \"2025-11-13T02:13:20Z\"}}";
	const char *part = "{\"CXL\": {\"StagedVolatileSizeMiB\": 0}}";

	/* port 4 has an SLD: Type 3 SLD (04h), LTSSM L0 (04h) */
	answer_identify(ep, 0x5013, 0x00);
	answer_switch_ports(ep, 6, 0x04, 0x04);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	fmd_discover(ctx);

	device_id(sw_id, sizeof(sw_id), 0x5013);
	snprintf(id, sizeof(id), "%.32s_port4_dev", sw_id);
	sld = fmd_topology_find(&ctx->topology, id);
	CHECK(sld && sld->type == FMD_COMPONENT_SLD, "no SLD %s", id);
	if (!sld)
		goto out;

	sent = commands_sent(ep);
	CHECK(fmd_get_device_timestamp(sld) == 0, "a timestamp for the SLD");
	rc = fmd_redfish_patch_pcie_device(ctx, id, id, ts, strlen(ts));
	CHECK(rc == -4, "Set Timestamp of the SLD: %d", rc);
	CHECK(fmd_get_security_state(sld, 0) == 0, "a security state");
	rc = fmd_redfish_action_scan_media(ctx, id, id, scan, strlen(scan));
	CHECK(rc != 0, "Scan Media of the SLD: %d", rc);
	rc = fmd_redfish_patch_memory(ctx, id, id, part, strlen(part));
	CHECK(rc != 0, "Set Partition Info of the SLD: %d", rc);
	rc = fmd_sld_set_partition(ctx, fmd_to_sld(sld), 0, false);
	CHECK(rc != 0, "fmd_sld_set_partition of the SLD: %d", rc);
	CHECK(commands_sent(ep) == sent,
	      "%u commands for the SLD went to the switch",
	      commands_sent(ep) - sent);

	/* the MLD on port 5: through the port */
	snprintf(id, sizeof(id), "%.32s_port5_dev", sw_id);
	mld = fmd_topology_find(&ctx->topology, id);
	CHECK(mld && mld->type == FMD_COMPONENT_MLD, "no MLD %s", id);
	if (mld) {
		answer(ep, 0x0300, (uint8_t[8]){ 1 }, 8);
		CHECK(fmd_get_device_timestamp(mld) == 1, "no MLD timestamp");
		CHECK(last_opcode(ep) == 0x0300 &&
		      last_tunnel_is(ep, CXLMI_TUNNEL_SWITCH(5)),
		      "Get Timestamp: %04xh, through port 5 %d", last_opcode(ep),
		      last_tunnel_is(ep, CXLMI_TUNNEL_SWITCH(5)));
	}
out:
	fmd_ctx_free(ctx);
	report("an SLD on a switch port is not sent commands", before);
}

/*
 * Get DCD Info (5600h), Table 7-65. Total Dynamic Capacity is "in multiples
 * of 256 MB"; libcxlmi returns it in bytes.
 */
static void test_dcd_info(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	uint8_t info[0x54] = { 0 };
	int before = failures;
	char id[FMD_MAX_ID_LEN];
	struct fmd_sld *sld;

	answer_identify(ep, 0xdc, 0x03);
	answer_memdev_identify(ep, 64, 64, 0);

	info[0x00] = 1;				/* Number of Hosts */
	info[0x01] = 1;				/* Number of Supported DC Regions */
	put16(info + 0x04, 0x07);		/* Free, Contiguous, Prescriptive */
	put16(info + 0x08, 0x03);		/* Tag-based, Prescriptive */
	put64(info + 0x0c, 4);			/* Total Dynamic Capacity: 1 GiB */
	put64(info + 0x14, 1ULL << 28);		/* Region 0: 256 MB blocks */
	answer(ep, 0x5600, info, sizeof(info));

	fmd_discover(ctx);

	device_id(id, sizeof(id), 0xdc);
	sld = fmd_topology_find_sld(&ctx->topology, id);
	CHECK(sld && sld->dcd, "no DCD %s", id);
	if (sld && sld->dcd) {
		json_t *cap = fmd_redfish_dc_capabilities(&sld->base, id, id);

		CHECK(sld->dcd->total_dc_capacity == 4ULL << 28,
		      "total dynamic capacity %" PRIu64 " bytes",
		      sld->dcd->total_dc_capacity);
		CHECK(cap && json_integer_value(json_object_get(cap,
		      "TotalDynamicCapacityMiB")) == 1024,
		      "TotalDynamicCapacityMiB %lld", cap ? (long long)
		      json_integer_value(json_object_get(cap,
		      "TotalDynamicCapacityMiB")) : -1);
		/* Bit[3] of the add policies must be 0: three are supported */
		CHECK(cap && json_array_size(json_object_get(cap,
		      "AddCapacityPoliciesSupported")) == 3, "add policies");
		json_decref(cap);
	}

	/*
	 * Draining the Dynamic Capacity Event Log. It is read until Get Event
	 * Records returns no records, whatever More Event Records (Bit[1] of
	 * its Flags) says: "After clearing log entries, the Get Event Records
	 * command should be used to confirm that all entries have been
	 * cleared from the log to ensure that the notification trigger has
	 * been re-armed" (Section 8.2.10.2.8). One record, no more said; then
	 * none.
	 */
	if (sld && sld->dcd) {
		uint8_t page[0x20 + 0x80] = { 0 };

		page[0x00] = 0x00;			/* not More Event Records */
		put16(page + 0x14, 1);			/* Event Record Count */
		put16(page + 0x20 + 0x14, 7);		/* Event Record Handle */
		answer(ep, 0x0100, page, sizeof(page));
		answer_rc(ep, 0x0101, CXLMI_RET_SUCCESS);
		memset(page, 0, sizeof(page));
		answer(ep, 0x0100, page, 0x20);

		fmd_dcd_poll_events(ctx);
		CHECK(last_opcode(ep) == 0x0100,
		      "the log was not read again after it was cleared: "
		      "last command %04xh", last_opcode(ep));
	}

	fmd_ctx_free(ctx);
	report("Get DCD Info", before);
}

/*
 * A one-host DCD (an SLD) with region 0 at 1 GiB, 1 GiB long, in 256 MB
 * blocks, with Attributes1 @flags, and one 256 MB extent at its base tagged
 * dc_tag. The refresh after a command the device accepts is answered as
 * discovery was: Get Host DC Region Configuration (5601h, Tables 7-67 and
 * 7-68), Get DC Region Extent Lists (5603h, Tables 7-70 and 7-71), and
 * Dynamic Capacity List Tags (5608h) unsupported.
 */
static const uint8_t dc_tag[16] = {
	0x6f, 0x1a, 0x2c, 0x3e, 0, 0, 0x40, 0, 0x80, 0, 0, 0, 0, 0, 0, 0x01,
};

static void answer_dc_refresh(struct cxlmi_endpoint *ep, uint8_t flags)
{
	uint8_t regions[0x04 + 0x28 + 0x10] = { 0 };
	uint8_t extents[0x18 + 0x28] = { 0 };

	regions[0x02] = 1;			/* Number of Available Regions */
	regions[0x03] = 1;			/* Number of Regions Returned */
	put64(regions + 0x04, 1ULL << 30);	/* Region Base */
	put64(regions + 0x0c, 4);		/* Region Decode Length, 256 MB units */
	put64(regions + 0x14, 1ULL << 30);	/* Region Length */
	put64(regions + 0x1c, 1ULL << 28);	/* Region Block Size */
	regions[0x24] = flags;			/* Attributes1 */
	put16(regions + 0x2c, 64);		/* Number of Extents Supported */
	put16(regions + 0x30, 63);		/* Number of Extents Available */
	put16(regions + 0x34, 16);		/* Number of Tags Supported */
	put16(regions + 0x38, 15);		/* Number of Tags Available */
	answer(ep, 0x5601, regions, sizeof(regions));

	put16(extents + 0x08, 1);		/* Number of Extents Returned */
	put16(extents + 0x0c, 1);		/* Total Number of Extents */
	put64(extents + 0x18, 1ULL << 30);	/* Starting DPA */
	put64(extents + 0x20, 1ULL << 28);	/* Length */
	memcpy(extents + 0x28, dc_tag, 16);	/* Tag */
	answer(ep, 0x5603, extents, sizeof(extents));

	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
}

static struct fmd_component *hw_dcd(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
				    uint64_t serial, uint8_t flags)
{
	uint8_t info[0x54] = { 0 };
	char id[FMD_MAX_ID_LEN];
	struct fmd_component *dev;

	answer_identify(ep, serial, 0x03);
	answer_memdev_identify(ep, 64, 64, 0);
	info[0x00] = 1;				/* Number of Hosts */
	info[0x01] = 1;				/* Number of Supported DC Regions */
	put16(info + 0x04, 0x07);		/* Free, Contiguous, Prescriptive */
	put16(info + 0x08, 0x03);		/* Tag-based, Prescriptive */
	put64(info + 0x0c, 4);			/* Total Dynamic Capacity: 1 GiB */
	put64(info + 0x14, 1ULL << 28);		/* Region 0: 256 MB blocks */
	answer(ep, 0x5600, info, sizeof(info));
	answer_dc_refresh(ep, flags);

	fmd_discover(ctx);
	device_id(id, sizeof(id), serial);
	dev = fmd_topology_find(&ctx->topology, id);
	CHECK(dev && fmd_memdev_dcd(dev) && fmd_dc_find_region(dev, 0, 0) &&
	      fmd_dc_find_extent(dev, 0, 1ULL << 30), "no DCD %s with its region and extent", id);
	if (!dev || !fmd_dc_find_region(dev, 0, 0) || !fmd_dc_find_extent(dev, 0, 1ULL << 30))
		return NULL;
	return dev;
}

/*
 * A jansson allocator that fails its oom_at-th call (counted from 0), on
 * whichever thread makes it
 */
static atomic_int oom_calls, oom_at = -1;
static json_malloc_t oom_saved_malloc;
static json_free_t oom_saved_free;

static void *oom_malloc(size_t size)
{
	if (atomic_fetch_add(&oom_calls, 1) == atomic_load(&oom_at))
		return NULL;
	return oom_saved_malloc(size);
}

static void oom_arm(int at)
{
	json_get_alloc_funcs(&oom_saved_malloc, &oom_saved_free);
	atomic_store(&oom_calls, 0);
	atomic_store(&oom_at, at);
	json_set_alloc_funcs(oom_malloc, oom_saved_free);
}

static void oom_disarm(void)
{
	json_set_alloc_funcs(oom_saved_malloc, oom_saved_free);
	atomic_store(&oom_at, -1);
}

/*
 * The 501 for $-parameters (review F18) when memory runs out: the body is
 * all of it or none, never one with a message missing or with no
 * @Message.ExtendedInfo, and a list of parameters that could not be
 * collected in full is no body. Each allocation of jansson is made to
 * fail in turn, until the body is made.
 */
static void test_unsupported_query_oom(void)
{
	json_t *found = json_pack("[s, s]", "$top", "$skip");
	json_t *ref = fmd_redfish_unsupported_query_body(found, 2), *got, *bad;
	int before = failures, nulls = 0, k;

	CHECK(ref && json_array_size(json_object_get(json_object_get(ref, "error"),
						     "@Message.ExtendedInfo")) == 2,
	      "no body for $top and $skip");
	CHECK(!fmd_redfish_unsupported_query_body(NULL, 1) &&
	      !fmd_redfish_unsupported_query_body(found, 3) &&
	      !fmd_redfish_unsupported_query_body(found, 0),
	      "a body for parameters not all collected");
	bad = json_pack("[s, i]", "$top", 1);
	CHECK(!fmd_redfish_unsupported_query_body(bad, 2), "a body for a parameter not a string");
	json_decref(bad);

	for (k = 0; k < 200; k++) {
		oom_arm(k);
		got = fmd_redfish_unsupported_query_body(found, 2);
		oom_disarm();
		if (!got) {
			nulls++;
			continue;
		}
		CHECK(json_equal(got, ref), "allocation %d failed: a body not whole", k);
		json_decref(got);
		if (atomic_load(&oom_calls) <= k)	/* nothing failed: done */
			break;
	}
	CHECK(nulls > 0 && k < 200, "%d allocations failed to no body, stopped at %d", nulls, k);
	json_decref(ref);
	json_decref(found);
	report("a 501 for $-parameters is whole or not made", before);
}

/* The status of @request sent to 127.0.0.1:@port, or -1 */
static int http_status(uint16_t port, const char *request)
{
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(port) };
	char buf[64] = { 0 };
	int fd, status = -1;
	size_t len = strlen(request);
	ssize_t got;

	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	if (!connect(fd, (struct sockaddr *)&sa, sizeof(sa)) &&
	    write(fd, request, len) == (ssize_t)len) {
		got = read(fd, buf, sizeof(buf) - 1);
		if (got > 0 && sscanf(buf, "HTTP/1.%*d %d", &status) != 1)
			status = -1;
	}
	close(fd);
	return status;
}

/*
 * A request with a $-parameter is answered 501 though memory runs out
 * (review F18): the first allocation the request makes fails. It was the
 * list of $-parameters, and the request was then carried out as if it had
 * none: GET /redfish/v1/Chassis?$top=1 answered 200.
 */
static void test_unsupported_query_oom_server(void)
{
	static const char req[] = "GET /redfish/v1/Chassis?$top=1 HTTP/1.1\r\n"
				  "Host: localhost\r\nConnection: close\r\n\r\n";
	struct fmd_ctx *ctx = new_ctx();
	const union MHD_DaemonInfo *info;
	int before = failures, status;
	uint16_t port;

	ctx->config.port = 0;		/* any free port */
	ctx->config.http_threads = 1;
	if (fmd_redfish_start(ctx)) {
		CHECK(0, "the HTTP server did not start");
		goto out;
	}
	info = MHD_get_daemon_info(ctx->redfish.daemon, MHD_DAEMON_INFO_BIND_PORT);
	port = info ? info->port : 0;
	CHECK(port, "no port");
	if (!port)
		goto stop;

	status = http_status(port, req);
	CHECK(status == 501, "with memory: %d", status);

	oom_arm(0);
	status = http_status(port, req);
	oom_disarm();
	CHECK(status == 501, "its first allocation failed: %d", status);
stop:
	fmd_redfish_stop(ctx);
out:
	fmd_ctx_free(ctx);
	report("a request with a $-parameter is 501 when memory runs out", before);
}

/*
 * An Id names one component (review F10): a second component with an Id
 * the topology has is refused, before anything of the topology changes,
 * so that lookup cannot find one and hide the other. The first is kept.
 * A refused component is freed by fmd_topology_add(), so the test frees
 * neither: with the refusal gone, it fails on the checks, not on a double
 * free (ASan reports a leak instead if the refusal does not free).
 */
static void test_duplicate_id_refused(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct fmd_topology *topo = &ctx->topology;
	struct fmd_sld *a = fmd_sld_create("dup_dev"), *b = fmd_sld_create("dup_dev");
	struct fmd_host *h = fmd_host_create("dup_dev");
	struct fmd_component *first_child, *c;
	unsigned int added;
	int count, devices, hosts, dups;
	uint32_t generation;
	int before = failures, rc;

	rc = fmd_topology_add(topo, &a->base, NULL);
	CHECK(rc == 0, "first add: %d", rc);

	count = topo->components.count;
	added = topo->added;
	generation = topo->generation;
	devices = topo->root->device_count;
	hosts = topo->root->host_count;
	first_child = topo->root->base.first_child;

	/* the same Id, of the same type and of another */
	rc = fmd_topology_add(topo, &b->base, NULL);
	CHECK(rc == -EEXIST, "second SLD dup_dev: %d", rc);
	rc = fmd_topology_add(topo, &h->base, NULL);
	CHECK(rc == -EEXIST, "host dup_dev: %d", rc);

	CHECK(topo->components.count == count && topo->added == added &&
	      topo->generation == generation && topo->root->device_count == devices &&
	      topo->root->host_count == hosts && topo->root->base.first_child == first_child,
	      "the topology changed: %d/%d components, generation %u/%u",
	      topo->components.count, count, topo->generation, generation);
	dups = 0;
	for (c = topo->root->base.first_child; c; c = c->next_sibling)
		dups += !strcmp(c->id, "dup_dev");
	CHECK(dups == 1, "%d components dup_dev under the root", dups);
	CHECK(fmd_topology_find(topo, "dup_dev") == &a->base, "dup_dev is not the first");

	/*
	 * b and h are not the test's after the add: a refusal freed them,
	 * and an add that went through gave them to the topology. Freeing
	 * them here would free twice whenever the refusal is gone.
	 */
	fmd_ctx_free(ctx);
	report("a second component with an Id is refused", before);
}

/*
 * A size in MiB that no byte count of 64 bits holds is refused before
 * anything is sent (review F11). MemoryChunkSizeMiB 2^44 + 256 wrapped to
 * 256 MiB, which Set LD Allocations (5402h) then gave; Length 2^44 + 256
 * of a DC add to 256 MiB, which Initiate Dynamic Capacity Add (5604h) then
 * asked for, though Length is "The number of bytes of capacity to add"
 * (Table 7-72). The same requests with 256 do send, so the mock sees it.
 */
static void test_mib_out_of_range_sends_nothing(void)
{
	static const char *const sizes[] = { "17592186044672", "17592186044416",
					     "-1", "0" };
	struct fmd_ctx *ctx = new_ctx();
	/* 2 x 1 GiB, of 2.25 GiB: room for a chunk of 256 MiB */
	struct cxlmi_endpoint *ep = new_mld_sized(ctx, 0x1170, 2, 0, 4,
						  (2ULL << 30) + (256ULL << 20));
	struct fmd_mem_domain *domain;
	struct fmd_component *dev;
	char id[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16], body[256];
	uint8_t alloc[4 + 16] = { 0 }, set[4 + 16] = { 0 };
	const char *msg = NULL;
	int before = failures, rc, chunks;
	unsigned int sent;
	json_t *resp = NULL, *task = NULL;

	fmd_discover(ctx);
	device_id(id, sizeof(id), 0x1170);
	snprintf(dom, sizeof(dom), "%s_domain0", id);
	domain = fmd_topology_find_domain(&ctx->topology, dom);
	CHECK(domain, "no domain %s", dom);
	if (!domain)
		goto dcd;
	chunks = fmd_component_count_children(&domain->base, FMD_COMPONENT_CHUNK);

	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		snprintf(body, sizeof(body),
			 "{\"MemoryChunkSizeMiB\": %s, \"InterleaveSets\": [{\"Memory\": "
			 "{\"@odata.id\": \"/redfish/v1/Chassis/%s/Memory/%s_ld0\"}}]}",
			 sizes[i], id, id);
		sent = commands_sent(ep);
		rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
		CHECK(rc == -10 && !resp && commands_sent(ep) == sent &&
		      fmd_component_count_children(&domain->base,
						   FMD_COMPONENT_CHUNK) == chunks,
		      "MemoryChunkSizeMiB %s: %d, %u commands sent", sizes[i], rc,
		      commands_sent(ep) - sent);
		json_decref(resp);
		resp = NULL;
	}

	/* 256 MiB: LD 0 goes from 4 to 5 units of 256 MB */
	alloc[0] = 2;				/* Number of LDs */
	alloc[3] = 1;				/* LD Allocation List Length */
	put64(alloc + 4, 4);			/* Range 1 Allocation Multiplier */
	answer(ep, 0x5401, alloc, sizeof(alloc));
	set[0] = 1;				/* Number of LDs */
	put64(set + 4, 5);			/* LD 0 as it is after */
	answer(ep, 0x5402, set, sizeof(set));
	snprintf(body, sizeof(body),
		 "{\"MemoryChunkSizeMiB\": 256, \"InterleaveSets\": [{\"Memory\": "
		 "{\"@odata.id\": \"/redfish/v1/Chassis/%s/Memory/%s_ld0\"}}]}", id, id);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == 0 && last_opcode(ep) == 0x5402,
	      "MemoryChunkSizeMiB 256: %d, last %04xh", rc, last_opcode(ep));
	json_decref(resp);

dcd:
	fmd_ctx_free(ctx);

	ctx = new_ctx();
	ep = new_device(ctx);
	dev = hw_dcd(ctx, ep, 0x1171, 0);
	if (!dev)
		goto out;
	device_id(id, sizeof(id), 0x1171);
	for (size_t i = 0; i < 2; i++) {
		snprintf(body, sizeof(body),
			 "{\"Policy\": \"Free\", \"RegionNumber\": 0, \"Length\": %s, "
			 "\"Tag\": \"6f1a2c3e-0000-4000-8000-0000000000aa\"}", sizes[i]);
		sent = commands_sent(ep);
		rc = fmd_redfish_action_dc_add(ctx, id, id, "0", body, strlen(body), &msg,
					       &task);
		CHECK(rc == -EINVAL && commands_sent(ep) == sent,
		      "DC add Length %s: %d, %u commands sent", sizes[i], rc,
		      commands_sent(ep) - sent);
	}
	answer(ep, 0x5604, NULL, 0);
	snprintf(body, sizeof(body),
		 "{\"Policy\": \"Free\", \"RegionNumber\": 0, \"Length\": 256, "
		 "\"Tag\": \"6f1a2c3e-0000-4000-8000-0000000000aa\"}");
	sent = commands_sent(ep);
	fmd_redfish_action_dc_add(ctx, id, id, "0", body, strlen(body), &msg, &task);
	json_decref(task);
	CHECK(commands_sent(ep) > sent, "DC add Length 256: nothing sent");
out:
	fmd_ctx_free(ctx);
	report("a size in MiB past 2^44 - 1 sends nothing", before);
}

/*
 * What a DCD Management command the device refused comes to. Initiate
 * Dynamic Capacity Add (5604h) "shall fail with Invalid Input", "with
 * Invalid Extent List", "with Resources Exhausted" and "with Retry Required"
 * (Section 7.6.7.6.5); Release (5605h) also "with Invalid Physical Address"
 * (Section 7.6.7.6.6); Set DC Region Configuration (5602h) "shall fail with
 * Unsupported" while blocks are allocated (Section 7.6.7.6.3). A command
 * libcxlmi could not carry, or whose response it could not read, has an
 * outcome that is not known.
 */
static void test_dc_return_codes(void)
{
	static const struct { uint16_t rc; int err; } add[] = {
		{ CXLMI_RET_INPUT, -EINVAL },
		{ CXLMI_RET_EXTLIST, -EINVAL },
		{ CXLMI_RET_RESOURCEEXHAUSTED, -ENOSPC },
		{ CXLMI_RET_RETRY, -EAGAIN },
		{ CXLMI_RET_BUSY, -EAGAIN },
		{ CXLMI_RET_INTERNAL, -EIO },
	};
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_component *dev = hw_dcd(ctx, ep, 0xd1, 0);
	struct fmd_dc_extent *ext;
	int before = failures, rc;

	if (!dev)
		goto out;

	/*
	 * 5608h answered Unsupported at discovery: the extents are kept, with
	 * no tag list, and none of them pending.
	 */
	CHECK(!fmd_memdev_dcd(dev)->tags.known && fmd_memdev_dcd(dev)->tags.unsupported &&
	      fmd_dc_find_extent(dev, 0, 1ULL << 30) &&
	      !fmd_dc_find_extent(dev, 0, 1ULL << 30)->pending,
	      "a device without 5608h: known %d, unsupported %d",
	      fmd_memdev_dcd(dev)->tags.known, fmd_memdev_dcd(dev)->tags.unsupported);

	for (size_t i = 0; i < sizeof(add) / sizeof(add[0]); i++) {
		answer_rc(ep, 0x5604, add[i].rc);
		rc = fmd_dc_add(ctx, dev, 0, FMD_DC_POLICY_FREE, 0, 1ULL << 28,
				dc_tag, NULL, 0);
		CHECK(rc == add[i].err, "5604h return code %u: %d, not %d",
		      add[i].rc, rc, add[i].err);
	}

	/*
	 * a payload where 5604h has none: the device answered, and libcxlmi
	 * cannot read the response; whether the add was carried out is not
	 * known, and the host is to be read again
	 */
	answer(ep, 0x5604, (uint8_t[4]){ 0 }, 4);
	rc = fmd_dc_add(ctx, dev, 0, FMD_DC_POLICY_FREE, 0, 1ULL << 28,
			dc_tag, NULL, 0);
	CHECK(rc == -EREMOTEIO && fmd_dc_sync_behind(fmd_dc_host_sync(dev, 0)),
	      "5604h with a response that cannot be read: %d, host 0 %d", rc,
	      fmd_dc_host_sync(dev, 0));

	ext = fmd_dc_find_extent(dev, 0, 1ULL << 30);
	answer_rc(ep, 0x5605, CXLMI_RET_PADDR);
	rc = fmd_dc_release(ctx, dev, 0, FMD_DC_REL_POLICY_PRESCRIPTIVE, false,
			    false, 0, dc_tag, &ext, 1);
	CHECK(rc == -EINVAL, "5605h Invalid Physical Address: %d", rc);

	answer_rc(ep, 0x5605, CXLMI_RET_RESOURCEEXHAUSTED);
	rc = fmd_dc_release(ctx, dev, 0, FMD_DC_REL_POLICY_TAG_BASED, false,
			    false, 1ULL << 29, dc_tag, NULL, 0);
	CHECK(rc == -ENOSPC, "5605h Resources Exhausted: %d", rc);

	answer_rc(ep, 0x5606, CXLMI_RET_INPUT);
	rc = fmd_dc_reference(ctx, dev, dc_tag, true);
	CHECK(rc == -EINVAL, "5606h Invalid Input: %d", rc);

	answer_rc(ep, 0x5607, CXLMI_RET_RETRY);
	rc = fmd_dc_reference(ctx, dev, dc_tag, false);
	CHECK(rc == -EAGAIN, "5607h Retry Required: %d", rc);

	/*
	 * cxl-fmd refuses 5602h itself while it knows of an extent; the
	 * device's refusal is seen once that extent has been released.
	 */
	fmd_topology_remove(&ctx->topology, &ext->base);
	answer_rc(ep, 0x5602, CXLMI_RET_UNSUPPORTED);
	rc = fmd_dc_set_region_config(ctx, dev, fmd_dc_find_region(dev, 0, 0),
				      1ULL << 28, false);
	CHECK(rc == -EBUSY, "5602h Unsupported: %d", rc);
out:
	fmd_ctx_free(ctx);
	report("a DCD's return codes", before);
}

static bool all_zero(const uint8_t *p, size_t n)
{
	while (n--) {
		if (*p++)
			return false;
	}
	return true;
}

/*
 * Fields a policy leaves reserved are sent as zero. Table 7-72 (5604h):
 * Region Number (03h) and Tag (0Ch) are "reserved when the Selection Policy
 * is set to Prescriptive", Length (04h) "when the Selection Policy is set to
 * Prescriptive or Enable Shared Access". Table 7-73 (5605h): Length (04h)
 * and Tag (0Ch) are reserved "when the Removal Policy is set to
 * Prescriptive". The device refuses each command, so that it is the last
 * one sent. A Free Length that is not a multiple of the region's block size
 * is not sent.
 */
static void test_dc_reserved_fields(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_component *dev = hw_dcd(ctx, ep, 0xd2, 0);
	struct fmd_dc_extent *ext;
	uint8_t pl[256];
	uint16_t op;
	unsigned int sent;
	size_t n;
	int before = failures, rc;

	if (!dev)
		goto out;
	ext = fmd_dc_find_extent(dev, 0, 1ULL << 30);

	answer_rc(ep, 0x5604, CXLMI_RET_INPUT);
	fmd_dc_add(ctx, dev, 0, FMD_DC_POLICY_PRESCRIPTIVE, 3, 1ULL << 28,
		   dc_tag, &ext, 1);
	n = last_payload(ep, &op, pl, sizeof(pl));
	CHECK(op == 0x5604 && n >= 0x48 && pl[0x02] == 2 && pl[0x03] == 0 &&
	      all_zero(pl + 0x04, 8) && all_zero(pl + 0x0c, 16) &&
	      get64(pl + 0x20) == 1ULL << 30,
	      "Prescriptive add: %04xh, region %u, length %" PRIu64 ", tag %s",
	      op, pl[0x03], get64(pl + 0x04),
	      all_zero(pl + 0x0c, 16) ? "zero" : "sent");

	answer_rc(ep, 0x5604, CXLMI_RET_INPUT);
	fmd_dc_add(ctx, dev, 0, FMD_DC_POLICY_SHARED_ACCESS, 0, 1ULL << 28,
		   dc_tag, NULL, 0);
	n = last_payload(ep, &op, pl, sizeof(pl));
	CHECK(op == 0x5604 && n >= 0x20 && pl[0x02] == 3 &&
	      all_zero(pl + 0x04, 8) && !memcmp(pl + 0x0c, dc_tag, 16),
	      "Enable Shared Access: %04xh, length %" PRIu64, op, get64(pl + 0x04));

	answer_rc(ep, 0x5605, CXLMI_RET_INPUT);
	fmd_dc_release(ctx, dev, 0, FMD_DC_REL_POLICY_PRESCRIPTIVE, false, false,
		       1ULL << 28, dc_tag, &ext, 1);
	n = last_payload(ep, &op, pl, sizeof(pl));
	CHECK(op == 0x5605 && n >= 0x48 && (pl[0x02] & 0x0f) == 1 &&
	      all_zero(pl + 0x04, 8) && all_zero(pl + 0x0c, 16),
	      "Prescriptive release: %04xh, length %" PRIu64 ", tag %s",
	      op, get64(pl + 0x04), all_zero(pl + 0x0c, 16) ? "zero" : "sent");

	sent = commands_sent(ep);
	rc = fmd_dc_add(ctx, dev, 0, FMD_DC_POLICY_FREE, 0, 100ULL << 20,
			dc_tag, NULL, 0);
	CHECK(rc == -EINVAL && commands_sent(ep) == sent,
	      "a Length of 100 MB in 256 MB blocks: %d, %u commands sent",
	      rc, commands_sent(ep) - sent);
out:
	fmd_ctx_free(ctx);
	report("reserved fields of a DCD request", before);
}

/*
 * A DCD MLD of @nr LDs, each LD a host (Host ID = LD-ID, Table 7-67), with
 * two DC regions: region 0 unavailable ("Report 0 if the region is
 * unavailable", Table 8-347) and region 1 in 256 MB blocks. Discovery is
 * left without answers to 5601h, so each host is then refreshed on its own,
 * with the answers its test queues: the order discovery walks the LDs in
 * does not matter.
 */
static struct fmd_component *hw_dcd_mld(struct fmd_ctx *ctx, struct cxlmi_endpoint **epp,
					 uint64_t serial, uint8_t nr)
{
	struct cxlmi_endpoint *ep = new_mld(ctx, serial, nr, 0, 4);
	uint8_t info[0x54] = { 0 };
	char id[FMD_MAX_ID_LEN];
	struct fmd_component *dev;

	info[0x00] = nr;			/* Number of Hosts */
	info[0x01] = 2;				/* Number of Supported DC Regions */
	put16(info + 0x04, 0x07);		/* Free, Contiguous, Prescriptive */
	put16(info + 0x08, 0x03);		/* Tag-based, Prescriptive */
	put64(info + 0x0c, 8);			/* Total Dynamic Capacity: 2 GiB */
	put64(info + 0x14, 1ULL << 28);		/* Region 0: 256 MB blocks */
	put64(info + 0x1c, 1ULL << 28);		/* Region 1: 256 MB blocks */
	answer(ep, 0x5600, info, sizeof(info));
	fmd_discover(ctx);
	cxlmi_mock_clear_responses(ep);

	device_id(id, sizeof(id), serial);
	dev = fmd_topology_find(&ctx->topology, id);
	CHECK(dev && fmd_memdev_dcd(dev), "no DCD MLD %s", id);
	*epp = ep;
	return dev && fmd_memdev_dcd(dev) ? dev : NULL;
}

/*
 * Get Host DC Region Configuration (5601h, Tables 7-67 and 7-68): region 0
 * with no length, region 1 at @base, @decode_units of 256 MB decoded,
 * @len long, in 256 MB blocks, with Attributes1 @flags.
 */
static void answer_dc_regions(struct cxlmi_endpoint *ep, uint64_t base,
			      uint64_t decode_units, uint64_t len, uint8_t flags)
{
	uint8_t pl[0x04 + 2 * 0x28 + 0x10] = { 0 };
	uint8_t *r1 = pl + 0x04 + 0x28, *tail = pl + 0x04 + 2 * 0x28;

	pl[0x02] = 2;				/* Number of Available Regions */
	pl[0x03] = 2;				/* Number of Regions Returned */
	put64(r1 + 0x00, base);			/* Region Base */
	put64(r1 + 0x08, decode_units);		/* Region Decode Length */
	put64(r1 + 0x10, len);			/* Region Length */
	put64(r1 + 0x18, 1ULL << 28);		/* Region Block Size */
	r1[0x20] = flags;			/* Attributes1 */
	put16(tail + 0x00, 64);			/* Number of Extents Supported */
	put16(tail + 0x04, 63);			/* Number of Extents Available */
	put16(tail + 0x08, 16);			/* Number of Tags Supported */
	put16(tail + 0x0c, 15);			/* Number of Tags Available */
	answer(ep, 0x5601, pl, sizeof(pl));
}

struct dc_ext {
	uint64_t dpa, len;
	const uint8_t *tag;
	uint16_t seq;
};

/*
 * One page of Get DC Region Extent Lists (5603h, Tables 7-71 and 8-230):
 * @n extents from Starting Extent Index @start of @total, generation @gen.
 */
static void answer_dc_extents(struct cxlmi_endpoint *ep, uint32_t gen, uint32_t start,
			      uint32_t total, const struct dc_ext *e, int n)
{
	uint8_t pl[0x18 + 4 * 0x28] = { 0 };

	put16(pl + 0x00, 0);			/* Host ID */
	pl[0x04] = start;			/* Starting Extent Index */
	pl[0x08] = n;				/* Returned Extent Count */
	pl[0x0c] = total;			/* Total Extent Count */
	put64(pl + 0x10, gen);			/* Extent List Generation Number */
	for (int i = 0; i < n; i++) {
		uint8_t *x = pl + 0x18 + i * 0x28;

		put64(x + 0x00, e[i].dpa);	/* Starting DPA */
		put64(x + 0x08, e[i].len);	/* Length */
		if (e[i].tag)
			memcpy(x + 0x10, e[i].tag, 16);
		put16(x + 0x20, e[i].seq);	/* Shared Extent Sequence */
	}
	answer(ep, 0x5603, pl, 0x18 + n * 0x28);
}

/* refresh one host: its regions, its extents, and no 5608h */
static int dc_refresh_host(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
			   struct fmd_component *dev, int host, uint64_t base,
			   uint64_t decode_units, uint8_t flags,
			   const struct dc_ext *e, int n)
{
	answer_dc_regions(ep, base, decode_units, 1ULL << 30, flags);
	answer_dc_extents(ep, 1, 0, n, e, n);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	return fmd_dcd_refresh(ctx, dev, host);
}

static const uint8_t dc_tag_b[16] = {
	0x6f, 0x1a, 0x2c, 0x3e, 0, 0, 0x40, 0, 0x80, 0, 0, 0, 0, 0, 0, 0x0b,
};
static const uint8_t dc_tag_c[16] = {
	0x6f, 0x1a, 0x2c, 0x3e, 0, 0, 0x40, 0, 0x80, 0, 0, 0, 0, 0, 0, 0x0c,
};

#define DC_EXT_FIELDS(e) ((char *)(e) + offsetof(struct fmd_dc_extent, host_id))
#define DC_EXT_FIELDS_LEN (sizeof(struct fmd_dc_extent) - offsetof(struct fmd_dc_extent, host_id))

/*
 * Sizes and offsets of a DCD in bytes, cxl-fmd's Oem: a block can be 2^6
 * bytes ("bit n being set indicates that block size 2^n is supported.
 * Bits[5:0] and bits[63:52] shall be 0", CXL r4.0 Table 7-65), and the
 * MiB properties round down. A region of 64 KiB blocks had BlockSizeMiB
 * 0 and BlockSizeMiB [] in MemoryBlockSizesSupported, and two 64 KiB
 * extents ExtentOffsetMiB 1024 and ExtentSizeMiB 0 both. Review F12
 * claims 4 and 5 (its cases c and d).
 */
static void test_dc_exact_bytes(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_mld(ctx, 0xf3, 1, 0, 4);
	uint8_t info[0x54] = { 0 };
	uint8_t pl[0x04 + 2 * 0x28 + 0x10] = { 0 };
	uint8_t *r1 = pl + 0x04 + 0x28, *tail = pl + 0x04 + 2 * 0x28;
	struct dc_ext e[3] = {
		{ 1ULL << 30, 1ULL << 16, dc_tag, 0 },
		{ (1ULL << 30) + (1ULL << 16), 1ULL << 16, dc_tag_b, 0 },
		{ (1ULL << 30) + (2ULL << 16), 14ULL << 16, dc_tag_c, 0 },
	};
	char id[FMD_MAX_ID_LEN];
	struct fmd_component *dev;
	int before = failures;
	json_t *j, *oem, *want;
	json_int_t ld_mib;

	info[0x00] = 1;					/* Number of Hosts */
	info[0x01] = 2;					/* Number of Regions */
	put16(info + 0x04, 0x07);
	put16(info + 0x08, 0x03);
	put64(info + 0x0c, 8);				/* 8 x 256 MB */
	put64(info + 0x14, (1ULL << 16) | (1ULL << 20));	/* region 0: 64 KiB, 1 MiB */
	put64(info + 0x1c, (1ULL << 16));			/* region 1: 64 KiB only */
	answer(ep, 0x5600, info, sizeof(info));
	fmd_discover(ctx);
	cxlmi_mock_clear_responses(ep);
	device_id(id, sizeof(id), 0xf3);
	dev = fmd_topology_find(&ctx->topology, id);
	CHECK(dev && fmd_memdev_dcd(dev), "no DCD");
	if (!dev || !fmd_memdev_dcd(dev))
		goto out;

	/* c: every block size of the mask, in bytes */
	j = fmd_redfish_dc_tags_oem(ctx, dev, id, id);
	oem = json_object_get(json_object_get(j, "Cxl"), "DynamicCapacity");
	want = json_pack("{s:I, s:[{s:i, s:[I, I]}, {s:i, s:[I]}]}",
			 "TotalDynamicCapacityBytes", (json_int_t)(8ULL << 28),
			 "MemoryBlockSizesSupported",
			 "RegionNumber", 0, "BlockSizeBytes", (json_int_t)1 << 16, (json_int_t)1 << 20,
			 "RegionNumber", 1, "BlockSizeBytes", (json_int_t)1 << 16);
	CHECK(oem && json_equal(oem, want), "Oem DynamicCapacity");
	CHECK(!strcmp(json_string_value(json_object_get(json_object_get(j, "Cxl"),
							 "@odata.type")) ?: "",
		      "#Cxl.v1_0_0.PCIeDevice"), "its @odata.type");
	json_decref(want);
	json_decref(j);

	/*
	 * d: a region of 64 KiB blocks, two 64 KiB extents in it, and one of
	 * 896 KiB: 1 MiB in all, which the LD's MemorySizeMiB gains only if
	 * the extents are added up in bytes (each alone is 0 MiB)
	 */
	j = fmd_redfish_cxl_logical_device(ctx, id, id, "0");
	ld_mib = json_integer_value(json_object_get(j, "MemorySizeMiB"));
	json_decref(j);
	pl[0x02] = 2;
	pl[0x03] = 2;
	put64(r1 + 0x00, 1ULL << 30);		/* Region Base */
	put64(r1 + 0x08, 4);			/* Decode Length, 256 MB units */
	put64(r1 + 0x10, (1ULL << 30) + (1ULL << 16));	/* Region Length */
	put64(r1 + 0x18, 1ULL << 16);		/* 64 KiB blocks */
	put16(tail + 0x00, 64);
	put16(tail + 0x04, 62);
	put16(tail + 0x08, 16);
	put16(tail + 0x0c, 15);
	answer(ep, 0x5601, pl, sizeof(pl));
	answer_dc_extents(ep, 1, 0, 3, e, 3);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	CHECK(fmd_dcd_refresh(ctx, dev, 0) == 0, "the refresh");
	j = fmd_redfish_cxl_logical_device(ctx, id, id, "0");
	CHECK(json_integer_value(json_object_get(j, "MemorySizeMiB")) == ld_mib + 1,
	      "MemorySizeMiB %lld, was %lld: the extents not added up in bytes",
	      (long long)json_integer_value(json_object_get(j, "MemorySizeMiB")),
	      (long long)ld_mib);
	json_decref(j);
	j = fmd_redfish_dc_memory_region(ctx, id, id, "0", "1");
	oem = json_object_get(json_object_get(j, "Oem"), "Cxl");
	want = json_pack("{s:s, s:I, s:I, s:I}", "@odata.type", "#Cxl.v1_0_0.MemoryRegion",
			 "RegionBaseOffsetBytes", (json_int_t)1 << 30,
			 "RegionSizeBytes", (json_int_t)((1ULL << 30) + (1ULL << 16)),
			 "BlockSizeBytes", (json_int_t)1 << 16);
	/* and when it was read (test_dc_last_refreshed()) */
	CHECK(json_is_string(json_object_get(oem, "LastRefreshed")), "region read when");
	json_object_del(oem, "LastRefreshed");
	CHECK(oem && json_equal(oem, want), "region Oem");
	CHECK(json_integer_value(json_object_get(j, "BlockSizeMiB")) == 0,
	      "BlockSizeMiB of a region of 64 KiB blocks");
	json_decref(want);
	json_decref(j);

	for (int i = 0; i < 2; i++) {
		char xid[32];
		uint64_t dpa = (1ULL << 30) + (uint64_t)i * (1ULL << 16);

		snprintf(xid, sizeof(xid), "ext_0_%" PRIx64, dpa);
		j = fmd_redfish_dc_memory_extent(ctx, id, id, xid);
		oem = json_object_get(json_object_get(j, "Oem"), "Cxl");
		want = json_pack("{s:s, s:I, s:I}", "@odata.type", "#Cxl.v1_0_0.MemoryExtent",
				 "ExtentOffsetBytes", (json_int_t)dpa,
				 "ExtentSizeBytes", (json_int_t)1 << 16);
		CHECK(json_is_string(json_object_get(oem, "LastRefreshed")),
		      "extent %s read when", xid);
		json_object_del(oem, "LastRefreshed");
		CHECK(j && oem && json_equal(oem, want), "extent %s Oem", xid);
		/* the MiB properties of both are the same */
		CHECK(json_integer_value(json_object_get(j, "ExtentOffsetMiB")) == 1024 &&
		      json_integer_value(json_object_get(j, "ExtentSizeMiB")) == 0,
		      "extent %s MiB properties", xid);
		json_decref(want);
		json_decref(j);
	}
out:
	fmd_ctx_free(ctx);
	report("DC sizes and offsets in bytes", before);
}

/*
 * 5603h returns the "Extent list for the specified host" (Table 7-71), and
 * "The DPA ranges exposed by the device to each host are independent of
 * one another" (Section 9.13.3): host 0 and host 1 can both list DPA 1 GiB,
 * with different tags. They are two extents, each its own, and refreshing
 * one host leaves the other's as it was.
 */
static void test_dc_same_dpa_two_hosts(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xd3, 2);
	struct fmd_dc_extent *e0, *e1, saved;
	int before = failures, rc;

	if (!dev)
		goto out;

	rc = dc_refresh_host(ctx, ep, dev, 0, 1ULL << 30, 4, 0,
			     &(struct dc_ext){ 1ULL << 30, 1ULL << 28, dc_tag, 0 }, 1);
	CHECK(rc == 0, "refresh of host 0: %d", rc);
	rc = dc_refresh_host(ctx, ep, dev, 1, 1ULL << 30, 4, 0,
			     &(struct dc_ext){ 1ULL << 30, 1ULL << 28, dc_tag_b, 0 }, 1);
	CHECK(rc == 0, "refresh of host 1: %d", rc);

	e0 = fmd_dc_find_extent(dev, 0, 1ULL << 30);
	e1 = fmd_dc_find_extent(dev, 1, 1ULL << 30);
	CHECK(e0 && e1 && e0 != e1, "the same DPA on two hosts is not two extents");
	if (!e0 || !e1 || e0 == e1)
		goto out;
	CHECK(!memcmp(e0->tag, dc_tag, 16) && !memcmp(e1->tag, dc_tag_b, 16),
	      "an extent has the other host's tag");
	CHECK(e0->region_id == 1 && e1->region_id == 1,
	      "regions %u and %u, not 1", e0->region_id, e1->region_id);
	CHECK(strcmp(e0->base.id, e1->base.id) &&
	      fmd_topology_find(&ctx->topology, e0->base.id) == &e0->base &&
	      fmd_topology_find(&ctx->topology, e1->base.id) == &e1->base,
	      "the two extents collide: %s, %s", e0->base.id, e1->base.id);

	/* host 1 again, with another tag: host 0's extent stays as it was */
	memcpy(DC_EXT_FIELDS(&saved), DC_EXT_FIELDS(e0), DC_EXT_FIELDS_LEN);
	rc = dc_refresh_host(ctx, ep, dev, 1, 1ULL << 30, 4, 0,
			     &(struct dc_ext){ 1ULL << 30, 1ULL << 28, dc_tag_c, 0 }, 1);
	CHECK(rc == 0, "refresh of host 1: %d", rc);
	CHECK(fmd_dc_find_extent(dev, 0, 1ULL << 30) == e0 &&
	      !memcmp(DC_EXT_FIELDS(&saved), DC_EXT_FIELDS(e0), DC_EXT_FIELDS_LEN),
	      "a refresh of host 1 changed host 0's extent");
	e1 = fmd_dc_find_extent(dev, 1, 1ULL << 30);
	CHECK(e1 && !memcmp(e1->tag, dc_tag_c, 16), "host 1's extent was not updated");

	/* host 1 lists nothing: its extent goes, host 0's stays */
	rc = dc_refresh_host(ctx, ep, dev, 1, 1ULL << 30, 4, 0, NULL, 0);
	CHECK(rc == 0 && !fmd_dc_find_extent(dev, 1, 1ULL << 30) &&
	      fmd_dc_find_extent(dev, 0, 1ULL << 30) == e0,
	      "host 1's empty list did not remove its extent alone");
out:
	fmd_ctx_free(ctx);
	report("the same DPA on two hosts", before);
}

/*
 * A host's extent is in a region of that host: "The DCD controls which DPA
 * range it assigns to each region for each host" (Section 9.13.3). Region 1
 * is at 1 GiB for host 0 and at 2 GiB for host 1; an extent of each at its
 * own base is in region 1. Host 1 listing DPA 1 GiB, which is in no region
 * of its own, is in no region, and the topology is not valid.
 */
static void test_dc_region_per_host(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xd4, 2);
	struct fmd_dc_extent *e0, *e1;
	int before = failures, invalid;

	if (!dev)
		goto out;

	dc_refresh_host(ctx, ep, dev, 0, 1ULL << 30, 4, 0,
			&(struct dc_ext){ 1ULL << 30, 1ULL << 28, dc_tag, 0 }, 1);
	dc_refresh_host(ctx, ep, dev, 1, 2ULL << 30, 4, 0,
			&(struct dc_ext){ 2ULL << 30, 1ULL << 28, dc_tag_b, 0 }, 1);
	e0 = fmd_dc_find_extent(dev, 0, 1ULL << 30);
	e1 = fmd_dc_find_extent(dev, 1, 2ULL << 30);
	CHECK(e0 && e0->region_id == 1 && e1 && e1->region_id == 1,
	      "extents at each host's base are not in its region 1");
	invalid = fmd_topology_validate(ctx);
	CHECK(invalid == 0, "%d violations with each extent in its region", invalid);

	dc_refresh_host(ctx, ep, dev, 1, 2ULL << 30, 4, 0,
			&(struct dc_ext){ 1ULL << 30, 1ULL << 28, dc_tag_b, 0 }, 1);
	e1 = fmd_dc_find_extent(dev, 1, 1ULL << 30);
	CHECK(e1 && e1->region_id == FMD_DC_REGION_NONE,
	      "host 1's extent at host 0's base is in region %d",
	      e1 ? e1->region_id : -1);
	CHECK(fmd_dc_find_extent(dev, 0, 1ULL << 30) == e0 && e0->region_id == 1,
	      "host 0's extent changed");
	invalid = fmd_topology_validate(ctx);
	CHECK(invalid > 0, "an extent in no region of its host is valid");
out:
	fmd_ctx_free(ctx);
	report("a host's extents in its own regions", before);
}

/*
 * "All extents for this region shall describe a memory range >= the Region
 * Base and < the Region Base + Region Decode Length" (Table 8-347): an
 * extent past Region Length, within the decode length, is in the region.
 * One past the decode length is in none.
 */
static void test_dc_extent_in_decode_tail(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xd5, 2);
	struct dc_ext e[2] = {
		{ (1ULL << 30) + (5ULL << 28), 1ULL << 28, dc_tag, 0 },	/* 2.25 GiB */
		{ 3ULL << 30, 1ULL << 28, dc_tag, 0 },			/* past it */
	};
	struct fmd_dc_extent *ext;
	int before = failures;

	if (!dev)
		goto out;

	/* 1 GiB long, 2 GiB (8 x 256 MB) decoded */
	dc_refresh_host(ctx, ep, dev, 0, 1ULL << 30, 8, 0, e, 2);
	ext = fmd_dc_find_extent(dev, 0, e[0].dpa);
	CHECK(ext && ext->region_id == 1, "an extent past Region Length is in region %d",
	      ext ? ext->region_id : -1);
	ext = fmd_dc_find_extent(dev, 0, e[1].dpa);
	CHECK(ext && ext->region_id == FMD_DC_REGION_NONE,
	      "an extent past the decode length is in region %d",
	      ext ? ext->region_id : -1);
out:
	fmd_ctx_free(ctx);
	report("an extent in a region's decode length", before);
}

/*
 * A Prescriptive Initiate Dynamic Capacity Release (5605h, Table 7-73) names
 * extents of the host released from, in its DPA space. Host 0 and host 1
 * share tag dc_tag at different DPAs: releasing host 1's sends host 1's
 * Starting DPA, Length, Tag and Shared Extent Sequence; host 0's extent is
 * not host 1's to release, and nothing is sent.
 */
static void test_dc_prescriptive_release_payload(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xd6, 2);
	struct fmd_dc_extent *e0, *e1;
	uint8_t pl[256];
	unsigned int sent;
	uint16_t op;
	size_t n;
	int before = failures, rc;

	if (!dev)
		goto out;

	dc_refresh_host(ctx, ep, dev, 0, 1ULL << 30, 4, 0x08,
			&(struct dc_ext){ 1ULL << 30, 1ULL << 28, dc_tag, 0 }, 1);
	dc_refresh_host(ctx, ep, dev, 1, 2ULL << 30, 4, 0x08,
			(struct dc_ext[2]){ { 2ULL << 30, 1ULL << 28, dc_tag_b, 0 },
					    { (2ULL << 30) + (1ULL << 29), 1ULL << 28, dc_tag, 0 } }, 2);
	e0 = fmd_dc_find_extent(dev, 0, 1ULL << 30);
	e1 = fmd_dc_find_extent(dev, 1, (2ULL << 30) + (1ULL << 29));
	CHECK(e0 && e1, "no extents of tag dc_tag on hosts 0 and 1");
	if (!e0 || !e1)
		goto out;

	answer_rc(ep, 0x5605, CXLMI_RET_INPUT);
	rc = fmd_dc_release(ctx, dev, 1, FMD_DC_REL_POLICY_PRESCRIPTIVE, false, false,
			    0, NULL, &e1, 1);
	n = last_payload(ep, &op, pl, sizeof(pl));
	CHECK(rc == -EINVAL && op == 0x5605 && n >= 0x48 && pl[0] == 1 && pl[1] == 0 &&
	      pl[0x1c] == 1 &&
	      get64(pl + 0x20) == (2ULL << 30) + (1ULL << 29) &&
	      get64(pl + 0x28) == 1ULL << 28 &&
	      !memcmp(pl + 0x30, dc_tag, 16) && pl[0x40] == 0 && pl[0x41] == 0,
	      "5605h for host 1: %d, %04xh, host %u, DPA %#" PRIx64, rc, op,
	      pl[0] | pl[1] << 8, get64(pl + 0x20));

	sent = commands_sent(ep);
	rc = fmd_dc_release(ctx, dev, 1, FMD_DC_REL_POLICY_PRESCRIPTIVE, false, false,
			    0, NULL, &e0, 1);
	CHECK(rc == -ENOENT && commands_sent(ep) == sent,
	      "host 0's extent released from host 1: %d, %u commands", rc,
	      commands_sent(ep) - sent);
out:
	fmd_ctx_free(ctx);
	report("a Prescriptive release names its host's extents", before);
}

/*
 * Set DC Region Configuration (5602h) "shall fail with Unsupported" "When
 * all capacity has been released from the DC Region on all hosts, and one or
 * more blocks are allocated to the specified region" (Section 7.6.7.6.3).
 * Host 1 alone has an extent in region 1: reconfiguring it, through host
 * 0's view, is refused without asking the device.
 */
static void test_dc_set_region_busy_any_host(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xd7, 2);
	unsigned int sent;
	int before = failures, rc;

	if (!dev)
		goto out;

	dc_refresh_host(ctx, ep, dev, 0, 1ULL << 30, 4, 0, NULL, 0);
	dc_refresh_host(ctx, ep, dev, 1, 1ULL << 30, 4, 0,
			&(struct dc_ext){ 1ULL << 30, 1ULL << 28, dc_tag, 0 }, 1);
	sent = commands_sent(ep);
	rc = fmd_dc_set_region_config(ctx, dev, fmd_dc_find_region(dev, 0, 1),
				      1ULL << 28, false);
	CHECK(rc == -EBUSY && commands_sent(ep) == sent,
	      "region 1 with host 1's extent in it: %d, %u commands sent", rc,
	      commands_sent(ep) - sent);
out:
	fmd_ctx_free(ctx);
	report("a region in use by any host", before);
}

struct dc_tag_row {
	const uint8_t *tag;
	bool fm_ref;
	int ref[4], n_ref;		/* LDs in the Reference Bitmap */
	int pend[4], n_pend;		/* and in the Pending Reference Bitmap */
};

/*
 * One page of Dynamic Capacity List Tags (5608h, Tables 7-77 and 7-78):
 * @n entries of @total, generation @gen, Validity Bitmap @validity.
 */
static void answer_dc_tags(struct cxlmi_endpoint *ep, uint32_t gen, uint32_t total,
			   uint8_t validity, const struct dc_tag_row *r, int n)
{
	uint8_t pl[0x10 + 4 * 0x54] = { 0 };

	put64(pl + 0x00, gen);			/* Generation Number */
	pl[0x04] = total;			/* Total Number of Tags */
	pl[0x08] = n;				/* Number of Tags Returned */
	pl[0x0c] = validity;			/* Validity Bitmap */
	for (int i = 0; i < n; i++) {
		uint8_t *t = pl + 0x10 + i * 0x54;

		memcpy(t, r[i].tag, 16);	/* Tag */
		t[0x10] = r[i].fm_ref;		/* Flags Bit[0]: FM Holds Reference */
		for (int j = 0; j < r[i].n_ref; j++)
			t[0x14 + r[i].ref[j] / 8] |= 1 << (r[i].ref[j] % 8);
		for (int j = 0; j < r[i].n_pend; j++)
			t[0x34 + r[i].pend[j] / 8] |= 1 << (r[i].pend[j] % 8);
	}
	answer(ep, 0x5608, pl, 0x10 + n * 0x54);
}

/* refresh one host, with the 5608h answers the caller queued */
static int dc_refresh_host_tags(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
				struct fmd_component *dev, int host,
				const struct dc_ext *e, int n)
{
	answer_dc_regions(ep, 1ULL << 30, 4, 1ULL << 30, 0x08);
	answer_dc_extents(ep, 1, 0, n, e, n);
	return fmd_dcd_refresh(ctx, dev, host);
}

/* "Pending" of the first of @dev's region (@ld, @region)'s MemoryExtents[] linking @ext */
static int dc_region_pending(struct fmd_component *dev, struct fmd_ctx *ctx,
			     const char *ld, const char *region, const char *ext)
{
	json_t *j = fmd_redfish_dc_memory_region(ctx, dev->id, dev->id, ld, region);
	json_t *arr = json_object_get(j, "MemoryExtents");
	int ret = -1;

	for (size_t i = 0; i < json_array_size(arr); i++) {
		json_t *e = json_array_get(arr, i);
		const char *u = json_string_value(json_object_get(json_object_get(e, "ExtentLink"),
								  "@odata.id"));

		if (u && strrchr(u, '/') && !strcmp(strrchr(u, '/') + 1, ext)) {
			json_t *p = json_object_get(e, "Pending");

			ret = json_is_boolean(p) ? json_is_true(p) : -2;
			break;
		}
	}
	json_decref(j);
	return ret;
}

/* Status.State and Status.Health of MemoryExtent @ext of @dev, or "" */
static void dc_extent_status(struct fmd_component *dev, struct fmd_ctx *ctx, const char *ext,
			     char *state, char *health, size_t len)
{
	json_t *j = fmd_redfish_dc_memory_extent(ctx, dev->id, dev->id, ext);
	json_t *st = json_object_get(j, "Status");
	const char *s = json_string_value(json_object_get(st, "State"));
	const char *h = json_string_value(json_object_get(st, "Health"));

	snprintf(state, len, "%s", s ? s : "");
	snprintf(health, len, "%s", h ? h : "");
	json_decref(j);
}

/* Status.Health of MemoryRegion (@ld, @region) of @dev, or "" */
static void dc_region_health(struct fmd_component *dev, struct fmd_ctx *ctx, const char *ld,
			     const char *region, char *health, size_t len)
{
	json_t *j = fmd_redfish_dc_memory_region(ctx, dev->id, dev->id, ld, region);
	const char *h = json_string_value(json_object_get(json_object_get(j, "Status"), "Health"));

	snprintf(health, len, "%s", h ? h : "");
	json_decref(j);
}

/*
 * The Pending Reference Bitmap is per tag, "Each 1 indicates an LD for
 * which the tagged capacity has been added with no host response yet"
 * (Table 7-78): it is the tag's, and no extent is made pending from it
 * (cxl-fmd's choice). Hosts 0 and 1 both list tag dc_tag, host 0 in the
 * Reference Bitmap and host 1 in the Pending one: neither listed extent is
 * pending, and host 1's add is in the tag's row. FM Holds Reference is the
 * tag's. The Redfish view writes Pending false whatever ext->pending is, so
 * the extents' own flag is checked too: on hardware it is set by nothing.
 */
static void test_dc_tags_pending(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xd8, 2);
	struct dc_ext e = { 1ULL << 30, 1ULL << 28, dc_tag, 0 };
	struct fmd_dc_extent *e0, *e1;
	const struct fmd_dc_tag *t;
	char state[32], health[32];
	json_t *view, *pend;
	int before = failures;

	if (!dev)
		goto out;

	answer_dc_tags(ep, 1, 1, 0x03, &(struct dc_tag_row){ dc_tag, true,
		       { 0 }, 1, { 1 }, 1 }, 1);
	dc_refresh_host_tags(ctx, ep, dev, 0, &e, 1);
	answer_dc_tags(ep, 1, 1, 0x03, &(struct dc_tag_row){ dc_tag, true,
		       { 0 }, 1, { 1 }, 1 }, 1);
	dc_refresh_host_tags(ctx, ep, dev, 1, &e, 1);
	e0 = fmd_dc_find_extent(dev, 0, 1ULL << 30);
	e1 = fmd_dc_find_extent(dev, 1, 1ULL << 30);
	t = fmd_dc_tag_find(dev, dc_tag);
	CHECK(e0 && e1 && t, "no extents, or no tag entry");
	if (!e0 || !e1 || !t)
		goto out;
	/* the extent itself, which the Redfish view does not read */
	CHECK(!e0->pending && !e1->pending,
	      "made pending from the tag's bitmap: host 0 %d, host 1 %d",
	      e0->pending, e1->pending);
	CHECK(dc_region_pending(dev, ctx, "1", "1", "ext_1_40000000") == 0,
	      "host 1's listed extent is Pending %d",
	      dc_region_pending(dev, ctx, "1", "1", "ext_1_40000000"));
	dc_extent_status(dev, ctx, "ext_1_40000000", state, health, sizeof(state));
	CHECK(!strcmp(state, "Enabled") && !strcmp(health, "OK"),
	      "host 1's listed extent is %s, %s", state, health);
	CHECK(t->fm_ref && fmd_dc_bm_test(t->ref, 0) && fmd_dc_bm_test(t->pend, 1) &&
	      !fmd_dc_bm_test(t->ref, 1), "the tag's entry is not as the device sent it");
	view = fmd_redfish_dc_tags_oem(ctx, dev, dev->id, dev->id);
	pend = json_object_get(json_object_get(json_object_get(view, "Cxl"),
					       "DynamicCapacityTags"), "Tags");
	pend = json_object_get(json_array_get(pend, 0), "PendingLDs");
	CHECK(json_array_size(pend) == 1 && json_integer_value(json_array_get(pend, 0)) == 1,
	      "the tag view has no PendingLDs [1]");
	json_decref(view);

	answer_dc_tags(ep, 2, 1, 0x03, &(struct dc_tag_row){ dc_tag, false,
		       { 0, 1 }, 2, { 0 }, 0 }, 1);
	dc_refresh_host_tags(ctx, ep, dev, 1, &e, 1);
	t = fmd_dc_tag_find(dev, dc_tag);
	CHECK(t && !t->fm_ref && !fmd_dc_bm_test(t->pend, 1) &&
	      fmd_memdev_dcd(dev)->tags.gen == 2, "the tag list was not replaced");
out:
	fmd_ctx_free(ctx);
	report("an add not answered is the tag's, not an extent's", before);
}

/*
 * Review F12 and DCD-Q T4b: one host holds accepted capacity and an add it
 * has not answered under one tag, its bit set in both the Reference and the
 * Pending Reference Bitmap (Table 7-78). Its two extents that 5603h lists
 * are neither of them pending, nor Starting: the bitmap does not say which
 * extent, if any, is the add. Neither is their ext->pending, which the
 * Redfish view does not read.
 */
static void test_dc_tags_accepted_and_pending(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xf1, 2);
	struct dc_ext e[2] = {
		{ 1ULL << 30, 1ULL << 28, dc_tag, 0 },
		{ (1ULL << 30) + (1ULL << 28), 1ULL << 28, dc_tag, 0 },
	};
	static const char *const ids[2] = { "ext_0_40000000", "ext_0_50000000" };
	char state[32], health[32];
	int before = failures;

	if (!dev)
		goto out;
	answer_dc_tags(ep, 1, 1, 0x03, &(struct dc_tag_row){ dc_tag, false,
		       { 0 }, 1, { 0 }, 1 }, 1);
	dc_refresh_host_tags(ctx, ep, dev, 0, e, 2);
	for (int i = 0; i < 2; i++) {
		struct fmd_dc_extent *x = fmd_dc_find_extent(dev, 0, e[i].dpa);
		int p = dc_region_pending(dev, ctx, "0", "1", ids[i]);

		CHECK(x && !x->pending, "%s made pending from the tag's bitmap", ids[i]);
		dc_extent_status(dev, ctx, ids[i], state, health, sizeof(state));
		CHECK(p == 0 && !strcmp(state, "Enabled"),
		      "%s, accepted under a tag with an add outstanding: Pending %d, %s",
		      ids[i], p, state);
	}
out:
	fmd_ctx_free(ctx);
	report("accepted and pending capacity under one tag", before);
}

/*
 * Review F12: a tag list that cannot be read is not "nothing pending". The
 * bitmaps are "reserved if the Pending Reference Bitmaps Valid bit is not
 * set" (Table 7-78), and with no read there is not even that. A failed
 * 5608h, with no list read before and after one was: the tag view has
 * TagsKnown false and no Tags, the host's region and its tagged extent are
 * Warning. A device that answers Unsupported has no list to fail: OK.
 */
static void test_dc_tags_unreadable(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xf2, 2);
	struct dc_ext e = { 1ULL << 30, 1ULL << 28, dc_tag, 0 };
	char state[32], health[32], rhealth[32];
	json_t *view, *tags;
	int before = failures;

	if (!dev)
		goto out;
	for (int round = 0; round < 3; round++) {
		/* 0: never read; 1: read with host 0 pending; 2: then failed */
		if (round == 1)
			answer_dc_tags(ep, 1, 1, 0x03, &(struct dc_tag_row){ dc_tag, false,
				       { 0 }, 0, { 0 }, 1 }, 1);
		else
			answer_rc(ep, 0x5608, CXLMI_RET_INTERNAL);
		dc_refresh_host_tags(ctx, ep, dev, 0, &e, 1);

		dc_extent_status(dev, ctx, "ext_0_40000000", state, health, sizeof(state));
		dc_region_health(dev, ctx, "0", "1", rhealth, sizeof(rhealth));
		view = fmd_redfish_dc_tags_oem(ctx, dev, dev->id, dev->id);
		tags = json_object_get(json_object_get(json_object_get(view, "Cxl"),
						       "DynamicCapacityTags"), "Tags");
		CHECK(dc_region_pending(dev, ctx, "0", "1", "ext_0_40000000") == 0 &&
		      !strcmp(state, "Enabled"), "round %d: Pending %d, %s", round,
		      dc_region_pending(dev, ctx, "0", "1", "ext_0_40000000"), state);
		if (round == 1)
			CHECK(!strcmp(health, "OK") && !strcmp(rhealth, "OK") &&
			      json_array_size(tags) == 1,
			      "a list read: extent %s, region %s, %zu tags", health, rhealth,
			      json_array_size(tags));
		else
			CHECK(!strcmp(health, "Warning") && !strcmp(rhealth, "Warning") && !tags,
			      "round %d, no list: extent %s, region %s, Tags %s", round,
			      health, rhealth, tags ? "given" : "absent");
		json_decref(view);
	}

	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	dc_refresh_host_tags(ctx, ep, dev, 0, &e, 1);
	dc_extent_status(dev, ctx, "ext_0_40000000", state, health, sizeof(state));
	dc_region_health(dev, ctx, "0", "1", rhealth, sizeof(rhealth));
	CHECK(!strcmp(health, "OK") && !strcmp(rhealth, "OK"),
	      "5608h Unsupported: extent %s, region %s", health, rhealth);
out:
	fmd_ctx_free(ctx);
	report("a tag list that cannot be read", before);
}

/*
 * The bitmaps are "reserved if the ... Valid bit is not set" (Table 7-78):
 * with a Validity Bitmap of 0 nothing is pending, whatever they hold.
 */
static void test_dc_tags_validity0(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xd9, 2);
	struct dc_ext e = { 1ULL << 30, 1ULL << 28, dc_tag, 0 };
	struct fmd_dc_extent *e1;
	int before = failures;

	if (!dev)
		goto out;

	answer_dc_tags(ep, 1, 1, 0x00, &(struct dc_tag_row){ dc_tag, false,
		       { 0, 1 }, 2, { 0, 1 }, 2 }, 1);
	dc_refresh_host_tags(ctx, ep, dev, 1, &e, 1);
	e1 = fmd_dc_find_extent(dev, 1, 1ULL << 30);
	CHECK(e1 && !e1->pending, "pending from a Pending Reference Bitmap that is not valid");
	CHECK(fmd_memdev_dcd(dev)->tags.known && fmd_memdev_dcd(dev)->tags.validity == 0,
	      "the list was not kept, with its Validity Bitmap");
out:
	fmd_ctx_free(ctx);
	report("tag bitmaps that are not valid", before);
}

/*
 * "Bit[0] of the first byte represents LD 0, and bit[7] of the last byte
 * represents LD 255" (Table 7-78): LDs past 63 are kept.
 */
static void test_dc_tags_ld200(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xda, 2);
	const struct fmd_dc_tag *t;
	int before = failures;

	if (!dev)
		goto out;

	answer_dc_tags(ep, 1, 1, 0x03, &(struct dc_tag_row){ dc_tag, false,
		       { 64, 255 }, 2, { 200 }, 1 }, 1);
	dc_refresh_host_tags(ctx, ep, dev, 0, NULL, 0);
	t = fmd_dc_tag_find(dev, dc_tag);
	CHECK(t && fmd_dc_bm_test(t->pend, 200) && !fmd_dc_bm_test(t->pend, 199) &&
	      fmd_dc_bm_test(t->ref, 64) && fmd_dc_bm_test(t->ref, 255) &&
	      !fmd_dc_bm_test(t->ref, 256), "LDs 64, 200 and 255 are not in the entry");
out:
	fmd_ctx_free(ctx);
	report("tag bitmaps up to LD 255", before);
}

/*
 * The Generation Number "shall change every time the remainder of the
 * command's payload would change" (Table 7-77): when it changes between
 * pages, the list is read again from Starting Index 0, and nothing of the
 * old generation is kept. A list that keeps changing past the retries
 * leaves the last complete one, not known to be current.
 */
static void test_dc_tags_generation_restart(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xdb, 2);
	struct fmd_dcd_info *dcd;
	struct dc_tag_row a = { dc_tag, false, { 0 }, 1, { 0 }, 0 };
	struct dc_tag_row b = { dc_tag_b, false, { 0 }, 1, { 0 }, 0 };
	struct dc_tag_row c = { dc_tag_c, false, { 1 }, 1, { 0 }, 0 };
	uint8_t pl[16];
	uint16_t op;
	int before = failures;

	if (!dev)
		goto out;
	dcd = fmd_memdev_dcd(dev);

	answer_dc_tags(ep, 1, 2, 0x03, &a, 1);	/* page 1, generation 1 */
	answer_dc_tags(ep, 2, 2, 0x03, &c, 1);	/* page 2, generation 2 */
	answer_dc_tags(ep, 2, 2, 0x03, &b, 1);	/* again: page 1 */
	answer_dc_tags(ep, 2, 2, 0x03, &c, 1);	/* page 2 */
	dc_refresh_host_tags(ctx, ep, dev, 0, NULL, 0);
	last_payload(ep, &op, pl, sizeof(pl));
	CHECK(dcd->tags.known && dcd->tags.gen == 2 && dcd->tags.n == 2 &&
	      !fmd_dc_tag_find(dev, dc_tag) && fmd_dc_tag_find(dev, dc_tag_b) &&
	      fmd_dc_tag_find(dev, dc_tag_c),
	      "after a restart: known %d, generation %u, %u tags, old tag %s",
	      dcd->tags.known, dcd->tags.gen, dcd->tags.n,
	      fmd_dc_tag_find(dev, dc_tag) ? "kept" : "gone");
	CHECK(op == 0x5608 && pl[0] == 1, "the last page read was not page 2: %04xh at %u",
	      op, pl[0]);

	/* every second page of a new generation: four reads, then given up */
	for (int i = 0; i < 4; i++) {
		answer_dc_tags(ep, 10 + 2 * i, 2, 0x03, &a, 1);
		answer_dc_tags(ep, 11 + 2 * i, 2, 0x03, &a, 1);
	}
	dc_refresh_host_tags(ctx, ep, dev, 0, NULL, 0);
	CHECK(!dcd->tags.known && dcd->tags.gen == 2 && dcd->tags.n == 2 &&
	      fmd_dc_tag_find(dev, dc_tag) == NULL,
	      "a list that kept changing: known %d, generation %u, %u tags",
	      dcd->tags.known, dcd->tags.gen, dcd->tags.n);
	CHECK(dcd->tags.v && !memcmp(dcd->tags.v[0].tag, dc_tag_b, 16),
	      "the last complete list was not kept");
	answer_rc(ep, 0x5608, CXLMI_RET_INTERNAL);
	dc_refresh_host_tags(ctx, ep, dev, 0, NULL, 0);
	CHECK(!dcd->tags.known && dcd->tags.n == 2 && !dcd->tags.unsupported,
	      "a failed read dropped the list");
out:
	fmd_ctx_free(ctx);
	report("a tag list that changes as it is read", before);
}

/*
 * Capacity the FM holds a reference on, that no host has: 5608h has its
 * tag, FM Holds Reference set, no LD in either bitmap; no host's 5603h
 * lists it. It is an entry of the tag list, and no extent.
 */
static void test_dc_tags_orphan(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xdc, 2);
	struct fmd_component *child;
	const struct fmd_dc_tag *t;
	int before = failures, n = 0;

	if (!dev)
		goto out;

	answer_dc_tags(ep, 1, 1, 0x03, &(struct dc_tag_row){ dc_tag, true,
		       { 0 }, 0, { 0 }, 0 }, 1);
	dc_refresh_host_tags(ctx, ep, dev, 0, NULL, 0);
	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT)
		n++;
	t = fmd_dc_tag_find(dev, dc_tag);
	CHECK(fmd_memdev_dcd(dev)->tags.n == 1 && t && t->fm_ref && n == 0,
	      "%u tags, %d extents", fmd_memdev_dcd(dev)->tags.n, n);
out:
	fmd_ctx_free(ctx);
	report("an FM reference no host holds", before);
}

/* MemorySizeMiB of CXLLogicalDevice @ld of @dev, or -1 */
static long long ld_size_mib(struct fmd_ctx *ctx, struct fmd_component *dev, const char *ld)
{
	json_t *j = fmd_redfish_cxl_logical_device(ctx, dev->id, dev->id, ld);
	json_t *v = json_object_get(j, "MemorySizeMiB");
	long long ret = json_is_integer(v) ? (long long)json_integer_value(v) : -1;

	json_decref(j);
	return ret;
}

/*
 * Review F12: an LD's MemorySizeMiB "shall equate to the sum of the dynamic
 * capacity extents and the static capacity assigned to this logical device"
 * (CXLLogicalDevice_v1.xml). Host 1 of a DCD MLD gets two 256 MB extents,
 * under a tag with an add of host 1 outstanding: LD 1 grows by 512 MiB,
 * LD 0 does not; when 5603h no longer lists them, it
 * is back.
 */
static void test_dc_ld_size(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xde, 2);
	struct dc_ext e[2] = {
		{ 1ULL << 30, 1ULL << 28, dc_tag, 0 },
		{ (1ULL << 30) + (1ULL << 28), 1ULL << 28, dc_tag, 0 },
	};
	long long ld0, ld1;
	int before = failures;

	if (!dev)
		goto out;
	ld0 = ld_size_mib(ctx, dev, "0");
	ld1 = ld_size_mib(ctx, dev, "1");
	answer_dc_tags(ep, 1, 1, 0x03, &(struct dc_tag_row){ dc_tag, false,
		       { 1 }, 1, { 1 }, 1 }, 1);
	dc_refresh_host_tags(ctx, ep, dev, 1, e, 2);
	CHECK(ld_size_mib(ctx, dev, "1") == ld1 + 512 && ld_size_mib(ctx, dev, "0") == ld0,
	      "LD 1 %lld MiB, LD 0 %lld MiB; %lld and %lld before, LD 1's host has 512 MiB",
	      ld_size_mib(ctx, dev, "1"), ld_size_mib(ctx, dev, "0"), ld1, ld0);
	dc_refresh_host(ctx, ep, dev, 1, 1ULL << 30, 4, 0, NULL, 0);
	CHECK(ld_size_mib(ctx, dev, "1") == ld1, "LD 1 %lld MiB with no extents, not %lld",
	      ld_size_mib(ctx, dev, "1"), ld1);
out:
	fmd_ctx_free(ctx);
	report("an LD's size includes its host's extents", before);
}

/*
 * Whether 5603h lists an extent the host has not responded to is not said
 * (only Get Dynamic Capacity Extent List, 4801h, excludes them): host 1's
 * list does not have it, and the tag's Pending Reference Bitmap has host 1.
 * No extent is made up for it; the tag list has it.
 */
static void test_dc_pending_unlisted(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xdd, 2);
	const struct fmd_dc_tag *t;
	int before = failures;

	if (!dev)
		goto out;

	answer_dc_tags(ep, 1, 1, 0x03, &(struct dc_tag_row){ dc_tag, false,
		       { 0 }, 0, { 1 }, 1 }, 1);
	dc_refresh_host_tags(ctx, ep, dev, 1, NULL, 0);
	t = fmd_dc_tag_find(dev, dc_tag);
	CHECK(!dev->first_child || !fmd_dc_find_extent(dev, 1, 1ULL << 30),
	      "an extent was made up");
	CHECK(t && fmd_dc_bm_test(t->pend, 1), "the tag list has no pending host 1");
out:
	fmd_ctx_free(ctx);
	report("a pending add 5603h does not list", before);
}

/*
 * A host's 5603h that does not complete leaves its extents as the last one
 * that did, marked stale, and the other hosts and 5608h are still read.
 * Host 0's list changes on page 2 of every read, past the retries: its
 * extent at 1 GiB is kept, stale, with Status.Health Warning; host 1 is
 * refreshed, 5608h is sent last, and the refresh returns host 0's -EAGAIN.
 */
static void test_dc_list_stale_keeps_old(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xde, 2);
	struct dc_ext old = { 1ULL << 30, 1ULL << 28, dc_tag, 0 };
	struct dc_ext e[2] = {
		{ (1ULL << 30) + (1ULL << 28), 1ULL << 28, dc_tag_b, 0 },
		{ (1ULL << 30) + (1ULL << 29), 1ULL << 28, dc_tag_b, 1 },
	};
	struct fmd_component *child;
	struct fmd_ld *ld0;
	char id[FMD_MAX_ID_LEN];
	json_t *ext;
	int before = failures, rc;

	if (!dev)
		goto out;
	device_id(id, sizeof(id), 0xde);
	ld0 = fmd_topology_find_ld(&ctx->topology, id, 0);

	rc = dc_refresh_host(ctx, ep, dev, 0, 1ULL << 30, 4, 0x08, &old, 1);
	CHECK(rc == 0 && ld0 && ld0->dc_sync == FMD_DC_SYNC_OK && ld0->dc_ext_gen == 1,
	      "host 0's first read: %d, sync %d", rc, ld0 ? ld0->dc_sync : -1);

	/* every host, in the order the refresh takes them */
	fmd_for_each_child_type(dev, child, FMD_COMPONENT_LD) {
		answer_dc_regions(ep, 1ULL << 30, 4, 1ULL << 30, 0x08);
		if (fmd_to_ld(child)->ld_id == 1) {
			answer_dc_extents(ep, 7, 0, 1, &e[0], 1);
			continue;
		}
		for (int i = 0; i < 4; i++) {
			answer_dc_extents(ep, 20 + 2 * i, 0, 2, &e[0], 1);
			answer_dc_extents(ep, 21 + 2 * i, 1, 2, &e[1], 1);
		}
	}
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	rc = fmd_dcd_refresh(ctx, dev, -1);

	CHECK(rc == -EAGAIN, "the refresh returned %d, not host 0's -EAGAIN", rc);
	CHECK(last_opcode(ep) == 0x5608, "the last command was %04xh, not 5608h",
	      last_opcode(ep));
	CHECK(fmd_dc_find_extent(dev, 0, old.dpa) && !fmd_dc_find_extent(dev, 0, e[0].dpa),
	      "host 0's extents are not those of its last complete read");
	CHECK(ld0 && ld0->dc_sync == FMD_DC_SYNC_STALE && ld0->dc_sync_err == -EAGAIN &&
	      ld0->dc_ext_gen == 1, "host 0: sync %d, error %d, generation %u",
	      ld0 ? ld0->dc_sync : -1, ld0 ? ld0->dc_sync_err : 0,
	      ld0 ? ld0->dc_ext_gen : 0);
	CHECK(fmd_dc_find_extent(dev, 1, e[0].dpa) &&
	      fmd_dc_host_sync(dev, 1) == FMD_DC_SYNC_OK,
	      "host 1 was not refreshed after host 0 failed");

	ext = fmd_redfish_dc_memory_extent(ctx, id, id, "ext_0_40000000");
	CHECK(ext && !strcmp(json_string_value(json_object_get(json_object_get(ext,
	      "Status"), "Health")) ?: "", "Warning"),
	      "a stale host's extent is not Health Warning");
	json_decref(ext);
	ext = fmd_redfish_dc_memory_extent(ctx, id, id, "ext_1_50000000");
	CHECK(ext && !strcmp(json_string_value(json_object_get(json_object_get(ext,
	      "Status"), "Health")) ?: "", "OK"),
	      "host 1's extent is not Health OK");
	json_decref(ext);
out:
	fmd_ctx_free(ctx);
	report("a host whose extent list cannot be read", before);
}

static struct fmd_bind_key bind_key(const char *sw, uint8_t vcs, uint8_t vppb,
				    uint8_t port, uint16_t ld);

/* The state of Connection @id, -1 if there is none */
static int conn_state(struct fmd_ctx *ctx, const char *id)
{
	struct fmd_conn_view v;
	int state = -1;

	fmd_topology_rdlock(&ctx->topology);
	if (!fmd_conn_lookup(ctx, id, &v))
		state = v.state;
	fmd_topology_rdunlock(&ctx->topology);
	return state;
}

static int ops_count(struct fmd_ctx *ctx)
{
	int n = 0;

	for (struct fmd_binding_op *op = ctx->binding_ops; op; op = op->next)
		n++;
	return n;
}

/*
 * A bind in the background, to its end. The switch answers Bind vPPB with
 * Background Command Started; Background Operation Status (0002h, Table
 * 8-217) then says whether it is in progress (Bit[0]), how far it is
 * (Bits[7:1]) and, when it is complete, its return code.
 */
static void answer_bg_status(struct cxlmi_endpoint *ep, bool running,
			     uint8_t percent, uint16_t opcode, uint16_t rc)
{
	uint8_t pl[8] = { 0 };

	pl[0] = (percent << 1) | (running ? 1 : 0);
	put16(pl + 2, opcode);			/* Command Opcode */
	put16(pl + 4, rc);			/* Return Code */
	answer(ep, 0x0002, pl, sizeof(pl));
}

static void test_bind_task(bool succeeds)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, succeeds ? 0x5007 : 0x5008);
	static const uint8_t ld1[3] = { 0x03, 5, 1 };
	int before = failures, rc;
	char id[FMD_MAX_ID_LEN], cid[FMD_CONN_ID_LEN];
	struct fmd_bind_key key;
	struct fmd_switch *sw;
	struct fmd_task *task;

	fmd_discover(ctx);
	device_id(id, sizeof(id), succeeds ? 0x5007 : 0x5008);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(sw, "no switch %s", id);
	if (!sw)
		goto out;

	/* LD 1 of port 5 to vPPB 1 of VCS 2: started, not done */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	answer_rc(ep, 0x5201, CXLMI_RET_BACKGROUND);
	rc = fmd_vppb_bind(ctx, sw, 2, 1, 5, 1);
	CHECK(rc == FMD_OP_STARTED, "bind: %d", rc);

	key = bind_key(id, 2, 1, 5, 1);
	fmd_conn_id_format(&key, cid, sizeof(cid));
	task = fmd_task_start(ctx, FMD_TASK_BIND, sw, &key, 0);
	CHECK(task && task->state == FMD_TASK_RUNNING, "no running task");
	if (!task)
		goto out;
	CHECK(!strcmp(task->connection_id, cid), "task for %s, not %s",
	      task->connection_id, cid);

	/* in progress, 40% */
	answer_bg_status(ep, true, 40, 0x5201, 0);
	fmd_tasks_poll(ctx);
	CHECK(last_opcode(ep) == 0x0002, "the switch was not asked: %04xh",
	      last_opcode(ep));
	CHECK(task->state == FMD_TASK_RUNNING && task->percent == 40,
	      "state %d at %d%%", task->state, task->percent);
	/* the vPPB reads unbound: the op says what it is becoming */
	CHECK(conn_state(ctx, cid) == FMD_CONN_STARTING && ops_count(ctx) == 1,
	      "Connection %s while it is bound: state %d, %d ops", cid,
	      conn_state(ctx, cid), ops_count(ctx));

	/* a switch that does not answer once is asked again */
	fmd_tasks_poll(ctx);
	CHECK(task->state == FMD_TASK_RUNNING, "one failed poll ended the task");

	if (succeeds) {
		/* complete, Success; the VCSs are read to see the binding */
		answer_bg_status(ep, false, 100, 0x5201, CXLMI_RET_SUCCESS);
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, ld1, unbound);
		fmd_tasks_poll(ctx);
		CHECK(task->state == FMD_TASK_COMPLETED && task->percent == 100,
		      "state %d at %d%%: %s", task->state, task->percent,
		      task->message);
		CHECK(conn_state(ctx, cid) >= 0 && conn_state(ctx, cid) != FMD_CONN_STARTING &&
		      !ops_count(ctx) && fmd_binding_mark_find(ctx, &key),
		      "after the bind: state %d, %d ops", conn_state(ctx, cid),
		      ops_count(ctx));
	} else {
		/* complete, with the return code of a failure */
		answer_bg_status(ep, false, 100, 0x5201, CXLMI_RET_INTERNAL);
		fmd_tasks_poll(ctx);
		CHECK(task->state == FMD_TASK_EXCEPTION, "state %d: %s",
		      task->state, task->message);
		CHECK(conn_state(ctx, cid) < 0 && !ops_count(ctx) &&
		      !fmd_binding_mark_find(ctx, &key),
		      "a bind that failed leaves Connection state %d, %d ops",
		      conn_state(ctx, cid), ops_count(ctx));
	}

	/* over: the switch is not asked again */
	rc = commands_sent(ep);
	fmd_tasks_poll(ctx);
	CHECK((int)commands_sent(ep) == rc, "a finished task is still polled");
out:
	fmd_ctx_free(ctx);
	report(succeeds ? "bind in the background, to success" :
			  "bind in the background, to failure", before);
}

/* a switch that is busy with a background command says so */
static void test_bind_busy(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5009);
	int before = failures, rc;
	struct fmd_switch *sw;
	char id[FMD_MAX_ID_LEN];

	fmd_discover(ctx);
	device_id(id, sizeof(id), 0x5009);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(sw, "no switch %s", id);
	if (sw) {
		unsigned int sent, once;

		answer_rc(ep, 0x5201, CXLMI_RET_BUSY);
		sent = commands_sent(ep);
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, unbound, unbound);
		rc = fmd_vppb_bind(ctx, sw, 2, 1, 4, 0xffff);
		CHECK(rc == -EAGAIN, "bind on a busy switch: %d", rc);
		/* the VCSs are read, then Bind vPPB is sent once */
		once = commands_sent(ep) - sent;

		/*
		 * Retry Required: "The command was not completed because of a
		 * temporary error. An optional single retry may resolve the
		 * issue." (Table 8-208). It is sent once more; a second Retry
		 * Required is a temporary condition, as Busy is, not a failure.
		 */
		answer_rc(ep, 0x5201, CXLMI_RET_RETRY);
		answer_rc(ep, 0x5201, CXLMI_RET_RETRY);
		sent = commands_sent(ep);
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, unbound, unbound);
		rc = fmd_vppb_bind(ctx, sw, 2, 1, 4, 0xffff);
		CHECK(rc == -EAGAIN, "bind answered Retry Required twice: %d", rc);
		/* Bind vPPB is sent twice, and not a third time */
		CHECK(commands_sent(ep) - sent == once + 1 &&
		      last_opcode(ep) == 0x5201, "%u commands sent, %u for Busy",
		      commands_sent(ep) - sent, once);

		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, unbound, unbound);
		answer_rc(ep, 0x5201, CXLMI_RET_RETRY);
		answer_rc(ep, 0x5201, CXLMI_RET_BACKGROUND);
		rc = fmd_vppb_bind(ctx, sw, 2, 1, 4, 0xffff);
		CHECK(rc == FMD_OP_STARTED, "bind retried after Retry Required: %d",
		      rc);

		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, unbound, unbound);
		answer_rc(ep, 0x5202, CXLMI_RET_RETRY);
		answer_rc(ep, 0x5202, CXLMI_RET_RETRY);
		rc = fmd_vppb_unbind(ctx, sw, 0, 1, 2, FMD_LD_NONE,
				     FMD_UNBIND_MANAGED_HOT_REMOVE);
		CHECK(rc == -EAGAIN, "unbind answered Retry Required twice: %d", rc);
	}

	fmd_ctx_free(ctx);
	report("bind on a busy switch, or one that asks for a retry", before);
}

/*
 * Re-scan: what has appeared since start-up is added, and nothing is
 * removed. "When a device is Hot-Added to an unbound port on a switch ...
 * FM issues the Get Physical Port State command for the physical port that
 * has linked up to discover the connected device type" (Section 7.6.6.7).
 */
static void test_rescan(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *sw_ep = new_switch(ctx, 0x500a), *late, *slow;
	struct fmd_fabric *root = ctx->topology.root;
	int before = failures, rc, ports, devices;
	unsigned int removed;
	char sw_id[FMD_MAX_ID_LEN], id[FMD_MAX_ID_LEN + 16];
	struct fmd_port *port;

	/* an endpoint that is not ready when cxl-fmd starts */
	slow = new_device(ctx);
	answer_rc(slow, 0x0001, CXLMI_RET_RETRY);

	fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x500a);
	ports = root->port_count;
	devices = root->device_count;
	port = fmd_topology_find_port(&ctx->topology, sw_id, 4);
	CHECK(port && port->link_status == FMD_LINK_DOWN && !port->base.first_child,
	      "port 4 is not empty to begin with");

	/* nothing has changed: nothing is added, and nothing twice */
	answer_rc(slow, 0x0001, CXLMI_RET_RETRY);
	answer_switch_ports(sw_ep, 6, 0x00, 0x00);
	rc = fmd_rescan(ctx);
	CHECK(rc == 0, "%d components added by a re-scan of an unchanged fabric", rc);
	CHECK(root->port_count == ports && root->switch_count == 1 &&
	      root->host_count == 2, "%d ports, %d switches, %d hosts",
	      root->port_count, root->switch_count, root->host_count);

	/* an SLD is plugged into port 4: Type 3 SLD (04h), LTSSM L0 (04h) */
	answer_rc(slow, 0x0001, CXLMI_RET_RETRY);
	answer_switch_ports(sw_ep, 6, 0x04, 0x04);
	rc = fmd_rescan(ctx);
	CHECK(rc == 1, "%d components added when an SLD appears on a port", rc);
	snprintf(id, sizeof(id), "%.32s_port4_dev", sw_id);
	CHECK(fmd_topology_find_sld(&ctx->topology, id), "no SLD %s", id);
	if (port) {
		CHECK(port->link_status == FMD_LINK_UP &&
		      port->conn_dev_type == FMD_CONN_SLD,
		      "port 4: link %d, device type %d", port->link_status,
		      port->conn_dev_type);
		CHECK(port->base.first_child && !port->base.first_child->next_sibling,
		      "port 4 does not have exactly one device");
	}
	CHECK(root->port_count == ports, "%d ports after a re-scan", root->port_count);

	/*
	 * and is pulled out: the port reports no device (Connected Device
	 * Type 00h), and the device is removed
	 */
	answer_rc(slow, 0x0001, CXLMI_RET_RETRY);
	answer_switch_ports(sw_ep, 6, 0x00, 0x00);
	removed = ctx->topology.removed;
	rc = fmd_rescan(ctx);
	CHECK(rc == 0, "%d components added when a device is removed", rc);
	CHECK(!fmd_topology_find_sld(&ctx->topology, id),
	      "a device that is gone was kept");
	CHECK(ctx->topology.removed == removed + 1, "%u components removed",
	      ctx->topology.removed - removed);
	CHECK(root->device_count == devices, "%d devices, %d to begin with",
	      root->device_count, devices);
	if (port)
		CHECK(port->link_status == FMD_LINK_DOWN &&
		      port->conn_dev_type == FMD_CONN_NONE,
		      "port 4 after removal: link %d, device type %d",
		      port->link_status, port->conn_dev_type);

	/* an endpoint appears, and the one that was not ready now is */
	late = new_device(ctx);
	answer_identify(late, 0x1003, 0x03);
	answer_memdev_identify(late, 64, 64, 0);
	answer_identify(slow, 0x1004, 0x03);
	answer_memdev_identify(slow, 32, 32, 0);
	answer_switch_ports(sw_ep, 6, 0x00, 0x00);
	rc = fmd_rescan(ctx);
	CHECK(rc == 2, "%d components added for two new endpoints", rc);
	device_id(id, sizeof(id), 0x1003);
	CHECK(fmd_topology_find_sld(&ctx->topology, id), "no SLD %s", id);
	device_id(id, sizeof(id), 0x1004);
	CHECK(fmd_topology_find_sld(&ctx->topology, id),
	      "an endpoint that was not ready was not asked again");
	CHECK(root->device_count == devices + 2, "%d devices, %d to begin with",
	      root->device_count, devices);

	/* and once known, an endpoint is not discovered again */
	answer_switch_ports(sw_ep, 6, 0x00, 0x00);
	rc = fmd_rescan(ctx);
	CHECK(rc == 0 && root->device_count == devices + 2,
	      "%d components added by a second look at the same endpoints", rc);

	fmd_ctx_free(ctx);
	report("re-scan", before);
}

/*
 * A device that fails a command that tells what it is, other than with
 * Unsupported, is not taken for what it is not: nothing of it is added,
 * its endpoint stays unknown, and it is discovered whole when it answers
 * (CXL r4.0 Table 8-208: "Retry Required: The command was not completed
 * because of a temporary error"). The review's F09 cases A to F.
 */
static struct fmd_component *find_serial(struct fmd_ctx *ctx, uint64_t serial)
{
	char id[FMD_MAX_ID_LEN];

	device_id(id, sizeof(id), serial);
	return fmd_topology_find(&ctx->topology, id);
}

static int count_lds(struct fmd_component *c)
{
	struct fmd_component *child;
	int n = 0;

	if (!c)
		return -1;
	fmd_for_each_child_type(c, child, FMD_COMPONENT_LD)
		n++;
	return n;
}

/* Identify, the probe and the discovery of an MLD of two LDs of 1 GB */
static void queue_good_mld(struct cxlmi_endpoint *ep, uint64_t serial)
{
	answer_identify(ep, serial, 0x03);
	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	answer_ld_allocations(ep, 2, 0, 4);
}

/* after a failure: none of it there, and the endpoint asked again */
static void check_not_added(struct fmd_ctx *ctx, uint64_t serial, const char *what)
{
	struct fmd_fabric *root = ctx->topology.root;

	CHECK(!find_serial(ctx, serial), "%s: a device was added", what);
	CHECK(root->device_count == 0 && root->ld_count == 0 &&
	      root->domain_count == 0, "%s: %d devices, %d LDs, %d domains",
	      what, root->device_count, root->ld_count, root->domain_count);
	CHECK(ctx->nknown_eps == 0, "%s: the endpoint is taken as discovered",
	      what);
}

/* and once it answers, the MLD it is, whole */
static void check_mld_whole(struct fmd_ctx *ctx, uint64_t serial, int rc,
			    const char *what)
{
	struct fmd_component *c = find_serial(ctx, serial), *child;

	CHECK(rc >= 3, "%s: %d components added by the re-scan", what, rc);
	CHECK(c && c->type == FMD_COMPONENT_MLD, "%s: not an MLD (%d)", what,
	      c ? (int)c->type : -1);
	CHECK(count_lds(c) == 2, "%s: %d LDs", what, count_lds(c));
	if (c)
		fmd_for_each_child_type(c, child, FMD_COMPONENT_LD)
			CHECK(fmd_to_ld(child)->memory_size == 1ULL << 30,
			      "%s: LD of %" PRIu64 " bytes", what,
			      (uint64_t)fmd_to_ld(child)->memory_size);
	CHECK(ctx->topology.root->domain_count == 1, "%s: %d memory domains",
	      what, ctx->topology.root->domain_count);
}

static void test_discovery_transient(void)
{
	static const struct { uint16_t rc; const char *name; } probe[] = {
		{ CXLMI_RET_RETRY, "Retry Required" },
		{ CXLMI_RET_BUSY, "Busy" },
		{ CXLMI_RET_INTERNAL, "Internal Error" },
	};
	struct fmd_ctx *ctx;
	struct cxlmi_endpoint *ep;
	struct fmd_component *c;
	char sw_id[FMD_MAX_ID_LEN];
	struct fmd_port *port;
	int before = failures, rc;

	/* A: the probe answered, the second Get LD Info Retry Required */
	ctx = new_ctx();
	ep = new_device(ctx);
	answer_identify(ep, 0xf09a, 0x03);
	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	answer_rc(ep, 0x5400, CXLMI_RET_RETRY);
	rc = fmd_discover(ctx);
	CHECK(rc == 0, "A: fmd_discover %d", rc);
	check_not_added(ctx, 0xf09a, "A");
	cxlmi_mock_clear_responses(ep);
	queue_good_mld(ep, 0xf09a);
	check_mld_whole(ctx, 0xf09a, fmd_rescan(ctx), "A");
	CHECK(ctx->nknown_eps == 1, "A: %d endpoints known", ctx->nknown_eps);
	fmd_ctx_free(ctx);

	/* B: the probe fails, but not with Unsupported: no SLD */
	for (size_t i = 0; i < sizeof(probe) / sizeof(probe[0]); i++) {
		ctx = new_ctx();
		ep = new_device(ctx);
		answer_identify(ep, 0xf09b, 0x03);
		answer_rc(ep, 0x5400, probe[i].rc);
		fmd_discover(ctx);
		check_not_added(ctx, 0xf09b, probe[i].name);
		cxlmi_mock_clear_responses(ep);
		queue_good_mld(ep, 0xf09b);
		check_mld_whole(ctx, 0xf09b, fmd_rescan(ctx), probe[i].name);
		fmd_ctx_free(ctx);
	}

	/* C: Get Multi-Headed Info Retry Required: not an SLD either */
	ctx = new_ctx();
	ep = new_device(ctx);
	answer_identify(ep, 0xf09c, 0x03);
	answer_rc(ep, 0x5500, CXLMI_RET_RETRY);
	fmd_discover(ctx);
	check_not_added(ctx, 0xf09c, "C");
	CHECK(last_opcode(ep) == 0x5500, "C: %04xh sent after 5500h failed",
	      last_opcode(ep));
	cxlmi_mock_clear_responses(ep);
	queue_good_mld(ep, 0xf09c);
	check_mld_whole(ctx, 0xf09c, fmd_rescan(ctx), "C");
	fmd_ctx_free(ctx);

	/* D: Get LD Allocations Retry Required: no LDs of no memory */
	ctx = new_ctx();
	ep = new_device(ctx);
	answer_identify(ep, 0xf09d, 0x03);
	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	answer_rc(ep, 0x5401, CXLMI_RET_RETRY);
	fmd_discover(ctx);
	check_not_added(ctx, 0xf09d, "D");
	cxlmi_mock_clear_responses(ep);
	queue_good_mld(ep, 0xf09d);
	check_mld_whole(ctx, 0xf09d, fmd_rescan(ctx), "D");
	fmd_ctx_free(ctx);

	/* and a reserved Memory Granularity likewise */
	ctx = new_ctx();
	ep = new_device(ctx);
	answer_identify(ep, 0xf09d, 0x03);
	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	answer_ld_allocations(ep, 2, 3, 4);
	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	fmd_discover(ctx);
	check_not_added(ctx, 0xf09d, "granularity 3");
	cxlmi_mock_clear_responses(ep);
	queue_good_mld(ep, 0xf09d);
	check_mld_whole(ctx, 0xf09d, fmd_rescan(ctx), "granularity 3");
	fmd_ctx_free(ctx);

	/* an SLD whose Identify Memory Device is Busy */
	ctx = new_ctx();
	ep = new_device(ctx);
	answer_identify(ep, 0xf09e, 0x03);
	answer_rc(ep, 0x4000, CXLMI_RET_BUSY);
	fmd_discover(ctx);
	check_not_added(ctx, 0xf09e, "SLD 4000h");
	answer_identify(ep, 0xf09e, 0x03);
	answer_memdev_identify(ep, 64, 64, 0);
	rc = fmd_rescan(ctx);
	c = find_serial(ctx, 0xf09e);
	CHECK(rc == 1 && c && c->type == FMD_COMPONENT_SLD &&
	      fmd_to_sld(c)->memory_size == 16ULL << 30,
	      "SLD 4000h: re-scan %d, SLD of %" PRIu64 " bytes", rc,
	      c && c->type == FMD_COMPONENT_SLD ?
	      (uint64_t)fmd_to_sld(c)->memory_size : 0);
	fmd_ctx_free(ctx);

	/* F: an MLD on a switch port whose Get LD Info is Retry Required */
	ctx = new_ctx();
	ep = new_switch(ctx, 0x5f09);
	answer_identify(ep, 0xf09f, 0x03);	/* through the tunnel to port 5 */
	answer_rc(ep, 0x5400, CXLMI_RET_RETRY);
	fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x5f09);
	port = fmd_topology_find_port(&ctx->topology, sw_id, 5);
	CHECK(port && !port->base.first_child && !find_serial(ctx, 0xf09f),
	      "F: a device on port 5");
	CHECK(port && port->dev_retry.failures == 1, "F: %d failures",
	      port ? port->dev_retry.failures : -1);

	/* not ready again: the next read of the ports lets it pass */
	answer_switch_ports(ep, 6, 0x00, 0x00);
	answer_identify(ep, 0xf09f, 0x03);
	answer_rc(ep, 0x5400, CXLMI_RET_RETRY);
	fmd_rescan(ctx);
	CHECK(port && port->dev_retry.failures == 2 && port->dev_retry.skip == 1,
	      "F: %d failures, %d to skip", port ? port->dev_retry.failures : -1,
	      port ? port->dev_retry.skip : -1);
	answer_switch_ports(ep, 6, 0x00, 0x00);
	rc = fmd_rescan(ctx);
	CHECK(rc == 0 && port && port->dev_retry.skip == 0 &&
	      !port->base.first_child, "F: tried while backing off");

	/* and the port's state unchanged, it answers */
	cxlmi_mock_clear_responses(ep);
	answer_switch_ports(ep, 6, 0x00, 0x00);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	answer_identify(ep, 0xf09f, 0x03);
	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	answer_ld_allocations(ep, 2, 0, 4);
	rc = fmd_rescan(ctx);
	c = find_serial(ctx, 0xf09f);
	CHECK(rc == 3 && c && c->type == FMD_COMPONENT_MLD &&
	      c->parent == &port->base && count_lds(c) == 2,
	      "F: re-scan %d, MLD %p with %d LDs", rc, (void *)c,
	      count_lds(c));
	CHECK(port && port->dev_retry.failures == 0, "F: %d failures kept",
	      port ? port->dev_retry.failures : -1);
	fmd_ctx_free(ctx);

	/* Unsupported still says what it is not: an SLD, at once */
	for (int i = 0; i < 2; i++) {
		ctx = new_ctx();
		ep = new_device(ctx);
		answer_identify(ep, 0xf090, 0x03);
		answer_rc(ep, 0x5400, i ? CXLMI_RET_MBUNSUPPORTED : CXLMI_RET_UNSUPPORTED);
		answer_memdev_identify(ep, 64, 64, 0);
		rc = fmd_discover(ctx);
		c = find_serial(ctx, 0xf090);
		CHECK(rc == 1 && c && c->type == FMD_COMPONENT_SLD &&
		      ctx->nknown_eps == 1, "probe %s: not an SLD",
		      i ? "Unsupported Mailbox or CCI" : "Unsupported");
		fmd_ctx_free(ctx);
	}

	/* how a return code and a transport error are read */
	CHECK(fmd_probe_result(0) == FMD_PROBE_OK, "Success");
	CHECK(fmd_probe_result(CXLMI_RET_UNSUPPORTED) == FMD_PROBE_ABSENT &&
	      fmd_probe_result(CXLMI_RET_MBUNSUPPORTED) == FMD_PROBE_ABSENT,
	      "Unsupported is not absence");
	CHECK(fmd_probe_result(CXLMI_RET_RETRY) == FMD_PROBE_TRANSIENT &&
	      fmd_probe_result(CXLMI_RET_BUSY) == FMD_PROBE_TRANSIENT &&
	      fmd_probe_result(CXLMI_RET_INTERNAL) == FMD_PROBE_TRANSIENT &&
	      fmd_probe_result(CXLMI_RET_INPUT) == FMD_PROBE_TRANSIENT,
	      "a failure is taken as absence");
	errno = ETIMEDOUT;
	CHECK(fmd_probe_result(-1) == FMD_PROBE_TRANSIENT, "a timeout is absence");
	errno = EHOSTUNREACH;
	CHECK(fmd_probe_result(-1) == FMD_PROBE_TRANSIENT,
	      "a route that is down is absence");
	errno = EPROTO;
	CHECK(fmd_probe_result(-1) == FMD_PROBE_TRANSIENT,
	      "a malformed response is absence");
	errno = 0;
	CHECK(fmd_probe_result(-1) == FMD_PROBE_ABSENT,
	      "a response libcxlmi will not use (no errno) is tried again");
	errno = EPERM;
	CHECK(fmd_probe_result(-1) == FMD_PROBE_ABSENT,
	      "a command the mailbox will not pass is tried again");
	errno = ENOTTY;
	CHECK(fmd_probe_result(-1) == FMD_PROBE_ABSENT,
	      "a command the kernel does not know is tried again");

	report("a temporary error does not decide a device's class", before);
}

/*
 * A device that is never ready is asked again with backoff, and not after
 * FMD_RETRY_MAX tries: at discovery, then at re-scans 1, 3, 7, 15, 31, 47
 * and 63.
 */
static void test_discovery_retry_cap(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	int before = failures, tries = 1, next = 1, gap = 1;

	answer_identify(ep, 0xf0aa, 0x03);
	answer_rc(ep, 0x5400, CXLMI_RET_RETRY);
	fmd_discover(ctx);
	for (int scan = 1; scan <= 80; scan++) {
		unsigned int sent;
		bool due = tries < FMD_RETRY_MAX && scan == next;

		cxlmi_mock_clear_responses(ep);
		answer_identify(ep, 0xf0aa, 0x03);
		answer_rc(ep, 0x5400, CXLMI_RET_RETRY);
		sent = commands_sent(ep);
		fmd_rescan(ctx);
		CHECK((commands_sent(ep) != sent) == due,
		      "re-scan %d: %u commands, a try %sdue", scan,
		      commands_sent(ep) - sent, due ? "" : "not ");
		if (due) {
			tries++;
			gap = gap < 16 ? gap * 2 : 16;
			next = scan + gap;
		}
	}
	CHECK(tries == FMD_RETRY_MAX, "%d tries", tries);
	CHECK(ctx->nknown_eps == 1 && ctx->topology.root->device_count == 0,
	      "%d endpoints known after the last try, %d devices",
	      ctx->nknown_eps, ctx->topology.root->device_count);
	fmd_ctx_free(ctx);
	report("discovery is retried with backoff, up to a cap", before);
}

/*
 * The event logs of a switch (Section 7.6.8). A page of Get Event Records
 * (Table 8-232) with one record in the Common Event Record Format (Table
 * 8-221): the identifier at 00h, the handle at 14h, and from 30h on what
 * the kind of record defines.
 */
static const uint8_t physical_switch_event[16] = {	/* 77cf9271-9c02-470b-... */
	0x77, 0xcf, 0x92, 0x71, 0x9c, 0x02, 0x47, 0x0b,
	0x9f, 0xe4, 0xbc, 0x7b, 0x75, 0xf2, 0xda, 0x97,
};
static const uint8_t virtual_switch_event[16] = {	/* 40d26425-3396-4c4d-... */
	0x40, 0xd2, 0x64, 0x25, 0x33, 0x96, 0x4c, 0x4d,
	0xa5, 0xda, 0x3d, 0x47, 0x26, 0x3a, 0xf4, 0x25,
};

static void answer_event(struct cxlmi_endpoint *ep, const uint8_t *uuid,
			 uint16_t handle, const uint8_t *data, size_t len)
{
	uint8_t page[0x20 + 0x80] = { 0 }, *rec = page + 0x20;

	put16(page + 0x14, 1);			/* Event Record Count */
	memcpy(rec, uuid, 16);			/* Event Record Identifier */
	rec[0x10] = 0x80;			/* Event Record Length */
	put16(rec + 0x14, handle);		/* Event Record Handle */
	memcpy(rec + 0x30, data, len);
	answer(ep, 0x0100, page, sizeof(page));
	answer_rc(ep, 0x0101, CXLMI_RET_SUCCESS);
}

/* a log with nothing in it, or one that has lost records */
static void answer_no_events(struct cxlmi_endpoint *ep, bool overflow)
{
	uint8_t page[0x20] = { overflow ? 0x01 : 0x00 };

	answer(ep, 0x0100, page, sizeof(page));
}

static uint16_t last_policy_set(struct cxlmi_endpoint *ep)
{
	uint8_t pl[2] = { 0 }, set = 0, cmd = 0;
	size_t size = sizeof(pl);

	cxlmi_mock_get_last_command(ep, &set, &cmd, pl, &size);
	return set == 0x01 && cmd == 0x05 ? (uint16_t)(pl[0] | pl[1] << 8) : 0xffff;
}

/*
 * Get DCD Info (5600h) that fails for the moment does not make a DCD a
 * device with no Dynamic Capacity (the review's F09 case E): it is asked
 * again on the next re-scan, with backoff, and the DCD is then read whole,
 * its DC log's notification asked for. Unsupported still says it is none.
 */
static void answer_dcd_info(struct cxlmi_endpoint *ep)
{
	uint8_t info[0x54] = { 0 };

	info[0x00] = 1;				/* Number of Hosts */
	info[0x01] = 1;				/* Number of Supported DC Regions */
	put16(info + 0x04, 0x07);		/* Free, Contiguous, Prescriptive */
	put16(info + 0x08, 0x03);		/* Tag-based, Prescriptive */
	put64(info + 0x0c, 4);			/* Total Dynamic Capacity: 1 GiB */
	put64(info + 0x14, 1ULL << 28);		/* Region 0: 256 MB blocks */
	answer(ep, 0x5600, info, sizeof(info));
}

static void test_dcd_info_transient(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_component *dev;
	struct fmd_sld *sld = NULL;
	char id[FMD_MAX_ID_LEN];
	int before = failures, rc;
	unsigned int sent;

	answer_identify(ep, 0xf09e, 0x03);
	answer_memdev_identify(ep, 64, 64, 0);
	answer_rc(ep, 0x5600, CXLMI_RET_RETRY);
	rc = fmd_discover(ctx);
	device_id(id, sizeof(id), 0xf09e);
	dev = fmd_topology_find(&ctx->topology, id);
	if (dev && dev->type == FMD_COMPONENT_SLD)
		sld = fmd_to_sld(dev);
	CHECK(rc == 1 && sld && !sld->dcd && sld->dcd_pending,
	      "E: discover %d, SLD %p, a DCD or not pending", rc, (void *)sld);
	if (!sld)
		goto out;

	/* Internal Error, the next time: still not known, and then let pass */
	answer_rc(ep, 0x5600, CXLMI_RET_INTERNAL);
	fmd_rescan(ctx);
	CHECK(!sld->dcd && sld->dcd_pending && sld->dcd_retry.failures == 2 &&
	      sld->dcd_retry.skip == 1, "E: re-scan 1: %d failures, skip %d",
	      sld->dcd_retry.failures, sld->dcd_retry.skip);
	/* the answer that would make it a DCD is not taken: not asked */
	answer_dcd_info(ep);
	fmd_rescan(ctx);
	CHECK(!sld->dcd && sld->dcd_retry.failures == 2 && sld->dcd_retry.skip == 0,
	      "E: Get DCD Info asked again while backing off");

	/*
	 * then it answers: the DCD, its region and extent, its notification
	 * (as the re-scan does, without the re-scan's Get Health Info after
	 * it, so that the last command is the notification's)
	 */
	answer_dc_refresh(ep, 0);
	answer(ep, 0x0104, (uint8_t[2]){ 0, 0 }, 2);
	answer_rc(ep, 0x0105, CXLMI_RET_SUCCESS);
	fmd_dcd_retry_pending(ctx);
	CHECK(sld->dcd && !sld->dcd_pending && sld->dcd->total_dc_capacity == 1ULL << 30 &&
	      fmd_dc_find_region(dev, 0, 0) && fmd_dc_find_extent(dev, 0, 1ULL << 30),
	      "E: no DCD with its region and extent after the re-scan");
	CHECK(last_policy_set(ep) != 0xffff && (last_policy_set(ep) & 0x0010),
	      "E: DC log notification not asked for: %04x", last_policy_set(ep));

	/* and once read, not again: a re-scan sends only Get Health Info */
	sent = commands_sent(ep);
	fmd_rescan(ctx);
	CHECK(commands_sent(ep) == sent + 1 && last_opcode(ep) == 0x4200,
	      "E: %u commands by a re-scan of a DCD known", commands_sent(ep) - sent);
	fmd_ctx_free(ctx);

	/* Unsupported: no DCD, and not asked again */
	ctx = new_ctx();
	ep = new_device(ctx);
	answer_identify(ep, 0xf09e, 0x03);
	answer_memdev_identify(ep, 64, 64, 0);
	answer_rc(ep, 0x5600, CXLMI_RET_UNSUPPORTED);
	fmd_discover(ctx);
	dev = fmd_topology_find(&ctx->topology, id);
	sld = dev && dev->type == FMD_COMPONENT_SLD ? fmd_to_sld(dev) : NULL;
	CHECK(sld && !sld->dcd && !sld->dcd_pending, "Unsupported: a DCD pending");
	answer_dcd_info(ep);
	sent = commands_sent(ep);
	fmd_rescan(ctx);
	CHECK(commands_sent(ep) == sent + 1 && last_opcode(ep) == 0x4200 &&
	      sld && !sld->dcd, "Unsupported: Get DCD Info asked again");
out:
	fmd_ctx_free(ctx);
	report("Get DCD Info that cannot be read for the moment is asked again", before);
}

static void test_switch_events(void)
{
	static const uint8_t ld1[3] = { 0x03, 5, 1 };
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x500c);
	struct fmd_fabric *root = ctx->topology.root;
	uint8_t ports[4 + 16] = { 0 }, pl[8] = { 0 }, set = 0, cmd = 0;
	size_t size = sizeof(pl);
	int before = failures, nports, rc;
	char sw_id[FMD_MAX_ID_LEN], id[FMD_MAX_ID_LEN + 16], cid[FMD_CONN_ID_LEN];
	struct fmd_bind_key key;
	struct fmd_switch *sw;
	struct fmd_task *task;
	struct fmd_port *port;

	fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x500c);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	CHECK(sw, "no switch %s", sw_id);
	if (!sw)
		goto out;
	nports = root->port_count;

	/*
	 * Set MCTP Event Interrupt Policy (0105h), Table 8-236: the four logs
	 * (Bits[3:0]) and a background operation that has completed (Bit[15]).
	 */
	answer(ep, 0x0104, (uint8_t[2]){ 0, 0 }, 2);
	answer_rc(ep, 0x0105, CXLMI_RET_SUCCESS);
	fmd_switch_events_enable(ctx, sw);
	cxlmi_mock_get_last_command(ep, &set, &cmd, pl, &size);
	CHECK(set == 0x01 && cmd == 0x05 && pl[0] == 0x0f && pl[1] == 0x80,
	      "event notifications asked for with %02x%02xh, %02x%02xh", set,
	      cmd, pl[1], pl[0]);

	/*
	 * Set even when the bits are set already, by another requester
	 * maybe: "The subsequent enabled events shall be sent to that
	 * address" (Section 8.2.10.2.7). Reserved Bit[5] is cleared.
	 */
	answer(ep, 0x0104, (uint8_t[2]){ 0x2f, 0x80 }, 2);
	answer_rc(ep, 0x0105, CXLMI_RET_SUCCESS);
	fmd_switch_events_enable(ctx, sw);
	CHECK(last_policy_set(ep) == 0x800f,
	      "a switch policy already set: %04x set", last_policy_set(ep));

	/* a Set reported as failed is read back */
	answer(ep, 0x0104, (uint8_t[2]){ 0x00, 0x00 }, 2);
	answer_rc(ep, 0x0105, CXLMI_RET_INTERNAL);
	answer(ep, 0x0104, (uint8_t[2]){ 0x0f, 0x80 }, 2);
	fmd_switch_events_enable(ctx, sw);
	CHECK(last_opcode(ep) == 0x0104, "the switch policy was not read back");

	/*
	 * A Physical Switch Event Record (Table 7-79) for port 4, in the
	 * Informational log: a device has been plugged in. Only that port is
	 * read again: Type 3 SLD (04h), LTSSM L0 (04h).
	 */
	answer_event(ep, physical_switch_event, 0x11,
		     (uint8_t[2]){ 4, 0x00 }, 2);	/* port 4, Link State Change */
	ports[0] = 1;
	port_block(ports + 4, 4, 0x03, 0x02, 0x04, 0x04, 0x0004);
	answer(ep, 0x5101, ports, sizeof(ports));
	fmd_switch_events_poll(ctx);

	port = fmd_topology_find_port(&ctx->topology, sw_id, 4);
	snprintf(id, sizeof(id), "%.32s_port4_dev", sw_id);
	CHECK(fmd_topology_find_sld(&ctx->topology, id),
	      "the device on the port the event named was not discovered");
	CHECK(port && port->link_status == FMD_LINK_UP, "port 4 link");
	CHECK(root->port_count == nports, "%d ports", root->port_count);

	/*
	 * A bind in the background, and the Virtual CXL Switch Event Record
	 * (Table 7-80) that says it is over: a Binding Change of vPPB 1 of
	 * VCS 2, in the Informational log, which is where a successful one
	 * goes.
	 */
	key = bind_key(sw_id, 2, 1, 5, 1);
	fmd_conn_id_format(&key, cid, sizeof(cid));
	/* the VCSs are read first, as a POST does */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	fmd_vcs_refresh(ctx, sw);
	task = fmd_task_alloc(ctx, FMD_TASK_BIND, sw, &key);
	CHECK(task && task->before.read &&
	      task->before.status == FMD_VPPB_UNBOUND, "no task, or the vPPB "
	      "not read unbound before the bind");
	if (!task)
		goto out;
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	answer_rc(ep, 0x5201, CXLMI_RET_BACKGROUND);
	rc = fmd_vppb_bind(ctx, sw, 2, 1, 5, 1);
	CHECK(rc == FMD_OP_STARTED, "bind: %d", rc);
	task = fmd_task_activate(ctx, task, 0);
	CHECK(task, "no task");
	if (!task)
		goto out;

	answer_event(ep, virtual_switch_event, 0x12,
		     (uint8_t[6]){ 2, 1, 0x00, 0x03, 5, 1 }, 6);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld1, unbound);
	fmd_switch_events_poll(ctx);
	CHECK(task->state == FMD_TASK_COMPLETED, "task state %d: %s",
	      task->state, task->message);
	CHECK(conn_state(ctx, cid) >= 0 && conn_state(ctx, cid) != FMD_CONN_STARTING &&
	      !ops_count(ctx) && fmd_binding_mark_find(ctx, &key),
	      "the connection is not made by the binding change: state %d, %d ops",
	      conn_state(ctx, cid), ops_count(ctx));
	/* both records are kept: the switch no longer has them */
	CHECK(sw->base.log && sw->base.log->count == 2,
	      "%d records kept of the switch", sw->base.log ? sw->base.log->count : 0);

	/*
	 * An unbind that fails: its Binding Change is in the Warning log. The
	 * Informational log is read first, and is empty.
	 */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld1, unbound);
	answer_rc(ep, 0x5202, CXLMI_RET_BACKGROUND);
	rc = fmd_vppb_unbind(ctx, sw, 2, 1, 5, 1, FMD_UNBIND_MANAGED_HOT_REMOVE);
	CHECK(rc == FMD_OP_STARTED, "unbind: %d", rc);
	task = fmd_task_start(ctx, FMD_TASK_UNBIND, sw, &key, 1);
	CHECK(task, "no task");
	if (!task)
		goto out;

	answer_no_events(ep, false);
	answer_event(ep, virtual_switch_event, 0x13,
		     (uint8_t[6]){ 2, 1, 0x00, 0x03, 5, 1 }, 6);
	fmd_switch_events_poll(ctx);
	CHECK(task->state == FMD_TASK_EXCEPTION, "task state %d: %s",
	      task->state, task->message);
	/* the record has no return code, and Background Operation Status none */
	CHECK(!strcmp(task->message, "Unbind vPPB failed: the switch logged it "
		      "as failed"), "task message: %s", task->message);
	CHECK(conn_state(ctx, cid) >= 0 && conn_state(ctx, cid) != FMD_CONN_UPDATING &&
	      !ops_count(ctx),
	      "the connection does not stand after an unbind that failed: %d",
	      conn_state(ctx, cid));

	/*
	 * Another that fails, and Background Operation Status (Table 8-217)
	 * has its return code: 100% complete, Unbind vPPB, Invalid Input.
	 */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld1, unbound);
	answer_rc(ep, 0x5202, CXLMI_RET_BACKGROUND);
	rc = fmd_vppb_unbind(ctx, sw, 2, 1, 5, 1, FMD_UNBIND_MANAGED_HOT_REMOVE);
	CHECK(rc == FMD_OP_STARTED, "unbind: %d", rc);
	task = fmd_task_start(ctx, FMD_TASK_UNBIND, sw, &key, 1);
	CHECK(task, "no task");
	if (!task)
		goto out;

	answer_no_events(ep, false);
	answer_event(ep, virtual_switch_event, 0x14,
		     (uint8_t[6]){ 2, 1, 0x00, 0x03, 5, 1 }, 6);
	answer(ep, 0x0002, (uint8_t[8]){ 100 << 1, 0, 0x02, 0x52,
					 CXLMI_RET_INPUT, 0 }, 8);
	fmd_switch_events_poll(ctx);
	CHECK(task->state == FMD_TASK_EXCEPTION, "task state %d: %s",
	      task->state, task->message);
	CHECK(strstr(task->message, cxlmi_cmd_retcode_tostr(CXLMI_RET_INPUT)) &&
	      !strstr(task->message, cxlmi_cmd_retcode_tostr(CXLMI_RET_INTERNAL)),
	      "task message: %s", task->message);

	/*
	 * A log that has overflowed has lost records, and what they said is
	 * only in the switch: all of it is read again. Port 4 has no device
	 * now.
	 */
	answer_no_events(ep, true);
	answer_switch_ports(ep, 6, 0x00, 0x00);
	fmd_switch_events_poll(ctx);
	CHECK(port && port->link_status == FMD_LINK_DOWN &&
	      port->conn_dev_type == FMD_CONN_NONE,
	      "the switch was not read again after an overflow");
out:
	fmd_ctx_free(ctx);
	report("event logs of a switch", before);
}

/*
 * The event logs of a component reached through the kernel's mailbox are
 * shared with the kernel's driver (Section 9.20.1): they are not drained.
 */
/*
 * Records are kept before they are cleared: the component has no other
 * copy afterwards. Those of a device go to the LD they are about.
 */
static const uint8_t general_media_event[16] = {	/* fbcd0a77-c260-... */
	0xfb, 0xcd, 0x0a, 0x77, 0xc2, 0x60, 0x41, 0x7f,
	0x85, 0xa9, 0x08, 0x8b, 0x16, 0x21, 0xeb, 0xa6,
};
static const uint8_t unknown_event[16] = { 0x12, 0x34 };

/*
 * A page with one record, with Event Record Flags and an LD-ID; its Clear
 * Event Records is answered with @clear_rc
 */
static void answer_device_page(struct cxlmi_endpoint *ep, const uint8_t *uuid,
			       uint16_t handle, uint8_t flags0, uint16_t ld_id,
			       uint8_t page_flags, uint16_t clear_rc)
{
	uint8_t page[0x20 + 0x80] = { 0 }, *rec = page + 0x20;

	page[0x00] = page_flags;
	if (page_flags & 0x01) {			/* Overflow */
		put16(page + 0x02, 7);			/* Overflow Error Count */
		put64(page + 0x04, 1000000000ULL);	/* First Overflow Event */
		put64(page + 0x0c, 2000000000ULL);	/* Last Overflow Event */
	}
	put16(page + 0x14, 1);
	memcpy(rec, uuid, 16);
	rec[0x10] = 0x80;
	rec[0x11] = flags0;				/* Event Record Flags */
	put16(rec + 0x14, handle);
	put16(rec + 0x22, ld_id);			/* LD-ID */
	answer(ep, 0x0100, page, sizeof(page));
	answer_rc(ep, 0x0101, clear_rc);
}

/* the same, with its Clear Event Records answered with success */
static void answer_device_event(struct cxlmi_endpoint *ep, const uint8_t *uuid,
				uint16_t handle, uint8_t flags0, uint16_t ld_id,
				uint8_t page_flags)
{
	answer_device_page(ep, uuid, handle, flags0, ld_id, page_flags,
			   CXLMI_RET_SUCCESS);
}

static int log_count(struct fmd_component *comp)
{
	return comp->log ? comp->log->count : 0;
}

static struct fmd_log_entry *log_newest(struct fmd_component *comp)
{
	struct fmd_log *log = comp->log;

	return log && log->count ?
	       &log->entries[(log->first + log->count - 1) % log->allocated] : NULL;
}

static void test_device_logs(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *sld_ep = new_device(ctx), *mld_ep;
	int before = failures;
	char id[FMD_MAX_ID_LEN];
	struct fmd_sld *sld;
	struct fmd_mld *mld;
	struct fmd_ld *ld0, *ld1;
	struct fmd_log_entry *e;

	answer_identify(sld_ep, 0xe1, 0x03);
	answer_memdev_identify(sld_ep, 64, 64, 0);
	mld_ep = new_mld(ctx, 0xe2, 2, 0, 4);
	fmd_discover(ctx);

	device_id(id, sizeof(id), 0xe1);
	sld = fmd_topology_find_sld(&ctx->topology, id);
	device_id(id, sizeof(id), 0xe2);
	mld = fmd_topology_find_mld(&ctx->topology, id);
	CHECK(sld && mld, "no SLD or MLD");
	if (!sld || !mld)
		goto out;

	/*
	 * The SLD: a General Media record and one of a kind that is not
	 * decoded in the Informational log; one in the Warning log, which
	 * has overflowed; the others empty. The MLD's logs are empty.
	 */
	answer_device_event(sld_ep, general_media_event, 1, 0x00, 0, 0x02);
	answer_device_event(sld_ep, unknown_event, 2, 0x00, 0, 0x00);
	answer_no_events(sld_ep, false);	/* read again: empty */
	answer_device_event(sld_ep, general_media_event, 3, 0x01, 0, 0x01);
	answer_no_events(sld_ep, false);
	answer_no_events(sld_ep, false);
	answer_no_events(sld_ep, false);
	for (int log = 0; log < 4; log++)
		answer_no_events(mld_ep, false);

	fmd_switch_events_poll(ctx);
	/* read, and with a record in the Warning log, its health after them */
	CHECK(last_opcode(sld_ep) == 0x4200, "the SLD's logs were not read, or "
	      "its health not after a Warning record: last %04xh",
	      last_opcode(sld_ep));
	CHECK(log_count(&sld->base) == 3, "%d records kept of the SLD",
	      log_count(&sld->base));
	e = log_newest(&sld->base);
	CHECK(e && e->log == 1 && e->overflow && e->overflow_count == 7 &&
	      e->first_overflow_ns == 1000000000ULL &&
	      e->last_overflow_ns == 2000000000ULL,
	      "the overflow is not on the last record of the Warning log");
	CHECK(sld->base.log && sld->base.log->overflow, "the log service did not overflow");
	if (sld->base.log) {
		struct fmd_log_entry *first = &sld->base.log->entries[sld->base.log->first];

		CHECK(!first->overflow, "an earlier record carries the overflow");
		CHECK(!memcmp(sld->base.log->entries[(sld->base.log->first + 1) %
			      sld->base.log->allocated].record.uuid, unknown_event, 16),
		      "a record of a kind that is not decoded was not kept");
	}

	/*
	 * The MLD: a record for LD 1 (LD-ID Valid Flag, Event Record Flags
	 * Bit[7]), and one about the whole device.
	 */
	answer_no_events(sld_ep, false);
	for (int log = 1; log < 4; log++)
		answer_no_events(sld_ep, false);
	answer_device_event(mld_ep, general_media_event, 4, 0x80, 1, 0x02);
	answer_device_event(mld_ep, general_media_event, 5, 0x00, 0, 0x00);
	answer_no_events(mld_ep, false);
	for (int log = 1; log < 4; log++)
		answer_no_events(mld_ep, false);
	fmd_switch_events_poll(ctx);

	ld0 = fmd_topology_find_ld(&ctx->topology, id, 0);
	ld1 = fmd_topology_find_ld(&ctx->topology, id, 1);
	CHECK(ld0 && ld1, "no LDs");
	if (ld0 && ld1) {
		CHECK(log_count(&ld1->base) == 2, "LD 1 has %d records",
		      log_count(&ld1->base));
		CHECK(log_count(&ld0->base) == 1, "LD 0 has %d records",
		      log_count(&ld0->base));
	}
	CHECK(log_count(&mld->base) == 0, "the MLD itself has records");
out:
	fmd_ctx_free(ctx);
	report("event logs of memory devices", before);
}

/*
 * Health is read again: on the --rescan timer, and after a record in the
 * Warning, Failure or Fatal Event Log, which a change of Health Status or
 * Media Status adds one to (CXL r4.0 Table 8-315). It was read once, at
 * discovery. Review F17 claim 4 (its case B).
 */
static void answer_health(struct cxlmi_endpoint *ep, uint8_t health, uint8_t media)
{
	uint8_t pl[0x12] = { 0 };

	pl[0] = health;				/* Health Status */
	pl[1] = media;				/* Media Status */
	pl[3] = 5;				/* Life Used */
	answer(ep, 0x4200, pl, sizeof(pl));
}

static char *chassis_status(struct fmd_ctx *ctx, const char *id)
{
	json_t *c = fmd_redfish_chassis(ctx, id);
	char *text = status_text(c);

	json_decref(c);
	return text;
}

static void test_health_refresh(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx), *ep2;
	char id[FMD_MAX_ID_LEN], *text;
	struct fmd_component *c;
	struct fmd_sld *sld;
	struct fmd_mld *mld;
	struct fmd_ld *ld0, *ld1;
	int before = failures;
	unsigned int sent;

	/* healthy at discovery */
	answer_identify(ep, 0x1702, 0x03);
	answer_memdev_identify(ep, 64, 64, 0);
	answer_health(ep, 0, 0);
	fmd_discover(ctx);
	device_id(id, sizeof(id), 0x1702);
	sld = fmd_topology_find_sld(&ctx->topology, id);
	CHECK(sld && sld->health_valid, "no SLD with its health read");
	if (!sld)
		goto out;

	/* B: Hardware Replacement Needed and All data lost, then a re-scan */
	answer_health(ep, 0x04, 0x03);
	fmd_rescan(ctx);
	CHECK(last_opcode(ep) == 0x4200 && sld->health_valid &&
	      sld->health.health_status == 0x04 && sld->health.media_status == 0x03,
	      "B: last %04xh, health %02xh media %02xh", last_opcode(ep),
	      sld->health.health_status, sld->health.media_status);
	text = chassis_status(ctx, id);
	CHECK(!strcmp(text, "{\"Health\":\"Critical\",\"HealthRollup\":\"Critical\","
		      "\"State\":\"UnavailableOffline\"}"), "B: Chassis Status %s", text);
	free(text);

	/* a read that fails: no Health, not the last one read */
	answer_rc(ep, 0x4200, CXLMI_RET_INTERNAL);
	fmd_rescan(ctx);
	text = chassis_status(ctx, id);
	CHECK(!sld->health_valid && !strcmp(text, "{\"State\":\"Enabled\"}"),
	      "a failed read: Chassis Status %s", text);
	free(text);

	/* and back to normal, which no event says */
	answer_health(ep, 0, 0);
	fmd_rescan(ctx);
	text = chassis_status(ctx, id);
	CHECK(sld->health_valid && !strcmp(text, "{\"Health\":\"OK\","
		      "\"HealthRollup\":\"OK\",\"State\":\"Enabled\"}"),
	      "back to normal: Chassis Status %s", text);
	free(text);

	/* a record in the Informational log only: health is not read */
	answer_device_event(ep, general_media_event, 1, 0x00, 0, 0x00);
	for (int log = 0; log < 4; log++)
		answer_no_events(ep, false);
	answer_health(ep, 0x01, 0);
	fmd_switch_events_poll(ctx);
	CHECK(last_opcode(ep) == 0x0100 && sld->health.health_status == 0,
	      "an Informational record: last %04xh, health %02xh",
	      last_opcode(ep), sld->health.health_status);
	cxlmi_mock_clear_responses(ep);

	/* one in the Failure log: it is, after the logs are read */
	answer_no_events(ep, false);			/* Informational */
	answer_no_events(ep, false);			/* Warning */
	answer_device_event(ep, general_media_event, 2, 0x02, 0, 0x00);
	answer_no_events(ep, false);			/* Failure, again */
	answer_no_events(ep, false);			/* Fatal */
	answer_health(ep, 0x04, 0x00);
	fmd_switch_events_poll(ctx);
	CHECK(last_opcode(ep) == 0x4200 && sld->health_valid &&
	      sld->health.health_status == 0x04,
	      "a Failure record: last %04xh, health %02xh", last_opcode(ep),
	      sld->health.health_status);
	text = chassis_status(ctx, id);
	CHECK(!strcmp(text, "{\"Health\":\"Critical\",\"HealthRollup\":\"Critical\","
		      "\"State\":\"Enabled\"}"), "after the Failure record: "
	      "Chassis Status %s", text);
	free(text);

	/* the Warning log overflowed, with no record: read too */
	answer_no_events(ep, false);
	answer_no_events(ep, true);
	answer_no_events(ep, false);
	answer_no_events(ep, false);
	answer_health(ep, 0, 0);
	fmd_switch_events_poll(ctx);
	CHECK(last_opcode(ep) == 0x4200 && sld->health.health_status == 0,
	      "an overflow: last %04xh, health %02xh", last_opcode(ep),
	      sld->health.health_status);

	/*
	 * An MLD: each LD's, through its tunnel. A device found by the
	 * re-scan has its health read once, by its discovery.
	 */
	ep2 = new_mld(ctx, 0x1703, 2, 0, 4);
	answer_health(ep2, 0x02, 0);
	answer_health(ep2, 0x02, 0);
	answer_health(ep, 0, 0);
	fmd_rescan(ctx);
	device_id(id, sizeof(id), 0x1703);
	mld = fmd_topology_find_mld(&ctx->topology, id);
	CHECK(mld, "no MLD %s", id);
	if (!mld)
		goto out;
	fmd_for_each_child_type(&mld->base, c, FMD_COMPONENT_LD)
		CHECK(fmd_to_ld(c)->health_valid && fmd_to_ld(c)->health.health_status == 2,
		      "LD %d of the MLD found by the re-scan: valid %d, health %02xh",
		      fmd_to_ld(c)->ld_id, fmd_to_ld(c)->health_valid,
		      fmd_to_ld(c)->health.health_status);
	answer_health(ep2, 0x08, 0);
	answer_health(ep2, 0x08, 0);
	answer_health(ep, 0, 0);
	sent = commands_sent(ep2);
	fmd_rescan(ctx);
	CHECK(commands_sent(ep2) - sent >= 2 && last_opcode(ep2) == 0x4200,
	      "MLD: %u sent, last %04xh", commands_sent(ep2) - sent,
	      last_opcode(ep2));
	ld0 = fmd_topology_find_ld(&ctx->topology, id, 0);
	ld1 = fmd_topology_find_ld(&ctx->topology, id, 1);
	CHECK(ld0 && ld1 && ld0->health_valid && ld0->health.health_status == 0x08 &&
	      ld1->health_valid && ld1->health.health_status == 0x08,
	      "the MLD's LDs after the re-scan");
	CHECK(last_tunnel_is(ep2, CXLMI_TUNNEL_MLD(0)) ||
	      last_tunnel_is(ep2, CXLMI_TUNNEL_MLD(1)),
	      "an LD's read was not through the tunnel to LD 0 or 1");
out:
	fmd_ctx_free(ctx);
	report("health is read again", before);
}

/* the record kept in @comp's log with @handle */
static struct fmd_log_entry *log_handle(struct fmd_component *comp, uint16_t handle)
{
	struct fmd_log *log = comp->log;

	for (int i = 0; log && i < log->count; i++) {
		struct fmd_log_entry *e = &log->entries[(log->first + i) % log->allocated];

		if (e->record.handle == handle)
			return e;
	}
	return NULL;
}

/*
 * The overflow is on a record stored before it. The Overflow flag "shall
 * remain set until the host has consumed one or more events" (Table
 * 8-232): a record read after the first page that said Overflow was cleared
 * may have been stored after it, in the room that clearing made. The last
 * record of that page carries it. An LD of an MLD that the record was not
 * about has none tagged. An Overflow Error Count of 0 is no count, and
 * OverflowErrorCount is left out.
 */
static void test_overflow_entry(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *sld_ep = new_device(ctx), *mld_ep;
	int before = failures;
	char sld_id[FMD_MAX_ID_LEN], mld_id[FMD_MAX_ID_LEN];
	struct fmd_component *sld;
	struct fmd_ld *ld0, *ld1;
	struct fmd_log_entry *a, *b;
	json_t *entry;

	answer_identify(sld_ep, 0xe7, 0x03);
	answer_memdev_identify(sld_ep, 64, 64, 0);
	mld_ep = new_mld(ctx, 0xe8, 2, 0, 4);
	fmd_discover(ctx);
	device_id(sld_id, sizeof(sld_id), 0xe7);
	sld = fmd_topology_find(&ctx->topology, sld_id);
	device_id(mld_id, sizeof(mld_id), 0xe8);
	ld0 = fmd_topology_find_ld(&ctx->topology, mld_id, 0);
	ld1 = fmd_topology_find_ld(&ctx->topology, mld_id, 1);
	CHECK(sld && ld0 && ld1, "devices not discovered");
	if (!sld || !ld0 || !ld1)
		goto out;

	/*
	 * The SLD's Warning log: a page that says Overflow, with record 0x21,
	 * then one that does not, with 0x22, then empty.
	 */
	answer_no_events(sld_ep, false);
	answer_device_event(sld_ep, general_media_event, 0x21, 0x01, 0, 0x03);
	answer_device_event(sld_ep, general_media_event, 0x22, 0x01, 0, 0x00);
	answer_no_events(sld_ep, false);
	answer_no_events(sld_ep, false);
	answer_no_events(sld_ep, false);
	/* the MLD's Informational log: Overflow, on a record about LD 1 */
	answer_device_event(mld_ep, general_media_event, 0x31, 0x80, 1, 0x01);
	answer_no_events(mld_ep, false);
	for (int log = 1; log < 4; log++)
		answer_no_events(mld_ep, false);
	fmd_switch_events_poll(ctx);

	a = log_handle(sld, 0x21);
	b = log_handle(sld, 0x22);
	CHECK(a && b, "records not kept");
	CHECK(a && a->overflow && a->overflow_count == 7,
	      "the record of the page that said Overflow does not carry it");
	CHECK(b && !b->overflow, "a record read after the overflow carries it");

	a = log_handle(&ld1->base, 0x31);
	CHECK(a && a->overflow, "LD 1's record does not carry the overflow");
	CHECK(ld0->base.log && ld0->base.log->overflow,
	      "LD 0's log service does not say Overflow");

	/* no count: OverflowErrorCount left out, the timestamps given */
	if (b) {
		b->overflow = true;
		b->overflow_count = 0;
		b->first_overflow_ns = 1000000000ULL;
		entry = fmd_redfish_ld_log(ctx, sld_id, sld_id, "0", "entry", b->id);
		CHECK(entry && !json_object_get(entry, "OverflowErrorCount") &&
		      json_object_get(entry, "FirstOverflowTimestamp"),
		      "an Overflow Error Count of 0 is given as a count");
		json_decref(entry);
	}
	if (a) {
		entry = fmd_redfish_ld_log(ctx, mld_id, mld_id, "1", "entry", a->id);
		CHECK(entry && json_integer_value(json_object_get(entry,
			"OverflowErrorCount")) == 7, "a count of 7 is not given");
		json_decref(entry);
	}
out:
	fmd_ctx_free(ctx);
	report("overflow on the record before it", before);
}

/*
 * A log keeps as many records as its capacity, the newest; the memory for
 * them grows as they come. And a switch-attached SLD's logs, which cannot
 * be reached, are not said to be read.
 */
static void test_log_ring(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x500e);
	struct cxlmi_event_record rec = { 0 };
	int before = failures;
	char sw_id[FMD_MAX_ID_LEN], id[FMD_MAX_ID_LEN + 16];
	struct fmd_component *sld;
	struct fmd_switch *sw;

	fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x500e);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	CHECK(sw, "no switch");
	if (!sw)
		goto out;

	for (int i = 1; i <= 300; i++) {
		rec.handle = (uint16_t)i;
		fmd_log_add(&sw->base, 0, &rec);
		if (i == 20)
			CHECK(sw->base.log->allocated < sw->base.log->capacity,
			      "%d entries allocated for 20 records",
			      sw->base.log->allocated);
	}
	CHECK(sw->base.log->count == sw->base.log->capacity &&
	      sw->base.log->allocated == sw->base.log->capacity,
	      "%d records, %d allocated, capacity %d", sw->base.log->count,
	      sw->base.log->allocated, sw->base.log->capacity);
	/* the oldest went: the first kept is 300 - capacity + 1 */
	CHECK(sw->base.log->entries[sw->base.log->first].record.handle ==
	      300 - sw->base.log->capacity + 1, "oldest kept is %d",
	      sw->base.log->entries[sw->base.log->first].record.handle);

	/* an SLD on port 4 */
	answer_switch_ports(ep, 6, 0x04, 0x04);
	fmd_rescan(ctx);
	snprintf(id, sizeof(id), "%.32s_port4_dev", sw_id);
	sld = fmd_topology_find(&ctx->topology, id);
	CHECK(sld && !fmd_device_logs_read(ctx, sld),
	      "a switch-attached SLD's logs are said to be read");
out:
	fmd_ctx_free(ctx);
	report("records kept, and their memory", before);
}

/* Get Physical Port State (5101h) of one port */
static void answer_one_port(struct cxlmi_endpoint *ep, uint8_t id,
			    uint8_t type, uint8_t ltssm)
{
	uint8_t ports[4 + 16] = { 1 };

	port_block(ports + 4, id, 0x03, type ? 0x02 : 0, type, ltssm,
		   type ? 0x0004 : 0x0000);
	answer(ep, 0x5101, ports, sizeof(ports));
}

/* the host on VCS @vcs_id of a switch */
static struct fmd_host *vcs_host(struct fmd_ctx *ctx, const char *sw_id, int vcs_id)
{
	struct fmd_component *comp;

	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_HOST) {
		struct fmd_host *host = fmd_to_host(comp);

		if (!strcmp(host->switch_id, sw_id) && host->vcs_id == vcs_id)
			return host;
	}
	return NULL;
}

/* a switch event for @port, which then reads as @type */
static void port_event(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
		       uint16_t handle, uint8_t port, uint8_t type, uint8_t ltssm,
		       const uint8_t *vcs2_vppb1)
{
	answer_event(ep, physical_switch_event, handle, (uint8_t[2]){ port, 0x00 }, 2);
	answer_one_port(ep, port, type, ltssm);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vcs2_vppb1, unbound);
	fmd_switch_events_poll(ctx);
}

/* GET of a connection: its Status.State, and whether it links to its device */
static const char *connection_state(struct fmd_ctx *ctx, const char *id,
				    bool *has_target, char *buf, size_t len)
{
	json_t *c = fmd_redfish_connection(ctx, "CXL", id);
	const char *state;

	if (!c)
		return NULL;
	state = json_string_value(json_object_get(json_object_get(c, "Status"), "State"));
	snprintf(buf, len, "%s", state ? state : "");
	*has_target = json_object_get(json_object_get(c, "Links"), "TargetEndpoints") &&
		      json_object_get(c, "MemoryChunkInfo");
	json_decref(c);
	return buf;
}

/*
 * A device that is removed from a switch port (CXL r4.0 Sections 7.6.6.7
 * and 7.6.6.8): the switch records it, the port is read again, and what
 * the device was goes. Its connections are the switch's to decide: one
 * whose vPPB the switch unbinds goes, and one whose vPPB stays bound stands,
 * absent, until it is deleted.
 */
static void test_device_removal(void)
{
	static const uint8_t ld1[3] = { 0x03, 5, 1 };
	static const uint8_t port4[3] = { 0x02, 4, 0xff };
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x500f);
	struct fmd_fabric *root = ctx->topology.root;
	char sw_id[FMD_MAX_ID_LEN], mld_id[FMD_MAX_ID_LEN + 16];
	char sld_id[FMD_MAX_ID_LEN + 16], a_id[FMD_CONN_ID_LEN], b_id[FMD_CONN_ID_LEN];
	char c_id[FMD_CONN_ID_LEN], state[32];
	int before = failures, devices, lds, domains, chunks, rc;
	struct fmd_bind_key key;
	struct fmd_component *dev;
	struct fmd_host *host;
	struct fmd_switch *sw;
	struct fmd_task *task;
	struct fmd_vcs *vcs;
	struct fmd_port *port;
	struct fmd_vppb *vppb;
	json_t *resp = NULL;
	bool linked;

	/* the MLD on port 5 has 2 LDs of 4 x 256 MiB (Get LD Info, Allocations) */
	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	answer_ld_allocations(ep, 2, 0, 4);

	fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x500f);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	host = vcs_host(ctx, sw_id, 2);
	snprintf(mld_id, sizeof(mld_id), "%.32s_port5_dev", sw_id);
	snprintf(sld_id, sizeof(sld_id), "%.32s_port4_dev", sw_id);
	CHECK(sw && host && fmd_topology_find_mld(&ctx->topology, mld_id),
	      "no switch, host of VCS 2 or MLD %s", mld_id);
	if (!sw || !host || !fmd_topology_find_mld(&ctx->topology, mld_id))
		goto out;
	CHECK(fmd_topology_find_ld(&ctx->topology, mld_id, 1), "no LD 1");

	/* LD 1 of it is bound to vPPB 1 of VCS 2, for a connection */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld1, unbound);
	fmd_vcs_refresh(ctx, sw);
	vcs = fmd_switch_find_vcs(sw, 2);
	vppb = vcs ? fmd_vcs_find_vppb(vcs, 1) : NULL;
	CHECK(vppb && vppb->ld, "the vPPB does not point at LD 1");
	key = bind_key(sw_id, 2, 1, 5, 1);
	fmd_conn_id_format(&key, a_id, sizeof(a_id));
	CHECK(conn_state(ctx, a_id) == FMD_CONN_ENABLED, "Connection %s: %d",
	      a_id, conn_state(ctx, a_id));

	/* and LD 0, which the switch is still binding to vPPB 2, with its task */
	key = bind_key(sw_id, 2, 2, 5, 0);
	fmd_conn_id_format(&key, b_id, sizeof(b_id));
	task = fmd_task_start(ctx, FMD_TASK_BIND, sw, &key, 0);
	CHECK(task, "no task");
	if (!task)
		goto out;
	CHECK(conn_state(ctx, b_id) == FMD_CONN_STARTING, "Connection %s: %d",
	      b_id, conn_state(ctx, b_id));

	devices = root->device_count;
	lds = root->ld_count;
	domains = root->domain_count;
	chunks = root->chunk_count;

	/*
	 * The MLD is pulled out: a Physical Switch Event Record for port 5,
	 * which then reports no device (00h). The VCSs cannot be read after
	 * it, so their tables are kept as they were: the vPPB that pointed at
	 * LD 1 must not still point at it, and the connection, whose vPPB the
	 * switch has not said is unbound, stands.
	 */
	answer_event(ep, physical_switch_event, 0x31, (uint8_t[2]){ 5, 0x00 }, 2);
	answer_one_port(ep, 5, 0x00, 0x00);
	answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	fmd_switch_events_poll(ctx);

	CHECK(!fmd_topology_find(&ctx->topology, mld_id), "the MLD is still there");
	CHECK(!fmd_topology_find_ld(&ctx->topology, mld_id, 1), "LD 1 is still there");
	CHECK(root->device_count == devices - 1, "%d devices, %d before",
	      root->device_count, devices);
	CHECK(root->ld_count < lds && root->domain_count < domains &&
	      root->chunk_count < chunks, "LDs %d/%d, domains %d/%d, chunks %d/%d",
	      root->ld_count, lds, root->domain_count, domains,
	      root->chunk_count, chunks);
	vcs = fmd_switch_find_vcs(sw, 2);
	vppb = vcs ? fmd_vcs_find_vppb(vcs, 1) : NULL;
	CHECK(vppb && !vppb->ld, "the vPPB still points at an LD that was removed");
	CHECK(connection_state(ctx, a_id, &linked, state, sizeof(state)) &&
	      !strcmp(state, "Absent") && !linked,
	      "connection to the removed MLD: %s, %slinked to it",
	      state, linked ? "" : "not ");
	port = fmd_topology_find_port(&ctx->topology, sw_id, 5);
	CHECK(port && !port->base.first_child && port->conn_dev_type == FMD_CONN_NONE,
	      "port 5 is not empty");

	/*
	 * "The switch will automatically unbind any existing LD bindings":
	 * read again, VCS 2 says so, and the connection is gone with them.
	 * The one being made is its task's to settle.
	 */
	port_event(ctx, ep, 0x32, 5, 0x00, 0x00, unbound);
	CHECK(conn_state(ctx, a_id) < 0,
	      "a connection whose vPPB the switch unbound is still there");
	CHECK(conn_state(ctx, b_id) == FMD_CONN_STARTING &&
	      task->state == FMD_TASK_RUNNING,
	      "a connection being bound was not left to its task");
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	fmd_task_binding_changed(ctx, sw, 2, 2, true, 0x00, 0, 0xff);
	CHECK(task->state == FMD_TASK_EXCEPTION && conn_state(ctx, b_id) < 0 &&
	      !ops_count(ctx), "task %d: %s", task->state, task->message);

	/* an SLD is plugged into port 4, and bound to vPPB 1 of VCS 2 */
	port_event(ctx, ep, 0x33, 4, 0x04, 0x04, port4);
	CHECK(fmd_topology_find_sld(&ctx->topology, sld_id), "no SLD on port 4");
	key = bind_key(sw_id, 2, 1, 4, FMD_LD_NONE);
	fmd_conn_id_format(&key, c_id, sizeof(c_id));
	CHECK(conn_state(ctx, c_id) == FMD_CONN_ENABLED, "Connection %s: %d",
	      c_id, conn_state(ctx, c_id));

	/*
	 * Its link goes down with the device still detected, a surprise Link
	 * Down: "the presence pin ... will remain asserted". It is kept.
	 */
	port_event(ctx, ep, 0x34, 4, 0x04, 0x00, port4);
	port = fmd_topology_find_port(&ctx->topology, sw_id, 4);
	CHECK(fmd_topology_find_sld(&ctx->topology, sld_id) && port &&
	      port->link_status == FMD_LINK_DOWN,
	      "a device whose link went down was removed");

	/*
	 * Pulled out of the bound port: "the FM can be notified but is not
	 * involved", and the vPPB stays bound to the port. So does the
	 * connection, absent.
	 */
	port_event(ctx, ep, 0x35, 4, 0x00, 0x00, port4);
	CHECK(!fmd_topology_find(&ctx->topology, sld_id), "the SLD is still there");
	CHECK(connection_state(ctx, c_id, &linked, state, sizeof(state)) &&
	      !strcmp(state, "Absent") && !linked,
	      "connection to the removed SLD: %s", state);

	/*
	 * Deleting it unbinds the vPPB, on the switch found through its host:
	 * the switch takes the Unbind vPPB (5202h) into the background, and
	 * the connection stands until it is done. The VCSs are read by the
	 * DELETE, then again just before 5202h.
	 */
	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, port4, unbound);
	}
	answer_rc(ep, 0x5202, CXLMI_RET_BACKGROUND);
	rc = fmd_redfish_delete_connection(ctx, "CXL", c_id, &resp);
	json_decref(resp);
	/* started: what only the answer to 5202h says */
	CHECK(rc == FMD_OP_STARTED, "delete: %d", rc);
	CHECK(conn_state(ctx, c_id) == FMD_CONN_UPDATING,
	      "the connection does not stand while it is unbound: %d",
	      conn_state(ctx, c_id));
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	fmd_task_binding_changed(ctx, sw, 2, 1, false, 0x00, 0, 0xff);
	CHECK(conn_state(ctx, c_id) < 0 && !ops_count(ctx),
	      "the connection is still there");

	/* plugged back in: found again */
	port_event(ctx, ep, 0x36, 4, 0x04, 0x04, unbound);
	dev = fmd_topology_find(&ctx->topology, sld_id);
	CHECK(dev && dev->type == FMD_COMPONENT_SLD, "the SLD was not found again");
	CHECK(root->device_count == devices, "%d devices, %d before the MLD went",
	      root->device_count, devices);
out:
	fmd_ctx_free(ctx);
	report("devices removed from a switch", before);
}

/*
 * MCTP Event Notifications from a memory device (Set MCTP Event Interrupt
 * Policy, Table 8-236): Bits[3:0] for the four logs cxl-fmd reads, Bit[4]
 * for a DCD's Dynamic Capacity Event Log, read-modify-write, with the
 * reserved Bits[14:5] cleared. Only a device on an endpoint of its own.
 */

static void test_device_notifications(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *sld_ep = new_device(ctx), *dcd_ep = new_device(ctx);
	struct cxlmi_endpoint *sw_ep = new_switch(ctx, 0x5012);
	uint8_t info[0x54] = { 0 };
	int before = failures;
	char id[FMD_MAX_ID_LEN + 16], sw_id[FMD_MAX_ID_LEN];
	struct fmd_component *sld, *dcd, *mld;
	unsigned int sent;

	answer_identify(sld_ep, 0xe5, 0x03);
	answer_memdev_identify(sld_ep, 64, 64, 0);
	answer_identify(dcd_ep, 0xe6, 0x03);
	answer_memdev_identify(dcd_ep, 64, 64, 0);
	info[0x00] = 1;
	info[0x01] = 1;
	put16(info + 0x04, 0x07);
	put16(info + 0x08, 0x03);
	put64(info + 0x0c, 4);
	put64(info + 0x14, 1ULL << 28);
	answer(dcd_ep, 0x5600, info, sizeof(info));
	answer_ld_info(sw_ep, 2ULL * 4 << 28, 2);
	answer_ld_allocations(sw_ep, 2, 0, 4);
	fmd_discover(ctx);

	device_id(id, sizeof(id), 0xe5);
	sld = fmd_topology_find(&ctx->topology, id);
	device_id(id, sizeof(id), 0xe6);
	dcd = fmd_topology_find(&ctx->topology, id);
	device_id(sw_id, sizeof(sw_id), 0x5012);
	snprintf(id, sizeof(id), "%.32s_port5_dev", sw_id);
	mld = fmd_topology_find(&ctx->topology, id);
	CHECK(sld && dcd && fmd_memdev_dcd(dcd) && mld, "devices not discovered");
	if (!sld || !dcd || !mld)
		goto out;

	/* Bit[15] already set stays; reserved Bit[5] is cleared */
	answer(sld_ep, 0x0104, (uint8_t[2]){ 0x20, 0x80 }, 2);
	answer_rc(sld_ep, 0x0105, CXLMI_RET_SUCCESS);
	fmd_device_events_enable(ctx, sld);
	CHECK(last_policy_set(sld_ep) == 0x800f, "SLD policy set to %04x",
	      last_policy_set(sld_ep));

	/* a DCD: and its Dynamic Capacity Event Log */
	answer(dcd_ep, 0x0104, (uint8_t[2]){ 0x00, 0x00 }, 2);
	answer_rc(dcd_ep, 0x0105, CXLMI_RET_SUCCESS);
	fmd_device_events_enable(ctx, dcd);
	CHECK(last_policy_set(dcd_ep) == 0x001f, "DCD policy set to %04x",
	      last_policy_set(dcd_ep));

	/*
	 * Already set, by another requester maybe: set again, so that the
	 * device sends cxl-fmd the notifications (Section 8.2.10.2.7).
	 */
	answer(dcd_ep, 0x0104, (uint8_t[2]){ 0x1f, 0x00 }, 2);
	answer_rc(dcd_ep, 0x0105, CXLMI_RET_SUCCESS);
	fmd_device_events_enable(ctx, dcd);
	CHECK(last_policy_set(dcd_ep) == 0x001f,
	      "a policy already set was not set again: %04x",
	      last_policy_set(dcd_ep));

	/*
	 * A Set reported as failed, the policy read back set: a libcxlmi
	 * that does not take Set's response payload says that.
	 */
	answer(sld_ep, 0x0104, (uint8_t[2]){ 0x00, 0x00 }, 2);
	answer_rc(sld_ep, 0x0105, CXLMI_RET_INTERNAL);
	answer(sld_ep, 0x0104, (uint8_t[2]){ 0x0f, 0x00 }, 2);
	fmd_device_events_enable(ctx, sld);
	CHECK(last_opcode(sld_ep) == 0x0104, "the policy was not read back");

	/* an MLD behind a switch has no way to notify the FM: not asked */
	sent = commands_sent(sw_ep);
	fmd_device_events_enable(ctx, mld);
	CHECK(commands_sent(sw_ep) == sent,
	      "%u commands sent to enable notifications through a tunnel",
	      commands_sent(sw_ep) - sent);
out:
	fmd_ctx_free(ctx);
	report("MCTP event notifications from memory devices", before);
}

/*
 * The logs of an MLD behind a switch port, read through the switch: its
 * records go to its LDs. The mock answers a tunnelled command as any
 * other, and records the tunnel it was sent through: the MLD's are sent
 * to its port (Tunnel Management Command, 5300h), the switch's to none.
 */
static void test_switch_mld_logs(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5010);
	struct fmd_ctx *ctx2 = new_ctx();
	struct cxlmi_endpoint *ep2 = new_switch(ctx2, 0x5011);
	char sw_id[FMD_MAX_ID_LEN], id[FMD_MAX_ID_LEN + 16];
	struct fmd_component *mld, *sw;
	struct fmd_ld *ld0, *ld1;
	int before = failures;
	unsigned int sent;

	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	answer_ld_allocations(ep, 2, 0, 4);
	fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x5010);
	snprintf(id, sizeof(id), "%.32s_port5_dev", sw_id);
	sw = fmd_topology_find(&ctx->topology, sw_id);
	mld = fmd_topology_find(&ctx->topology, id);
	ld0 = fmd_topology_find_ld(&ctx->topology, id, 0);
	ld1 = fmd_topology_find_ld(&ctx->topology, id, 1);
	CHECK(sw && mld && ld0 && ld1, "no MLD with two LDs on port 5");
	if (!sw || !mld || !ld0 || !ld1)
		goto out;
	CHECK(mld->ep == ep && fmd_to_mld(mld)->switch_port == 5 &&
	      fmd_device_logs_read(ctx, mld), "the MLD's logs are not read");

	/* the switch's logs are empty */
	for (int log = 0; log < 4; log++)
		answer_no_events(ep, false);
	/* the MLD's: a record for LD 1, more to come; one for the device */
	answer_device_event(ep, general_media_event, 0x41, 0x80, 1, 0x02);
	answer_device_event(ep, general_media_event, 0x42, 0x00, 0, 0x00);
	answer_no_events(ep, false);
	for (int log = 1; log < 4; log++)
		answer_no_events(ep, false);

	sent = commands_sent(ep);
	fmd_switch_events_poll(ctx);
	/* 4 for the switch; 3 Gets and 2 Clears for log 0; 3 Gets for 1-3 */
	CHECK(commands_sent(ep) - sent == 12, "%u commands", commands_sent(ep) - sent);
	CHECK(log_count(sw) == 0 && log_count(mld) == 0 &&
	      log_count(&ld1->base) == 2 && log_count(&ld0->base) == 1,
	      "records: switch %d, MLD %d, LD 0 %d, LD 1 %d", log_count(sw),
	      log_count(mld), log_count(&ld0->base), log_count(&ld1->base));

	/* the last command was the MLD's: through the tunnel to port 5 */
	CHECK(last_opcode(ep) == 0x0100 &&
	      last_tunnel_is(ep, CXLMI_TUNNEL_SWITCH(5)),
	      "the MLD's log: %04xh, through port 5 %d", last_opcode(ep),
	      last_tunnel_is(ep, CXLMI_TUNNEL_SWITCH(5)));

	/*
	 * An MLD whose LDs could not be read has nothing to keep its records
	 * on: they would be cleared from it and lost. Its logs are not read.
	 */
	fmd_discover(ctx2);
	device_id(sw_id, sizeof(sw_id), 0x5011);
	snprintf(id, sizeof(id), "%.32s_port5_dev", sw_id);
	mld = fmd_topology_find(&ctx2->topology, id);
	CHECK(mld && !mld->first_child, "no MLD without LDs");
	if (mld)
		CHECK(!fmd_device_logs_read(ctx2, mld),
		      "the logs of an MLD with no LDs are read");
	for (int log = 0; log < 4; log++)
		answer_no_events(ep2, false);
	answer_device_event(ep2, general_media_event, 0x51, 0x00, 0, 0x00);
	sent = commands_sent(ep2);
	fmd_switch_events_poll(ctx2);
	CHECK(commands_sent(ep2) - sent == 4,
	      "%u commands: the MLD's records were read", commands_sent(ep2) - sent);

	/* so the last command was the switch's own: through none */
	CHECK(last_tunnel_is(ep2, CXLMI_NO_TUNNEL),
	      "the switch's log was read through a tunnel");
out:
	fmd_ctx_free(ctx);
	fmd_ctx_free(ctx2);
	report("event logs of an MLD behind a switch", before);
}

/*
 * The Dynamic Capacity Event Log of a DCD: Add Capacity Response (04h) and
 * Capacity Released (05h) name the host, by its LD-ID (Table 8-229 Host
 * ID), and are kept in that LD's log; the host's events (00h-03h) are not
 * the FM's.
 */
static const uint8_t dc_event[16] = {	/* ca95afa7-f183-4018-... */
	0xca, 0x95, 0xaf, 0xa7, 0xf1, 0x83, 0x40, 0x18,
	0x8c, 0x2f, 0x95, 0x26, 0x8e, 0x10, 0x1a, 0x2a,
};

static void test_dc_records(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_mld(ctx, 0xe7, 2, 0, 4);
	uint8_t info[0x54] = { 0 }, page[0x20 + 0x80 * 3] = { 0 };
	char id[FMD_MAX_ID_LEN];
	struct fmd_ld *ld0, *ld1;
	struct fmd_log_entry *e;
	int before = failures;

	info[0x00] = 2;				/* Number of Hosts */
	info[0x01] = 1;
	put16(info + 0x04, 0x07);
	put16(info + 0x08, 0x03);
	put64(info + 0x0c, 4);
	put64(info + 0x14, 1ULL << 28);
	answer(ep, 0x5600, info, sizeof(info));
	fmd_discover(ctx);
	device_id(id, sizeof(id), 0xe7);
	ld0 = fmd_topology_find_ld(&ctx->topology, id, 0);
	ld1 = fmd_topology_find_ld(&ctx->topology, id, 1);
	CHECK(ld0 && ld1, "no DCD MLD with two LDs");
	if (!ld0 || !ld1)
		goto out;

	/*
	 * One page, overflowed: Capacity Released by host 1, Add Capacity
	 * Response by host 0, and an Add Capacity (00h), which is the host's.
	 */
	page[0x00] = 0x01;			/* Overflow */
	put16(page + 0x02, 5);			/* Overflow Error Count */
	put16(page + 0x14, 3);
	for (int i = 0; i < 3; i++) {
		uint8_t *rec = page + 0x20 + i * 0x80;
		static const uint8_t types[3] = { 0x05, 0x04, 0x00 };
		static const uint8_t hosts[3] = { 1, 0, 1 };

		memcpy(rec, dc_event, 16);
		rec[0x10] = 0x80;
		put16(rec + 0x14, 0x61 + i);
		rec[0x30] = types[i];		/* Dynamic Capacity Event Type */
		put16(rec + 0x32, hosts[i]);	/* Host ID */
	}
	answer(ep, 0x0100, page, sizeof(page));
	answer_rc(ep, 0x0101, CXLMI_RET_SUCCESS);
	answer_no_events(ep, false);
	fmd_dcd_poll_events(ctx);

	CHECK(log_count(&ld1->base) == 1 && log_count(&ld0->base) == 1,
	      "LD 0 has %d records, LD 1 %d", log_count(&ld0->base),
	      log_count(&ld1->base));
	e = log_newest(&ld1->base);
	CHECK(e && e->log == FMD_LOG_DYNAMIC_CAPACITY && e->record.data[0] == 0x05,
	      "LD 1's record is not the Capacity Released");
	CHECK(e && e->overflow && e->overflow_count == 5,
	      "the overflow is not on the last record of the log");
	e = log_newest(&ld0->base);
	CHECK(e && e->log == FMD_LOG_DYNAMIC_CAPACITY && e->record.data[0] == 0x04,
	      "LD 0's record is not the Add Capacity Response");
	if (e) {
		json_t *entry = NULL;
		char ld[8];

		snprintf(ld, sizeof(ld), "0");
		entry = fmd_redfish_ld_log(ctx, id, id, ld, "entry", e->id);
		CHECK(entry && !strcmp(json_string_value(json_object_get(entry,
		      "CXLEntryType")) ?: "", "DynamicCapacity") &&
		      !strcmp(json_string_value(json_object_get(entry,
		      "Severity")) ?: "", "OK"), "the entry is not a DynamicCapacity one");
		json_decref(entry);
	}
out:
	fmd_ctx_free(ctx);
	report("Dynamic Capacity records", before);
}

/*
 * A record whose Clear Event Records failed is still in the device, and is
 * read again: it is kept once.
 */
static void test_record_read_again(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	char id[FMD_MAX_ID_LEN];
	struct fmd_component *sld;
	int before = failures;

	answer_identify(ep, 0xe8, 0x03);
	answer_memdev_identify(ep, 64, 64, 0);
	fmd_discover(ctx);
	device_id(id, sizeof(id), 0xe8);
	sld = fmd_topology_find(&ctx->topology, id);
	CHECK(sld, "no SLD");
	if (!sld)
		goto out;

	/* read, and its Clear fails: the drain of that log stops */
	answer_device_page(ep, general_media_event, 9, 0x00, 0, 0x00,
			   CXLMI_RET_INTERNAL);
	for (int log = 1; log < 4; log++)
		answer_no_events(ep, false);
	fmd_switch_events_poll(ctx);

	/* read again, cleared this time, then the log is empty */
	answer_device_event(ep, general_media_event, 9, 0x00, 0, 0x00);
	answer_no_events(ep, false);
	for (int log = 1; log < 4; log++)
		answer_no_events(ep, false);
	fmd_switch_events_poll(ctx);

	CHECK(log_count(sld) == 1, "a record read twice is kept %d times",
	      log_count(sld));
out:
	fmd_ctx_free(ctx);
	report("a record read again", before);
}

/*
 * A host's Add Capacity Response, cleared, then a Get Event Records that
 * fails: the host is still refreshed, as nothing will name it again. The
 * refresh starts with Get Host DC Region Configuration (5601h); that it
 * fails does not stop Dynamic Capacity List Tags (5608h).
 */
static void test_dc_refresh_after_failed_read(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_mld(ctx, 0xe9, 2, 0, 4);
	uint8_t info[0x54] = { 0 }, page[0x20 + 0x80] = { 0 };
	unsigned int sent;
	int before = failures;

	info[0x00] = 2;
	info[0x01] = 1;
	put16(info + 0x04, 0x07);
	put16(info + 0x08, 0x03);
	put64(info + 0x0c, 4);
	put64(info + 0x14, 1ULL << 28);
	answer(ep, 0x5600, info, sizeof(info));
	fmd_discover(ctx);

	put16(page + 0x14, 1);
	memcpy(page + 0x20, dc_event, 16);
	page[0x20 + 0x10] = 0x80;
	put16(page + 0x20 + 0x14, 0x71);
	page[0x20 + 0x30] = 0x04;		/* Add Capacity Response */
	put16(page + 0x20 + 0x32, 1);		/* by host 1 */
	answer(ep, 0x0100, page, sizeof(page));
	answer_rc(ep, 0x0101, CXLMI_RET_SUCCESS);
	answer_rc(ep, 0x0100, CXLMI_RET_INTERNAL);
	sent = commands_sent(ep);
	fmd_dcd_poll_events(ctx);
	/* read, clear, read; then 5601h, which fails, and 5608h */
	CHECK(last_opcode(ep) == 0x5608 && commands_sent(ep) - sent == 5,
	      "host 1 was not refreshed: last command %04xh, %u commands",
	      last_opcode(ep), commands_sent(ep) - sent);

	fmd_ctx_free(ctx);
	report("a DC refresh after a failed read", before);
}

/* One Dynamic Capacity Event Record (Table 8-229) of @type by @host */
static void put_dc_record(uint8_t *rec, uint16_t handle, uint8_t type, uint16_t host,
			  uint8_t validity, uint32_t extents, uint32_t tags)
{
	memcpy(rec, dc_event, 16);
	rec[0x10] = 0x80;			/* Event Record Length */
	put16(rec + 0x14, handle);		/* Event Record Handle */
	rec[0x30] = type;			/* Dynamic Capacity Event Type */
	rec[0x31] = validity;			/* Validity Flags */
	put16(rec + 0x32, host);		/* Host ID */
	put16(rec + 0x78, extents);		/* Number of Available Extents */
	put16(rec + 0x7c, tags);		/* Number of Available Tags */
}

/*
 * The Host ID of an Add Capacity Response is "the LD-ID of the host
 * interface that triggered the generation of the event" (Table 8-229), and
 * the 5608h bitmaps go up to LD 255. A record of host 200 is not dropped:
 * the device has no LD 200 here, so no host is read, but the tag list is.
 * read, clear, read, 5608h.
 */
static void test_dc_records_ld200(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xdf, 2);
	uint8_t page[0x20 + 0x80] = { 0 };
	unsigned int sent;
	int before = failures;

	if (!dev)
		goto out;

	put16(page + 0x14, 1);			/* Event Record Count */
	put_dc_record(page + 0x20, 0x81, 0x04, 200, 0, 0, 0);
	answer(ep, 0x0100, page, sizeof(page));
	answer_rc(ep, 0x0101, CXLMI_RET_SUCCESS);
	answer_no_events(ep, false);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	sent = commands_sent(ep);
	fmd_dcd_poll_events(ctx);
	CHECK(last_opcode(ep) == 0x5608 && commands_sent(ep) - sent == 4,
	      "a record of host 200: last command %04xh, %u commands",
	      last_opcode(ep), commands_sent(ep) - sent);
out:
	fmd_ctx_free(ctx);
	report("a DC record of LD 200", before);
}

/*
 * Number of Available Extents (78h) and Number of Available Tags (7Ch) of
 * an Add Capacity Response are those of the host, valid when Bit[0] of the
 * Validity Flags is set (Table 8-229). Host 1's record sets its counters;
 * host 1 alone is read again, and its 5601h fails, so the counters are the
 * record's: read, clear, read, 5601h, 5608h. A record whose Validity Flags
 * are clear leaves them.
 */
static void test_dc_records_counts(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xe0, 2);
	uint8_t page[0x20 + 0x80] = { 0 };
	char id[FMD_MAX_ID_LEN];
	struct fmd_ld *ld0, *ld1;
	unsigned int sent;
	int before = failures;

	if (!dev)
		goto out;
	device_id(id, sizeof(id), 0xe0);
	ld0 = fmd_topology_find_ld(&ctx->topology, id, 0);
	ld1 = fmd_topology_find_ld(&ctx->topology, id, 1);
	if (!ld0 || !ld1)
		goto out;
	ld0->dc_extents_available = ld1->dc_extents_available = 100;
	ld0->dc_tags_available = ld1->dc_tags_available = 50;

	put16(page + 0x14, 1);
	put_dc_record(page + 0x20, 0x82, 0x04, 1, 0x01, 17, 5);
	answer(ep, 0x0100, page, sizeof(page));
	answer_rc(ep, 0x0101, CXLMI_RET_SUCCESS);
	answer_no_events(ep, false);
	answer_rc(ep, 0x5601, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	sent = commands_sent(ep);
	fmd_dcd_poll_events(ctx);
	CHECK(ld1->dc_extents_available == 17 && ld1->dc_tags_available == 5,
	      "host 1: %u extents, %u tags available, not 17 and 5",
	      ld1->dc_extents_available, ld1->dc_tags_available);
	CHECK(ld0->dc_extents_available == 100 && ld0->dc_tags_available == 50,
	      "host 0's counters changed");
	CHECK(last_opcode(ep) == 0x5608 && commands_sent(ep) - sent == 5,
	      "not host 1 alone: last command %04xh, %u commands",
	      last_opcode(ep), commands_sent(ep) - sent);

	put_dc_record(page + 0x20, 0x83, 0x05, 1, 0x00, 99, 99);
	answer(ep, 0x0100, page, sizeof(page));
	answer_rc(ep, 0x0101, CXLMI_RET_SUCCESS);
	answer_no_events(ep, false);
	answer_rc(ep, 0x5601, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	fmd_dcd_poll_events(ctx);
	CHECK(ld1->dc_extents_available == 17 && ld1->dc_tags_available == 5,
	      "counters a record does not say are valid were taken: %u, %u",
	      ld1->dc_extents_available, ld1->dc_tags_available);
out:
	fmd_ctx_free(ctx);
	report("counters of a DC record", before);
}

/*
 * A DCD MLD of two hosts, both read and the tag list Unsupported, so that
 * nothing about it is stale: host 0 with no extent, host 1 with @e.
 */
static struct fmd_component *dc_retry_dev(struct fmd_ctx *ctx, struct cxlmi_endpoint **epp,
					  uint64_t serial, const struct dc_ext *e, int n)
{
	struct fmd_component *dev = hw_dcd_mld(ctx, epp, serial, 2);

	if (!dev)
		return NULL;
	dc_refresh_host(ctx, *epp, dev, 0, 1ULL << 30, 4, 0x08, NULL, 0);
	dc_refresh_host(ctx, *epp, dev, 1, 1ULL << 30, 4, 0x08, e, n);
	CHECK(fmd_dc_host_sync(dev, 0) == FMD_DC_SYNC_OK &&
	      fmd_dc_host_sync(dev, 1) == FMD_DC_SYNC_OK &&
	      fmd_memdev_dcd(dev)->tags.unsupported,
	      "the fixture is stale: hosts %d %d", fmd_dc_host_sync(dev, 0),
	      fmd_dc_host_sync(dev, 1));
	return dev;
}

/*
 * The review's reproduction (F07): host 1's Add Capacity Response is read
 * and cleared ("Clear Event Records provides a mechanism for the host to
 * clear events that it has consumed from the device's Event Log", CXL r4.0
 * Section 8.2.10.2.3; a cleared record is not read again), and the 5601h that
 * follows fails. Later polls found the log empty and sent only 0100h: host
 * 1 stayed stale for good, though the device answered again. Now the host
 * is DIRTY from the moment the record is read, STALE once its read fails,
 * and fmd_dcd_retry_stale() reads it on every tick until a read completes:
 * one that fails again is tried on the next. A device with nothing stale
 * is sent nothing.
 */
static void test_dc_retry_cleared_event(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct dc_ext old = { 1ULL << 30, 1ULL << 28, dc_tag, 0 };
	struct dc_ext now[2] = {
		{ 1ULL << 30, 1ULL << 28, dc_tag, 0 },
		{ (1ULL << 30) + (1ULL << 28), 1ULL << 28, dc_tag_b, 0 },
	};
	struct fmd_component *dev = dc_retry_dev(ctx, &ep, 0xf7, &old, 1);
	uint8_t page[0x20 + 0x80] = { 0 };
	unsigned int sent;
	int before = failures, rc;

	if (!dev)
		goto out;

	/* the record names host 1; cleared; the log empty; 5601h fails */
	put16(page + 0x14, 1);
	put_dc_record(page + 0x20, 0x91, 0x04, 1, 0, 0, 0);
	answer(ep, 0x0100, page, sizeof(page));
	answer_rc(ep, 0x0101, CXLMI_RET_SUCCESS);
	answer_no_events(ep, false);
	answer_rc(ep, 0x5601, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	fmd_dcd_poll_events(ctx);
	CHECK(fmd_dc_host_sync(dev, 1) == FMD_DC_SYNC_STALE &&
	      fmd_dc_host_sync(dev, 0) == FMD_DC_SYNC_OK,
	      "after a failed read: host 1 %d, host 0 %d",
	      fmd_dc_host_sync(dev, 1), fmd_dc_host_sync(dev, 0));

	/* a retry that fails again: host 1 alone, still stale */
	cxlmi_mock_clear_responses(ep);
	answer_rc(ep, 0x5601, CXLMI_RET_RETRY);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	sent = commands_sent(ep);
	rc = fmd_dcd_retry_stale(ctx);
	CHECK(rc == -1 && commands_sent(ep) - sent == 2 &&
	      fmd_dc_host_sync(dev, 1) == FMD_DC_SYNC_STALE,
	      "a retry that fails: %d, %u commands, host 1 %d", rc,
	      commands_sent(ep) - sent, fmd_dc_host_sync(dev, 1));

	/* the device answers: the next tick reads host 1 and it converges */
	cxlmi_mock_clear_responses(ep);
	answer_dc_regions(ep, 1ULL << 30, 4, 1ULL << 30, 0x08);
	answer_dc_extents(ep, 2, 0, 2, now, 2);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	sent = commands_sent(ep);
	rc = fmd_dcd_retry_stale(ctx);
	CHECK(rc == 1 && commands_sent(ep) - sent == 3 && last_opcode(ep) == 0x5608 &&
	      fmd_dc_host_sync(dev, 1) == FMD_DC_SYNC_OK &&
	      fmd_dc_find_extent(dev, 1, now[1].dpa),
	      "host 1 did not converge: %d, %u commands, last %04xh, sync %d", rc,
	      commands_sent(ep) - sent, last_opcode(ep), fmd_dc_host_sync(dev, 1));

	/* nothing stale: nothing sent */
	cxlmi_mock_clear_responses(ep);
	sent = commands_sent(ep);
	rc = fmd_dcd_retry_stale(ctx);
	CHECK(rc == 0 && commands_sent(ep) == sent,
	      "nothing stale: %d, %u commands", rc, commands_sent(ep) - sent);
out:
	fmd_ctx_free(ctx);
	report("a DC host whose read failed after its record was cleared is retried", before);
}

struct retry_worker {
	struct fmd_ctx *ctx;
	int rc;
	atomic_bool done;
};

static void *retry_worker_fn(void *arg)
{
	struct retry_worker *w = arg;

	w->rc = fmd_dcd_retry_stale(w->ctx);
	atomic_store(&w->done, true);
	return NULL;
}

/* Whether @w finishes within @ms milliseconds */
static bool retry_worker_wait(struct retry_worker *w, int ms)
{
	struct timespec step = { 0, 10 * 1000 * 1000 };

	for (int t = 0; t < ms && !atomic_load(&w->done); t += 10)
		nanosleep(&step, NULL);
	return atomic_load(&w->done);
}

/*
 * fmd_dcd_retry_stale() runs on every --event-poll tick, and most ticks
 * have nothing to read again: it then takes fabric_lock shared, not
 * exclusive, so a GET (which holds it shared) is not held up by it. The
 * test holds fabric_lock shared, as a GET does: with nothing stale the
 * retry finishes while it does; with host 1 stale it waits for the
 * exclusive lock, and reads host 1 once the test lets go.
 */
static void test_dc_retry_shared_lock(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct dc_ext old = { 1ULL << 30, 1ULL << 28, dc_tag, 0 };
	struct fmd_component *dev = dc_retry_dev(ctx, &ep, 0xf9, &old, 1);
	struct retry_worker w = { .ctx = ctx };
	uint8_t page[0x20 + 0x80] = { 0 };
	unsigned int sent;
	pthread_t th;
	bool done;
	int before = failures;

	if (!dev)
		goto out;

	/* nothing stale: done under a GET's shared lock, nothing sent */
	cxlmi_mock_clear_responses(ep);
	sent = commands_sent(ep);
	pthread_rwlock_rdlock(&ctx->fabric_lock);
	atomic_init(&w.done, false);
	if (pthread_create(&th, NULL, retry_worker_fn, &w)) {
		pthread_rwlock_unlock(&ctx->fabric_lock);
		CHECK(0, "cannot start a thread");
		goto out;
	}
	done = retry_worker_wait(&w, 2000);
	pthread_rwlock_unlock(&ctx->fabric_lock);
	pthread_join(th, NULL);
	CHECK(done && w.rc == 0 && commands_sent(ep) == sent,
	      "nothing stale: %s while fabric_lock was held shared, %d, %u commands",
	      done ? "done" : "waited", w.rc, commands_sent(ep) - sent);

	/* host 1 stale (its record read and cleared, its 5601h failed) */
	put16(page + 0x14, 1);
	put_dc_record(page + 0x20, 0x91, 0x04, 1, 0, 0, 0);
	answer(ep, 0x0100, page, sizeof(page));
	answer_rc(ep, 0x0101, CXLMI_RET_SUCCESS);
	answer_no_events(ep, false);
	answer_rc(ep, 0x5601, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	fmd_dcd_poll_events(ctx);
	CHECK(fmd_dc_host_sync(dev, 1) == FMD_DC_SYNC_STALE, "host 1 is %d, not stale",
	      fmd_dc_host_sync(dev, 1));

	/* it waits for the exclusive lock, then reads host 1 */
	cxlmi_mock_clear_responses(ep);
	answer_dc_regions(ep, 1ULL << 30, 4, 1ULL << 30, 0x08);
	answer_dc_extents(ep, 1, 0, 1, &old, 1);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	w.rc = 0;
	atomic_store(&w.done, false);
	pthread_rwlock_rdlock(&ctx->fabric_lock);
	if (pthread_create(&th, NULL, retry_worker_fn, &w)) {
		pthread_rwlock_unlock(&ctx->fabric_lock);
		CHECK(0, "cannot start a thread");
		goto out;
	}
	done = retry_worker_wait(&w, 200);
	pthread_rwlock_unlock(&ctx->fabric_lock);
	pthread_join(th, NULL);
	CHECK(!done && w.rc == 1 && fmd_dc_host_sync(dev, 1) == FMD_DC_SYNC_OK,
	      "host 1 stale: %s while fabric_lock was held shared, %d, host 1 %d",
	      done ? "done" : "waited", w.rc, fmd_dc_host_sync(dev, 1));
out:
	fmd_ctx_free(ctx);
	report("a DC retry with nothing stale takes fabric_lock shared", before);
}

/*
 * A record names a host, and the read of it fails before it starts (no
 * memory, say): the host is DIRTY, not OK, and read on the next tick. An
 * overflowed log has every host read; those whose read fails are read
 * again on the next tick. A tag list that could not be read is read again
 * on its own.
 */
static void test_dc_retry_overflow_and_tags(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct dc_ext e = { 1ULL << 30, 1ULL << 28, dc_tag, 0 };
	struct fmd_component *dev = dc_retry_dev(ctx, &ep, 0xf9, &e, 1);
	struct fmd_dcd_info *dcd;
	uint8_t page[0x20 + 0x80] = { 0 };
	unsigned int sent;
	int before = failures, rc;
	json_t *j;
	char id[FMD_MAX_ID_LEN];

	if (!dev)
		goto out;
	dcd = fmd_memdev_dcd(dev);
	device_id(id, sizeof(id), 0xf9);

	/* overflow: both hosts read, and both reads fail */
	answer_no_events(ep, true);
	answer_rc(ep, 0x5601, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5601, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	fmd_dcd_poll_events(ctx);
	CHECK(fmd_dc_host_sync(dev, 0) == FMD_DC_SYNC_STALE &&
	      fmd_dc_host_sync(dev, 1) == FMD_DC_SYNC_STALE,
	      "after an overflow: host 0 %d, host 1 %d",
	      fmd_dc_host_sync(dev, 0), fmd_dc_host_sync(dev, 1));

	/* the next tick reads both, once each, and the tag list once */
	cxlmi_mock_clear_responses(ep);
	for (int h = 0; h < 2; h++) {
		answer_dc_regions(ep, 1ULL << 30, 4, 1ULL << 30, 0x08);
		answer_dc_extents(ep, 1, 0, 1, &e, 1);
	}
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	sent = commands_sent(ep);
	rc = fmd_dcd_retry_stale(ctx);
	CHECK(rc == 1 && commands_sent(ep) - sent == 5 &&
	      fmd_dc_host_sync(dev, 0) == FMD_DC_SYNC_OK &&
	      fmd_dc_host_sync(dev, 1) == FMD_DC_SYNC_OK,
	      "after an overflow: %d, %u commands, hosts %d %d", rc,
	      commands_sent(ep) - sent, fmd_dc_host_sync(dev, 0),
	      fmd_dc_host_sync(dev, 1));

	/*
	 * A record of host 1, and no answer to its 5601h: the host is behind,
	 * and its extent Warning, until a read of it completes.
	 */
	cxlmi_mock_clear_responses(ep);
	put16(page + 0x14, 1);
	put_dc_record(page + 0x20, 0x92, 0x04, 1, 0, 0, 0);
	answer(ep, 0x0100, page, sizeof(page));
	answer_rc(ep, 0x0101, CXLMI_RET_SUCCESS);
	answer_no_events(ep, false);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	fmd_dcd_poll_events(ctx);
	CHECK(fmd_dc_sync_behind(fmd_dc_host_sync(dev, 1)),
	      "host 1 after its record and no read: %d", fmd_dc_host_sync(dev, 1));
	j = fmd_redfish_dc_memory_extent(ctx, id, id, "ext_1_40000000");
	CHECK(j && json_string_value(json_object_get(json_object_get(j, "Status"), "Health")) &&
	      !strcmp(json_string_value(json_object_get(json_object_get(j, "Status"),
							"Health")), "Warning"),
	      "an extent of a host that is behind is not Warning");
	json_decref(j);

	cxlmi_mock_clear_responses(ep);
	answer_dc_regions(ep, 1ULL << 30, 4, 1ULL << 30, 0x08);
	answer_dc_extents(ep, 1, 0, 1, &e, 1);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	rc = fmd_dcd_retry_stale(ctx);
	CHECK(rc == 1 && fmd_dc_host_sync(dev, 1) == FMD_DC_SYNC_OK,
	      "host 1 not read again: %d, sync %d", rc, fmd_dc_host_sync(dev, 1));

	/* a tag list that could not be read is read again, alone */
	dcd->tags.unsupported = false;
	dcd->tags.known = false;
	cxlmi_mock_clear_responses(ep);
	answer_rc(ep, 0x5608, CXLMI_RET_INTERNAL);
	sent = commands_sent(ep);
	rc = fmd_dcd_retry_stale(ctx);
	CHECK(rc == -1 && commands_sent(ep) - sent == 1 && last_opcode(ep) == 0x5608 &&
	      fmd_dc_tags_failed(&dcd->tags),
	      "a failed tag list: %d, %u commands, last %04xh", rc,
	      commands_sent(ep) - sent, last_opcode(ep));
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	rc = fmd_dcd_retry_stale(ctx);
	sent = commands_sent(ep);
	CHECK(rc == 1 && !fmd_dc_tags_failed(&dcd->tags) &&
	      fmd_dcd_retry_stale(ctx) == 0 && commands_sent(ep) == sent,
	      "the tag list was not read again, or is read with nothing failed: %d", rc);
out:
	fmd_ctx_free(ctx);
	report("an overflow, a record not yet read, and a tag list are retried", before);
}

/*
 * The retry runs on the --event-poll tick, after the drain, whether or not
 * the drain found anything, and on a device whose DC event log is the
 * host's (one on a mailbox endpoint), which is not drained.
 */
static void test_dc_retry_on_tick(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct dc_ext e = { 1ULL << 30, 1ULL << 28, dc_tag, 0 };
	struct fmd_component *dev = dc_retry_dev(ctx, &ep, 0xfa, &e, 1);
	unsigned int sent;
	int before = failures;

	if (!dev)
		goto out;

	/* as if the scan of /dev/cxl had opened it: the log is the host's */
	ctx->ioctl_eps = calloc(1, sizeof(*ctx->ioctl_eps));
	if (ctx->ioctl_eps)
		ctx->ioctl_eps[ctx->nioctl_eps++] = ep;

	/* host 1 is read and fails, as after an accepted command */
	answer_rc(ep, 0x5601, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	fmd_dcd_refresh(ctx, dev, 1);
	CHECK(fmd_dc_host_sync(dev, 1) == FMD_DC_SYNC_STALE, "host 1 is not stale");

	cxlmi_mock_clear_responses(ep);
	answer_dc_regions(ep, 1ULL << 30, 4, 1ULL << 30, 0x08);
	answer_dc_extents(ep, 1, 0, 1, &e, 1);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	ctx->config.event_poll_sec = 10;
	ctx->next_dc_poll_ms = 1;		/* due */
	sent = commands_sent(ep);
	fmd_events_poll(ctx, 0);
	CHECK(fmd_dc_host_sync(dev, 1) == FMD_DC_SYNC_OK && commands_sent(ep) - sent == 3,
	      "the tick did not read host 1: sync %d, %u commands",
	      fmd_dc_host_sync(dev, 1), commands_sent(ep) - sent);
out:
	fmd_ctx_free(ctx);
	report("a stale DC host is read on the --event-poll tick", before);
}

/*
 * Dynamic Capacity tasks on hardware (review F06.6c, F13.C4, DCD-A1a,
 * DCD-A1c). 5604h "shall complete when the device initiates the Add
 * Capacity procedure" (CXL r4.0 Section 7.6.7.6.5): the add is a task, and
 * it ends only on what a read of the host shows. hw_dcd()'s host 0 has one
 * 256 MB extent tagged dc_tag at 1 GiB, in a 1 GiB region.
 */

/* A read of hw_dcd()'s host: 5601h, 5603h (@n extents, generation @gen),
 * and 5608h with @nr rows, or Unsupported for @nr < 0, or failing 5603h
 * for @gen 0 */
static void answer_dcd_host(struct cxlmi_endpoint *ep, uint32_t gen,
			    const struct dc_ext *e, int n,
			    const struct dc_tag_row *r, int nr)
{
	uint8_t regions[0x04 + 0x28 + 0x10] = { 0 };

	regions[0x02] = 1;
	regions[0x03] = 1;
	put64(regions + 0x04, 1ULL << 30);	/* Region Base */
	put64(regions + 0x0c, 4);		/* Region Decode Length */
	put64(regions + 0x14, 1ULL << 30);	/* Region Length */
	put64(regions + 0x1c, 1ULL << 28);	/* Region Block Size */
	put16(regions + 0x2c, 64);
	put16(regions + 0x30, 63);
	put16(regions + 0x34, 16);
	put16(regions + 0x38, 15);
	answer(ep, 0x5601, regions, sizeof(regions));
	if (!gen)
		answer_rc(ep, 0x5603, CXLMI_RET_INTERNAL);
	else
		answer_dc_extents(ep, gen, 0, n, e, n);
	if (nr < 0)
		answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	else
		answer_dc_tags(ep, gen + 100, nr, 0x03, r, nr);
}

static const char *dc_task_state(json_t *task)
{
	const char *s = json_string_value(json_object_get(task, "TaskState"));

	return s ? s : "";
}

/* the task @id as it is served, and its monitor's status */
static json_t *dc_task_now(struct fmd_ctx *ctx, const char *id, int *monitor)
{
	char location[256];
	json_t *resp = NULL;

	*monitor = fmd_redfish_task_monitor(ctx, id, &resp, location, sizeof(location));
	json_decref(resp);
	return fmd_redfish_task(ctx, id);
}

/* @task's Id into @buf (FMD_TASK_ID_LEN), "" if it has none */
static const char *dc_task_id(json_t *task, char *buf)
{
	const char *id = json_string_value(json_object_get(task, "Id"));

	snprintf(buf, FMD_TASK_ID_LEN, "%s", id ? id : "");
	return buf;
}

static json_t *dc_task_oem(json_t *task, const char *key)
{
	return json_object_get(json_object_get(json_object_get(json_object_get(task, "Oem"),
					"Cxl"), "DynamicCapacity"), key);
}

/* a Free add of 256 MB, or @mib, with @tag, to hw_dcd()'s host */
static int dc_task_add(struct fmd_ctx *ctx, const char *id, const char *tag, int mib,
		       json_t **task)
{
	char body[256];
	const char *msg = NULL;

	snprintf(body, sizeof(body), "{\"Policy\": \"Free\", \"RegionNumber\": 0, "
		 "\"Length\": %d, \"Tag\": \"%s\"}", mib, tag);
	return fmd_redfish_action_dc_add(ctx, id, id, "0", body, strlen(body), &msg, task);
}

#define TAG_B "6f1a2c3e-0000-4000-8000-00000000000b"
#define TAG_C "6f1a2c3e-0000-4000-8000-00000000000c"

/*
 * Follow-up review item 4: a whole-tag DELETE (a tagged extent in a
 * Sharable region) is built from the read of its host for the task's
 * baseline, not from the view before it. hw_dcd(.., 0x08) has host 0 with
 * one 256 MB extent tagged dc_tag at 1 GiB, Sharable. Each case makes host
 * 0 stale (5603h fails), so that the DELETE reads it again first.
 */
static void dc_sharable_regions(struct cxlmi_endpoint *ep)
{
	uint8_t regions[0x04 + 0x28 + 0x10] = { 0 };

	regions[0x02] = 1;
	regions[0x03] = 1;
	put64(regions + 0x04, 1ULL << 30);
	put64(regions + 0x0c, 4);
	put64(regions + 0x14, 1ULL << 30);
	put64(regions + 0x1c, 1ULL << 28);
	regions[0x24] = 0x08;			/* Attributes1: Sharable */
	put16(regions + 0x2c, 64);
	put16(regions + 0x30, 63);
	put16(regions + 0x34, 16);
	put16(regions + 0x38, 15);
	answer(ep, 0x5601, regions, sizeof(regions));
}

static struct fmd_component *dc_sharable_stale(struct fmd_ctx *ctx,
					       struct cxlmi_endpoint *ep,
					       uint64_t serial, char *id, size_t idlen)
{
	struct fmd_component *dev = hw_dcd(ctx, ep, serial, 0x08);

	if (!dev)
		return NULL;
	device_id(id, idlen, serial);
	dc_sharable_regions(ep);
	answer_rc(ep, 0x5603, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	fmd_dcd_refresh(ctx, dev, 0);
	CHECK(fmd_dc_host_sync(dev, 0) == FMD_DC_SYNC_STALE, "host 0 of %s not stale", id);
	return dev;
}

/*
 * The tag grew to 512 MB, and the device accepts the release: the
 * task is not Completed while the host still has the second 256 MB
 */
static void dc_whole_tag_delete_held_in_part(uint64_t mb256, uint64_t second,
					    const struct dc_ext *two,
					    const struct dc_ext *only_second)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	char id[FMD_MAX_ID_LEN];
	struct fmd_component *dev = dc_sharable_stale(ctx, ep, 0x2f0, id, sizeof(id));
	const char *msg = NULL, *m;
	json_t *task = NULL, *t;
	char tid[FMD_TASK_ID_LEN] = "";
	int rc, monitor = 0;

	if (dev) {
		dc_sharable_regions(ep);
		answer_dc_extents(ep, 5, 0, 2, two, 2);
		answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
		answer_rc(ep, 0x5605, CXLMI_RET_SUCCESS);
		/* the read after the command: the host has both still */
		dc_sharable_regions(ep);
		answer_dc_extents(ep, 6, 0, 2, two, 2);
		answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
		rc = fmd_redfish_delete_dc_memory_extent(ctx, id, id, "ext_0_40000000",
							 &msg, &task);
		dc_task_id(task, tid);
		CHECK(rc == FMD_OP_STARTED && tid[0] &&
		      json_array_size(dc_task_oem(task, "BaselineExtents")) == 2 &&
		      json_integer_value(dc_task_oem(task, "LengthBytes")) ==
		      (json_int_t)(2 * mb256),
		      "an accepted whole-tag DELETE: rc %d, task %s", rc, tid);
		json_decref(task);

		/* the next tick: the host gave back the first 256 MB only */
		dc_sharable_regions(ep);
		answer_dc_extents(ep, 7, 0, 1, only_second, 1);
		answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
		fmd_dcd_retry_stale(ctx);
		fmd_dc_tasks_poll(ctx);
		t = dc_task_now(ctx, tid, &monitor);
		m = json_string_value(json_object_get(json_array_get(
			json_object_get(t, "Messages"), 0), "Message"));
		CHECK(!strcmp(dc_task_state(t), "Running") && monitor == 202 &&
		      m && strstr(m, "256 MiB of the 512 MiB") &&
		      fmd_dc_find_extent(dev, 0, second),
		      "a whole-tag DELETE with 256 MB of the tag still held: %s, "
		      "monitor %d, \"%s\"", dc_task_state(t), monitor, m ? m : "");
		json_decref(t);

		/* and the second */
		dc_sharable_regions(ep);
		answer_dc_extents(ep, 8, 0, 0, NULL, 0);
		answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
		fmd_dcd_retry_stale(ctx);
		fmd_dc_tasks_poll(ctx);
		t = dc_task_now(ctx, tid, &monitor);
		CHECK(!strcmp(dc_task_state(t), "Completed") && monitor == 204,
		      "a whole-tag DELETE, the whole tag gone: %s, monitor %d",
		      dc_task_state(t), monitor);
		json_decref(t);
	}
	fmd_ctx_free(ctx);
}

/*
 * A Tag-based release of 512 MB of a tag the host has 256 MB of, at
 * the baseline: it is over once those 256 MB are gone, as no more of
 * the tag can be seen to go
 */
static void dc_tag_release_longer_than_held(uint64_t mb256, uint64_t first)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_component *dev = hw_dcd(ctx, ep, 0x2f1, 0x00);
	struct dc_ext seed = { first, mb256, dc_tag, 0 };
	static const char *rel =
		"{\"Policy\": \"TagBased\", \"ForcedRemoval\": false, "
		"\"SanitizeOnRelease\": false, \"Length\": 512, "
		"\"Tag\": \"6f1a2c3e-0000-4000-8000-000000000001\"}";
	char id[FMD_MAX_ID_LEN];
	const char *msg = NULL;
	json_t *task = NULL, *t;
	char tid[FMD_TASK_ID_LEN] = "";
	int rc, monitor = 0;

	if (dev) {
		device_id(id, sizeof(id), 0x2f1);
		answer_rc(ep, 0x5605, CXLMI_RET_SUCCESS);
		answer_dcd_host(ep, 2, &seed, 1, NULL, -1);
		rc = fmd_redfish_action_dc_release(ctx, id, id, "0", rel, strlen(rel),
						   &msg, &task);
		dc_task_id(task, tid);
		json_decref(task);
		answer_dcd_host(ep, 3, NULL, 0, NULL, -1);
		fmd_dcd_retry_stale(ctx);
		t = dc_task_now(ctx, tid, &monitor);
		CHECK(rc == FMD_OP_STARTED && !strcmp(dc_task_state(t), "Completed") &&
		      monitor == 200,
		      "a Tag-based release longer than the host's tag, all of it gone: "
		      "%d, %s, monitor %d", rc, dc_task_state(t), monitor);
		json_decref(t);
	}
	fmd_ctx_free(ctx);
}

static void dc_tasks_whole_tag_delete(void)
{
	const uint64_t mb256 = 1ULL << 28, first = 1ULL << 30, second = first + mb256;
	struct dc_ext two[2] = {
		{ first, mb256, dc_tag, 0 },
		{ second, mb256, dc_tag, 0 },
	};
	struct dc_ext only_second[1] = { { second, mb256, dc_tag, 0 } };
	struct dc_ext retagged[1] = { { first, mb256, dc_tag_b, 0 } };
	static const char *const what[] = {
		"the tag grew to 512 MB (Tag-based)",
		"the extent is gone, another of the tag stays",
		"the extent and the tag are gone",
		"the tag grew to 512 MB (Prescriptive)",
		"the extent's DPA now has another tag",
	};

	for (int c = 0; c < 5; c++) {
		struct fmd_ctx *ctx = new_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		char id[FMD_MAX_ID_LEN];
		struct fmd_component *dev = dc_sharable_stale(ctx, ep, 0x2e0 + c, id,
							      sizeof(id));
		const char *msg = NULL;
		json_t *task = NULL;
		uint8_t pl[256];
		uint16_t op = 0;
		size_t n;
		int rc;

		if (!dev) {
			fmd_ctx_free(ctx);
			continue;
		}
		if (c == 3)
			fmd_memdev_dcd(dev)->release_policies =
				fmd_dc_policy_cap_bit(true, FMD_DC_REL_POLICY_PRESCRIPTIVE);

		/* the read for the baseline */
		dc_sharable_regions(ep);
		if (c == 0 || c == 3)
			answer_dc_extents(ep, 5, 0, 2, two, 2);
		else if (c == 1)
			answer_dc_extents(ep, 5, 0, 1, only_second, 1);
		else if (c == 4)
			answer_dc_extents(ep, 5, 0, 1, retagged, 1);
		else
			answer_dc_extents(ep, 5, 0, 0, NULL, 0);
		answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
		/* refused, so that the 5605h, if sent, is the last command */
		answer_rc(ep, 0x5605, CXLMI_RET_INPUT);

		rc = fmd_redfish_delete_dc_memory_extent(ctx, id, id, "ext_0_40000000",
							 &msg, &task);
		n = last_payload(ep, &op, pl, sizeof(pl));
		switch (c) {
		case 0:
			CHECK(op == 0x5605 && n >= 0x20 && (pl[2] & 0xf) == 0 &&
			      get64(pl + 4) == 2 * mb256 && pl[0x1c] == 0,
			      "DELETE, %s: last %04xh, policy %u, Length 0x%" PRIx64
			      ": want Tag-based of the whole tag, 0x20000000", what[c], op,
			      pl[2] & 0xf, get64(pl + 4));
			break;
		case 3:
			CHECK(op == 0x5605 && n >= 0x20 + 2 * 0x28 && (pl[2] & 0xf) == 1 &&
			      pl[0x1c] == 2 &&
			      get64(pl + 0x20) + get64(pl + 0x48) == first + second &&
			      get64(pl + 0x28) + get64(pl + 0x50) == 2 * mb256,
			      "DELETE, %s: last %04xh, policy %u, ExtentCount %u: want "
			      "both extents of the tag", what[c], op, pl[2] & 0xf, pl[0x1c]);
			break;
		default:
			CHECK(rc == -ENOENT && op != 0x5605 && !task && !ctx->tasks &&
			      msg && strstr(msg, "no longer the host's"),
			      "DELETE, %s: rc %d, last %04xh, %s: want 404 and no 5605h",
			      what[c], rc, op, msg ? msg : "");
			break;
		}
		json_decref(task);
		fmd_ctx_free(ctx);
	}

	dc_whole_tag_delete_held_in_part(mb256, second, two, only_second);
	dc_tag_release_longer_than_held(mb256, first);
}

/*
 * No tag list, and the host's list does not change: Running, however
 * many ticks (never a refusal made up). An Add Capacity Response
 * record with no capacity, "the capacity accepted by the host" (Table
 * 8-229), is the host refusing it.
 */
static void dc_tasks_hw_no_tag_list(struct dc_ext seed)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_component *dev = hw_dcd(ctx, ep, 0x1a8, 0x00);
	uint8_t page[0x20 + 0x80] = { 0 };
	char id[FMD_MAX_ID_LEN];
	json_t *task = NULL, *t;
	char tid[FMD_TASK_ID_LEN] = "";
	int monitor;

	if (dev) {
		device_id(id, sizeof(id), 0x1a8);
		answer_rc(ep, 0x5604, CXLMI_RET_SUCCESS);
		answer_dcd_host(ep, 2, &seed, 1, NULL, -1);
		dc_task_add(ctx, id, TAG_B, 256, &task);
		dc_task_id(task, tid);
		json_decref(task);
		for (int k = 0; k < 3; k++) {
			answer_dcd_host(ep, 2, &seed, 1, NULL, -1);
			fmd_dcd_retry_stale(ctx);
		}
		t = dc_task_now(ctx, tid, &monitor);
		CHECK(!strcmp(dc_task_state(t), "Running") && monitor == 202,
		      "no tag list, nothing listed: %s", dc_task_state(t));
		json_decref(t);

		put16(page + 0x14, 1);
		put_dc_record(page + 0x20, 0x91, 0x04, 0, 0, 0, 0);
		answer(ep, 0x0100, page, sizeof(page));
		answer_rc(ep, 0x0101, CXLMI_RET_SUCCESS);
		answer_no_events(ep, false);
		answer_dcd_host(ep, 2, &seed, 1, NULL, -1);
		fmd_dcd_poll_events(ctx);
		t = dc_task_now(ctx, tid, &monitor);
		CHECK(!strcmp(dc_task_state(t), "Exception") && monitor == 409,
		      "a record of no capacity: %s, monitor %d", dc_task_state(t),
		      monitor);
		json_decref(t);
	}
	fmd_ctx_free(ctx);
}

/*
 * One task at a time follows a host and a tag: a second add of it is
 * refused with nothing sent, one of another tag is sent
 */
static void dc_tasks_hw_one_per_tag(struct dc_ext seed)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_component *dev = hw_dcd(ctx, ep, 0x1a9, 0x00);
	char id[FMD_MAX_ID_LEN];
	json_t *task = NULL;
	unsigned int sent;
	int rc;

	if (dev) {
		/* no tag list: only the task says an add of the tag is open */
		device_id(id, sizeof(id), 0x1a9);
		answer_rc(ep, 0x5604, CXLMI_RET_SUCCESS);
		answer_dcd_host(ep, 2, &seed, 1, NULL, -1);
		dc_task_add(ctx, id, TAG_B, 256, &task);
		json_decref(task);
		sent = commands_sent(ep);
		rc = dc_task_add(ctx, id, TAG_B, 256, &task);
		CHECK(rc == -EALREADY && !task && commands_sent(ep) == sent,
		      "a second add of the tag: %d, %u sent", rc,
		      commands_sent(ep) - sent);
		answer_rc(ep, 0x5604, CXLMI_RET_SUCCESS);
		answer_dcd_host(ep, 3, &seed, 1, NULL, -1);
		rc = dc_task_add(ctx, id, TAG_C, 256, &task);
		CHECK(rc == FMD_OP_STARTED, "an add of another tag: %d", rc);
		json_decref(task);
	}
	fmd_ctx_free(ctx);
}

/*
 * The baseline is the host as the device has it: a host whose last
 * read failed is read before the command, and if that fails, nothing
 * is sent
 */
static void dc_tasks_hw_baseline_unread(const struct dc_ext *with_b)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_component *dev = hw_dcd(ctx, ep, 0x1aa, 0x00);
	char id[FMD_MAX_ID_LEN];
	json_t *task = NULL;
	unsigned int sent;
	int rc;

	if (dev) {
		device_id(id, sizeof(id), 0x1aa);
		answer_dcd_host(ep, 0, NULL, 0, NULL, -1);
		fmd_dcd_refresh(ctx, dev, 0);
		CHECK(fmd_dc_host_sync(dev, 0) == FMD_DC_SYNC_STALE, "host 0 not stale");
		answer_rc(ep, 0x5601, CXLMI_RET_INTERNAL);
		answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
		sent = commands_sent(ep);
		rc = dc_task_add(ctx, id, TAG_B, 256, &task);
		CHECK(rc == -EAGAIN && !task && last_opcode(ep) == 0x5608 &&
		      commands_sent(ep) - sent == 2,
		      "a baseline that cannot be read: %d, last %04xh", rc,
		      last_opcode(ep));
		answer_dcd_host(ep, 5, with_b, 2, NULL, -1);
		answer_rc(ep, 0x5604, CXLMI_RET_SUCCESS);
		answer_dcd_host(ep, 5, with_b, 2, NULL, -1);
		rc = dc_task_add(ctx, id, TAG_B, 256, &task);
		CHECK(rc == FMD_OP_STARTED &&
		      json_array_size(dc_task_oem(task, "BaselineExtents")) == 2 &&
		      json_integer_value(dc_task_oem(task, "BaselineGeneration")) == 5,
		      "the baseline read first: %d, %zu extents", rc,
		      json_array_size(dc_task_oem(task, "BaselineExtents")));
		json_decref(task);
	}
	fmd_ctx_free(ctx);
}

/* a Tag-based release the host carries out in two parts */
static void dc_tasks_hw_release_in_parts(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_component *dev = hw_dcd(ctx, ep, 0x1ab, 0x00);
	struct dc_ext two[2] = {
		{ 1ULL << 30, 1ULL << 28, dc_tag, 0 },
		{ (1ULL << 30) + (1ULL << 28), 1ULL << 28, dc_tag, 0 },
	};
	static const char *rel =
		"{\"Policy\": \"TagBased\", \"ForcedRemoval\": false, "
		"\"SanitizeOnRelease\": false, \"Length\": 512, "
		"\"Tag\": \"6f1a2c3e-0000-4000-8000-000000000001\"}";
	char id[FMD_MAX_ID_LEN];
	const char *msg = NULL;
	json_t *task = NULL, *t;
	char tid[FMD_TASK_ID_LEN] = "";
	int rc, monitor;

	if (dev) {
		device_id(id, sizeof(id), 0x1ab);
		answer_dcd_host(ep, 2, two, 2, NULL, -1);
		fmd_dcd_refresh(ctx, dev, 0);
		answer_rc(ep, 0x5605, CXLMI_RET_SUCCESS);
		answer_dcd_host(ep, 2, two, 2, NULL, -1);
		rc = fmd_redfish_action_dc_release(ctx, id, id, "0", rel, strlen(rel),
						   &msg, &task);
		dc_task_id(task, tid);
		json_decref(task);
		answer_dcd_host(ep, 3, &two[1], 1, NULL, -1);
		fmd_dcd_retry_stale(ctx);
		t = dc_task_now(ctx, tid, &monitor);
		CHECK(rc == FMD_OP_STARTED && !strcmp(dc_task_state(t), "Running") &&
		      json_array_size(dc_task_oem(t, "ReleasedExtents")) == 1 &&
		      strstr(json_string_value(json_object_get(json_array_get(
				json_object_get(t, "Messages"), 0), "Message")),
			     "256 MiB of the 512 MiB"),
		      "half released: %d, %s", rc, dc_task_state(t));
		json_decref(t);
		answer_dcd_host(ep, 4, NULL, 0, NULL, -1);
		fmd_dcd_retry_stale(ctx);
		t = dc_task_now(ctx, tid, &monitor);
		CHECK(!strcmp(dc_task_state(t), "Completed") && monitor == 200 &&
		      json_array_size(dc_task_oem(t, "ReleasedExtents")) == 2,
		      "all released: %s, monitor %d", dc_task_state(t), monitor);
		json_decref(t);
	}
	fmd_ctx_free(ctx);
}

static void test_dc_tasks_hw(void)
{
	struct dc_ext seed = { 1ULL << 30, 1ULL << 28, dc_tag, 0 };
	struct dc_ext with_b[2] = {
		{ 1ULL << 30, 1ULL << 28, dc_tag, 0 },
		{ (1ULL << 30) + (1ULL << 28), 1ULL << 28, dc_tag_b, 0 },
	};
	struct dc_tag_row pend_b[2] = {
		{ dc_tag, false, { 0 }, 1, { 0 }, 0 },
		{ dc_tag_b, false, { 0 }, 0, { 0 }, 1 },
	};
	struct dc_tag_row took_b[2] = {
		{ dc_tag, false, { 0 }, 1, { 0 }, 0 },
		{ dc_tag_b, false, { 0 }, 1, { 0 }, 0 },
	};
	int before = failures;

	/* accepted: Running while the host is pending, Completed once it is listed */
	for (int c = 0; c < 4; c++) {
		static const char *const what[] = {
			"accepted", "accepted in part", "refused", "a read that fails",
		};
		struct fmd_ctx *ctx = new_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct fmd_component *dev = hw_dcd(ctx, ep, 0x1a0 + c, 0x00);
		char id[FMD_MAX_ID_LEN];
		json_t *task = NULL, *t, *acc;
		char tid[FMD_TASK_ID_LEN] = "";
		int rc, monitor;

		if (!dev) {
			fmd_ctx_free(ctx);
			continue;
		}
		device_id(id, sizeof(id), 0x1a0 + c);
		answer_rc(ep, 0x5604, CXLMI_RET_SUCCESS);
		answer_dcd_host(ep, 2, &seed, 1, pend_b, 2);
		rc = dc_task_add(ctx, id, TAG_B, c == 1 ? 512 : 256, &task);
		dc_task_id(task, tid);
		CHECK(rc == FMD_OP_STARTED && !strcmp(dc_task_state(task), "Running") &&
		      json_array_size(dc_task_oem(task, "BaselineExtents")) == 1 &&
		      json_integer_value(dc_task_oem(task, "BaselineGeneration")) == 0,
		      "%s: %d, %s", what[c], rc, dc_task_state(task));
		json_decref(task);

		/* the next tick: the host is read though it is current */
		switch (c) {
		case 0:
		case 1:
			answer_dcd_host(ep, 3, with_b, 2, took_b, 2);
			break;
		case 2:	/* pending no more, and nothing listed: refused */
			answer_dcd_host(ep, 3, &seed, 1, took_b, 1);
			break;
		default:
			answer_dcd_host(ep, 0, NULL, 0, took_b, 2);
			break;
		}
		rc = fmd_dcd_retry_stale(ctx);
		CHECK(rc == (c == 3 ? -1 : 1), "%s: the host is not read on the tick: %d",
		      what[c], rc);
		t = dc_task_now(ctx, tid, &monitor);
		acc = dc_task_oem(t, "AcceptedExtents");
		switch (c) {
		case 0:
			CHECK(!strcmp(dc_task_state(t), "Completed") && monitor == 200 &&
			      !strcmp(json_string_value(json_object_get(t, "TaskStatus")), "OK") &&
			      json_array_size(acc) == 1 &&
			      json_integer_value(json_object_get(json_array_get(acc, 0),
						 "ExtentOffsetBytes")) == (1LL << 30) + (1LL << 28) &&
			      json_array_size(json_object_get(json_object_get(t, "Links"),
							      "CreatedResources")) == 1,
			      "accepted: %s, monitor %d, %zu accepted", dc_task_state(t),
			      monitor, json_array_size(acc));
			break;
		case 1:
			CHECK(!strcmp(dc_task_state(t), "Completed") && monitor == 200 &&
			      !strcmp(json_string_value(json_object_get(t, "TaskStatus")),
				      "Warning") && json_array_size(acc) == 1,
			      "accepted in part: %s, monitor %d", dc_task_state(t), monitor);
			break;
		case 2:
			CHECK(!strcmp(dc_task_state(t), "Exception") && monitor == 409 &&
			      json_array_size(acc) == 0,
			      "refused: %s, monitor %d", dc_task_state(t), monitor);
			break;
		default:
			/* a read that fails says nothing: still Running, read again */
			CHECK(!strcmp(dc_task_state(t), "Running") && monitor == 202 &&
			      fmd_dc_host_sync(dev, 0) == FMD_DC_SYNC_STALE,
			      "a read that fails: %s, monitor %d", dc_task_state(t), monitor);
			json_decref(t);
			/* and the device goes: what the host did is not known */
			fmd_topology_remove(&ctx->topology, dev);
			fmd_tasks_poll(ctx);
			t = dc_task_now(ctx, tid, &monitor);
			CHECK(!strcmp(dc_task_state(t), "Exception") && monitor == 500,
			      "the device is gone: %s, monitor %d", dc_task_state(t), monitor);
			break;
		}
		json_decref(t);
		fmd_ctx_free(ctx);
	}

	dc_tasks_hw_no_tag_list(seed);
	dc_tasks_hw_one_per_tag(seed);
	dc_tasks_hw_baseline_unread(with_b);
	dc_tasks_hw_release_in_parts();

	/*
	 * The read for the baseline frees the extents the device no longer
	 * lists: a Prescriptive release, or a DELETE, of an extent of a stale
	 * host that is gone once it is read is 404 with nothing sent, not a
	 * 5605h built from the freed extent
	 */
	for (int c = 0; c < 2; c++) {
		struct fmd_ctx *ctx = new_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct fmd_component *dev = hw_dcd(ctx, ep, 0x1ac + c, 0x00);
		char id[FMD_MAX_ID_LEN], rel[512];
		const char *msg = NULL;
		json_t *task = NULL;
		unsigned int sent;
		int rc;

		if (!dev) {
			fmd_ctx_free(ctx);
			continue;
		}
		device_id(id, sizeof(id), 0x1ac + c);
		answer_dcd_host(ep, 0, NULL, 0, NULL, -1);
		fmd_dcd_refresh(ctx, dev, 0);
		CHECK(fmd_dc_host_sync(dev, 0) == FMD_DC_SYNC_STALE &&
		      fmd_dc_find_extent(dev, 0, 1ULL << 30),
		      "host 0 not stale with its extent");
		answer_dcd_host(ep, 3, NULL, 0, NULL, -1);
		answer_rc(ep, 0x5605, CXLMI_RET_SUCCESS);
		sent = commands_sent(ep);
		if (c == 0) {
			snprintf(rel, sizeof(rel), "{\"Policy\": \"Prescriptive\", "
				 "\"ForcedRemoval\": false, \"SanitizeOnRelease\": false, "
				 "\"ExtentList\": [{\"@odata.id\": \"/redfish/v1/Chassis/%s/"
				 "PCIeDevices/%s/MemoryExtents/ext_0_40000000\"}]}", id, id);
			rc = fmd_redfish_action_dc_release(ctx, id, id, "0", rel, strlen(rel),
							   &msg, &task);
		} else {
			rc = fmd_redfish_delete_dc_memory_extent(ctx, id, id, "ext_0_40000000",
								 &msg, &task);
		}
		CHECK(rc == -ENOENT && !task && !ctx->tasks &&
		      last_opcode(ep) != 0x5605 && commands_sent(ep) - sent == 3 &&
		      msg && strstr(msg, "no longer the host's"),
		      "%s of an extent gone when read for the baseline: %d, last %04xh, "
		      "%u sent, %s", c ? "a DELETE" : "a Prescriptive release", rc,
		      last_opcode(ep), commands_sent(ep) - sent, msg ? msg : "");
		json_decref(task);
		fmd_ctx_free(ctx);
	}

	dc_tasks_whole_tag_delete();
	report("Dynamic Capacity tasks follow the host", before);
}

/* answer_dcd_host() without its 5608h: the caller queues that */
static void answer_dcd_host_nt(struct cxlmi_endpoint *ep, uint32_t gen,
			       const struct dc_ext *e, int n)
{
	uint8_t regions[0x04 + 0x28 + 0x10] = { 0 };

	regions[0x02] = 1;
	regions[0x03] = 1;
	put64(regions + 0x04, 1ULL << 30);
	put64(regions + 0x0c, 4);
	put64(regions + 0x14, 1ULL << 30);
	put64(regions + 0x1c, 1ULL << 28);
	put16(regions + 0x2c, 64);
	put16(regions + 0x30, 63);
	put16(regions + 0x34, 16);
	put16(regions + 0x38, 15);
	answer(ep, 0x5601, regions, sizeof(regions));
	answer_dc_extents(ep, gen, 0, n, e, n);
}

static const char *dc_task_msg(json_t *t)
{
	const char *m = json_string_value(json_object_get(json_array_get(
		json_object_get(t, "Messages"), 0), "Message"));

	return m ? m : "";
}

/*
 * G: while an add of tag B runs on an unread tag list (case A), a
 * second add of tag B is refused, with nothing sent
 */
static void dc_pending_unread_second_add(struct dc_ext seed, const struct dc_ext *with_b,
					 const struct dc_tag_row *pend_b)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_component *dev = hw_dcd(ctx, ep, 0x3a8, 0x00);
	char id[FMD_MAX_ID_LEN];
	json_t *task = NULL;
	unsigned int sent;
	int rc;

	if (dev) {
		device_id(id, sizeof(id), 0x3a8);
		answer_rc(ep, 0x5604, CXLMI_RET_SUCCESS);
		answer_dcd_host(ep, 2, &seed, 1, pend_b, 2);
		dc_task_add(ctx, id, TAG_B, 256, &task);
		json_decref(task);
		task = NULL;
		answer_dcd_host_nt(ep, 3, with_b, 2);
		answer_rc(ep, 0x5608, CXLMI_RET_INTERNAL);
		fmd_dcd_retry_stale(ctx);
		sent = commands_sent(ep);
		rc = dc_task_add(ctx, id, TAG_B, 256, &task);
		CHECK(rc == -EALREADY && commands_sent(ep) == sent,
		      "G: a second add of tag B while the first's runs: %d, %u sent",
		      rc, commands_sent(ep) - sent);
		json_decref(task);
	}
	fmd_ctx_free(ctx);
}

/*
 * Follow-up review item 3: a 5608h that fails leaves whether the host is
 * in the tag's Pending Reference Bitmap unknown. That is not "not
 * pending": it neither completes a tagged add nor lets another add of the
 * tag through. hw_dcd()'s host 0 has 256 MB of dc_tag at 1 GiB.
 */
static void test_dc_pending_unread(void)
{
	static const uint8_t dc_tag_zero[16] = { 0 };
	struct dc_ext seed = { 1ULL << 30, 1ULL << 28, dc_tag, 0 };
	struct dc_ext with_b[2] = {
		{ 1ULL << 30, 1ULL << 28, dc_tag, 0 },
		{ (1ULL << 30) + (1ULL << 28), 1ULL << 28, dc_tag_b, 0 },
	};
	struct dc_ext with_zero[2] = {
		{ 1ULL << 30, 1ULL << 28, dc_tag, 0 },
		{ (1ULL << 30) + (1ULL << 28), 1ULL << 28, dc_tag_zero, 0 },
	};
	struct dc_tag_row pend_b[2] = {
		{ dc_tag, false, { 0 }, 1, { 0 }, 0 },
		{ dc_tag_b, false, { 0 }, 0, { 0 }, 1 },
	};
	struct dc_tag_row answered_b[2] = {
		{ dc_tag, false, { 0 }, 1, { 0 }, 0 },
		{ dc_tag_b, false, { 0 }, 1, { 0 }, 0 },
	};
	int before = failures;

	/*
	 * A, B: an add of 256 or 512 MB the host is pending on; the tick
	 * lists 256 MB of tag B, and 5608h fails: the task runs. A read of
	 * the tag list then ends it. C: the tick's 5608h has Validity Bit[1]
	 * clear, which is no bitmap at all: the delta ends it.
	 */
	for (int c = 0; c < 3; c++) {
		struct fmd_ctx *ctx = new_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct fmd_component *dev = hw_dcd(ctx, ep, 0x3a0 + c, 0x00);
		char id[FMD_MAX_ID_LEN];
		json_t *task = NULL, *t;
		char tid[FMD_TASK_ID_LEN] = "";
		int rc, monitor = 0;

		if (!dev) {
			fmd_ctx_free(ctx);
			continue;
		}
		device_id(id, sizeof(id), 0x3a0 + c);
		answer_rc(ep, 0x5604, CXLMI_RET_SUCCESS);
		answer_dcd_host(ep, 2, &seed, 1, pend_b, 2);
		rc = dc_task_add(ctx, id, TAG_B, c == 1 ? 512 : 256, &task);
		dc_task_id(task, tid);
		json_decref(task);
		answer_dcd_host_nt(ep, 3, with_b, 2);
		if (c == 2)
			answer_dc_tags(ep, 103, 2, 0x01, pend_b, 2);
		else
			answer_rc(ep, 0x5608, CXLMI_RET_INTERNAL);
		fmd_dcd_retry_stale(ctx);
		t = dc_task_now(ctx, tid, &monitor);
		if (c < 2)
			CHECK(rc == FMD_OP_STARTED && !strcmp(dc_task_state(t), "Running") &&
			      monitor == 202 && strstr(dc_task_msg(t), "tag list could not be read"),
			      "case %c: an add judged on an unread tag list: %d, %s, monitor %d, "
			      "\"%s\"", 'A' + c, rc, dc_task_state(t), monitor, dc_task_msg(t));
		else
			CHECK(rc == FMD_OP_STARTED && !strcmp(dc_task_state(t), "Completed") &&
			      monitor == 200,
			      "an add on a tag list with Validity Bit[1] clear, its capacity "
			      "listed: %d, %s, monitor %d", rc, dc_task_state(t), monitor);
		json_decref(t);

		if (c < 2) {
			/* the tag list read: host 0 answered */
			answer_dcd_host_nt(ep, 3, with_b, 2);
			answer_dc_tags(ep, 104, 2, 0x03, answered_b, 2);
			fmd_dcd_retry_stale(ctx);
			fmd_dc_tasks_poll(ctx);
			t = dc_task_now(ctx, tid, &monitor);
			CHECK(!strcmp(dc_task_state(t), "Completed") && monitor == 200 &&
			      !strcmp(json_string_value(json_object_get(t, "TaskStatus")),
				      c ? "Warning" : "OK"),
			      "case %c, the tag list read again: %s, monitor %d, %s", 'A' + c,
			      dc_task_state(t), monitor,
			      json_string_value(json_object_get(t, "TaskStatus")));
			json_decref(t);
		}

		fmd_ctx_free(ctx);
	}

	dc_pending_unread_second_add(seed, with_b, pend_b);

	/*
	 * D (control): the tag list read, host 0 pending on tag B: -EALREADY.
	 * E: 5608h fails at the refresh and again in the prepare: -EAGAIN
	 * after 5601h, 5603h and 5608h, no 5604h. Then a read showing host 0
	 * pending: -EALREADY.
	 * F: as E, after a 5604h whose reply could not be read
	 */
	for (int c = 0; c < 3; c++) {
		struct fmd_ctx *ctx = new_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct fmd_component *dev = hw_dcd(ctx, ep, 0x3b0 + c, 0x00);
		char id[FMD_MAX_ID_LEN];
		json_t *task = NULL;
		unsigned int sent;
		int rc;

		if (!dev) {
			fmd_ctx_free(ctx);
			continue;
		}
		device_id(id, sizeof(id), 0x3b0 + c);
		if (c == 2) {
			answer(ep, 0x5604, (uint8_t[4]){ 0 }, 4);
			rc = dc_task_add(ctx, id, TAG_B, 256, &task);
			CHECK(rc == FMD_OP_STARTED && ctx->tasks,
			      "F: an unreadable 5604h reply: %d", rc);
			json_decref(task);
			task = NULL;
			/* its task holds the tag; ended, the tag list decides */
			if (ctx->tasks)
				fmd_redfish_task_monitor_delete(ctx, ctx->tasks->id);
		} else {
			answer_dcd_host_nt(ep, 2, &seed, 1);
			if (c == 0)
				answer_dc_tags(ep, 102, 2, 0x03, pend_b, 2);
			else
				answer_rc(ep, 0x5608, CXLMI_RET_INTERNAL);
			fmd_dcd_refresh(ctx, dev, 0);
			CHECK(fmd_dc_host_sync(dev, 0) == FMD_DC_SYNC_OK, "host 0 not synced");
		}
		sent = commands_sent(ep);
		if (c) {
			answer_dcd_host_nt(ep, 2, &seed, 1);
			answer_rc(ep, 0x5608, CXLMI_RET_INTERNAL);
		}
		rc = dc_task_add(ctx, id, TAG_B, 256, &task);
		json_decref(task);
		task = NULL;
		if (c == 0)
			CHECK(rc == -EALREADY && commands_sent(ep) == sent,
			      "D: an add of a tag the host is pending on: %d, %u sent", rc,
			      commands_sent(ep) - sent);
		else
			CHECK(rc == -EAGAIN && commands_sent(ep) - sent == 3 &&
			      last_opcode(ep) == 0x5608 && !ctx->tasks,
			      "%c: an add of a tag whose pending state is not known: %d, "
			      "%u sent, last %04xh", 'D' + c, rc, commands_sent(ep) - sent,
			      last_opcode(ep));
		if (c) {
			sent = commands_sent(ep);
			answer_dcd_host_nt(ep, 2, &seed, 1);
			answer_dc_tags(ep, 105, 2, 0x03, pend_b, 2);
			rc = dc_task_add(ctx, id, TAG_B, 256, &task);
			json_decref(task);
			CHECK(rc == -EALREADY && commands_sent(ep) - sent == 3 &&
			      last_opcode(ep) == 0x5608,
			      "%c, then the tag list read with host 0 pending: %d, %u sent",
			      'D' + c, rc, commands_sent(ep) - sent);
		}
		fmd_ctx_free(ctx);
	}

	/*
	 * No evidence to wait for: an add of no tag (all zeros) with 5608h
	 * failing, and an add on a device that answers 5608h Unsupported,
	 * end on the delta. A release is judged while the tag list fails.
	 */
	for (int c = 0; c < 3; c++) {
		struct fmd_ctx *ctx = new_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct fmd_component *dev = hw_dcd(ctx, ep, 0x3c0 + c, 0x00);
		static const char *rel =
			"{\"Policy\": \"TagBased\", \"ForcedRemoval\": false, "
			"\"SanitizeOnRelease\": false, \"Length\": 256, "
			"\"Tag\": \"6f1a2c3e-0000-4000-8000-000000000001\"}";
		char id[FMD_MAX_ID_LEN];
		const char *msg = NULL;
		json_t *task = NULL, *t;
		char tid[FMD_TASK_ID_LEN] = "";
		int rc, monitor = 0;

		if (!dev) {
			fmd_ctx_free(ctx);
			continue;
		}
		device_id(id, sizeof(id), 0x3c0 + c);
		if (c == 2) {
			answer_rc(ep, 0x5605, CXLMI_RET_SUCCESS);
			answer_dcd_host(ep, 2, &seed, 1, pend_b, 2);
			rc = fmd_redfish_action_dc_release(ctx, id, id, "0", rel, strlen(rel),
							   &msg, &task);
		} else {
			answer_rc(ep, 0x5604, CXLMI_RET_SUCCESS);
			if (c == 0)
				answer_dcd_host(ep, 2, &seed, 1, pend_b, 2);
			else
				answer_dcd_host(ep, 2, &seed, 1, NULL, -1);
			rc = dc_task_add(ctx, id, c == 0 ? "00000000-0000-0000-0000-000000000000" :
					 TAG_B, 256, &task);
		}
		dc_task_id(task, tid);
		json_decref(task);
		if (c == 2)
			answer_dcd_host_nt(ep, 3, NULL, 0);
		else
			answer_dcd_host_nt(ep, 3, c == 0 ? with_zero : with_b, 2);
		answer_rc(ep, 0x5608, c == 1 ? CXLMI_RET_UNSUPPORTED : CXLMI_RET_INTERNAL);
		fmd_dcd_retry_stale(ctx);
		fmd_dc_tasks_poll(ctx);
		t = dc_task_now(ctx, tid, &monitor);
		CHECK(rc == FMD_OP_STARTED && !strcmp(dc_task_state(t), "Completed"),
		      "%s: %d, %s, monitor %d, \"%s\"",
		      c == 0 ? "an add of no tag, the tag list failing" :
		      c == 1 ? "an add, 5608h Unsupported" :
		      "a release, the tag list failing", rc, dc_task_state(t), monitor,
		      dc_task_msg(t));
		json_decref(t);
		fmd_ctx_free(ctx);
	}
	report("an unread Pending Reference Bitmap is not \"not pending\"", before);
}

/*
 * The review's reproduction (F06): Initiate Dynamic Capacity Add (5604h)
 * "shall complete when the device initiates the Add Capacity procedure"
 * (CXL r4.0 Section 7.6.7.6.5), and Release (5605h) "when the device
 * initiates the Remove Capacity procedure" (Section 7.6.7.6.6). An add the
 * device answered Success for, whose 5601h read after it failed, was -EIO,
 * "Initiate Dynamic Capacity Add failed" and 500; a 5601h answered Retry
 * Required, a 5603h that failed, and a 5605h likewise. A client told so
 * may send a Free add again, and get a second one. Now each is
 * FMD_DC_ACCEPTED_STALE with a message that says the request was accepted
 * and is not to be sent again, one command sent, and the host stale and
 * read again on the next tick. A 5603h whose generation keeps changing is
 * not 503 either. The same for an extent DELETE, a MemoryRegion PATCH
 * (5602h) and CXLReferenceDCMemory (5606h). A device that refuses is
 * still a failure.
 */
static int dc_accepted_case(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
			    const char *id, int kind,
			    unsigned int *cmds, const char **msg, json_t **task)
{
	static const char *add =
		"{\"Policy\": \"Free\", \"RegionNumber\": 0, \"Length\": 256, "
		"\"Tag\": \"6f1a2c3e-0000-4000-8000-0000000000aa\"}";
	static const char *rel =
		"{\"Policy\": \"TagBased\", \"ForcedRemoval\": false, "
		"\"SanitizeOnRelease\": false, \"Length\": 256, "
		"\"Tag\": \"6f1a2c3e-0000-4000-8000-0000000000aa\"}";
	static const char *patch = "{\"BlockSizeMiB\": 256}";
	static const char *ref =
		"{\"Tag\": \"6f1a2c3e-0000-4000-8000-0000000000aa\", \"FMReference\": true}";
	unsigned int sent = commands_sent(ep);
	int rc;

	*msg = NULL;
	*task = NULL;
	switch (kind) {
	case 0:
		rc = fmd_redfish_action_dc_add(ctx, id, id, "0", add, strlen(add), msg,
					       task);
		break;
	case 1:
		rc = fmd_redfish_action_dc_release(ctx, id, id, "0", rel, strlen(rel), msg,
						   task);
		break;
	case 2:
		rc = fmd_redfish_delete_dc_memory_extent(ctx, id, id, "ext_0_40000000", msg,
							 task);
		break;
	case 3:
		rc = fmd_redfish_patch_dc_memory_region(ctx, id, id, "0", "0", patch,
							strlen(patch), msg);
		break;
	default:
		rc = fmd_redfish_action_dc_reference(ctx, id, id, ref, strlen(ref), msg);
		break;
	}
	*cmds = commands_sent(ep) - sent;
	return rc;
}

/* refused by the device: still a failure, nothing marked */
static void dc_accepted_stale_refused(const struct dc_ext *e)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_component *dev = hw_dcd(ctx, ep, 0xf6, 0x08);
	char id[FMD_MAX_ID_LEN];
	const char *msg;
	unsigned int cmds;
	json_t *task;
	int rc;

	if (dev) {
		device_id(id, sizeof(id), 0xf6);
		answer_rc(ep, 0x5604, CXLMI_RET_INTERNAL);
		rc = dc_accepted_case(ctx, ep, id, 0, &cmds, &msg, &task);
		CHECK(rc == -EIO && cmds == 1 && fmd_dc_host_sync(dev, 0) == FMD_DC_SYNC_OK,
		      "5604h Internal Error: %d, %u commands, host 0 %d", rc, cmds,
		      fmd_dc_host_sync(dev, 0));
		answer_rc(ep, 0x5604, CXLMI_RET_RETRY);
		rc = dc_accepted_case(ctx, ep, id, 0, &cmds, &msg, &task);
		CHECK(rc == -EAGAIN && msg && strstr(msg, "try again"),
		      "5604h Retry Required: %d", rc);

		/*
		 * not known: the outcome; a task follows it, and the
		 * host is read again (follow-up review item 6)
		 */
		answer(ep, 0x5604, (uint8_t[4]){ 0 }, 4);
		rc = dc_accepted_case(ctx, ep, id, 0, &cmds, &msg, &task);
		CHECK(rc == FMD_OP_STARTED && task && ctx->tasks &&
		      ctx->tasks->dc->unknown_send &&
		      strstr(ctx->tasks->message, "Outcome unknown") &&
		      cmds == 1 && fmd_dc_host_sync(dev, 0) == FMD_DC_SYNC_DIRTY,
		      "5604h with a response that cannot be read: %d, %u commands, "
		      "host 0 %d", rc, cmds, fmd_dc_host_sync(dev, 0));
		json_decref(task);
		task = NULL;
		/* the operator ends it */
		if (ctx->tasks)
			CHECK(fmd_redfish_task_monitor_delete(ctx, ctx->tasks->id) == 204 &&
			      !ctx->tasks, "the monitor DELETE");

		/* 5605h likewise */
		cxlmi_mock_clear_responses(ep);
		answer_dc_regions(ep, 1ULL << 30, 4, 1ULL << 30, 0x08);
		answer_dc_extents(ep, 1, 0, 1, &e[0], 1);
		answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
		fmd_dcd_retry_stale(ctx);
		answer(ep, 0x5605, (uint8_t[4]){ 0 }, 4);
		rc = dc_accepted_case(ctx, ep, id, 1, &cmds, &msg, &task);
		CHECK(rc == FMD_OP_STARTED && ctx->tasks &&
		      ctx->tasks->dc->unknown_send &&
		      cmds == 1 && fmd_dc_host_sync(dev, 0) == FMD_DC_SYNC_DIRTY,
		      "5605h with a response that cannot be read: %d, %u commands, "
		      "host 0 %d", rc, cmds, fmd_dc_host_sync(dev, 0));
		json_decref(task);
		task = NULL;

		/* 5606h: the tag list is read again */
		fmd_memdev_dcd(dev)->tags.unsupported = false;
		fmd_memdev_dcd(dev)->tags.known = true;
		answer(ep, 0x5606, (uint8_t[4]){ 0 }, 4);
		rc = dc_accepted_case(ctx, ep, id, 4, &cmds, &msg, &task);
		CHECK(rc == -EREMOTEIO && msg && strstr(msg, "Outcome unknown") &&
		      cmds == 1 && fmd_dc_tags_failed(&fmd_memdev_dcd(dev)->tags),
		      "5606h with a response that cannot be read: %d, %u commands, "
		      "tags known %d", rc, cmds, fmd_memdev_dcd(dev)->tags.known);
	}
	fmd_ctx_free(ctx);
}

/*
 * 5602h: every host is read again, on an MLD whose hosts were current. A
 * reply shorter than the 16 bytes of Table 7-69 is read, as libcxlmi
 * reads any of up to 16: the command was carried out, and as nothing
 * answers the read after it, its state is stale until each host is read
 * again.
 */
static void dc_accepted_stale_5602h(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = dc_retry_dev(ctx, &ep, 0xfb, NULL, 0);
	int rc;

	if (dev) {
		answer(ep, 0x5602, (uint8_t[4]){ 0 }, 4);
		rc = fmd_dc_set_region_config(ctx, dev, fmd_dc_find_region(dev, 1, 1),
					      1ULL << 28, false);
		CHECK(rc == FMD_DC_ACCEPTED_STALE &&
		      fmd_dc_sync_behind(fmd_dc_host_sync(dev, 0)) &&
		      fmd_dc_sync_behind(fmd_dc_host_sync(dev, 1)),
		      "5602h with a short response: %d, hosts %d %d", rc,
		      fmd_dc_host_sync(dev, 0), fmd_dc_host_sync(dev, 1));
	}
	fmd_ctx_free(ctx);
}

static void test_dc_accepted_stale(void)
{
	static const struct {
		const char *what;
		int kind;		/* 0 add, 1 release, 2 DELETE, 3 PATCH, 4 reference */
		uint16_t op;
		int read;		/* 0: 5601h fails, 1: Retry Required, 2: 5603h fails,
					 * 3: 5603h generation churn, 4: 5608h fails */
		unsigned int cmds;
	} cases[] = {
		{ "5604h, 5601h Internal Error", 0, 0x5604, 0, 3 },
		{ "5604h, 5601h Retry Required", 0, 0x5604, 1, 3 },
		{ "5604h, 5603h Internal Error", 0, 0x5604, 2, 4 },
		{ "5604h, 5603h list keeps changing", 0, 0x5604, 3, 11 },
		{ "5604h, 5608h Internal Error", 0, 0x5604, 4, 4 },
		{ "5605h, 5601h Internal Error", 1, 0x5605, 0, 3 },
		{ "DELETE extent, 5601h Internal Error", 2, 0x5605, 0, 3 },
		{ "PATCH region, 5601h Internal Error", 3, 0x5602, 0, 3 },
		{ "5606h, 5608h Internal Error", 4, 0x5606, 4, 2 },
	};
	struct dc_ext e[2] = {
		{ 1ULL << 30, 1ULL << 28, dc_tag, 0 },
		{ (1ULL << 30) + (1ULL << 28), 1ULL << 28, dc_tag, 0 },
	};
	int before = failures;

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct fmd_ctx *ctx = new_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct fmd_component *dev = hw_dcd(ctx, ep, 0xf6, 0x08);
		char id[FMD_MAX_ID_LEN];
		const char *msg;
		unsigned int cmds;
		json_t *j, *task;
		int rc;

		if (!dev) {
			fmd_ctx_free(ctx);
			continue;
		}
		device_id(id, sizeof(id), 0xf6);
		if (cases[i].kind == 3)		/* 5602h is refused while it has one */
			fmd_topology_remove(&ctx->topology,
					    &fmd_dc_find_extent(dev, 0, 1ULL << 30)->base);
		if (cases[i].read == 4) {	/* a device with a tag list */
			fmd_memdev_dcd(dev)->tags.unsupported = false;
			fmd_memdev_dcd(dev)->tags.known = true;
		}

		answer_rc(ep, cases[i].op, CXLMI_RET_SUCCESS);
		switch (cases[i].read) {
		case 0:
			answer_rc(ep, 0x5601, CXLMI_RET_INTERNAL);
			break;
		case 1:
			answer_rc(ep, 0x5601, CXLMI_RET_RETRY);
			break;
		case 2:
			answer_dc_regions(ep, 1ULL << 30, 4, 1ULL << 30, 0x08);
			answer_rc(ep, 0x5603, CXLMI_RET_INTERNAL);
			break;
		case 3:
			answer_dc_regions(ep, 1ULL << 30, 4, 1ULL << 30, 0x08);
			for (int k = 0; k < 5; k++) {
				answer_dc_extents(ep, 10 + 2 * k, 0, 2, &e[0], 1);
				answer_dc_extents(ep, 11 + 2 * k, 1, 2, &e[1], 1);
			}
			break;
		default:
			if (cases[i].kind != 4) {	/* the host is read, the tag list not */
				answer_dc_regions(ep, 1ULL << 30, 4, 1ULL << 30, 0x08);
				answer_dc_extents(ep, 1, 0, 1, &e[0], 1);
			}
			break;
		}
		answer_rc(ep, 0x5608, cases[i].read == 4 ? CXLMI_RET_INTERNAL :
			  CXLMI_RET_UNSUPPORTED);

		rc = dc_accepted_case(ctx, ep, id, cases[i].kind, &cmds, &msg, &task);
		if (cases[i].kind <= 2) {
			/* a Task, Running, whose message says the read failed */
			const char *m = json_string_value(json_object_get(json_array_get(
				json_object_get(task, "Messages"), 0), "Message"));

			CHECK(rc == FMD_OP_STARTED && task &&
			      !strcmp(json_string_value(json_object_get(task, "TaskState")),
				      "Running") &&
			      m && strstr(m, "accepted") && strstr(m, "could not be read") &&
			      cmds == cases[i].cmds,
			      "%s: %d \"%s\", %u commands", cases[i].what, rc, m ? m : "",
			      cmds);
		} else {
			CHECK(rc == FMD_DC_ACCEPTED_STALE && msg && strstr(msg, "accepted") &&
			      strstr(msg, "Do not send") && cmds == cases[i].cmds,
			      "%s: %d \"%s\", %u commands", cases[i].what, rc,
			      msg ? msg : "", cmds);
		}
		json_decref(task);
		if (cases[i].read == 4) {
			CHECK(fmd_dc_tags_failed(&fmd_memdev_dcd(dev)->tags),
			      "%s: the tag list is not marked unknown", cases[i].what);
		} else {
			CHECK(fmd_dc_host_sync(dev, 0) == FMD_DC_SYNC_STALE,
			      "%s: host 0 %d", cases[i].what, fmd_dc_host_sync(dev, 0));
		}
		if (cases[i].kind == 0) {
			j = fmd_redfish_dc_memory_extent(ctx, id, id, "ext_0_40000000");
			CHECK(j && json_string_value(json_object_get(json_object_get(j, "Status"),
								     "Health")) &&
			      !strcmp(json_string_value(json_object_get(
					json_object_get(j, "Status"), "Health")), "Warning"),
			      "%s: the extent is not Warning", cases[i].what);
			json_decref(j);
		}

		/* the next tick reads it, and it is current again */
		cxlmi_mock_clear_responses(ep);
		answer_dc_regions(ep, 1ULL << 30, 4, 1ULL << 30, 0x08);
		answer_dc_extents(ep, 1, 0, 1, &e[0], 1);
		answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
		CHECK(fmd_dcd_retry_stale(ctx) == 1 && fmd_dc_host_sync(dev, 0) == FMD_DC_SYNC_OK &&
		      !fmd_dc_tags_failed(&fmd_memdev_dcd(dev)->tags),
		      "%s: not read again on the next tick", cases[i].what);
		fmd_ctx_free(ctx);
	}

	dc_accepted_stale_refused(e);
	dc_accepted_stale_5602h();
	report("a DC request the device accepted is not reported as a failure", before);
}

/*
 * One page of Get Host DC Region Configuration (5601h, Tables 7-67 and
 * 8-347): Number of Available Regions @num, @n regions from @start on,
 * region N at (N + 1) GiB, 4 x 256 MB decoded, 1 GiB long in 256 MB
 * blocks, with Attributes1 @flags.
 */
static void answer_regions_page(struct cxlmi_endpoint *ep, int num, int start,
				int n, uint8_t flags)
{
	uint8_t pl[0x04 + 2 * 0x28 + 0x10] = { 0 };
	uint8_t *tail = pl + 0x04 + n * 0x28;

	pl[0x02] = num;				/* Number of Available Regions */
	pl[0x03] = n;				/* Number of Regions Returned */
	for (int i = 0; i < n; i++) {
		uint8_t *r = pl + 0x04 + i * 0x28;

		put64(r + 0x00, (uint64_t)(start + i + 1) << 30);
		put64(r + 0x08, 4);
		put64(r + 0x10, 1ULL << 30);
		put64(r + 0x18, 1ULL << 28);
		r[0x20] = flags;
	}
	put16(tail + 0x00, 64);
	put16(tail + 0x04, 63);
	put16(tail + 0x08, 16);
	put16(tail + 0x0c, 15);
	answer(ep, 0x5601, pl, 0x04 + n * 0x28 + 0x10);
}

static int host_region_count(struct fmd_component *dev, int host)
{
	struct fmd_component *owner = fmd_dc_host_component(dev, host), *c;
	int n = 0;

	for (c = owner ? owner->first_child : NULL; c; c = c->next_sibling)
		n += c->type == FMD_COMPONENT_DC_REGION;
	return n;
}

static bool region_health_is(struct fmd_ctx *ctx, const char *id, const char *region,
			     const char *health)
{
	json_t *j = fmd_redfish_dc_memory_region(ctx, id, id, "1", region);
	const char *h = j ? json_string_value(json_object_get(
				json_object_get(j, "Status"), "Health")) : NULL;
	bool ok = h && !strcmp(h, health);

	json_decref(j);
	return ok;
}

/*
 * 5601h is read a page at a time (Starting Region Index, Region Count,
 * Number of Available Regions: Table 7-66 and 7-67). The review's
 * reproduction (F07): host 1 has regions 0 and 1 and an extent in region
 * 1; a read whose page 1 says region 0 of 2 and whose page 2 fails left
 * region 0 alone, so GET of region 1 was 404 and the extent linked to it.
 * Now the table changes only once every page has been read: a failed page
 * leaves both regions and the host's counters, the host stale and its
 * regions Warning. A complete read keeps the region components it updates.
 * A region gone takes no extent's link with it, even when the extent
 * list then cannot be read.
 */
static void test_dc_region_pages_staged(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xf8, 2);
	struct dc_ext e = { 2ULL << 30, 1ULL << 28, dc_tag, 0 };	/* in region 1 */
	struct fmd_dc_region *r0, *r1;
	struct fmd_dc_extent *x;
	struct fmd_ld *ld;
	char id[FMD_MAX_ID_LEN];
	json_t *j;
	int before = failures, rc;

	if (!dev)
		goto out;
	device_id(id, sizeof(id), 0xf8);
	ld = fmd_to_ld(fmd_dc_host_component(dev, 1));

	answer_regions_page(ep, 2, 0, 2, 0x08);
	answer_dc_extents(ep, 1, 0, 1, &e, 1);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	rc = fmd_dcd_refresh(ctx, dev, 1);
	r0 = fmd_dc_find_region(dev, 1, 0);
	r1 = fmd_dc_find_region(dev, 1, 1);
	x = fmd_dc_find_extent(dev, 1, e.dpa);
	CHECK(rc == 0 && r0 && r1 && x && x->region_id == 1 &&
	      region_health_is(ctx, id, "1", "OK"),
	      "a complete read: %d, regions %p %p, extent region %d", rc,
	      (void *)r0, (void *)r1, x ? x->region_id : -1);

	/* one region a page, Shareable no more: the same components */
	cxlmi_mock_clear_responses(ep);
	answer_regions_page(ep, 2, 0, 1, 0x00);
	answer_regions_page(ep, 2, 1, 1, 0x00);
	answer_dc_extents(ep, 2, 0, 1, &e, 1);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	rc = fmd_dcd_refresh(ctx, dev, 1);
	CHECK(rc == 0 && fmd_dc_find_region(dev, 1, 0) == r0 &&
	      fmd_dc_find_region(dev, 1, 1) == r1 && host_region_count(dev, 1) == 2 &&
	      !(r1->flags & FMD_DC_REGION_SHAREABLE),
	      "a two-page read: %d, regions %p %p (were %p %p), %d of them", rc,
	      (void *)fmd_dc_find_region(dev, 1, 0), (void *)fmd_dc_find_region(dev, 1, 1),
	      (void *)r0, (void *)r1, host_region_count(dev, 1));

	/* page 1 says region 0 of 2, page 2 fails */
	ld->dc_extents_available = 7;
	cxlmi_mock_clear_responses(ep);
	answer_regions_page(ep, 2, 0, 1, 0x08);
	answer_rc(ep, 0x5601, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	rc = fmd_dcd_refresh(ctx, dev, 1);
	j = fmd_redfish_dc_memory_region(ctx, id, id, "1", "1");
	CHECK(rc && j && host_region_count(dev, 1) == 2 &&
	      fmd_dc_find_region(dev, 1, 0) == r0 && !(r0->flags & FMD_DC_REGION_SHAREABLE) &&
	      ld->dc_extents_available == 7 &&
	      fmd_dc_host_sync(dev, 1) == FMD_DC_SYNC_STALE,
	      "a failed page 2: %d, %d regions, GET region 1 %s, counter %u, sync %d",
	      rc, host_region_count(dev, 1), j ? "200" : "404",
	      ld->dc_extents_available, fmd_dc_host_sync(dev, 1));
	json_decref(j);
	CHECK(region_health_is(ctx, id, "0", "Warning") &&
	      region_health_is(ctx, id, "1", "Warning"),
	      "the regions of a stale host are not Warning");

	/* region 1 gone, and the extent list not read: no link to it */
	cxlmi_mock_clear_responses(ep);
	answer_regions_page(ep, 1, 0, 1, 0x08);
	answer_rc(ep, 0x5603, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	rc = fmd_dcd_refresh(ctx, dev, 1);
	x = fmd_dc_find_extent(dev, 1, e.dpa);
	CHECK(rc && host_region_count(dev, 1) == 1 && fmd_dc_find_region(dev, 1, 0) == r0 &&
	      x && x->region_id == FMD_DC_REGION_NONE && ld->dc_extents_available == 63,
	      "region 1 gone: %d, %d regions, extent region %d, counter %u", rc,
	      host_region_count(dev, 1), x ? x->region_id : -1, ld->dc_extents_available);
out:
	fmd_ctx_free(ctx);
	report("a DC region table changes only once every page is read", before);
}

/* @t as cxl-fmd serves it, "" for 0 */
static void date_time_str(time_t t, char *buf, size_t len)
{
	struct tm tm;

	buf[0] = '\0';
	if (!t)
		return;
	gmtime_r(&t, &tm);
	strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* Whether @obj's @name is the date-time @t, or absent for 0 */
static bool served_time_is(json_t *obj, const char *name, time_t t)
{
	const char *v = json_string_value(json_object_get(obj, name));
	char want[32];

	date_time_str(t, want, sizeof(want));
	return t ? v && !strcmp(v, want) : !json_object_get(obj, name);
}

/* Oem/Cxl of a resource */
static json_t *oem_cxl(json_t *j)
{
	return json_object_get(json_object_get(j, "Oem"), "Cxl");
}

/*
 * What host 1 of @dev is served with: its LD's two times, region 0's and
 * its extent's, and the tag view's, each the stored one, or absent for 0.
 */
static bool dc_times_served(struct fmd_ctx *ctx, struct fmd_component *dev,
			    const char *id, time_t regions, time_t extents,
			    time_t tags)
{
	json_t *ld = fmd_redfish_cxl_logical_device(ctx, id, id, "1");
	json_t *region = fmd_redfish_dc_memory_region(ctx, id, id, "1", "0");
	json_t *ext = fmd_redfish_dc_memory_extent(ctx, id, id, "ext_1_80000000");
	json_t *view = fmd_redfish_dc_tags_oem(ctx, dev, id, id);
	json_t *ld_oem = oem_cxl(ld);
	bool ok;

	ok = ld && (regions || extents ? ld_oem != NULL : !json_object_get(ld, "Oem"));
	ok = ok && served_time_is(ld_oem, "DynamicCapacityRegionsLastRefreshed", regions) &&
	     served_time_is(ld_oem, "DynamicCapacityExtentsLastRefreshed", extents);
	ok = ok && (!region || served_time_is(oem_cxl(region), "LastRefreshed", regions));
	ok = ok && (!ext || served_time_is(oem_cxl(ext), "LastRefreshed", extents));
	/* the PCIeDevice's Oem */
	ok = ok && served_time_is(json_object_get(json_object_get(view, "Cxl"),
						  "DynamicCapacityTags"),
				  "LastRefreshed", tags);
	json_decref(ld);
	json_decref(region);
	json_decref(ext);
	json_decref(view);
	return ok;
}

/*
 * Review F07 claim 6: no time of the last good read was served. A host's
 * region table (5601h) and extent list (5603h), and the device's tag list
 * (5608h), each have the time their last read to the end completed, kept
 * by a read that fails: on the CXLLogicalDevice
 * (DynamicCapacityRegionsLastRefreshed, DynamicCapacityExtentsLastRefreshed),
 * the MemoryRegion and the MemoryExtent (LastRefreshed), and the tag view
 * (DynamicCapacityTags/LastRefreshed), absent until there is one.
 */
static void test_dc_last_refreshed(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev = hw_dcd_mld(ctx, &ep, 0xf9, 2);
	struct dc_ext e = { 2ULL << 30, 1ULL << 28, dc_tag, 0 };	/* in region 1 */
	struct dc_ext e2 = { (2ULL << 30) + (1ULL << 28), 1ULL << 28, dc_tag, 0 };
	struct dc_tag_row row = { dc_tag, false, { 1 }, 1, { 0 }, 0 };
	struct fmd_dcd_info *dcd;
	struct fmd_ld *ld;
	char id[FMD_MAX_ID_LEN];
	int before = failures, rc;
	time_t t0;

	if (!dev)
		goto out;
	device_id(id, sizeof(id), 0xf9);
	dcd = fmd_memdev_dcd(dev);
	ld = fmd_to_ld(fmd_dc_host_component(dev, 1));

	/* discovery's reads were not answered: nothing has been read */
	CHECK(!ld->dc_regions_read && !ld->dc_extents_read && !dcd->tags.read_at &&
	      dc_times_served(ctx, dev, id, 0, 0, 0),
	      "never read: %ld %ld %ld", (long)ld->dc_regions_read,
	      (long)ld->dc_extents_read, (long)dcd->tags.read_at);

	/* a complete read: now, in each view */
	t0 = time(NULL);
	answer_regions_page(ep, 2, 0, 2, 0x00);
	answer_dc_extents(ep, 1, 0, 1, &e, 1);
	answer_dc_tags(ep, 1, 1, 0x03, &row, 1);
	rc = fmd_dcd_refresh(ctx, dev, 1);
	CHECK(rc == 0 && ld->dc_regions_read >= t0 && ld->dc_extents_read >= t0 &&
	      dcd->tags.read_at >= t0 && dcd->tags.known &&
	      dc_times_served(ctx, dev, id, ld->dc_regions_read, ld->dc_extents_read,
			      dcd->tags.read_at),
	      "a complete read: %d, %ld %ld %ld (from %ld)", rc, (long)ld->dc_regions_read,
	      (long)ld->dc_extents_read, (long)dcd->tags.read_at, (long)t0);

	/* page 2 of the regions and the tag list fail: the times stay */
	ld->dc_regions_read = 1000;
	ld->dc_extents_read = 2000;
	dcd->tags.read_at = 3000;
	cxlmi_mock_clear_responses(ep);
	answer_regions_page(ep, 2, 0, 1, 0x00);
	answer_rc(ep, 0x5601, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5608, CXLMI_RET_INTERNAL);
	rc = fmd_dcd_refresh(ctx, dev, 1);
	CHECK(rc && ld->dc_regions_read == 1000 && ld->dc_extents_read == 2000 &&
	      dcd->tags.read_at == 3000 && !dcd->tags.known &&
	      dc_times_served(ctx, dev, id, 1000, 2000, 3000),
	      "a failed page 2: %d, %ld %ld %ld", rc, (long)ld->dc_regions_read,
	      (long)ld->dc_extents_read, (long)dcd->tags.read_at);

	/* the regions are read, the extents fail: only the regions' time */
	t0 = time(NULL);
	cxlmi_mock_clear_responses(ep);
	answer_regions_page(ep, 2, 0, 2, 0x00);
	answer_rc(ep, 0x5603, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5608, CXLMI_RET_INTERNAL);
	rc = fmd_dcd_refresh(ctx, dev, 1);
	CHECK(rc && ld->dc_regions_read >= t0 && ld->dc_extents_read == 2000 &&
	      dc_times_served(ctx, dev, id, ld->dc_regions_read, 2000, 3000),
	      "5603h failed: %d, %ld %ld", rc, (long)ld->dc_regions_read,
	      (long)ld->dc_extents_read);

	/* an extent list that keeps changing as it is read is not read */
	ld->dc_regions_read = 1000;
	cxlmi_mock_clear_responses(ep);
	answer_regions_page(ep, 2, 0, 2, 0x00);
	for (uint32_t i = 0; i <= 3; i++) {
		answer_dc_extents(ep, 10 + 2 * i, 0, 2, &e, 1);
		answer_dc_extents(ep, 11 + 2 * i, 1, 2, &e2, 1);
	}
	answer_rc(ep, 0x5608, CXLMI_RET_INTERNAL);
	rc = fmd_dcd_refresh(ctx, dev, 1);
	CHECK(rc && ld->dc_regions_read != 1000 && ld->dc_extents_read == 2000 &&
	      fmd_dc_host_sync(dev, 1) == FMD_DC_SYNC_STALE,
	      "a changing extent list: %d, %ld %ld", rc, (long)ld->dc_regions_read,
	      (long)ld->dc_extents_read);

	/* Unsupported: there is no list, nor a time */
	cxlmi_mock_clear_responses(ep);
	answer_regions_page(ep, 2, 0, 2, 0x00);
	answer_dc_extents(ep, 20, 0, 1, &e, 1);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	rc = fmd_dcd_refresh(ctx, dev, 1);
	CHECK(rc == 0 && ld->dc_extents_read >= t0 && !dcd->tags.read_at &&
	      dc_times_served(ctx, dev, id, ld->dc_regions_read, ld->dc_extents_read, 0),
	      "tags Unsupported: %d, %ld %ld", rc, (long)ld->dc_extents_read,
	      (long)dcd->tags.read_at);
out:
	fmd_ctx_free(ctx);
	report("the time of each DC read that completed is served", before);
}

/*
 * A device found on a re-scan with records in its logs already: those send
 * no notification until they have been emptied, so the re-scan reads them.
 */
static void test_rescan_reads_new_logs(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	char id[FMD_MAX_ID_LEN];
	struct fmd_component *sld;
	int before = failures;

	fmd_discover(ctx);
	ctx->config.event_poll_sec = 0;		/* no timer: notifications only */
	ctx->config.rescan_sec = 30;
	ctx->next_rescan_ms = 1;		/* due */

	ep = new_device(ctx);
	answer_identify(ep, 0xea, 0x03);
	answer_memdev_identify(ep, 64, 64, 0);
	answer_device_event(ep, general_media_event, 0x81, 0x00, 0, 0x00);
	answer_no_events(ep, false);
	for (int log = 1; log < 4; log++)
		answer_no_events(ep, false);
	fmd_events_poll(ctx, 0);

	device_id(id, sizeof(id), 0xea);
	sld = fmd_topology_find(&ctx->topology, id);
	CHECK(sld && log_count(sld) == 1,
	      "the logs of a device found on a re-scan were not read");

	fmd_ctx_free(ctx);
	report("a re-scan reads the logs of what it finds", before);
}

/*
 * The Command Effects Log of an SLD (Get Supported Logs, then Get Log of
 * the CEL, Table 8-253) with Identify Memory Device, Get Partition Info and
 * Set Partition Info, this one with Command Effect @effect, or without Set
 * Partition Info for @effect -1.
 */
static void answer_cel_set_partition(struct cxlmi_endpoint *ep, int effect)
{
	static const uint8_t cel_uuid[16] = {
		0x0d, 0xa9, 0xc0, 0xb5, 0xbf, 0x41, 0x4b, 0x78,
		0x8f, 0x79, 0x96, 0xb1, 0x62, 0x3b, 0x3f, 0x17
	};
	static const uint16_t ops[] = { 0x4000, 0x4100, 0x4200, 0x4101 };
	uint8_t logs[8 + 20] = { 0 }, cel[4 * 4] = { 0 };
	size_t n = effect < 0 ? 3 : 4;

	logs[0] = 1;					/* one log */
	memcpy(logs + 8, cel_uuid, 16);
	logs[8 + 16] = 4 * n;				/* its Log Size */
	for (size_t i = 0; i < n; i++) {
		cel[4 * i] = ops[i] & 0xff;
		cel[4 * i + 1] = ops[i] >> 8;
	}
	if (effect >= 0)
		put16(cel + 4 * 3 + 2, (uint16_t)effect);	/* Command Effect */
	answer(ep, 0x0400, logs, sizeof(logs));
	answer(ep, 0x0401, cel, 4 * n);
}

/* The Oem/Cxl/PendingPartition of @j, a MemoryChunk */
static json_t *pending_partition(json_t *j)
{
	return json_object_get(json_object_get(json_object_get(j, "Oem"), "Cxl"),
			       "PendingPartition");
}

/* Whether @pending has the ActivationResets @want, NULL for none */
static bool activation_resets_are(json_t *pending, const char *const *want)
{
	json_t *v = json_object_get(pending, "ActivationResets");
	size_t n = 0;

	if (!want)
		return pending && !v;
	while (want[n])
		n++;
	if (!json_is_array(v) || json_array_size(v) != n)
		return false;
	for (size_t i = 0; i < n; i++) {
		const char *s = json_string_value(json_array_get(v, i));

		if (!s || strcmp(s, want[i]))
			return false;
	}
	return true;
}

/*
 * Review F15 claim 4: a staged chunk said nothing of the reset it waits
 * for. Set Partition Info's change is "to become active on the next reset
 * (as specified in the command effects)" (Table 8-311): its Command Effect
 * in the CEL (Table 8-254) is read at discovery, and a staged chunk has
 * Oem/Cxl/PendingPartition, its Next Volatile Capacity in bytes and the
 * resets the effect names: Bit[0] Cold Reset, and Bits[10] Conventional
 * and [11] CXL Reset only when Bit[9], CEL[11:10] Valid, is set. A CEL
 * not read, or not listing 4101h, gives none. Then a record in the SLD's
 * event logs has its staged chunk looked at again, with no re-scan.
 */
static void test_staged_chunk_resets(void)
{
	static const char *const all[] = { "ColdReset", "ConventionalReset", "CXLReset", NULL };
	static const char *const cold[] = { "ColdReset", NULL };
	static const char *const cxl[] = { "CXLReset", NULL };
	static const char *const none[] = { NULL };
	static const struct {
		int effect;			/* -1: no 4101h; -2: no CEL */
		const char *const *want;
	} cases[] = {
		{ 0x0e07, all },	/* Section 8.2.10.9.2.2's: Bits[0] to [2], [9] to [11] */
		{ 0x0c01, cold },	/* Bits[10] and [11] with Bit[9] clear */
		{ 0x0a00, cxl },	/* Bit[11] with Bit[9] */
		{ 0x0c00, none },	/* none of them valid: an empty list */
		{ -1, NULL },
		{ -2, NULL },
	};
	static const char body[] =
		"{\"MemoryChunkSizeMiB\": 1024, \"AddressRangeType\": \"Volatile\"}";
	int before = failures;

	for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
		struct fmd_ctx *ctx = new_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct fmd_component *dom, *chunk;
		char id[FMD_MAX_ID_LEN], dom_id[FMD_MAX_ID_LEN + 16];
		char chunk_id[FMD_MAX_ID_LEN];
		struct fmd_sld *sld;
		json_t *rsp = NULL, *j;
		unsigned int sent;
		int rc;

		if (cases[c].effect != -2)
			answer_cel_set_partition(ep, cases[c].effect);
		sld = direct_sld_on(ctx, ep, 0x1120 + c, 64, 8, 16, 4, 24);
		CHECK(sld && sld->set_partition_effect.known ==
		      (cases[c].effect >= 0) &&
		      (cases[c].effect < 0 ||
		       sld->set_partition_effect.effect == cases[c].effect),
		      "effect %#x: known %d, %#x", cases[c].effect,
		      sld ? sld->set_partition_effect.known : -1,
		      sld ? sld->set_partition_effect.effect : 0);
		if (!sld)
			goto next;
		ctx->config.allow_mctp_restricted = true;
		snprintf(id, sizeof(id), "%s", sld->base.id);
		dom = fmd_first_child_type(&sld->base, FMD_COMPONENT_DOMAIN);
		chunk = dom ? fmd_first_child_type(dom, FMD_COMPONENT_CHUNK) : NULL;
		if (!dom || !chunk)
			goto next;
		snprintf(dom_id, sizeof(dom_id), "%s", dom->id);

		/* an active chunk has no Oem */
		j = fmd_redfish_memory_chunk(ctx, id, dom_id, chunk->id);
		CHECK(j && !json_object_get(j, "Oem"), "an active chunk has an Oem");
		json_decref(j);

		rc = fmd_redfish_delete_memory_chunk(ctx, id, dom_id, chunk->id);
		answer(ep, 0x4101, NULL, 0);
		rc = rc ? rc : fmd_redfish_post_memory_chunk(ctx, id, dom_id, body,
							     strlen(body), &rsp);
		/* 6 GiB active, and 1 GiB more: 7 GiB, Next Volatile 28 */
		CHECK(rc == 0 && json_integer_value(json_object_get(
				pending_partition(rsp), "NextVolatileCapacityBytes")) ==
		      (json_int_t)(28 * CXL_CAPACITY_UNIT) &&
		      activation_resets_are(pending_partition(rsp), cases[c].want),
		      "effect %#x: the POST: %d", cases[c].effect, rc);
		snprintf(chunk_id, sizeof(chunk_id), "%s",
			 rsp ? json_string_value(json_object_get(rsp, "Id")) : "");
		json_decref(rsp);
		j = fmd_redfish_memory_chunk(ctx, id, dom_id, chunk_id);
		CHECK(activation_resets_are(pending_partition(j), cases[c].want),
		      "effect %#x: the GET", cases[c].effect);
		json_decref(j);
		if (c)
			goto next;

		/*
		 * A record in a log of the SLD: the reset may have come, and
		 * its staged chunk is looked at again with no re-scan. With
		 * the change still pending it stays staged.
		 */
		cxlmi_mock_clear_responses(ep);
		answer_device_event(ep, general_media_event, 1, 0x00, 0, 0x00);
		for (int log = 0; log < 4; log++)
			answer_no_events(ep, false);
		answer_partition(ep, 24, 40, 28, 36);
		fmd_switch_events_poll(ctx);
		CHECK(last_opcode(ep) == 0x4100 &&
		      fmd_topology_find_chunk(&ctx->topology, chunk_id) &&
		      fmd_topology_find_chunk(&ctx->topology, chunk_id)->staged,
		      "a record with the change pending: last %04xh",
		      last_opcode(ep));

		/* empty logs: nothing more */
		cxlmi_mock_clear_responses(ep);
		for (int log = 0; log < 4; log++)
			answer_no_events(ep, false);
		answer_partition(ep, 28, 36, 0, 0);
		sent = commands_sent(ep);
		fmd_switch_events_poll(ctx);
		CHECK(commands_sent(ep) == sent + 4 && last_opcode(ep) == 0x0100 &&
		      fmd_topology_find_chunk(&ctx->topology, chunk_id)->staged,
		      "empty logs: %u sent, last %04xh",
		      commands_sent(ep) - sent, last_opcode(ep));

		/* an overflow, and the reset has come: Enabled, no Oem */
		cxlmi_mock_clear_responses(ep);
		answer_no_events(ep, true);
		for (int log = 1; log < 4; log++)
			answer_no_events(ep, false);
		answer_partition(ep, 28, 36, 0, 0);
		fmd_switch_events_poll(ctx);
		j = fmd_redfish_memory_chunk(ctx, id, dom_id, chunk_id);
		CHECK(last_opcode(ep) == 0x4100 &&
		      !fmd_topology_find_chunk(&ctx->topology, chunk_id)->staged &&
		      j && !json_object_get(j, "Oem"),
		      "an overflow, the reset come: last %04xh, staged %d",
		      last_opcode(ep),
		      fmd_topology_find_chunk(&ctx->topology, chunk_id)->staged);
		json_decref(j);
next:
		fmd_ctx_free(ctx);
	}
	report("a staged chunk says which reset it waits for, and is looked at "
	       "on an event", before);
}

/*
 * An Event Notification says only which logs have records; who sent it is
 * the MCTP address it came from. The logs read are those of the component
 * on that endpoint, and every component's for an address that is none of
 * cxl-fmd's endpoints.
 */
static void test_notification_route(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *sw = new_switch(ctx, 0x5013);
	struct cxlmi_endpoint *sld = new_device(ctx), *dcd = new_device(ctx);
	uint8_t info[0x54] = { 0 };
	unsigned int s0, d0, c0;
	int before = failures;

	answer_identify(sld, 0xeb, 0x03);
	answer_memdev_identify(sld, 64, 64, 0);
	answer_identify(dcd, 0xec, 0x03);
	answer_memdev_identify(dcd, 64, 64, 0);
	info[0x00] = 1;
	info[0x01] = 1;
	put16(info + 0x04, 0x07);
	put16(info + 0x08, 0x03);
	put64(info + 0x0c, 4);
	put64(info + 0x14, 1ULL << 28);
	answer(dcd, 0x5600, info, sizeof(info));
	fmd_discover(ctx);

	cxlmi_mock_set_mctp_addr(sw, 1, 10);
	cxlmi_mock_set_mctp_addr(sld, 1, 11);
	cxlmi_mock_set_mctp_addr(dcd, 1, 12);

#define SENT() do { s0 = commands_sent(sw); d0 = commands_sent(sld); \
		     c0 = commands_sent(dcd); } while (0)
#define READ(ep, n0) (commands_sent(ep) != (n0))

	/* from the SLD: its logs, no one else's */
	SENT();
	fmd_events_route(ctx, 1, 11, 0x0001);
	CHECK(READ(sld, d0) && !READ(sw, s0) && !READ(dcd, c0),
	      "from the SLD: SLD %d, switch %d, DCD %d", READ(sld, d0),
	      READ(sw, s0), READ(dcd, c0));

	/* from the switch: its logs alone */
	SENT();
	fmd_events_route(ctx, 1, 10, 0x0002);
	CHECK(READ(sw, s0) && !READ(sld, d0) && !READ(dcd, c0),
	      "from the switch: switch %d, SLD %d, DCD %d", READ(sw, s0),
	      READ(sld, d0), READ(dcd, c0));

	/*
	 * The Dynamic Capacity Event Log of the DCD: its alone. Its drain
	 * fails, the log unanswered: that is not a reason to read anyone's
	 * again, its own included.
	 */
	SENT();
	fmd_events_route(ctx, 1, 12, 0x0010);
	CHECK(READ(dcd, c0) && !READ(sw, s0) && !READ(sld, d0),
	      "DC log from the DCD: DCD %d, switch %d, SLD %d", READ(dcd, c0),
	      READ(sw, s0), READ(sld, d0));
	CHECK(commands_sent(dcd) - c0 == 1,
	      "%u commands to a DCD whose drain failed: it was read again",
	      commands_sent(dcd) - c0);

	/* the same address on another network is none of ours: everyone's */
	SENT();
	fmd_events_route(ctx, 2, 11, 0x0001);
	CHECK(READ(sw, s0) && READ(sld, d0) && READ(dcd, c0),
	      "from no endpoint of ours: switch %d, SLD %d, DCD %d",
	      READ(sw, s0), READ(sld, d0), READ(dcd, c0));

	/*
	 * An endpoint opened on MCTP_NET_ANY reports network 0, and its
	 * notifications come from whichever network the kernel chose.
	 */
	cxlmi_mock_set_mctp_addr(sld, 0, 11);
	SENT();
	fmd_events_route(ctx, 5, 11, 0x0001);
	CHECK(READ(sld, d0) && !READ(sw, s0) && !READ(dcd, c0),
	      "from an endpoint on any network: SLD %d, switch %d, DCD %d",
	      READ(sld, d0), READ(sw, s0), READ(dcd, c0));
	cxlmi_mock_set_mctp_addr(sld, 1, 11);

	/* the DC log from a device that is no DCD: every DCD's */
	SENT();
	fmd_events_route(ctx, 1, 11, 0x0010);
	CHECK(READ(dcd, c0), "a DC log notification read no DC log");
#undef SENT
#undef READ

	fmd_ctx_free(ctx);
	report("event notifications routed to their sender", before);
}

/*
 * An Event Notification is a request, received with its Tag Owner bit set
 * (MCTP_TAG_OWNER in smctp_tag). Its acknowledgement is a response to it:
 * to its sender, with that bit clear and the device's tag, or the kernel
 * sends a new request with a tag of its own.
 */
static void test_notification_ack(void)
{
	struct sockaddr_mctp from = {
		.smctp_family = AF_MCTP,
		.smctp_network = 3,
		.smctp_addr.s_addr = 42,
		.smctp_type = 0x08,
		.smctp_tag = MCTP_TAG_OWNER | 5,
	}, to;
	int before = failures;

	memset(&to, 0xff, sizeof(to));
	fmd_events_ack_addr(&from, &to);
	CHECK(to.smctp_tag == 5, "acknowledged with tag %#x, not as a response "
	      "with tag 5", to.smctp_tag);
	CHECK(to.smctp_family == AF_MCTP && to.smctp_network == 3 &&
	      to.smctp_addr.s_addr == 42 && to.smctp_type == 0x08,
	      "acknowledged to network %u EID %u type %#x", to.smctp_network,
	      to.smctp_addr.s_addr, to.smctp_type);

	report("event notifications acknowledged as responses", before);
}

/*
 * A Volatile chunk of an SLD with partitionable capacity moves its
 * partition with Set Partition Info (4101h), which "shall fail with an
 * Unsupported error if there is no partitionable capacity (i.e., Identify
 * Memory Device reports Partition Alignment as zero)" (Section
 * 8.2.10.9.2.2). On a device that has only Volatile Only capacity a
 * Volatile chunk is of that fixed capacity: its DELETE and POST send
 * nothing and are carried out, as they are in a mock (it was 400 to both,
 * so the chunk found at discovery could never be deleted). A partition a
 * partitionable device cannot be given is still the request's fault, 400,
 * and the chunk stays: deleting all of the volatile memory of a device
 * with 2 GiB of Volatile Only capacity would ask for less than that.
 */
static void test_chunk_delete_partition_refused(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	char id[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16], chunk[FMD_MAX_ID_LEN + 16];
	static const char body[] =
		"{\"MemoryChunkSizeMiB\": 1024, \"AddressRangeType\": \"Volatile\"}";
	struct fmd_sld *sld;
	json_t *rsp = NULL;
	unsigned int sent;
	int before = failures, rc;

	/* 16 GiB, all of it Volatile Only, Partition Alignment 0 */
	answer_identify(ep, 0xed, 0x03);
	answer_memdev_identify(ep, 64, 64, 0);
	fmd_discover(ctx);
	device_id(id, sizeof(id), 0xed);
	snprintf(dom, sizeof(dom), "%.50s_domain0", id);
	snprintf(chunk, sizeof(chunk), "%.50s_chunk0", id);
	CHECK(fmd_topology_find_chunk(&ctx->topology, chunk), "no chunk %s", chunk);

	sent = commands_sent(ep);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, chunk);
	CHECK(rc == 0 && commands_sent(ep) == sent,
	      "delete of a Volatile Only chunk: %d, %u commands sent", rc,
	      commands_sent(ep) - sent);
	CHECK(!fmd_topology_find_chunk(&ctx->topology, chunk), "the chunk stayed");

	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &rsp);
	CHECK(rc == 0 && commands_sent(ep) == sent,
	      "Volatile chunk of Volatile Only capacity: %d, %u commands sent",
	      rc, commands_sent(ep) - sent);
	CHECK(rsp && json_is_string(json_object_get(rsp, "AddressRangeType")) &&
	      !strcmp(json_string_value(json_object_get(rsp, "AddressRangeType")),
		      "Volatile"), "the new chunk is not Volatile");
	json_decref(rsp);
	fmd_ctx_free(ctx);

	/*
	 * 16 GiB, 2 GiB Volatile Only, 14 GiB partitionable in steps of 2 GiB,
	 * all of it volatile now: its one chunk is Volatile.
	 */
	ctx = new_ctx();
	ctx->config.allow_mctp_restricted = true;
	sld = direct_sld(ctx, &ep, 0xee, 64, 8, 0, 8, 64);
	CHECK(sld, "no partitionable SLD");
	if (sld) {
		snprintf(id, sizeof(id), "%s", sld->base.id);
		snprintf(dom, sizeof(dom), "%.50s_domain0", id);
		snprintf(chunk, sizeof(chunk), "%.50s_chunk0", id);
		sent = commands_sent(ep);
		rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, chunk);
		CHECK(rc == -4 && commands_sent(ep) == sent,
		      "delete: %d, %u commands sent, not a refused partition", rc,
		      commands_sent(ep) - sent);
		CHECK(fmd_topology_find_chunk(&ctx->topology, chunk),
		      "the chunk went although its partition could not");
	}
	fmd_ctx_free(ctx);
	report("a chunk whose partition cannot be moved", before);
}

/* ---- Follow-up review item 5: staged SLD partitions ---- */

#define SLD_VOL_CHUNK "{\"MemoryChunkSizeMiB\": 1024, \"AddressRangeType\": \"Volatile\"}"

/* POST a 1 GiB Volatile chunk to @dom of @id; its Id in @out */
static int sld_vol_post(struct fmd_ctx *ctx, const char *id, const char *dom,
			char *out, size_t n)
{
	json_t *rsp = NULL;
	int rc = fmd_redfish_post_memory_chunk(ctx, id, dom, SLD_VOL_CHUNK,
					       strlen(SLD_VOL_CHUNK), &rsp);

	snprintf(out, n, "%s", rsp ? json_string_value(json_object_get(rsp, "Id")) : "");
	json_decref(rsp);
	return rc;
}

/*
 * A directly attached SLD of 16 GiB (64 units of 256 MB), all of it
 * partitionable in steps of 1 GiB, with 4 GiB (16) volatile now, on which
 * Set Partition Info may be sent. The chunk found at discovery (of no one
 * type) is deleted, which sends nothing. Its ID in @id, its domain's in
 * @dom.
 */
static struct fmd_sld *sld_partitionable(struct fmd_ctx *ctx, struct cxlmi_endpoint **ep,
					 uint64_t serial, char *id, char *dom)
{
	struct fmd_sld *sld = direct_sld(ctx, ep, serial, 64, 0, 0, 4, 16);
	struct fmd_component *d, *c;
	unsigned int sent;
	int rc;

	ctx->config.allow_mctp_restricted = true;
	if (!sld)
		return NULL;
	snprintf(id, FMD_MAX_ID_LEN, "%s", sld->base.id);
	d = fmd_first_child_type(&sld->base, FMD_COMPONENT_DOMAIN);
	c = d ? fmd_first_child_type(d, FMD_COMPONENT_CHUNK) : NULL;
	if (!d || !c)
		return NULL;
	snprintf(dom, FMD_MAX_ID_LEN + 16, "%s", d->id);
	sent = commands_sent(*ep);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, c->id);
	if (rc || commands_sent(*ep) != sent)
		return NULL;
	return sld;
}

/* A chunk of @sld made active: POSTed, then a reset to @active units */
static struct fmd_mem_chunk *sld_active_chunk(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
					      const char *id, const char *dom,
					      uint64_t active, char *out, size_t n)
{
	struct fmd_mem_chunk *c;

	answer(ep, 0x4101, NULL, 0);
	if (sld_vol_post(ctx, id, dom, out, n))
		return NULL;
	answer_partition(ep, active, 64 - active, 0, 0);
	fmd_rescan(ctx);
	c = fmd_topology_find_chunk(&ctx->topology, out);
	return c && !c->staged ? c : NULL;
}

/* The Volatile Capacity of the last 4101h sent to @ep, -1 if it was not one */
static int64_t last_volatile_capacity(struct cxlmi_endpoint *ep)
{
	uint8_t pl[16] = { 0 };
	uint16_t op = 0;

	if (last_payload(ep, &op, pl, sizeof(pl)) < 9 || op != 0x4101)
		return -1;
	return (int64_t)get64(pl);
}

/*
 * Follow-up review item 5 (a): each staged chunk keeps the Next Volatile
 * Capacity it was staged with, an absolute total, and a DELETE of a chunk
 * staged before it left it waiting for more than the device would have.
 * With 4 GiB active and A and B of 1 GiB staged (20 and 24, in units of
 * 256 MB), a DELETE of A stages 20: the reset makes 5 GiB active, exactly
 * the plan, and B, still waiting for 24, was removed. A DELETE lowers what
 * the chunks staged after it wait for; one of an active chunk lowers what
 * every staged chunk waits for.
 */
static void test_sld_staged_delete(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	char id[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16], a[64], b[64];
	struct fmd_sld *sld = sld_partitionable(ctx, &ep, 0x5a01, id, dom);
	struct fmd_mem_chunk *ca, *cb;
	int before = failures, rc;
	json_t *j;

	CHECK(sld, "no SLD");
	if (!sld)
		goto out;
	answer(ep, 0x4101, NULL, 0);
	rc = sld_vol_post(ctx, id, dom, a, sizeof(a));
	CHECK(rc == 0 && last_volatile_capacity(ep) == 20, "POST A: %d", rc);
	answer(ep, 0x4101, NULL, 0);
	rc = sld_vol_post(ctx, id, dom, b, sizeof(b));
	CHECK(rc == 0 && last_volatile_capacity(ep) == 24, "POST B: %d", rc);

	answer(ep, 0x4101, NULL, 0);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, a);
	ca = fmd_topology_find_chunk(&ctx->topology, a);
	cb = fmd_topology_find_chunk(&ctx->topology, b);
	CHECK(rc == 0 && last_volatile_capacity(ep) == 20 && !ca && cb &&
	      cb->staged && cb->staged_vmem == 20,
	      "DELETE A: %d, A %s, B waits for %" PRIu64, rc, ca ? "kept" : "gone",
	      cb ? cb->staged_vmem : 0);
	j = fmd_redfish_memory_chunk(ctx, id, dom, b);
	CHECK(json_integer_value(json_object_get(pending_partition(j),
						 "NextVolatileCapacityBytes")) == 20LL << 28 &&
	      json_is_false(json_object_get(pending_partition(j), "Removal")),
	      "B served waiting for %" JSON_INTEGER_FORMAT,
	      json_integer_value(json_object_get(pending_partition(j),
						 "NextVolatileCapacityBytes")));
	json_decref(j);

	/* the reset makes the revised plan active: B is */
	answer_partition(ep, 20, 44, 0, 0);
	fmd_rescan(ctx);
	cb = fmd_topology_find_chunk(&ctx->topology, b);
	CHECK(cb && !cb->staged, "after the reset B is %s",
	      cb ? "still staged" : "removed");
	fmd_ctx_free(ctx);

	/* an active chunk deleted after another was staged */
	ctx = new_ctx();
	sld = sld_partitionable(ctx, &ep, 0x5a02, id, dom);
	ca = sld ? sld_active_chunk(ctx, ep, id, dom, 20, a, sizeof(a)) : NULL;
	CHECK(ca, "no active chunk");
	if (!ca)
		goto out;
	answer(ep, 0x4101, NULL, 0);
	rc = sld_vol_post(ctx, id, dom, b, sizeof(b));
	CHECK(rc == 0 && last_volatile_capacity(ep) == 24, "POST B: %d", rc);
	answer(ep, 0x4101, NULL, 0);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, a);
	cb = fmd_topology_find_chunk(&ctx->topology, b);
	CHECK(rc == 0 && last_volatile_capacity(ep) == 20 && cb && cb->staged_vmem == 20,
	      "DELETE of active A: %d, B waits for %" PRIu64, rc, cb ? cb->staged_vmem : 0);
	answer_partition(ep, 20, 44, 0, 0);
	fmd_rescan(ctx);
	cb = fmd_topology_find_chunk(&ctx->topology, b);
	CHECK(cb && !cb->staged && !fmd_topology_find_chunk(&ctx->topology, a),
	      "after the reset: B %s, A %s", cb ? (cb->staged ? "staged" : "active") : "gone",
	      fmd_topology_find_chunk(&ctx->topology, a) ? "kept" : "gone");
out:
	fmd_ctx_free(ctx);
	report("a DELETE of a staged chunk moves those staged after it", before);
}

/*
 * A 4101h whose answer libcxlmi cannot read: 4101h has no output payload,
 * and the mock answers -1 for one with 4 bytes, after counting it sent,
 * as libcxlmi answers for a message not sent or not answered
 */
static void answer_4101_lost(struct cxlmi_endpoint *ep)
{
	uint8_t junk[4] = { 0 };

	answer(ep, 0x4101, junk, sizeof(junk));
}

/* how many chunks @dom of the topology of @ctx has */
static int domain_chunks(struct fmd_ctx *ctx, const char *dom)
{
	struct fmd_mem_domain *domain = fmd_topology_find_domain(&ctx->topology, dom);
	struct fmd_component *c;
	int n = 0;

	if (domain)
		fmd_for_each_child_type(&domain->base, c, FMD_COMPONENT_CHUNK)
			n++;
	return n;
}

/*
 * Follow-up review item 5 (b): a Set Partition Info whose answer is lost
 * was taken as failed, and the chunk POSTed removed, though "If cleared,
 * the change in partitioning shall become the "next" configuration"
 * (CXL r4.0 Table 8-311) whether or not the answer comes back. The
 * partition is read back: what it shows decides, and if it cannot be
 * read, the chunk is kept and the partition read before any chunk changes
 * it again.
 */
static void test_sld_partition_lost(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	char id[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16], a[64], b[64];
	struct fmd_sld *sld = sld_partitionable(ctx, &ep, 0x5b01, id, dom);
	struct fmd_component *c;
	struct fmd_mem_chunk *ca;
	unsigned int sent;
	int before = failures, rc;

	CHECK(sld, "no SLD");
	if (!sld)
		goto out;

	/* the read back shows it staged: 201, the chunk staged */
	answer_4101_lost(ep);
	answer_partition(ep, 16, 48, 20, 44);
	sent = commands_sent(ep);
	rc = sld_vol_post(ctx, id, dom, a, sizeof(a));
	ca = fmd_topology_find_chunk(&ctx->topology, a);
	CHECK(rc == 0 && commands_sent(ep) == sent + 2 && last_opcode(ep) == 0x4100 &&
	      ca && ca->staged && ca->staged_vmem == 20 && sld->partition.next_vmem == 20,
	      "read back staged: %d, %u sent, chunk %s", rc, commands_sent(ep) - sent,
	      ca ? (ca->staged ? "staged" : "active") : "gone");
	fmd_ctx_free(ctx);

	/* the read back shows nothing staged: not done, the chunk goes */
	ctx = new_ctx();
	sld = sld_partitionable(ctx, &ep, 0x5b02, id, dom);
	if (!sld)
		goto out;
	answer_4101_lost(ep);
	answer_partition(ep, 16, 48, 0, 0);
	rc = sld_vol_post(ctx, id, dom, a, sizeof(a));
	CHECK(rc == -5 && domain_chunks(ctx, dom) == 0 && !sld->partition_unknown,
	      "read back not staged: %d, %d chunks", rc, domain_chunks(ctx, dom));

	/* a refusal is not read back */
	answer_rc(ep, 0x4101, CXLMI_RET_BUSY);
	sent = commands_sent(ep);
	rc = sld_vol_post(ctx, id, dom, a, sizeof(a));
	CHECK(rc == -5 && commands_sent(ep) == sent + 1 && domain_chunks(ctx, dom) == 0,
	      "Busy: %d, %u sent", rc, commands_sent(ep) - sent);
	fmd_ctx_free(ctx);

	/*
	 * the read back fails: outcome unknown, the chunk kept staged, and
	 * no chunk changes the partition until a read shows it
	 */
	ctx = new_ctx();
	sld = sld_partitionable(ctx, &ep, 0x5b03, id, dom);
	if (!sld)
		goto out;
	answer_4101_lost(ep);
	answer_rc(ep, 0x4100, CXLMI_RET_INTERNAL);
	rc = sld_vol_post(ctx, id, dom, a, sizeof(a));
	/* a 500 has no Id: the domain's one chunk */
	c = fmd_first_child_type(&fmd_topology_find_domain(&ctx->topology, dom)->base,
				 FMD_COMPONENT_CHUNK);
	ca = c ? fmd_to_chunk(c) : NULL;
	CHECK(rc == -19 && ca && ca->staged && ca->staged_vmem == 20 &&
	      sld->partition_unknown,
	      "read back failed: %d, chunk %s, unknown %d", rc, ca ? "kept" : "gone",
	      sld->partition_unknown);
	if (ca) {
		answer_rc(ep, 0x4100, CXLMI_RET_INTERNAL);
		sent = commands_sent(ep);
		rc = sld_vol_post(ctx, id, dom, b, sizeof(b));
		CHECK(rc == -5 && commands_sent(ep) == sent + 1 && last_opcode(ep) == 0x4100 &&
		      domain_chunks(ctx, dom) == 1,
		      "POST while not known: %d, %u sent, last %04xh", rc,
		      commands_sent(ep) - sent, last_opcode(ep));
		/* the next re-scan reads it: staged after all */
		answer_partition(ep, 16, 48, 20, 44);
		sent = commands_sent(ep);
		fmd_rescan(ctx);
		CHECK(commands_sent(ep) == sent + 2 && last_opcode(ep) == 0x4100 &&
		      !sld->partition_unknown && ca->staged && sld->partition.next_vmem == 20,
		      "re-scan: %u sent, last %04xh, unknown %d", commands_sent(ep) - sent,
		      last_opcode(ep), sld->partition_unknown);
	}
	fmd_ctx_free(ctx);

	/*
	 * a DELETE of an active chunk whose 4101h answer is lost and cannot be
	 * read back: the chunk is kept as it was; the read that shows the
	 * decrease staged carries the DELETE out, and one sent again then
	 * sends nothing
	 */
	ctx = new_ctx();
	sld = sld_partitionable(ctx, &ep, 0x5b04, id, dom);
	ca = sld ? sld_active_chunk(ctx, ep, id, dom, 20, a, sizeof(a)) : NULL;
	CHECK(ca, "no active chunk");
	if (!ca)
		goto out;
	answer_4101_lost(ep);
	answer_rc(ep, 0x4100, CXLMI_RET_INTERNAL);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, a);
	CHECK(rc == -11 && ca == fmd_topology_find_chunk(&ctx->topology, a) &&
	      !ca->staged && sld->partition_unknown,
	      "DELETE, read back failed: %d, chunk %s", rc,
	      fmd_topology_find_chunk(&ctx->topology, a) ? "kept" : "gone");
	answer_partition(ep, 20, 44, 16, 48);
	fmd_rescan(ctx);
	CHECK(ca->staged && ca->removing && !sld->partition_unknown,
	      "after a read showing it staged: %s",
	      ca->removing ? "removing" : "as it was");
	sent = commands_sent(ep);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, a);
	CHECK(rc == 0 && commands_sent(ep) == sent, "DELETE again: %d, %u sent", rc,
	      commands_sent(ep) - sent);
	fmd_ctx_free(ctx);

	/* the same, and the read shows it was not carried out: as it was */
	ctx = new_ctx();
	sld = sld_partitionable(ctx, &ep, 0x5b05, id, dom);
	ca = sld ? sld_active_chunk(ctx, ep, id, dom, 20, a, sizeof(a)) : NULL;
	CHECK(ca, "no active chunk");
	if (!ca)
		goto out;
	answer_4101_lost(ep);
	answer_rc(ep, 0x4100, CXLMI_RET_INTERNAL);
	fmd_redfish_delete_memory_chunk(ctx, id, dom, a);
	answer_partition(ep, 20, 44, 0, 0);
	answer(ep, 0x4101, NULL, 0);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, a);
	ca = fmd_topology_find_chunk(&ctx->topology, a);
	CHECK(rc == 0 && last_volatile_capacity(ep) == 16 && ca && ca->removing,
	      "DELETE again after a read showing it not done: %d, %" PRId64, rc,
	      last_volatile_capacity(ep));
out:
	fmd_ctx_free(ctx);
	report("a Set Partition Info whose answer is lost is read back", before);
}

/*
 * Follow-up review item 5 (c-2): Get Partition Info was read again only
 * for an SLD with a staged chunk. A DELETE of an active Volatile chunk
 * stages a decrease, "the "next" configuration, to become active on the
 * next reset" (CXL r4.0 Table 8-311), with no staged chunk left: the
 * partition was never read again, and Memory served the Next Volatile
 * Capacity as staged after the reset had made it active. A change pending
 * as last read or set is read again, as a staged chunk is.
 */
static void test_sld_partition_pending(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	char id[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16], a[64];
	struct fmd_sld *sld = sld_partitionable(ctx, &ep, 0x5c01, id, dom);
	struct direct_chunks d = { .dev = sld ? &sld->base : NULL };
	char state[32], type[16], c[64];
	struct fmd_mem_domain *domain;
	struct fmd_mem_chunk *ca, *cc;
	unsigned int sent;
	int before = failures, rc;
	json_t *m, *j;

	CHECK(sld, "no SLD");
	if (!sld)
		goto out;
	domain = fmd_topology_find_domain(&ctx->topology, dom);

	/* a chunk staged, then made active by a reset: 5 GiB volatile */
	answer(ep, 0x4101, NULL, 0);
	rc = sld_vol_post(ctx, id, dom, a, sizeof(a));
	answer_partition(ep, 20, 44, 0, 0);
	fmd_rescan(ctx);
	ca = fmd_topology_find_chunk(&ctx->topology, a);
	CHECK(rc == 0 && ca && !ca->staged && sld->partition.active_vmem == 20,
	      "POST %d, chunk %s", rc, ca ? (ca->staged ? "staged" : "active") : "gone");

	/*
	 * its DELETE stages the decrease: 4 GiB volatile from the next reset.
	 * Active until then, the chunk is kept, removing: StandbyOffline, in
	 * no Connection, its range its own.
	 */
	answer(ep, 0x4101, NULL, 0);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, a);
	CHECK(rc == 0 && last_opcode(ep) == 0x4101 && sld->partition.next_vmem == 16,
	      "DELETE %d, %04xh, next %" PRIu64, rc, last_opcode(ep),
	      (uint64_t)sld->partition.next_vmem);
	ca = fmd_topology_find_chunk(&ctx->topology, a);
	CHECK(ca && ca->staged && ca->removing && ca->staged_vmem == 16 &&
	      domain->remaining == domain->capacity - (1024ULL << 20),
	      "deleted active chunk %s, %" PRIu64 " MiB remaining",
	      ca ? (ca->removing ? "removing" : "kept") : "gone", domain->remaining >> 20);
	chunk_state(ctx, id, dom, a, state, sizeof(state), type, sizeof(type));
	j = fmd_redfish_memory_chunk(ctx, id, dom, a);
	CHECK(!strcmp(state, "StandbyOffline") &&
	      json_is_true(json_object_get(pending_partition(j), "Removal")) &&
	      json_integer_value(json_object_get(pending_partition(j),
						 "NextVolatileCapacityBytes")) == 16LL << 28,
	      "removing chunk served %s", state);
	json_decref(j);
	fmd_conn_for_each(ctx, direct_conn_chunks, &d);
	CHECK(d.conns == 1 && d.chunks == 0, "%d direct Connections, %d chunks",
	      d.conns, d.chunks);

	/* a DELETE again sends nothing: the decrease is staged once */
	sent = commands_sent(ep);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, a);
	CHECK(rc == 0 && commands_sent(ep) == sent &&
	      fmd_topology_find_chunk(&ctx->topology, a),
	      "DELETE again: %d, %u sent", rc, commands_sent(ep) - sent);

	/* pending: the re-scan reads Get Health Info and Get Partition Info */
	answer_partition(ep, 20, 44, 16, 48);
	sent = commands_sent(ep);
	fmd_rescan(ctx);
	CHECK(commands_sent(ep) == sent + 2 && last_opcode(ep) == 0x4100 &&
	      fmd_topology_find_chunk(&ctx->topology, a),
	      "pending: %u sent, last %04xh", commands_sent(ep) - sent, last_opcode(ep));

	/* the reset has come: read again, and served as it is */
	cxlmi_mock_clear_responses(ep);
	answer_partition(ep, 16, 48, 0, 0);
	sent = commands_sent(ep);
	fmd_rescan(ctx);
	CHECK(commands_sent(ep) == sent + 2 && last_opcode(ep) == 0x4100 &&
	      sld->partition.active_vmem == 16 && !sld->partition.next_vmem,
	      "after the reset: %u sent, last %04xh, active %" PRIu64 " next %" PRIu64,
	      commands_sent(ep) - sent, last_opcode(ep),
	      (uint64_t)sld->partition.active_vmem, (uint64_t)sld->partition.next_vmem);
	CHECK(!fmd_topology_find_chunk(&ctx->topology, a) &&
	      domain->remaining == domain->capacity,
	      "after the reset the chunk is %s, %" PRIu64 " MiB remaining",
	      fmd_topology_find_chunk(&ctx->topology, a) ? "kept" : "gone",
	      domain->remaining >> 20);
	m = fmd_redfish_memory(ctx, id, id);
	CHECK(json_integer_value(json_object_get(m, "VolatileSizeLimitMiB")) == 4096 &&
	      !json_object_get(m, "CXL"),
	      "Memory: VolatileSizeLimitMiB %" JSON_INTEGER_FORMAT ", CXL %s",
	      json_integer_value(json_object_get(m, "VolatileSizeLimitMiB")),
	      json_object_get(m, "CXL") ? "served" : "absent");
	json_decref(m);

	/* nothing pending, nothing staged: Get Health Info alone, as before */
	sent = commands_sent(ep);
	fmd_rescan(ctx);
	CHECK(commands_sent(ep) == sent + 1 && last_opcode(ep) == 0x4200,
	      "nothing pending: %u sent, last %04xh", commands_sent(ep) - sent,
	      last_opcode(ep));

	/*
	 * Net zero: an active chunk deleted (16), another staged after it
	 * (20, as active is). With no change pending after the reset, the
	 * one goes and the other is active.
	 */
	ca = sld_active_chunk(ctx, ep, id, dom, 20, a, sizeof(a));
	CHECK(ca, "no active chunk");
	if (!ca)
		goto out;
	answer(ep, 0x4101, NULL, 0);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, a);
	answer(ep, 0x4101, NULL, 0);
	rc |= sld_vol_post(ctx, id, dom, c, sizeof(c));
	CHECK(rc == 0 && last_volatile_capacity(ep) == 20, "DELETE and POST: %d", rc);
	answer_partition(ep, 20, 44, 0, 0);
	fmd_rescan(ctx);
	cc = fmd_topology_find_chunk(&ctx->topology, c);
	CHECK(!fmd_topology_find_chunk(&ctx->topology, a) && cc && !cc->staged,
	      "net zero: the deleted one %s, the new one %s",
	      fmd_topology_find_chunk(&ctx->topology, a) ? "kept" : "gone",
	      cc ? (cc->staged ? "staged" : "active") : "gone");
out:
	fmd_ctx_free(ctx);
	report("an SLD's partition read again while a change is pending", before);
}

static void test_mailbox_events_are_the_hosts(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x500d);
	char sw_id[FMD_MAX_ID_LEN];
	struct fmd_switch *sw;
	int before = failures;
	unsigned int sent;

	fmd_discover(ctx);

	/* as if the scan of /dev/cxl had opened it */
	ctx->ioctl_eps = calloc(1, sizeof(*ctx->ioctl_eps));
	if (ctx->ioctl_eps)
		ctx->ioctl_eps[ctx->nioctl_eps++] = ep;
	CHECK(!fmd_endpoint_owns_events(ctx, ep), "a mailbox endpoint owns its events");

	/* nor are its notifications asked for: they are the host's too */
	device_id(sw_id, sizeof(sw_id), 0x500d);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	CHECK(sw, "no switch %s", sw_id);
	sent = commands_sent(ep);
	if (sw)
		fmd_switch_events_enable(ctx, sw);
	CHECK(commands_sent(ep) == sent,
	      "%u commands sent to ask for a mailbox switch's notifications",
	      commands_sent(ep) - sent);

	sent = commands_sent(ep);
	answer_event(ep, physical_switch_event, 0x21, (uint8_t[2]){ 4, 0 }, 2);
	fmd_switch_events_poll(ctx);
	CHECK(commands_sent(ep) == sent,
	      "%u commands sent to a switch whose logs are the host's",
	      commands_sent(ep) - sent);

	fmd_ctx_free(ctx);
	report("event logs behind the kernel's mailbox", before);
}

/*
 * A Fabric Port of a mock switch, "type": "fabric": Current Port
 * Configuration State 5h (Get Physical Port State, CXL r4.0 Table 7-21).
 * It is neither a USP nor a DSP, so the switch does not count it among
 * its DSPs, and it is one of the switch's physical ports: "Number of
 * Physical Ports: Total number of physical ports in the CXL switch,
 * including inactive/disabled ports" (Identify Switch Device, Table 7-18).
 * Connected Device Mode "is reserved for all values of Current
 * Port Configuration State except DSP", so it is 0h by default whatever
 * is on the port and with its link up, where a DSP with the same device
 * gets a mode, and it is not published; one the file gives is kept.
 */
static void test_mock_fabric_port(void)
{
	static const char topology[] =
		"{\"switches\": [{\"id\": \"sw_fab\", \"ports\": ["
		"{\"port_number\": 0, \"type\": \"upstream\", \"link_status\": \"up\"},"
		"{\"port_number\": 1, \"type\": \"downstream\", \"link_status\": \"up\","
		" \"conn_dev_type\": \"sld\"},"
		"{\"port_number\": 2, \"type\": \"fabric\", \"link_status\": \"up\","
		" \"conn_dev_type\": \"sld\"},"
		"{\"port_number\": 3, \"type\": \"fabric\", \"link_status\": \"up\","
		" \"conn_dev_type\": \"pbr\", \"conn_dev_cxl_ver\": 5}]}]}";
	char path[] = "/tmp/cxl-fmd-mock-XXXXXX";
	struct fmd_ctx *ctx = new_ctx();
	int before = failures, fd = mkstemp(path), rc;
	struct fmd_port *dsp, *fab, *pbr;
	struct fmd_switch *sw;
	json_t *j, *cxl;

	if (fd < 0 || write(fd, topology, strlen(topology)) !=
		      (ssize_t)strlen(topology)) {
		printf("FAIL  cannot write a mock topology\n");
		exit(1);
	}
	close(fd);
	/* as --mock has it: the context is a mock one, of that file */
	ctx->config.mock_topology_path = strdup(path);
	rc = ctx->config.mock_topology_path ? fmd_mock_load(ctx, path) : -1;
	unlink(path);
	CHECK(rc == 0, "the topology is not loaded: %d", rc);

	sw = fmd_topology_find_switch(&ctx->topology, "sw_fab");
	dsp = fmd_topology_find_port(&ctx->topology, "sw_fab", 1);
	fab = fmd_topology_find_port(&ctx->topology, "sw_fab", 2);
	pbr = fmd_topology_find_port(&ctx->topology, "sw_fab", 3);
	CHECK(sw && dsp && fab && pbr, "no switch sw_fab with ports 1 to 3");
	if (!sw || !dsp || !fab || !pbr)
		goto out;

	CHECK(sw->num_usps == 1 && sw->num_dsps == 1, "%d USP(s) and %d "
	      "DSP(s), not 1 and 1: a Fabric Port counted", sw->num_usps,
	      sw->num_dsps);
	/* every port of the switch, of whatever kind (Table 7-18) */
	CHECK(sw->sw_identify.num_physical_ports == 4, "Number of Physical "
	      "Ports %d, not the 4 ports the switch has",
	      sw->sw_identify.num_physical_ports);
	CHECK(dsp->state == FMD_PORT_DSP && fab->state == FMD_PORT_FABRIC &&
	      pbr->state == FMD_PORT_FABRIC, "port states %d, %d and %d",
	      dsp->state, fab->state, pbr->state);
	CHECK(fab->conn_dev_type == FMD_CONN_SLD &&
	      pbr->conn_dev_type == FMD_CONN_PBR,
	      "Connected Device Types %d and %d", fab->conn_dev_type,
	      pbr->conn_dev_type);
	CHECK(dsp->conn_dev_cxl_ver == 2 && fab->conn_dev_cxl_ver == 0 &&
	      pbr->conn_dev_cxl_ver == 5,
	      "Connected Device Mode %d of the DSP, %d of the Fabric Port by "
	      "default, %d of the one that gives 5",
	      dsp->conn_dev_cxl_ver, fab->conn_dev_cxl_ver,
	      pbr->conn_dev_cxl_ver);

	j = fmd_redfish_port(ctx, "CXL", "sw_fab", fab->base.id);
	cxl = json_object_get(j, "CXL");
	CHECK(cxl && !json_object_get(cxl, "ConnectedDeviceMode") &&
	      json_object_get(cxl, "ConnectedDeviceType"),
	      "the Fabric Port has a ConnectedDeviceMode, or no "
	      "ConnectedDeviceType");
	json_decref(j);
out:
	fmd_ctx_free(ctx);
	report("mock: a Fabric Port is no DSP, and has no Connected Device Mode",
	       before);
}

static void test_not_ready(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	int before = failures, rc;

	answer_rc(ep, 0x0001, CXLMI_RET_RETRY);

	rc = fmd_discover(ctx);
	CHECK(rc == 0, "fmd_discover: %d", rc);
	CHECK(ctx->topology.root->device_count == 0 &&
	      ctx->topology.root->switch_count == 0, "something was added");
	CHECK(commands_sent(ep) == 1, "%u commands sent", commands_sent(ep));

	fmd_ctx_free(ctx);
	report("device not ready", before);
}

/*
 * Get Virtual CXL Switch Info, Table 7-34. USP ID: "Physical Port ID of the
 * current VCS's Upstream Port, or the current VCS's fabric physical Port ID
 * of a Downstream ES VCS. Valid only when the VCS is enabled." A Downstream
 * ES VCS on a Fabric Port, and a disabled VCS whose USP ID is that of
 * another VCS, are both valid.
 */
static struct fmd_port *add_port(struct fmd_ctx *ctx, struct fmd_switch *sw,
				 uint8_t number, enum fmd_port_state state)
{
	char id[FMD_MAX_ID_LEN];
	struct fmd_port *port;

	snprintf(id, sizeof(id), "%.40s_port%d", sw->base.id, number);
	port = fmd_port_create(id, number);
	if (!port) {
		printf("FAIL  cannot create a port\n");
		exit(1);
	}
	port->state = state;
	fmd_topology_add(&ctx->topology, &port->base, &sw->base);
	return port;
}

static void test_validate_usp_id(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct fmd_switch *sw = fmd_switch_create("sw_validate");
	int before = failures, invalid;

	if (!sw) {
		printf("FAIL  cannot create a switch\n");
		exit(1);
	}
	fmd_topology_add(&ctx->topology, &sw->base, NULL);
	add_port(ctx, sw, 0, FMD_PORT_USP);
	add_port(ctx, sw, 1, FMD_PORT_FABRIC);

	sw->num_vcs = 3;
	sw->vcs[0].vcs_id = 0;			/* on the USP */
	sw->vcs[0].state = 0x01;
	sw->vcs[0].upstream_port_id = 0;
	sw->vcs[1].vcs_id = 1;			/* a Downstream ES VCS */
	sw->vcs[1].state = 0x01;
	sw->vcs[1].upstream_port_id = 1;
	sw->vcs[2].vcs_id = 2;			/* disabled: USP ID not valid */
	sw->vcs[2].state = 0x00;
	sw->vcs[2].upstream_port_id = 0;

	invalid = fmd_topology_validate(ctx);
	CHECK(invalid == 0, "%d rule(s) broken", invalid);

	/* enabled, the third VCS is on the first one's USP */
	sw->vcs[2].state = 0x01;
	invalid = fmd_topology_validate(ctx);
	CHECK(invalid == 1, "%d rule(s) broken by two VCSs on one USP", invalid);

	fmd_ctx_free(ctx);
	report("USP ID of a Downstream ES VCS and of a disabled VCS", before);
}

/*
 * A VirtualCXLSwitch's Links.Port is the port its USP ID names: "Physical
 * Port ID of the current VCS's Upstream Port, or the current VCS's fabric
 * physical Port ID of a Downstream ES VCS. Valid only when the VCS is
 * enabled." (CXL r4.0 Table 7-34). A Fabric Port is not named as a USP is, so
 * the link is the Id of the port found by its number; a USP ID that names no
 * port of the switch gives no link.
 */
static void test_vcs_link_fabric_usp(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct fmd_switch *sw = fmd_switch_create("sw_link");
	int before = failures;
	const char *link;
	json_t *vcs;

	if (!sw) {
		printf("FAIL  cannot create a switch\n");
		exit(1);
	}
	fmd_topology_add(&ctx->topology, &sw->base, NULL);
	add_port(ctx, sw, 0, FMD_PORT_USP);
	add_port(ctx, sw, 5, FMD_PORT_FABRIC);

	sw->num_vcs = 3;
	sw->vcs[0].vcs_id = 0;			/* on the USP */
	sw->vcs[0].state = 0x01;
	sw->vcs[0].upstream_port_id = 0;
	sw->vcs[1].vcs_id = 1;			/* a Downstream ES VCS */
	sw->vcs[1].state = 0x01;
	sw->vcs[1].upstream_port_id = 5;
	sw->vcs[2].vcs_id = 2;			/* disabled: USP ID not valid */
	sw->vcs[2].state = 0x00;
	sw->vcs[2].upstream_port_id = 9;

	vcs = fmd_redfish_vcs(ctx, "CXL", "sw_link", "sw_link_vcs0");
	link = json_string_value(json_object_get(json_object_get(
			json_object_get(vcs, "Links"), "Port"), "@odata.id"));
	CHECK(link && !strcmp(link, "/redfish/v1/Fabrics/CXL/Switches/sw_link/"
			      "Ports/sw_link_port0"),
	      "Links.Port of the VCS on the USP is %s", link ? link : "(none)");
	json_decref(vcs);

	vcs = fmd_redfish_vcs(ctx, "CXL", "sw_link", "sw_link_vcs1");
	link = json_string_value(json_object_get(json_object_get(
			json_object_get(vcs, "Links"), "Port"), "@odata.id"));
	CHECK(link && !strcmp(link, "/redfish/v1/Fabrics/CXL/Switches/sw_link/"
			      "Ports/sw_link_port5"),
	      "Links.Port of the Downstream ES VCS is %s", link ? link : "(none)");
	json_decref(vcs);

	vcs = fmd_redfish_vcs(ctx, "CXL", "sw_link", "sw_link_vcs2");
	CHECK(vcs != NULL, "no VirtualCXLSwitch for the disabled VCS");
	CHECK(!json_object_get(json_object_get(vcs, "Links"), "Port"),
	      "Links.Port to port 9, which the switch does not have");
	json_decref(vcs);

	fmd_ctx_free(ctx);
	report("vcs_link_fabric_usp: Links.Port is the port the USP ID names", before);
}

/*
 * A switch that is reached through another: it shares the endpoint of the
 * one it is reached through, and has a path from it, here to a PID of the
 * fabric (Fabric Crawl Out, 5701h, Target Type 1: "PBR-ID - Target PID",
 * CXL r4.0 Table 7-115). Every command to the switch goes along that path.
 * The endpoint's event notifications are not its own, so it is asked for
 * none (Set MCTP Event Interrupt Policy, 0105h), and it is not the switch
 * on that endpoint; its logs are read on the timer.
 *
 * It has two ports and one VCS: port 0 a USP, port 1 a DSP with nothing
 * attached, so no command goes past the switch to a device.
 */
static void answer_remote_switch(struct cxlmi_endpoint *ep, bool ports_read)
{
	uint8_t id[0x49] = { 0 }, ports[4 + 2 * 16] = { 0 };

	/* Identify Switch Device (5100h), Table 7-18 */
	id[0x02] = 2;				/* Number of Physical Ports */
	id[0x03] = 1;				/* Number of VCSs */
	id[0x04] = 0x03;			/* Active Port Bitmask */
	id[0x24] = 0x01;			/* Active VCS Bitmask */
	put16(id + 0x44, 3);			/* Total Number of vPPBs */
	put16(id + 0x46, 1);			/* Number of Bound vPPBs */
	answer(ep, 0x5100, id, sizeof(id));

	/* Get Physical Port State (5101h), Table 7-20 */
	if (!ports_read) {
		answer_rc(ep, 0x5101, CXLMI_RET_INTERNAL);
		return;
	}
	ports[0] = 2;				/* Number of Ports */
	port_block(ports + 4 + 0 * 16, 0, 0x04, 0, 0x00, 0x04, 0x0004);
	port_block(ports + 4 + 1 * 16, 1, 0x03, 0, 0x00, 0x00, 0x0000);
	answer(ep, 0x5101, ports, sizeof(ports));
}

static void test_switch_path(void)
{
	DEFINE_CXLMI_TUNNEL(want, { CXLMI_TUNNEL_HOP_PBR_PID, 0x20 });
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_switch *sw = fmd_switch_create("sw_remote");
	int before = failures, rc, percent = 0;
	uint16_t bg_rc = 0;
	unsigned int sent, once;
	struct fmd_port *port;

	if (!sw) {
		printf("FAIL  cannot create a switch\n");
		exit(1);
	}
	sw->base.ep = ep;
	sw->path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 });
	fmd_topology_add(&ctx->topology, &sw->base, NULL);

	/* Identify Switch Device (5100h), the first command of a discovery */
	answer_rc(ep, 0x5100, CXLMI_RET_INTERNAL);
	rc = fmd_switch_rediscover(ctx, sw);
	CHECK(rc != 0, "a switch that fails 5100h is discovered: %d", rc);
	CHECK(last_opcode(ep) == 0x5100, "last command %04xh, not 5100h",
	      last_opcode(ep));
	CHECK(last_tunnel_is(ep, &want), "5100h not sent along the path");

	/* Get Physical Port State (5101h) */
	cxlmi_mock_clear_responses(ep);
	answer_remote_switch(ep, false);
	rc = fmd_switch_rediscover(ctx, sw);
	CHECK(rc != 0, "a switch that fails 5101h is discovered: %d", rc);
	CHECK(last_opcode(ep) == 0x5101, "last command %04xh, not 5101h",
	      last_opcode(ep));
	CHECK(last_tunnel_is(ep, &want), "5101h not sent along the path");

	/* Get Virtual CXL Switch Info (5200h), the last one of a discovery */
	cxlmi_mock_clear_responses(ep);
	answer_remote_switch(ep, true);
	answer_vcs(ep, 0, 0, unbound, unbound);
	sent = commands_sent(ep);
	rc = fmd_switch_rediscover(ctx, sw);
	CHECK(rc == 0, "the switch is not discovered: %d", rc);
	CHECK(commands_sent(ep) == sent + 3, "%u commands, not 5100h, 5101h "
	      "and 5200h", commands_sent(ep) - sent);
	CHECK(last_opcode(ep) == 0x5200, "last command %04xh, not 5200h",
	      last_opcode(ep));
	CHECK(last_tunnel_is(ep, &want), "5200h not sent along the path");
	CHECK(sw->num_vcs == 1 && sw->num_usps == 1 && sw->num_dsps == 1,
	      "%d VCS(s), %d USP(s), %d DSP(s)", sw->num_vcs, sw->num_usps,
	      sw->num_dsps);
	port = fmd_topology_find_port(&ctx->topology, "sw_remote", 1);
	CHECK(port && port->state == FMD_PORT_DSP, "no DSP 1");

	/* 5101h of one port and the VCSs after it, as an event has them read */
	answer_one_port(ep, 1, 0x00, 0x00);
	answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	sent = commands_sent(ep);
	fmd_switch_refresh_ports(ctx, sw, (uint8_t[]){ 1 }, 1);
	CHECK(commands_sent(ep) == sent + 2, "%u commands, not 5101h and 5200h",
	      commands_sent(ep) - sent);
	CHECK(last_tunnel_is(ep, &want), "%04xh of a port refresh not sent "
	      "along the path", last_opcode(ep));

	/* Bind vPPB (5201h) and Unbind vPPB (5202h), each refused */
	cxlmi_mock_clear_responses(ep);
	answer_vcs(ep, 0, 0, unbound, unbound);
	answer_rc(ep, 0x5201, CXLMI_RET_INPUT);
	sent = commands_sent(ep);
	rc = fmd_vppb_bind(ctx, sw, 0, 1, 1, 0xFFFF);
	CHECK(rc != 0, "bind returns %d for Invalid Input", rc);
	CHECK(last_opcode(ep) == 0x5201, "last command %04xh, not 5201h",
	      last_opcode(ep));
	CHECK(last_tunnel_is(ep, &want), "5201h not sent along the path");
	once = commands_sent(ep) - sent;

	/*
	 * Retry Required, then refused: "An optional single retry may
	 * resolve the issue" (Table 8-208), and the one more 5201h goes to
	 * the same switch
	 */
	cxlmi_mock_clear_responses(ep);
	answer_vcs(ep, 0, 0, unbound, unbound);
	answer_rc(ep, 0x5201, CXLMI_RET_RETRY);
	answer_rc(ep, 0x5201, CXLMI_RET_INPUT);
	sent = commands_sent(ep);
	rc = fmd_vppb_bind(ctx, sw, 0, 1, 1, 0xFFFF);
	CHECK(rc != 0 && commands_sent(ep) == sent + once + 1 &&
	      last_opcode(ep) == 0x5201,
	      "bind after Retry Required: %d, %u command(s), not %u, the last "
	      "%04xh", rc, commands_sent(ep) - sent, once + 1, last_opcode(ep));
	CHECK(last_tunnel_is(ep, &want), "5201h not sent again along the path");

	cxlmi_mock_clear_responses(ep);
	answer_vcs(ep, 0, 0, (uint8_t[3]){ 0x02, 1, 0xff }, unbound);
	answer_rc(ep, 0x5202, CXLMI_RET_INPUT);
	sent = commands_sent(ep);
	rc = fmd_vppb_unbind(ctx, sw, 0, 1, 1, FMD_LD_NONE,
			     FMD_UNBIND_WAIT_FOR_CLEAN);
	CHECK(rc != 0, "unbind returns %d for Invalid Input", rc);
	CHECK(last_opcode(ep) == 0x5202, "last command %04xh, not 5202h",
	      last_opcode(ep));
	CHECK(last_tunnel_is(ep, &want), "5202h not sent along the path");
	once = commands_sent(ep) - sent;

	cxlmi_mock_clear_responses(ep);
	answer_vcs(ep, 0, 0, (uint8_t[3]){ 0x02, 1, 0xff }, unbound);
	answer_rc(ep, 0x5202, CXLMI_RET_RETRY);
	answer_rc(ep, 0x5202, CXLMI_RET_INPUT);
	sent = commands_sent(ep);
	rc = fmd_vppb_unbind(ctx, sw, 0, 1, 1, FMD_LD_NONE,
			     FMD_UNBIND_WAIT_FOR_CLEAN);
	CHECK(rc != 0 && commands_sent(ep) == sent + once + 1 &&
	      last_opcode(ep) == 0x5202,
	      "unbind after Retry Required: %d, %u command(s), not %u, the "
	      "last %04xh", rc, commands_sent(ep) - sent, once + 1,
	      last_opcode(ep));
	CHECK(last_tunnel_is(ep, &want), "5202h not sent again along the path");

	/* Physical Port Control (5102h), the Reset PPB of a DSP */
	cxlmi_mock_clear_responses(ep);
	answer_rc(ep, 0x5102, CXLMI_RET_SUCCESS);
	rc = port ? fmd_redfish_action_reset_ppb(ctx, "sw_remote",
						 port->base.id) : -1;
	CHECK(rc == 0, "Reset PPB: %d", rc);
	CHECK(last_opcode(ep) == 0x5102, "last command %04xh, not 5102h",
	      last_opcode(ep));
	CHECK(last_tunnel_is(ep, &want), "5102h not sent along the path");

	/* Background Operation Status (0002h) */
	answer_bg_status(ep, true, 40, 0x5201, CXLMI_RET_SUCCESS);
	rc = fmd_switch_bg_status(ctx, sw, 0x5201, &percent, &bg_rc);
	CHECK(rc == 1 && percent == 40, "background status %d, %d%%", rc,
	      percent);
	CHECK(last_opcode(ep) == 0x0002, "last command %04xh, not 0002h",
	      last_opcode(ep));
	CHECK(last_tunnel_is(ep, &want), "0002h not sent along the path");

	/*
	 * Set MCTP Event Interrupt Policy (0105h) is not sent, nor Get
	 * (0104h) before it: the endpoint would notify for the switch whose
	 * own it is, not for this one.
	 */
	answer(ep, 0x0104, (uint8_t[2]){ 0, 0 }, 2);
	answer_rc(ep, 0x0105, CXLMI_RET_SUCCESS);
	sent = commands_sent(ep);
	fmd_switch_events_enable(ctx, sw);
	CHECK(commands_sent(ep) == sent, "%u command(s) to have the switch "
	      "notify, the last %04xh", commands_sent(ep) - sent,
	      last_opcode(ep));
	cxlmi_mock_clear_responses(ep);

	/* it is not the component an Event Notification of the endpoint is of */
	CHECK(!fmd_component_on_ep(&sw->base, ep),
	      "a switch reached along a path is the one on the endpoint");
	CHECK(fmd_component_on_ep(&sw->base, NULL),
	      "a switch reached along a path is not polled on the timer");
	for (int i = 0; i < 4; i++)
		answer_no_events(ep, false);
	sent = commands_sent(ep);
	rc = fmd_switch_events_poll_ep(ctx, ep);
	CHECK(rc == 0 && commands_sent(ep) == sent, "a notification of the "
	      "endpoint had %d component(s) read, with %u command(s)", rc,
	      commands_sent(ep) - sent);

	/* Get Event Records (0100h) of its four logs, on the timer */
	fmd_switch_events_poll(ctx);
	CHECK(commands_sent(ep) == sent + 4, "%u commands, not 0100h of four "
	      "logs", commands_sent(ep) - sent);
	CHECK(last_opcode(ep) == 0x0100, "last command %04xh, not 0100h",
	      last_opcode(ep));
	CHECK(last_tunnel_is(ep, &want), "0100h not sent along the path");

	/*
	 * The same switch on an endpoint of its own, with no path: no
	 * tunnel, and it is asked to notify.
	 */
	sw->path = FMD_PATH({ 0 });
	answer_bg_status(ep, false, 100, 0x5201, CXLMI_RET_SUCCESS);
	rc = fmd_switch_bg_status(ctx, sw, 0x5201, &percent, &bg_rc);
	CHECK(rc == 0 && last_tunnel_is(ep, CXLMI_NO_TUNNEL),
	      "0002h to a switch with no path: %d, through a tunnel", rc);
	CHECK(fmd_component_on_ep(&sw->base, ep),
	      "a switch with no path is not the one on its endpoint");
	answer(ep, 0x0104, (uint8_t[2]){ 0, 0 }, 2);
	answer_rc(ep, 0x0105, CXLMI_RET_SUCCESS);
	fmd_switch_events_enable(ctx, sw);
	CHECK(last_opcode(ep) == 0x0105, "a switch with no path is not asked "
	      "to notify: last command %04xh", last_opcode(ep));

	fmd_ctx_free(ctx);
	report("switch_path: every command to a switch goes along its path", before);
}

/*
 * An MLD on a port of a switch that is reached along a path: the switch
 * tunnels a command "to the FM-owned LD of the MLD on the specified port"
 * (Tunnel Management Command, 5300h, CXL r4.0 Section 7.6.7.3.1), so the
 * MLD's own CCI is one layer past the switch, and each of its LDs is one
 * more. A request through a PBR fabric has at most two: "Components shall
 * terminate the processing of a request that includes more than two layers
 * of tunneling and provide an Unsupported return code" (Fabric Crawl Out,
 * 5701h, Section 7.7.13.2). So the MLD is read, the LDs it lists are known
 * with the sizes it gives them (Get LD Allocations, 5401h), and no command
 * is sent to an LD, which has Status State UnavailableOffline.
 *
 * The switch has two ports and no VCS: port 0 a USP, port 1 a DSP with a
 * Type 3 MLD (05h, Table 7-21). With no VCS to read, the last command of a
 * discovery is the last one for the device on port 1.
 */
static void answer_remote_mld_switch(struct cxlmi_endpoint *ep)
{
	uint8_t id[0x49] = { 0 }, ports[4 + 2 * 16] = { 0 };

	/* Identify Switch Device (5100h), Table 7-18 */
	id[0x02] = 2;				/* Number of Physical Ports */
	id[0x03] = 0;				/* Number of VCSs */
	id[0x04] = 0x03;			/* Active Port Bitmask */
	put16(id + 0x44, 0);			/* Total Number of vPPBs */
	answer(ep, 0x5100, id, sizeof(id));

	/* Get Physical Port State (5101h), Table 7-20 */
	ports[0] = 2;				/* Number of Ports */
	port_block(ports + 4 + 0 * 16, 0, 0x04, 0, 0x00, 0x04, 0x0004);
	port_block(ports + 4 + 1 * 16, 1, 0x03, 0x02, 0x05, 0x04, 0x0004);
	ports[4 + 1 * 16 + 0xf] = 1;		/* Supported LD Count: 1 more */
	answer(ep, 0x5101, ports, sizeof(ports));
}

static char *ld_status(struct fmd_ctx *ctx, const char *dev, int ld, bool memory)
{
	char mem[FMD_MAX_ID_LEN + 16], num[8];
	json_t *j;
	char *text;

	snprintf(mem, sizeof(mem), "%s_ld%d", dev, ld);
	snprintf(num, sizeof(num), "%d", ld);
	j = memory ? fmd_redfish_memory(ctx, dev, mem) :
		     fmd_redfish_cxl_logical_device(ctx, dev, dev, num);
	text = status_text(j);
	json_decref(j);
	return text;
}

static void test_mld_on_remote_switch(void)
{
	DEFINE_CXLMI_TUNNEL(to_mld, { CXLMI_TUNNEL_HOP_PBR_PID, 0x20 },
			    { CXLMI_TUNNEL_HOP_PORT, 1 });
	const char *offline = "{\"State\":\"UnavailableOffline\"}";
	const char *scan = "{\"PhysicalAddress\": \"0x0\", \"Length\": 64}";
	const char *msg = NULL;
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_switch *sw = fmd_switch_create("sw_remote");
	char id[FMD_MAX_ID_LEN], mem[FMD_MAX_ID_LEN + 16], *text;
	uint8_t alloc[4 + 16] = { 0 };
	struct fmd_path path;
	int before = failures, rc;
	struct fmd_component *mld;
	struct fmd_ld *ld0, *ld1;
	struct fmd_port *port;
	unsigned int sent;

	if (!sw) {
		printf("FAIL  cannot create a switch\n");
		exit(1);
	}
	ctx->config.allow_mctp_restricted = true;
	sw->base.ep = ep;
	fmd_topology_add(&ctx->topology, &sw->base, NULL);
	device_id(id, sizeof(id), 0x3120);

	/*
	 * A switch two hops into the fabric is as far as a request goes:
	 * the device on its port would be a third layer, so it is not asked
	 * to identify itself, and the port has no device.
	 */
	sw->path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 2 },
			    { CXLMI_TUNNEL_HOP_PBR_PORT, 3 });
	answer_remote_mld_switch(ep);
	answer_identify(ep, 0x3120, 0x03);
	rc = fmd_switch_rediscover(ctx, sw);
	port = fmd_topology_find_port(&ctx->topology, "sw_remote", 1);
	CHECK(rc == 0 && commands_sent(ep) == 2 && last_opcode(ep) == 0x5101,
	      "a switch along two hops: %d, %u command(s), not 5100h and "
	      "5101h, the last %04xh", rc, commands_sent(ep), last_opcode(ep));
	CHECK(port && port->conn_dev_type == FMD_CONN_MLD &&
	      !port->base.first_child && !fmd_topology_find(&ctx->topology, id),
	      "an MLD three layers into a PBR fabric is discovered");
	cxlmi_mock_clear_responses(ep);
	sw->path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 });

	/* Identify (0001h) of the device on the port: not for the moment */
	answer_remote_mld_switch(ep);
	answer_rc(ep, 0x0001, CXLMI_RET_RETRY);
	rc = fmd_switch_rediscover(ctx, sw);
	CHECK(rc == 0, "the switch is not discovered: %d", rc);
	CHECK(last_opcode(ep) == 0x0001, "last command %04xh, not 0001h",
	      last_opcode(ep));
	CHECK(last_tunnel_is(ep, &to_mld), "0001h of the device on port 1 not "
	      "sent along the switch's path and through the port");
	CHECK(!fmd_topology_find(&ctx->topology, id), "an MLD that did not "
	      "answer Identify is there");

	/* Get LD Info (5400h), the first command of the MLD's own */
	cxlmi_mock_clear_responses(ep);
	answer_remote_mld_switch(ep);
	answer_identify(ep, 0x3120, 0x03);
	answer_rc(ep, 0x5400, CXLMI_RET_RETRY);
	fmd_retry_reset(&fmd_topology_find_port(&ctx->topology, "sw_remote",
						1)->dev_retry);
	rc = fmd_switch_rediscover(ctx, sw);
	CHECK(rc == 0 && last_opcode(ep) == 0x5400, "discovered: %d, last "
	      "command %04xh, not 5400h", rc, last_opcode(ep));
	CHECK(last_tunnel_is(ep, &to_mld), "5400h not sent along the switch's "
	      "path and through the port");

	/*
	 * The MLD and its two LDs of 1 GiB. Each LD would be asked to
	 * identify itself and for its health: the answers are there, and
	 * are for nobody.
	 */
	cxlmi_mock_clear_responses(ep);
	answer_remote_mld_switch(ep);
	answer_identify(ep, 0x3120, 0x03);
	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	answer_ld_allocations(ep, 2, 0, 4);
	for (int i = 0; i < 2; i++) {
		answer_memdev_identify(ep, 4, 4, 0);
		answer_health(ep, 0, 0);
	}
	fmd_retry_reset(&fmd_topology_find_port(&ctx->topology, "sw_remote",
						1)->dev_retry);
	rc = fmd_switch_rediscover(ctx, sw);
	CHECK(rc == 0, "the switch is not discovered: %d", rc);
	mld = fmd_topology_find(&ctx->topology, id);
	ld0 = fmd_topology_find_ld(&ctx->topology, id, 0);
	ld1 = fmd_topology_find_ld(&ctx->topology, id, 1);
	CHECK(mld && mld->type == FMD_COMPONENT_MLD && ld0 && ld1,
	      "no MLD %s with two LDs on port 1", id);
	if (!mld || mld->type != FMD_COMPONENT_MLD || !ld0 || !ld1)
		goto out;
	CHECK(mld->ep == ep && fmd_to_mld(mld)->switch_port == 1,
	      "the MLD is on port %d", fmd_to_mld(mld)->switch_port);
	CHECK(last_tunnel_is(ep, &to_mld), "the last command of the "
	      "discovery, %04xh, was not for the MLD", last_opcode(ep));
	CHECK(last_opcode(ep) != 0x4200 && last_opcode(ep) != 0x4000,
	      "the last command of the discovery, %04xh, is one for an LD",
	      last_opcode(ep));

	/* the paths: to the MLD two layers, to an LD of it one too many */
	CHECK(fmd_mld_path(fmd_to_mld(mld), &path) &&
	      fmd_path_equal(&path, &FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 },
					      { CXLMI_TUNNEL_HOP_PORT, 1 })),
	      "the path to the MLD is not the switch's and its port");
	CHECK(!fmd_mld_ld_path(fmd_to_mld(mld), 0, &path) &&
	      !fmd_ld_reachable(ld0) && !fmd_ld_reachable(ld1),
	      "an LD three layers into a PBR fabric has a path");

	/* what Get LD Allocations said of each LD is known; no more is */
	CHECK(ld0->memory_size == 4ULL << 28 && ld1->memory_size == 4ULL << 28,
	      "LD sizes %" PRIu64 " and %" PRIu64, ld0->memory_size,
	      ld1->memory_size);
	CHECK(!ld0->health_valid && !ld1->health_valid &&
	      !ld0->memdev.total_capacity && !ld1->memdev.total_capacity,
	      "an LD was read: health %d %d, capacity %" PRIu64 " %" PRIu64,
	      ld0->health_valid, ld1->health_valid,
	      (uint64_t)ld0->memdev.total_capacity,
	      (uint64_t)ld1->memdev.total_capacity);

	/* nothing is sent to an LD after discovery either */
	sent = commands_sent(ep);
	rc = fmd_refresh_health(ctx, mld);
	CHECK(rc == 0 && !ld0->health_valid && !ld1->health_valid,
	      "health of the LDs read again: %d", rc);
	rc = fmd_refresh_health(ctx, &ld1->base);
	CHECK(rc == 0 && !ld1->health_valid, "health of LD 1 read again: %d", rc);
	answer(ep, 0x4500, (uint8_t[4]){ 0x01 }, 4);
	CHECK(fmd_get_security_state(mld, 0) == 0, "a security state of LD 0");
	snprintf(mem, sizeof(mem), "%s_ld1", id);
	rc = fmd_redfish_action_scan_media(ctx, id, mem, scan, strlen(scan));
	CHECK(rc != 0, "Scan Media of LD 1: %d", rc);
	rc = fmd_redfish_action_freeze_security_state(ctx, id, mem, &msg);
	CHECK(rc != 0, "Freeze Security State of LD 1: %d", rc);
	/*
	 * The same with a CEL that lists the command, which no LD here was
	 * asked for: it is then the path alone that keeps it from being sent
	 */
	ld1->supported_cmds |= security_cmds();
	answer_rc(ep, 0x4504, CXLMI_RET_SUCCESS);
	msg = NULL;
	rc = fmd_redfish_action_freeze_security_state(ctx, id, mem, &msg);
	CHECK(rc == -EOPNOTSUPP && msg, "Freeze Security State of LD 1, which "
	      "its CEL lists: %d", rc);
	ld1->supported_cmds &= ~security_cmds();
	CHECK(commands_sent(ep) == sent, "%u command(s) for an LD beyond the "
	      "two layers, the last %04xh", commands_sent(ep) - sent,
	      last_opcode(ep));

	/* each LD is UnavailableOffline, as a Memory and as a CXLLogicalDevice */
	for (int i = 0; i < 4; i++) {
		text = ld_status(ctx, id, i / 2, i % 2);
		CHECK(!strcmp(text, offline), "LD %d %s Status %s", i / 2,
		      i % 2 ? "Memory" : "CXLLogicalDevice", text);
		free(text);
	}

	/* the MLD's own CCI is still asked: its timestamp, its logs */
	cxlmi_mock_clear_responses(ep);
	answer(ep, 0x0300, (uint8_t[8]){ 1 }, 8);
	CHECK(fmd_get_device_timestamp(mld) == 1, "no MLD timestamp");
	CHECK(last_opcode(ep) == 0x0300 && last_tunnel_is(ep, &to_mld),
	      "Get Timestamp: %04xh, not along the path to the MLD",
	      last_opcode(ep));
	answer_rc(ep, 0x0301, CXLMI_RET_SUCCESS);
	rc = fmd_set_device_timestamp(mld, 2);
	CHECK(rc == 0 && last_opcode(ep) == 0x0301 && last_tunnel_is(ep, &to_mld),
	      "Set Timestamp: %d, %04xh, not along the path to the MLD", rc,
	      last_opcode(ep));

	/*
	 * and its LD allocations: Get LD Allocations (5401h, Table 7-48) of
	 * LD 1, then Set LD Allocations (5402h), which it refuses
	 */
	alloc[0] = 2;				/* Number of LDs */
	alloc[2] = 1;				/* Start LD ID */
	alloc[3] = 1;				/* LD Allocation List Length */
	put64(alloc + 4, 4);			/* Range 1 Allocation Multiplier */
	answer(ep, 0x5401, alloc, sizeof(alloc));
	rc = fmd_ld_alloc_refresh_ld(ctx, mld, ld1);
	CHECK(rc == 0 && last_opcode(ep) == 0x5401 && last_tunnel_is(ep, &to_mld),
	      "Get LD Allocations: %d, %04xh, not along the path to the MLD",
	      rc, last_opcode(ep));
	answer_rc(ep, 0x5402, CXLMI_RET_INPUT);
	rc = fmd_ld_alloc_set(ctx, mld, ld1, 8ULL << 28);
	CHECK(rc == -EIO && last_opcode(ep) == 0x5402 &&
	      last_tunnel_is(ep, &to_mld) && ld1->memory_size == 4ULL << 28,
	      "Set LD Allocations: %d, %04xh, not along the path to the MLD",
	      rc, last_opcode(ep));

	/*
	 * The switch is now a hop further: the MLD is past the limit, and
	 * nothing is sent to it, where a command with no tunnel would go to
	 * the endpoint itself.
	 */
	sw->path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 2 },
			    { CXLMI_TUNNEL_HOP_PBR_PID, 0x20 });
	answer(ep, 0x0300, (uint8_t[8]){ 1 }, 8);
	answer_rc(ep, 0x0301, CXLMI_RET_SUCCESS);
	answer(ep, 0x5401, alloc, sizeof(alloc));
	answer_rc(ep, 0x5402, CXLMI_RET_INPUT);
	sent = commands_sent(ep);
	CHECK(!fmd_mld_path(fmd_to_mld(mld), &path), "an MLD three layers "
	      "into a PBR fabric has a path");
	CHECK(fmd_get_device_timestamp(mld) == 0, "a timestamp of an MLD "
	      "with no path");
	rc = fmd_set_device_timestamp(mld, 2);
	CHECK(rc == -EOPNOTSUPP, "Set Timestamp of an MLD with no path: %d", rc);
	rc = fmd_ld_alloc_refresh_ld(ctx, mld, ld1);
	CHECK(rc == -EOPNOTSUPP, "Get LD Allocations of an MLD with no path: "
	      "%d", rc);
	rc = fmd_ld_alloc_set(ctx, mld, ld1, 8ULL << 28);
	CHECK(rc == -EOPNOTSUPP, "Set LD Allocations of an MLD with no path: "
	      "%d", rc);
	CHECK(commands_sent(ep) == sent, "%u command(s) for an MLD beyond the "
	      "two layers, the last %04xh", commands_sent(ep) - sent,
	      last_opcode(ep));
	cxlmi_mock_clear_responses(ep);
	sw->path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 });
	for (int log = 0; log < 8; log++)
		answer_no_events(ep, false);
	sent = commands_sent(ep);
	fmd_switch_events_poll(ctx);
	CHECK(commands_sent(ep) == sent + 8, "%u commands, not 0100h of four "
	      "logs of the switch and four of the MLD", commands_sent(ep) - sent);
	CHECK(last_opcode(ep) == 0x0100 && last_tunnel_is(ep, &to_mld),
	      "the MLD's log: %04xh, not along the path to the MLD",
	      last_opcode(ep));

	/*
	 * The same MLD on a switch with an endpoint of its own: through the
	 * port alone, and its LDs through the port and to the LD.
	 */
	sw->path = FMD_PATH({ 0 });
	answer(ep, 0x0300, (uint8_t[8]){ 1 }, 8);
	CHECK(fmd_get_device_timestamp(mld) == 1 &&
	      last_tunnel_is(ep, CXLMI_TUNNEL_SWITCH(1)),
	      "Get Timestamp of an MLD on a switch with no path: not through "
	      "its port alone");
	CHECK(fmd_ld_reachable(ld0) && fmd_ld_reachable(ld1),
	      "an LD two layers from the endpoint has no path");
	answer_health(ep, 0, 0);
	rc = fmd_refresh_health(ctx, &ld1->base);
	CHECK(rc == 0 && ld1->health_valid && last_opcode(ep) == 0x4200 &&
	      last_tunnel_is(ep, CXLMI_TUNNEL_SWITCH_MLD(1, 1)),
	      "health of LD 1: %d, valid %d, last command %04xh", rc,
	      ld1->health_valid, last_opcode(ep));
	text = ld_status(ctx, id, 1, true);
	CHECK(!strcmp(text, "{\"Health\":\"OK\",\"State\":\"Enabled\"}"),
	      "LD 1 Memory Status %s", text);
	free(text);
out:
	fmd_ctx_free(ctx);
	report("mld_on_remote_switch: an MLD along a path, its LDs a layer too far",
	       before);
}

/* fmd_topology_validate(), with what it logs at warning level and above in @buf */
static int validate_logged(struct fmd_ctx *ctx, char *buf, size_t len)
{
	enum fmd_log_level level = ctx->log_level;
	FILE *tmp = tmpfile();
	int saved, invalid;
	size_t n;

	if (!tmp) {
		printf("FAIL  cannot make a temporary file\n");
		exit(1);
	}
	fflush(stderr);
	saved = dup(STDERR_FILENO);
	dup2(fileno(tmp), STDERR_FILENO);
	ctx->log_level = FMD_LOG_WARN;
	invalid = fmd_topology_validate(ctx);
	ctx->log_level = level;
	fflush(stderr);
	dup2(saved, STDERR_FILENO);
	close(saved);
	rewind(tmp);
	n = fread(buf, 1, len - 1, tmp);
	buf[n] = '\0';
	fclose(tmp);
	return invalid;
}

/*
 * The "fm" of a mock topology is the identity of the FM: its UUID, whatever
 * UUID the context had (the fm-uuid of a state directory), and its PID
 * unless --fm-pid gave one. The switches of the file are described as
 * registered with them. And a rule no file can break, as none gives a
 * secondary FM: the PID of a switch is not that of its secondary FM
 * either ("FMs connected to a PBR switch via an MCTP-based CCI also
 * consume a PID", CXL r4.0 Section 7.7.6.5).
 */
static void test_mock_fm_identity(void)
{
	static const char topology[] =
		"{\"fm\": {\"uuid\": \"6c1f0a4e-93d2-4b7a-8e15-2f6d0c9b7a31\","
		" \"pid\": \"0x001\", \"switch\": \"pbr_sw0\"},"
		" \"switches\": [{\"id\": \"pbr_sw0\", \"pbr\": {\"owner\": \"self\","
		" \"pid\": \"0x010\", \"drts\": 2}, \"ports\": ["
		"{\"port_number\": 0, \"type\": \"upstream\", \"link_status\": \"up\"}"
		"]}]}";
	static const uint8_t kept[16] = {
		0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
		0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff
	};
	char uuid[FMD_UUID_STR_LEN], log[2048];
	int before = failures, invalid;
	struct fmd_switch *sw;

	for (int given = 0; given < 2; given++) {
		char path[] = "/tmp/cxl-fmd-mock-XXXXXX";
		struct fmd_ctx *ctx = new_ctx();
		int fd = mkstemp(path), rc;

		if (fd < 0 || write(fd, topology, strlen(topology)) !=
			      (ssize_t)strlen(topology)) {
			printf("FAIL  cannot write a mock topology\n");
			exit(1);
		}
		close(fd);
		if (given) {
			/* an fm-uuid that was read, and --fm-pid 0x005 */
			memcpy(ctx->pbr.fm_uuid, kept, sizeof(kept));
			ctx->pbr.fm_uuid_valid = true;
			ctx->config.fm_pid = 0x005;
		}
		ctx->config.mock_topology_path = strdup(path);
		rc = ctx->config.mock_topology_path ? fmd_mock_load(ctx, path) : -1;
		unlink(path);
		CHECK(rc == 0, "given %d: the topology is not loaded: %d", given,
		      rc);

		fmd_uuid_format(ctx->pbr.fm_uuid, uuid, sizeof(uuid));
		CHECK(ctx->pbr.fm_uuid_valid &&
		      !strcmp(uuid, "6c1f0a4e-93d2-4b7a-8e15-2f6d0c9b7a31"),
		      "given %d: the FM UUID is %s (valid %d), not the fm's",
		      given, uuid, ctx->pbr.fm_uuid_valid);
		CHECK(ctx->config.fm_pid == (given ? 0x005 : 0x001),
		      "given %d: the FM PID is %03xh", given, ctx->config.fm_pid);

		sw = fmd_topology_find_switch(&ctx->topology, "pbr_sw0");
		CHECK(sw && sw->pbr.owner == FMD_PBR_SELF &&
		      sw->pbr.id.primary_fm_pid == 0x001 &&
		      !memcmp(sw->pbr.id.primary_fm_uuid, ctx->pbr.fm_uuid, 16) &&
		      sw->pbr.fm_pid_mismatch == !!given,
		      "given %d: the switch: owner %d, primary FM %03xh, "
		      "mismatch %d", given, sw ? (int)sw->pbr.owner : -1,
		      sw ? sw->pbr.id.primary_fm_pid : 0,
		      sw ? sw->pbr.fm_pid_mismatch : 0);
		invalid = validate_logged(ctx, log, sizeof(log));
		CHECK(invalid == 0, "given %d: %d error(s): %s", given, invalid,
		      log);
		if (sw && !given) {
			sw->pbr.id.secondary_fm_pid = sw->pbr.id.pid;
			invalid = validate_logged(ctx, log, sizeof(log));
			CHECK(invalid == 1 && strstr(log, "pbr_sw0 has the PID "
			      "010h, which is the PID of its secondary FM"),
			      "a switch with the PID of its secondary FM: %d "
			      "error(s): %s", invalid, log);
		}
		fmd_ctx_free(ctx);
	}

	report("mock: the fm of a topology is the identity of the FM", before);
}

/*
 * The "links" and the port "pids" of a mock topology are loaded as what its
 * switches would have answered. Each end of a link gets, as from Get PBR
 * Link Partner Info (5702h, CXL r4.0 Table 7-119), what the far end sends
 * (Section 7.7.11.5.1): its port number, the first PID of that port (FFFh,
 * "un-initialized", if it has none), Device Type 0, "PBR switch", the Link
 * Partner ID, "the first 16 bytes of the Identify Output Payload" of the far
 * switch, and the UUID of its primary FM, all 0s for a secondary FM it
 * does not have. Each port of a switch of this FM's is a PID target, as
 * from Get PID Target List (5703h, Table 7-122): Target ID and Physical
 * Port ID its number, an Instance ID for each of its PIDs, the VCS ID of a
 * Host Edge Port, and FFFh, "unassigned", for a port with no PID.
 *
 * And two rules of the validator on what a file cannot say or a discovery
 * need not know: a vPPB bound to a PID that no PID target has is refused
 * in a mock topology, which is all of a fabric, and not in a discovered
 * one, where the switch that has it may not have been found; and a PID
 * target of a reserved type shares its PID with no other.
 */
static void test_mock_pbr_links(void)
{
	static const char topology[] =
		"{\"fm\": {\"uuid\": \"6c1f0a4e-93d2-4b7a-8e15-2f6d0c9b7a31\","
		" \"pid\": \"0x001\", \"switch\": \"sw_a\"},"
		" \"switches\": ["
		"{\"id\": \"sw_a\", \"vendor_id\": \"0x8086\","
		" \"device_id\": \"0x0d93\", \"serial_number\": \"0x7f20\","
		" \"pbr\": {\"owner\": \"self\", \"pid\": \"0x010\"}, \"ports\": ["
		"{\"port_number\": 9, \"type\": \"downstream\"},"
		"{\"port_number\": 1, \"type\": \"upstream\", \"link_status\": \"up\","
		" \"pids\": [\"0x100\", \"0x101\"]},"
		"{\"port_number\": 4, \"type\": \"fabric\", \"link_status\": \"up\","
		" \"pids\": [\"0x020\"]}],"
		" \"vcs\": [{\"vcs_id\": 3, \"upstream_port_id\": 1, \"vppbs\": ["
		"{\"vppb_id\": 0, \"binding_status\": \"bound_physical_port\","
		" \"bound_port_id\": 1},"
		"{\"vppb_id\": 1, \"binding_status\": \"bound_pbr\","
		" \"bound_pbr_id\": \"0x021\"}]}]},"
		"{\"id\": \"sw_b\", \"vendor_id\": \"0x8086\","
		" \"device_id\": \"0x0d93\", \"serial_number\": \"0x7f21\","
		" \"pbr\": {\"owner\": \"self\", \"pid\": \"0x011\","
		" \"reached_through\": {\"switch\": \"sw_a\", \"port\": 4}},"
		" \"max_vcs\": 0, \"ports\": ["
		"{\"port_number\": 6, \"type\": \"fabric\", \"link_status\": \"up\","
		" \"pids\": [\"0x021\", \"0x022\"]},"
		"{\"port_number\": 7, \"type\": \"fabric\"}]},"
		"{\"id\": \"sw_c\", \"vendor_id\": \"0x8086\","
		" \"device_id\": \"0x0d93\", \"serial_number\": \"0x7f22\","
		" \"pbr\": {\"owner\": \"other\", \"pid\": \"0x012\", \"primary_fm\":"
		" {\"pid\": \"0x002\","
		" \"uuid\": \"d2a8c5f0-1b3e-4c6d-9f47-5e8a0b1c2d3e\"},"
		" \"reached_through\": {\"switch\": \"sw_b\", \"port\": 7}}}],"
		" \"links\": ["
		"{\"a\": {\"switch\": \"sw_a\", \"port\": 4},"
		" \"b\": {\"switch\": \"sw_b\", \"port\": 6}},"
		"{\"a\": {\"switch\": \"sw_c\", \"port\": 2, \"pid\": \"0x031\"},"
		" \"b\": {\"switch\": \"sw_b\", \"port\": 7}}]}";
	/* vendor 8086h, device 0d93h, no subsystem IDs, serial 7f2xh */
	static const uint8_t id_a[16] = { 0x86, 0x80, 0x93, 0x0d, 0, 0, 0, 0,
					  0x20, 0x7f };
	static const uint8_t id_b[16] = { 0x86, 0x80, 0x93, 0x0d, 0, 0, 0, 0,
					  0x21, 0x7f };
	static const uint8_t id_c[16] = { 0x86, 0x80, 0x93, 0x0d, 0, 0, 0, 0,
					  0x22, 0x7f };
	static const uint8_t fm[16] = {
		0x6c, 0x1f, 0x0a, 0x4e, 0x93, 0xd2, 0x4b, 0x7a,
		0x8e, 0x15, 0x2f, 0x6d, 0x0c, 0x9b, 0x7a, 0x31
	};
	static const uint8_t other[16] = {
		0xd2, 0xa8, 0xc5, 0xf0, 0x1b, 0x3e, 0x4c, 0x6d,
		0x9f, 0x47, 0x5e, 0x8a, 0x0b, 0x1c, 0x2d, 0x3e
	};
	static const uint8_t zeros[16];
	static const struct fmd_pid_target want_a[] = {
		{ 1, FMD_PID_TARGET_HOST_EDGE, 0, 3, 1, 0x100 },
		{ 1, FMD_PID_TARGET_HOST_EDGE, 1, 3, 1, 0x101 },
		{ 4, FMD_PID_TARGET_FABRIC, 0, 0, 4, 0x020 },
		{ 9, FMD_PID_TARGET_DS_EDGE, 0, 0, 9, FMD_PID_NONE },
	};
	char path[] = "/tmp/cxl-fmd-mock-XXXXXX", log[4096];
	struct fmd_ctx *ctx = new_ctx();
	struct fmd_mock_fabric *fabric;
	struct fmd_switch *a, *b, *c;
	struct fmd_port *a4, *a9, *b6, *b7;
	int before = failures, invalid, fd = mkstemp(path), rc;

	if (fd < 0 || write(fd, topology, strlen(topology)) !=
		      (ssize_t)strlen(topology)) {
		printf("FAIL  cannot write a mock topology\n");
		exit(1);
	}
	close(fd);
	ctx->config.mock_topology_path = strdup(path);
	rc = ctx->config.mock_topology_path ? fmd_mock_load(ctx, path) : -1;
	unlink(path);
	CHECK(rc == 0, "the topology is not loaded: %d", rc);

	a = fmd_topology_find_switch(&ctx->topology, "sw_a");
	b = fmd_topology_find_switch(&ctx->topology, "sw_b");
	c = fmd_topology_find_switch(&ctx->topology, "sw_c");
	if (rc || !a || !b || !c) {
		CHECK(false, "no switches");
		fmd_ctx_free(ctx);
		report("mock: links and port PIDs, as the switches would "
		       "have answered", before);
		return;
	}
	a4 = fmd_switch_find_port(a, 4);
	a9 = fmd_switch_find_port(a, 9);
	b6 = fmd_switch_find_port(b, 6);
	b7 = fmd_switch_find_port(b, 7);

	/* what each end received */
	CHECK(a4 && a4->lp.valid && a4->lp.far_port == 6 &&
	      a4->lp.pid == 0x021 && a4->lp.dev_type == FMD_LINK_PARTNER_SWITCH &&
	      !memcmp(a4->lp.id, id_b, 16) &&
	      !memcmp(a4->lp.primary_fm_uuid, fm, 16) &&
	      !memcmp(a4->lp.secondary_fm_uuid, zeros, 16),
	      "port 4 of sw_a: valid %d, far port %d, PID %03xh, type %d",
	      a4 ? a4->lp.valid : -1, a4 ? a4->lp.far_port : 0,
	      a4 ? a4->lp.pid : 0, a4 ? a4->lp.dev_type : 0);
	CHECK(b6 && b6->lp.valid && b6->lp.far_port == 4 &&
	      b6->lp.pid == 0x020 && !memcmp(b6->lp.id, id_a, 16) &&
	      !memcmp(b6->lp.primary_fm_uuid, fm, 16),
	      "port 6 of sw_b: valid %d, far port %d, PID %03xh",
	      b6 ? b6->lp.valid : -1, b6 ? b6->lp.far_port : 0,
	      b6 ? b6->lp.pid : 0);
	/* from a port of a switch that is not read: as the link end says */
	CHECK(b7 && b7->lp.valid && b7->lp.far_port == 2 &&
	      b7->lp.pid == 0x031 && !memcmp(b7->lp.id, id_c, 16) &&
	      !memcmp(b7->lp.primary_fm_uuid, other, 16),
	      "port 7 of sw_b: valid %d, far port %d, PID %03xh",
	      b7 ? b7->lp.valid : -1, b7 ? b7->lp.far_port : 0,
	      b7 ? b7->lp.pid : 0);
	CHECK(a9 && !a9->lp.valid, "port 9 of sw_a, on no link, received "
	      "something");
	if (a4 && b6 && b7) {
		CHECK(fmd_port_peer(&ctx->topology, a4) == b6 &&
		      fmd_port_peer(&ctx->topology, b6) == a4 &&
		      fmd_port_isl(&ctx->topology, a4) &&
		      fmd_port_isl(&ctx->topology, b6),
		      "the two ends of the link do not name each other");
		/* sw_c has no ports: it is named, and its port is not found */
		CHECK(!fmd_port_peer(&ctx->topology, b7) &&
		      !fmd_port_isl(&ctx->topology, b7),
		      "port 7 of sw_b has a peer in a switch with no ports");
	}

	/* the PID targets, in the order of the port numbers */
	CHECK(a->pbr.targets_valid && a->pbr.ntargets == 4 &&
	      a->pbr.total_targets == 4, "sw_a: valid %d, %d of %d targets",
	      a->pbr.targets_valid, a->pbr.ntargets, a->pbr.total_targets);
	for (int i = 0; a->pbr.targets_valid && i < a->pbr.ntargets && i < 4;
	     i++) {
		const struct fmd_pid_target *t = &a->pbr.targets[i];
		const struct fmd_pid_target *w = &want_a[i];

		CHECK(t->target_id == w->target_id && t->type == w->type &&
		      t->instance == w->instance && t->vcs_id == w->vcs_id &&
		      t->port == w->port && t->pid == w->pid,
		      "sw_a target %d: ID %d type %d instance %d VCS %d port "
		      "%d PID %03xh", i, t->target_id, t->type, t->instance,
		      t->vcs_id, t->port, t->pid);
	}
	CHECK(b->pbr.targets_valid && b->pbr.ntargets == 3 &&
	      b->pbr.targets[1].instance == 1 && b->pbr.targets[1].pid == 0x022 &&
	      b->pbr.targets[2].port == 7 &&
	      b->pbr.targets[2].pid == FMD_PID_NONE,
	      "sw_b: valid %d, %d targets", b->pbr.targets_valid,
	      b->pbr.ntargets);
	/* 5703h fails for an FM that is not the primary (Section 7.7.12.2) */
	CHECK(!c->pbr.targets_valid && !c->pbr.targets,
	      "sw_c, another FM's, has PID targets");

	invalid = validate_logged(ctx, log, sizeof(log));
	CHECK(invalid == 0, "%d error(s): %s", invalid, log);

	/*
	 * A vPPB bound to a PID that nothing read has: sw_c is not read,
	 * so it may be a Fabric Port's of it
	 */
	a->vcs[0].vppbs[1].bound_pbr_id = 0x0aa;
	invalid = validate_logged(ctx, log, sizeof(log));
	CHECK(invalid == 0, "bound to a PID a switch that is not read may "
	      "have: %d error(s): %s", invalid, log);
	/* every PBR switch is read, in a mock topology: no port has it */
	c->pbr.owner = FMD_PBR_NOT;
	invalid = validate_logged(ctx, log, sizeof(log));
	CHECK(invalid == 1 && strstr(log, "sw_a: vPPB 1 of VCS 3 is bound to "
	      "the PID 0aah, which is not the PID of a Fabric Port of another "
	      "switch"), "bound to a PID no port has: %d error(s): %s",
	      invalid, log);
	/* and in a discovered one, which need not be all of the fabric */
	fabric = ctx->mock_fabric;
	ctx->mock_fabric = NULL;
	invalid = validate_logged(ctx, log, sizeof(log));
	CHECK(invalid == 0, "discovered, bound to a PID no port has: %d "
	      "error(s): %s", invalid, log);
	/* one that is known, and is not a Fabric Port's, is refused there too */
	a->vcs[0].vppbs[1].bound_pbr_id = 0x011;
	invalid = validate_logged(ctx, log, sizeof(log));
	CHECK(invalid == 1 && strstr(log, "is bound to the PID 011h, which is "
	      "not the PID of a Fabric Port of another switch"),
	      "discovered, bound to the PID of a switch: %d error(s): %s",
	      invalid, log);
	a->vcs[0].vppbs[1].bound_pbr_id = 0x021;
	ctx->mock_fabric = fabric;
	c->pbr.owner = FMD_PBR_OTHER;

	/*
	 * vPPB 0 of VCS 3, its USP vPPB (Section 7.1.4), bound to a PID. The
	 * USP ID names port 1, a USP: the VCS is known to be no Downstream
	 * ES VCS, and that is said. A port whose Current Port Configuration
	 * State is Disabled (Table 7-21) tells nothing of the VCS's role:
	 * vPPB 0 is then checked as a vUSP is, and the VCS is not said to be
	 * no Downstream ES VCS (only its USP ID is refused)
	 */
	{
		struct fmd_port *a1 = fmd_switch_find_port(a, 1);
		struct fmd_vppb usp_vppb = a->vcs[0].vppbs[0];
		uint8_t state = a->vcs[0].state;

		a->vcs[0].vppbs[0].binding_status = FMD_VPPB_BOUND_PBR;
		a->vcs[0].vppbs[0].bound_pbr_id = 0x020;
		invalid = validate_logged(ctx, log, sizeof(log));
		CHECK(invalid == 1 && strstr(log, "sw_a: vPPB 0 of VCS 3, the USP "
		      "vPPB of a VCS that is not a Downstream ES VCS, is bound to "
		      "the PID 020h"), "vPPB 0 of a VCS on a USP bound to a PID: "
		      "%d error(s): %s", invalid, log);
		if (a1) {
			a1->state = FMD_PORT_DISABLED;
			invalid = validate_logged(ctx, log, sizeof(log));
			CHECK(invalid == 2 && !strstr(log, "not a Downstream ES "
			      "VCS") && strstr(log, "sw_a: vPPB 0 of VCS 3, a USP "
			      "vPPB, is bound to the PID 020h, which is not the PID "
			      "of a Host Edge Port of another switch") &&
			      strstr(log, "sw_a: VCS 3: USP ID 1 is not an "
			      "upstream port"), "vPPB 0 of a VCS on a Disabled port "
			      "bound to a PID: %d error(s): %s", invalid, log);
			/* a DSP tells the VCS is no Downstream ES VCS too */
			a1->state = FMD_PORT_DSP;
			invalid = validate_logged(ctx, log, sizeof(log));
			CHECK(strstr(log, "sw_a: vPPB 0 of VCS 3, the USP vPPB of "
			      "a VCS that is not a Downstream ES VCS, is bound to "
			      "the PID 020h"), "vPPB 0 of a VCS on a DSP bound to a "
			      "PID: %d error(s): %s", invalid, log);
			a1->state = FMD_PORT_USP;
		}
		CHECK(a1, "sw_a has no port 1");
		/*
		 * Not enabled, its USP ID is "Valid only when the VCS is
		 * enabled" (Table 7-34): that it names a USP tells nothing of
		 * the VCS's role, and vPPB 0 is checked as a vUSP is
		 */
		a->vcs[0].state = 0x00;
		invalid = validate_logged(ctx, log, sizeof(log));
		CHECK(!strstr(log, "not a Downstream ES VCS") && strstr(log,
		      "sw_a: vPPB 0 of VCS 3, a USP vPPB, is bound to the PID "
		      "020h, which is not the PID of a Host Edge Port of another "
		      "switch"), "vPPB 0 of a disabled VCS on a USP bound to a "
		      "PID: %d error(s): %s", invalid, log);
		a->vcs[0].state = state;
		a->vcs[0].vppbs[0] = usp_vppb;
	}

	/* a target of a type that is reserved (Table 7-122) shares no PID */
	if (b->pbr.targets_valid && b->pbr.ntargets == 3) {
		b->pbr.targets[2].type = 5;
		b->pbr.targets[2].pid = 0x021;
	}
	invalid = validate_logged(ctx, log, sizeof(log));
	CHECK(invalid == 1 && strstr(log, "PID 021h is used by Fabric Port 6 "
	      "of sw_b and by PID target 7 of sw_b"),
	      "a reserved target type with a Fabric Port's PID: %d error(s): "
	      "%s", invalid, log);

	fmd_ctx_free(ctx);
	report("mock: links and port PIDs, as the switches would have answered",
	       before);
}

/*
 * The validator's rules on bindings a real switch may report, which the mock
 * loader cannot load: a vPPB bound to an LD of a head of a Multi-Headed
 * device that presents an MLD is valid, and warned of: "The MH-MLD maps the
 * LD-IDs received at a head to the device-wide LD index in the MH-MLD's LD
 * pool" (CXL r4.0 Section 2.5.1) by no rule the FM is told, so its
 * Connection is unresolved. vPPB 0 of an enabled VCS bound to anything but
 * its USP is refused (vPPB Ordering, Section 7.1.4, as cxl-fmd reads it).
 */
static void test_validate_bindings(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct fmd_switch *sw = fmd_switch_create("sw_vb");
	struct fmd_port *p4;
	struct fmd_mhd *mhd;
	struct fmd_head *h0, *h1;
	struct fmd_ld *ld;
	char id[FMD_MAX_ID_LEN], log[8192];
	int before = failures, invalid;

	fmd_topology_add(&ctx->topology, &sw->base, NULL);
	add_port(ctx, sw, 0, FMD_PORT_USP);
	p4 = add_port(ctx, sw, 4, FMD_PORT_DSP);
	p4->conn_dev_type = FMD_CONN_MLD;
	p4->supported_ld_count = 1;

	mhd = fmd_mhd_create("mhd_vb");
	mhd->num_heads = 2;
	mhd->total_lds = 3;
	fmd_topology_add(&ctx->topology, &mhd->base, NULL);
	h0 = fmd_head_create("mhd_vb_head0", 0);
	h0->presentation = FMD_HEAD_MLD;
	h0->port = p4;
	p4->head = h0;
	h1 = fmd_head_create("mhd_vb_head1", 1);
	h1->presentation = FMD_HEAD_SLD;
	snprintf(h1->attached_host_id, sizeof(h1->attached_host_id), "elsewhere");
	fmd_topology_add(&ctx->topology, &h0->base, &mhd->base);
	fmd_topology_add(&ctx->topology, &h1->base, &mhd->base);
	for (int i = 0; i < 3; i++) {
		snprintf(id, sizeof(id), "mhd_vb_ld%d", i);
		ld = fmd_ld_create(id, i);
		ld->binding_point_id = i < 2 ? 0 : 1;
		fmd_topology_add(&ctx->topology, &ld->base, &mhd->base);
	}

	sw->num_vcs = 1;
	sw->vcs[0].vcs_id = 0;
	sw->vcs[0].state = 0x01;
	sw->vcs[0].upstream_port_id = 0;
	sw->vcs[0].num_vppbs = 2;
	sw->vcs[0].vppbs[0] = (struct fmd_vppb){ .vppb_id = 0,
		.binding_status = FMD_VPPB_BOUND_PHYSICAL_PORT,
		.bound_port_id = 0, .bound_ld_id = 0xff };
	sw->vcs[0].vppbs[1] = (struct fmd_vppb){ .vppb_id = 1,
		.binding_status = FMD_VPPB_BOUND_LD,
		.bound_port_id = 4, .bound_ld_id = 1 };

	invalid = validate_logged(ctx, log, sizeof(log));
	CHECK(invalid == 0 && strstr(log, "doubtful topology: sw_vb: vPPB 1 of VCS 0 "
				     "is bound to LD 1 of head 0 of mhd_vb, which "
				     "presents an MLD"),
	      "an LD of a head that presents an MLD: %d rule(s) broken\n%s",
	      invalid, log);

	/* vPPB 0 is the USP vPPB: bound to the LD instead, it is refused */
	sw->vcs[0].vppbs[0] = sw->vcs[0].vppbs[1];
	sw->vcs[0].vppbs[0].vppb_id = 0;
	sw->vcs[0].vppbs[1] = (struct fmd_vppb){ .vppb_id = 1,
		.binding_status = FMD_VPPB_BOUND_PHYSICAL_PORT,
		.bound_port_id = 0, .bound_ld_id = 0xff };
	invalid = validate_logged(ctx, log, sizeof(log));
	CHECK(invalid == 1 && strstr(log, "vPPB 0 of VCS 0, the USP vPPB, is bound "
				     "to port 4 by LD, not to its USP 0"),
	      "vPPB 0 bound to an LD: %d rule(s) broken\n%s", invalid, log);

	fmd_ctx_free(ctx);
	report("validator rules on a head that presents an MLD and on vPPB 0", before);
}

/*
 * Bound LD ID: "Valid only when vPPB[Start vPPB] Binding Status is 03h;
 * otherwise, the value is FFh" (Table 7-34). A switch that puts something
 * else there for another status is read as FFh, and so are the vPPBs the
 * mock binds and unbinds; the validator refuses any other.
 */
static void test_bound_ld_sentinel(void)
{
	static const uint8_t port2_junk[3] = { 0x02, 2, 0x07 };
	static const uint8_t unbound_zero[3] = { 0x00, 0x00, 0x00 };
	static const uint8_t busy[3] = { 0x01, 4, 0x00 };
	static const uint8_t ld1[3] = { 0x03, 5, 1 };
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_switch *sw, *msw;
	struct fmd_vcs *vcs;
	char id[FMD_MAX_ID_LEN];
	int before = failures, rc, invalid;

	answer_identify(ep, 0x5100, 0x00);
	answer_switch_ports(ep, 6, 0x00, 0x00);
	answer_vcs(ep, 0, 0, port2_junk, unbound_zero);
	answer_vcs(ep, 2, 1, busy, ld1);
	fmd_discover(ctx);

	device_id(id, sizeof(id), 0x5100);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(sw, "no switch %s", id);
	if (!sw)
		goto out;

	vcs = fmd_switch_find_vcs(sw, 0);
	CHECK(vcs && vcs->num_vppbs == 3, "VCS 0");
	if (vcs) {
		CHECK(vcs->vppbs[0].bound_ld_id == 0xff,
		      "USP vPPB (02h): Bound LD ID %d", vcs->vppbs[0].bound_ld_id);
		CHECK(vcs->vppbs[1].binding_status == FMD_VPPB_BOUND_PHYSICAL_PORT &&
		      vcs->vppbs[1].bound_port_id == 2 &&
		      vcs->vppbs[1].bound_ld_id == 0xff,
		      "02h with 07h in Bound LD ID: port %d LD %d",
		      vcs->vppbs[1].bound_port_id, vcs->vppbs[1].bound_ld_id);
		CHECK(vcs->vppbs[2].binding_status == FMD_VPPB_UNBOUND &&
		      vcs->vppbs[2].bound_ld_id == 0xff,
		      "00h with 00h in Bound LD ID: LD %d",
		      vcs->vppbs[2].bound_ld_id);
	}
	vcs = fmd_switch_find_vcs(sw, 2);
	CHECK(vcs && vcs->num_vppbs == 3, "VCS 2");
	if (vcs) {
		/* Bound Port ID is valid only for 02h and 03h */
		CHECK(vcs->vppbs[1].binding_status == FMD_VPPB_BUSY &&
		      vcs->vppbs[1].bound_port_id == 0 &&
		      vcs->vppbs[1].bound_ld_id == 0xff,
		      "01h: port %d LD %d", vcs->vppbs[1].bound_port_id,
		      vcs->vppbs[1].bound_ld_id);
		CHECK(vcs->vppbs[2].binding_status == FMD_VPPB_BOUND_LD &&
		      vcs->vppbs[2].bound_port_id == 5 &&
		      vcs->vppbs[2].bound_ld_id == 1,
		      "03h: port %d LD %d", vcs->vppbs[2].bound_port_id,
		      vcs->vppbs[2].bound_ld_id);
	}

	/* a mock switch: what it binds as a whole and unbinds has LD FFh */
	fmd_ctx_free(ctx);
	ctx = new_mock_ctx();
	msw = fmd_switch_create("sw_sentinel");
	if (!msw) {
		printf("FAIL  cannot create a switch\n");
		exit(1);
	}
	fmd_topology_add(&ctx->topology, &msw->base, NULL);
	add_port(ctx, msw, 0, FMD_PORT_USP);
	add_port(ctx, msw, 4, FMD_PORT_DSP);
	msw->num_vcs = 1;
	msw->vcs[0].vcs_id = 0;
	msw->vcs[0].state = 0x01;
	msw->vcs[0].upstream_port_id = 0;
	msw->vcs[0].num_vppbs = 2;
	msw->vcs[0].vppbs[0] = (struct fmd_vppb){
		.vppb_id = 0, .binding_status = FMD_VPPB_BOUND_PHYSICAL_PORT,
		.bound_port_id = 0, .bound_ld_id = 0xff };
	msw->vcs[0].vppbs[1] = (struct fmd_vppb){
		.vppb_id = 1, .binding_status = FMD_VPPB_UNBOUND,
		.bound_ld_id = 0xff };

	rc = fmd_vppb_bind(ctx, msw, 0, 1, 4, 0xffff);
	CHECK(rc == 0 && msw->vcs[0].vppbs[1].binding_status ==
	      FMD_VPPB_BOUND_PHYSICAL_PORT &&
	      msw->vcs[0].vppbs[1].bound_ld_id == 0xff,
	      "mock bind of a whole port: %d, LD %d", rc,
	      msw->vcs[0].vppbs[1].bound_ld_id);
	rc = fmd_vppb_unbind(ctx, msw, 0, 1, 4, FMD_LD_NONE,
			     FMD_UNBIND_MANAGED_HOT_REMOVE);
	CHECK(rc == 0 && msw->vcs[0].vppbs[1].binding_status == FMD_VPPB_UNBOUND &&
	      msw->vcs[0].vppbs[1].bound_ld_id == 0xff,
	      "mock unbind: %d, LD %d", rc, msw->vcs[0].vppbs[1].bound_ld_id);

	/* in the background, too */
	msw->mock_bind_time_ms = 1;
	rc = fmd_vppb_bind(ctx, msw, 0, 1, 4, 0xffff);
	CHECK(rc == FMD_OP_STARTED &&
	      msw->vcs[0].vppbs[1].mock_next_ld_id == 0xff,
	      "mock background bind: %d, next LD %d", rc,
	      msw->vcs[0].vppbs[1].mock_next_ld_id);
	msw->vcs[0].vppbs[1] = (struct fmd_vppb){
		.vppb_id = 1, .binding_status = FMD_VPPB_BOUND_PHYSICAL_PORT,
		.bound_port_id = 4, .bound_ld_id = 0xff };
	rc = fmd_vppb_unbind(ctx, msw, 0, 1, 4, FMD_LD_NONE,
			     FMD_UNBIND_MANAGED_HOT_REMOVE);
	CHECK(rc == FMD_OP_STARTED &&
	      msw->vcs[0].vppbs[1].mock_next_ld_id == 0xff,
	      "mock background unbind: %d, next LD %d", rc,
	      msw->vcs[0].vppbs[1].mock_next_ld_id);
	msw->vcs[0].vppbs[1] = (struct fmd_vppb){
		.vppb_id = 1, .binding_status = FMD_VPPB_BOUND_PHYSICAL_PORT,
		.bound_port_id = 4, .bound_ld_id = 0xff };

	/* the validator: any other Bound LD ID on a 02h vPPB is refused */
	invalid = fmd_topology_validate(ctx);
	CHECK(invalid == 0, "%d rule(s) broken with LD FFh", invalid);
	msw->vcs[0].vppbs[1].bound_ld_id = 3;
	invalid = fmd_topology_validate(ctx);
	CHECK(invalid == 1, "%d rule(s) broken by Bound LD ID 3 on 02h", invalid);
	msw->vcs[0].vppbs[1].binding_status = FMD_VPPB_UNBOUND;
	invalid = fmd_topology_validate(ctx);
	CHECK(invalid == 1, "%d rule(s) broken by Bound LD ID 3 on 00h", invalid);
out:
	fmd_ctx_free(ctx);
	report("Bound LD ID is FFh unless Bound LD", before);
}

/*
 * Bound PID: "For PBR Switches when Binding Status is 04h: Bits[11:0]:
 * vPPB[Start vPPB] Bound PID ... Bits[15:12]: Reserved." (Table 7-34). The
 * two bytes at 5h are 34h F2h: PID 234h, and no port or LD.
 */
static void test_bound_pid_decode(void)
{
	static const uint8_t pid[3] = { 0x04, 0x34, 0xf2 };
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_switch *sw;
	struct fmd_vcs *vcs;
	char id[FMD_MAX_ID_LEN];
	int before = failures;

	answer_identify(ep, 0x5101, 0x00);
	answer_switch_ports(ep, 6, 0x00, 0x00);
	answer_vcs(ep, 0, 0, pid, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	fmd_discover(ctx);

	device_id(id, sizeof(id), 0x5101);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	vcs = sw ? fmd_switch_find_vcs(sw, 0) : NULL;
	CHECK(vcs && vcs->num_vppbs == 3, "no VCS 0");
	if (vcs) {
		struct fmd_vppb *vppb = &vcs->vppbs[1];

		CHECK(vppb->binding_status == FMD_VPPB_BOUND_PBR,
		      "status %d", vppb->binding_status);
		CHECK(vppb->bound_pbr_id == 0x234, "Bound PID %03xh",
		      vppb->bound_pbr_id);
		CHECK(vppb->bound_port_id == 0 && vppb->bound_ld_id == 0xff,
		      "a Bound PID read as port %d LD %d", vppb->bound_port_id,
		      vppb->bound_ld_id);
	}
	fmd_ctx_free(ctx);
	report("Bound PID of a vPPB", before);
}

/*
 * A VCS that is not enabled has no host: its USP ID is "Valid only when the
 * VCS is enabled" (Table 7-34). Its vPPBs are still read.
 */
static void test_disabled_vcs_has_no_host(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	char id[FMD_MAX_ID_LEN], host[FMD_MAX_ID_LEN + 16];
	struct fmd_switch *sw;
	struct fmd_vcs *vcs;
	int before = failures;

	answer_identify(ep, 0x5102, 0x00);
	answer_switch_ports(ep, 6, 0x00, 0x00);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs_state(ep, 2, 0x00, 1, unbound, unbound);
	fmd_discover(ctx);

	device_id(id, sizeof(id), 0x5102);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(sw, "no switch %s", id);
	if (!sw)
		goto out;
	vcs = fmd_switch_find_vcs(sw, 2);
	CHECK(sw->num_vcs == 2 && vcs && vcs->state == 0x00 &&
	      vcs->num_vppbs == 3, "VCS 2, disabled, not read");
	CHECK(ctx->topology.root->host_count == 1, "%d hosts",
	      ctx->topology.root->host_count);
	snprintf(host, sizeof(host), "%.50s_host0", id);
	CHECK(fmd_topology_find_host(&ctx->topology, host), "no host of VCS 0");
	snprintf(host, sizeof(host), "%.50s_host2", id);
	CHECK(!fmd_topology_find_host(&ctx->topology, host),
	      "a host for disabled VCS 2");
out:
	fmd_ctx_free(ctx);
	report("a disabled VCS has no host", before);
}

/*
 * A Binding Change that no task follows: a bind made by another FM,
 * through another CCI, or by the switch. The VCSs are read again, and the
 * vPPB is what the switch says.
 */
static void test_untracked_binding_change_refreshes(void)
{
	static const uint8_t port4[3] = { 0x02, 4, 0xff };
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5104);
	char id[FMD_MAX_ID_LEN];
	struct fmd_switch *sw;
	struct fmd_vcs *vcs;
	int before = failures;

	fmd_discover(ctx);
	device_id(id, sizeof(id), 0x5104);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(sw, "no switch %s", id);
	if (!sw)
		goto out;

	/* vPPB 2 of VCS 0, now bound to port 4, in the Informational log */
	answer_event(ep, virtual_switch_event, 0x21,
		     (uint8_t[6]){ 0, 2, 0x00, 0x02, 4, 0xff }, 6);
	answer_vcs(ep, 0, 0, port2, port4);
	answer_vcs(ep, 2, 1, unbound, unbound);
	fmd_switch_events_poll(ctx);

	vcs = fmd_switch_find_vcs(sw, 0);
	CHECK(vcs && vcs->vppbs[2].binding_status == FMD_VPPB_BOUND_PHYSICAL_PORT &&
	      vcs->vppbs[2].bound_port_id == 4,
	      "vPPB 2 of VCS 0 after an untracked Binding Change: status %d",
	      vcs ? (int)vcs->vppbs[2].binding_status : -1);
	CHECK(last_opcode(ep) == 0x5200, "the VCSs were not read: last %04xh",
	      last_opcode(ep));
out:
	fmd_ctx_free(ctx);
	report("a Binding Change no task follows reads the VCSs", before);
}

/*
 * A task that is lost: its switch is gone, or does not answer Background
 * Operation Status five times. When the switch is gone, or the vPPB read
 * then has settled, the task ends, its op is freed, and its Connection is
 * what the vPPB is: a DELETE answered 503 while it ran is accepted again.
 * The task ends on what the vPPB reads, as the switch was not asked how
 * it went.
 */
static void test_lost_task_frees_op(void)
{
	static const uint8_t ld1[3] = { 0x03, 5, 1 };
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5105);
	char id[FMD_MAX_ID_LEN], conn_id[FMD_CONN_ID_LEN];
	struct fmd_bind_key key;
	struct fmd_switch *sw;
	struct fmd_task *task;
	struct fmd_host *host;
	json_t *resp = NULL;
	unsigned int taken, then;
	int before = failures, rc;

	fmd_discover(ctx);
	device_id(id, sizeof(id), 0x5105);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	host = sw ? vcs_host(ctx, id, 2) : NULL;
	CHECK(sw && host, "no switch %s or host of VCS 2", id);
	if (!sw || !host)
		goto out;

	/*
	 * A bind of LD 1 of port 5 to vPPB 1 of VCS 2, and a switch that
	 * then does not answer 0002h. On the fifth failed poll the VCSs are
	 * read: the vPPB is bound.
	 */
	key = bind_key(id, 2, 1, 5, 1);
	fmd_conn_id_format(&key, conn_id, sizeof(conn_id));
	task = fmd_task_alloc(ctx, FMD_TASK_BIND, sw, &key);
	CHECK(task && task->before.read &&
	      task->before.status == FMD_VPPB_UNBOUND, "no task, or the vPPB "
	      "not read unbound before the bind");
	if (!task)
		goto out;
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	answer_rc(ep, 0x5201, CXLMI_RET_BACKGROUND);
	rc = fmd_vppb_bind(ctx, sw, 2, 1, 5, 1);
	CHECK(rc == FMD_OP_STARTED, "bind: %d", rc);
	task = fmd_task_activate(ctx, task, 0);
	CHECK(task, "no task");
	if (!task)
		goto out;

	/* the DELETE reads the vPPB being bound */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, (const uint8_t[3]){ 0x01, 0x00, 0xff }, unbound);
	rc = fmd_redfish_delete_connection(ctx, "CXL", conn_id, &resp);
	CHECK(rc == -3, "DELETE while binding: %d", rc);
	for (int i = 0; i < 4; i++)
		fmd_tasks_poll(ctx);
	CHECK(task->state == FMD_TASK_RUNNING, "four failed polls ended the task");
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld1, unbound);
	fmd_tasks_poll(ctx);
	CHECK(task->state == FMD_TASK_COMPLETED &&
	      strstr(task->message, "the switch was not asked"),
	      "task state %d: %s", task->state, task->message);
	CHECK(!ops_count(ctx) && conn_state(ctx, conn_id) >= 0 &&
	      conn_state(ctx, conn_id) != FMD_CONN_STARTING,
	      "the Connection of a bound vPPB after its task is lost: %d, %d ops",
	      conn_state(ctx, conn_id), ops_count(ctx));

	/*
	 * It is deleted, and the vPPB the switch bound is unbound: the reads
	 * of the DELETE and of the unbind, 5202h, and the read after it that
	 * shows the vPPB unbound, are taken.
	 */
	cxlmi_mock_get_stats(ep, NULL, &then);
	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, ld1, unbound);
	}
	answer_rc(ep, 0x5202, CXLMI_RET_SUCCESS);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	rc = fmd_redfish_delete_connection(ctx, "CXL", conn_id, &resp);
	cxlmi_mock_get_stats(ep, NULL, &taken);
	CHECK(rc == 0 && taken - then == 7 && !ops_count(ctx),
	      "DELETE after the task was lost: %d, %u responses taken",
	      rc, taken - then);
	json_decref(resp);
	resp = NULL;

	/* a bind whose switch is gone: nothing says it is bound */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	answer_rc(ep, 0x5201, CXLMI_RET_BACKGROUND);
	rc = fmd_vppb_bind(ctx, sw, 2, 2, 4, 0xffff);
	CHECK(rc == FMD_OP_STARTED, "bind: %d", rc);
	key = bind_key(id, 2, 2, 4, FMD_LD_NONE);
	fmd_conn_id_format(&key, conn_id, sizeof(conn_id));
	task = fmd_task_start(ctx, FMD_TASK_BIND, sw, &key, 0);
	CHECK(task, "no task");
	if (!task)
		goto out;
	CHECK(conn_state(ctx, conn_id) == FMD_CONN_STARTING, "%s: %d", conn_id,
	      conn_state(ctx, conn_id));
	snprintf(task->switch_id, sizeof(task->switch_id), "no_such_switch");
	fmd_tasks_poll(ctx);
	CHECK(task->state == FMD_TASK_EXCEPTION, "task state %d", task->state);
	CHECK(conn_state(ctx, conn_id) < 0 && !ops_count(ctx),
	      "a Connection is left Starting by a task whose switch is gone");

	/*
	 * An unbind lost the same way, of a vPPB the switch then reads as
	 * unbound: the Connection is gone. One still bound stands, and
	 * DELETE is accepted again.
	 */
	key = bind_key(id, 2, 1, 5, 1);
	fmd_conn_id_format(&key, conn_id, sizeof(conn_id));
	for (int unbinds = 0; unbinds < 2; unbinds++) {
		bool done = unbinds == 0;

		/* the vPPB is read bound first, as a DELETE does */
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, ld1, unbound);
		fmd_vcs_refresh(ctx, sw);
		task = fmd_task_start(ctx, FMD_TASK_UNBIND, sw, &key, 1);
		CHECK(task, "no task");
		if (!task)
			goto out;
		for (int i = 0; i < 4; i++)
			fmd_tasks_poll(ctx);
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, done ? unbound : ld1, unbound);
		fmd_tasks_poll(ctx);
		CHECK(task->state == (done ? FMD_TASK_COMPLETED : FMD_TASK_EXCEPTION) &&
		      !ops_count(ctx),
		      "task state %d, %d ops", task->state, ops_count(ctx));
		if (done) {
			CHECK(conn_state(ctx, conn_id) < 0,
			      "a Connection stands after its vPPB was unbound");
		} else {
			CHECK(conn_state(ctx, conn_id) >= 0 &&
			      conn_state(ctx, conn_id) != FMD_CONN_UPDATING,
			      "a Connection stays Updating after its unbind was lost: %d",
			      conn_state(ctx, conn_id));
			for (int i = 0; i < 2; i++) {
				answer_vcs(ep, 0, 0, port2, unbound);
				answer_vcs(ep, 2, 1, ld1, unbound);
			}
			answer_rc(ep, 0x5202, CXLMI_RET_SUCCESS);
			answer_vcs(ep, 0, 0, port2, unbound);
			answer_vcs(ep, 2, 1, unbound, unbound);
			rc = fmd_redfish_delete_connection(ctx, "CXL", conn_id, &resp);
			CHECK(rc == 0, "DELETE after the unbind was lost: %d", rc);
			json_decref(resp);
			resp = NULL;
		}
	}

out:
	fmd_ctx_free(ctx);
	report("a lost task frees its op", before);
}

/*
 * A task is judged on the vPPB as read after the switch says the operation
 * is over, and only on such a read (Review F08). Switch @serial, a bind of
 * LD 1 of port 5 to vPPB 1 of VCS 2 (@unbind: an unbind of it, bound), the
 * Connection's ID in @cid.
 */
static const uint8_t vppb_busy[3] = { 0x01, 0x00, 0xff };
static const uint8_t vppb_ld1[3] = { 0x03, 5, 1 };

static struct fmd_task *task_on(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
				uint64_t serial, bool unbind, char *cid,
				struct fmd_switch **swp)
{
	char id[FMD_MAX_ID_LEN];
	struct fmd_vppb_seen seen;
	struct fmd_bind_key key;
	struct fmd_switch *sw;

	fmd_discover(ctx);
	device_id(id, sizeof(id), serial);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	*swp = sw;
	if (!sw)
		return NULL;
	key = bind_key(id, 2, 1, 5, 1);
	fmd_conn_id_format(&key, cid, FMD_CONN_ID_LEN);
	if (unbind) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, vppb_ld1, unbound);
		fmd_vcs_refresh(ctx, sw);
		return fmd_task_start(ctx, FMD_TASK_UNBIND, sw, &key, 1);
	}
	fmd_vppb_seen(sw, 2, 1, &seen);
	fmd_binding_op_add(ctx, &key, FMD_BIND_OP_BIND, 0, NULL, &seen);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	answer_rc(ep, 0x5201, CXLMI_RET_BACKGROUND);
	if (fmd_vppb_bind(ctx, sw, 2, 1, 5, 1) != FMD_OP_STARTED)
		return NULL;
	return fmd_task_start(ctx, FMD_TASK_BIND, sw, &key, 0);
}

/* the switch says it is over, with Success, and the vPPB reads what was asked */
static void task_done(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep, bool unbind)
{
	answer_bg_status(ep, false, 100, unbind ? 0x5202 : 0x5201, CXLMI_RET_SUCCESS);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbind ? unbound : vppb_ld1, unbound);
	fmd_tasks_poll(ctx);
}

static void test_task_fresh_observation(void)
{
	int before = failures;

	for (int unbind = 0; unbind < 2; unbind++) {
		const char *what = unbind ? "unbind" : "bind";
		enum fmd_conn_state during = unbind ? FMD_CONN_UPDATING : FMD_CONN_STARTING;
		struct fmd_ctx *ctx;
		struct cxlmi_endpoint *ep;
		struct fmd_switch *sw;
		struct fmd_task *task;
		char cid[FMD_CONN_ID_LEN];
		unsigned int sent;

		/*
		 * 0002h says it is over with Success, and neither VCS can be
		 * read: what is known of the vPPB is from before, which says
		 * nothing of the outcome. The task goes on, and ends when the
		 * vPPB is read.
		 */
		ctx = new_ctx();
		ep = new_switch(ctx, 0x5f10 + unbind);
		task = task_on(ctx, ep, 0x5f10 + unbind, unbind, cid, &sw);
		CHECK(task, "%s: no task", what);
		if (task) {
			answer_bg_status(ep, false, 100, unbind ? 0x5202 : 0x5201,
					 CXLMI_RET_SUCCESS);
			answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
			answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
			fmd_tasks_poll(ctx);
			CHECK(task->state == FMD_TASK_RUNNING && ops_count(ctx) == 1 &&
			      conn_state(ctx, cid) == (int)during,
			      "%s over, VCSs not read: task %d (%s), %d ops, "
			      "Connection %d", what, task->state, task->message,
			      ops_count(ctx), conn_state(ctx, cid));
			task_done(ctx, ep, unbind);
			CHECK(task->state == FMD_TASK_COMPLETED && !ops_count(ctx) &&
			      task->percent == 100,
			      "%s read at last: task %d (%s)", what, task->state,
			      task->message);
		}
		fmd_ctx_free(ctx);

		/*
		 * A Binding Change of the vPPB, in the Informational log, from
		 * before: its 33h-35h are not what the task asked for (an
		 * earlier unbind of it, for a bind; an earlier bind, for an
		 * unbind), and the vPPB reads 01h. The task goes on, and the
		 * next poll asks the switch.
		 */
		ctx = new_ctx();
		ep = new_switch(ctx, 0x5f12 + unbind);
		task = task_on(ctx, ep, 0x5f12 + unbind, unbind, cid, &sw);
		CHECK(task, "%s: no task", what);
		if (task) {
			if (unbind)
				answer_event(ep, virtual_switch_event, 0x31,
					     (uint8_t[6]){ 2, 1, 0x00, 0x03, 5, 1 }, 6);
			else
				answer_event(ep, virtual_switch_event, 0x31,
					     (uint8_t[6]){ 2, 1, 0x00, 0x00, 0, 0xff }, 6);
			answer_vcs(ep, 0, 0, port2, unbound);
			answer_vcs(ep, 2, 1, vppb_busy, unbound);
			fmd_switch_events_poll(ctx);
			CHECK(task->state == FMD_TASK_RUNNING && ops_count(ctx) == 1 &&
			      task->percent != 100,
			      "%s, a record from before: task %d (%s) at %d%%", what,
			      task->state, task->message, task->percent);
			/* turned away, not taken for the end and then not seen */
			CHECK(!task->unobserved, "%s: a record from before was "
			      "taken for the end of the task", what);

			/*
			 * A Warning record (a failure) that shows what the task
			 * asked for, and a record that shows 01h: neither can
			 * be its end, and both are turned away.
			 */
			answer_no_events(ep, false);
			if (unbind)
				answer_event(ep, virtual_switch_event, 0x32,
					     (uint8_t[6]){ 2, 1, 0x00, 0x00, 0, 0xff }, 6);
			else
				answer_event(ep, virtual_switch_event, 0x32,
					     (uint8_t[6]){ 2, 1, 0x00, 0x03, 5, 1 }, 6);
			answer_vcs(ep, 0, 0, port2, unbound);
			answer_vcs(ep, 2, 1, vppb_busy, unbound);
			fmd_switch_events_poll(ctx);
			CHECK(task->state == FMD_TASK_RUNNING && !task->unobserved,
			      "%s: a Warning record of what was asked was taken: "
			      "task %d (%s)", what, task->state, task->message);
			answer_event(ep, virtual_switch_event, 0x33,
				     (uint8_t[6]){ 2, 1, 0x00, 0x01, 0, 0xff }, 6);
			answer_vcs(ep, 0, 0, port2, unbound);
			answer_vcs(ep, 2, 1, vppb_busy, unbound);
			fmd_switch_events_poll(ctx);
			CHECK(task->state == FMD_TASK_RUNNING && !task->unobserved,
			      "%s: a record of 01h was taken: task %d (%s)", what,
			      task->state, task->message);
			cxlmi_mock_clear_responses(ep);
			sent = commands_sent(ep);
			task_done(ctx, ep, unbind);
			CHECK(commands_sent(ep) > sent &&
			      task->state == FMD_TASK_COMPLETED && !ops_count(ctx),
			      "%s after the record: task %d (%s)", what,
			      task->state, task->message);
		}
		fmd_ctx_free(ctx);

		/*
		 * 0002h says it is over, and the vPPB still reads 01h: the
		 * operation is not over, and the task goes on.
		 */
		ctx = new_ctx();
		ep = new_switch(ctx, 0x5f14 + unbind);
		task = task_on(ctx, ep, 0x5f14 + unbind, unbind, cid, &sw);
		CHECK(task, "%s: no task", what);
		if (task) {
			answer_bg_status(ep, false, 100, unbind ? 0x5202 : 0x5201,
					 CXLMI_RET_SUCCESS);
			answer_vcs(ep, 0, 0, port2, unbound);
			answer_vcs(ep, 2, 1, vppb_busy, unbound);
			fmd_tasks_poll(ctx);
			CHECK(task->state == FMD_TASK_RUNNING && ops_count(ctx) == 1 &&
			      conn_state(ctx, cid) == (int)during,
			      "%s over and the vPPB at 01h: task %d (%s), Connection %d",
			      what, task->state, task->message, conn_state(ctx, cid));
			task_done(ctx, ep, unbind);
			CHECK(task->state == FMD_TASK_COMPLETED, "%s: task %d (%s)",
			      what, task->state, task->message);
		}
		fmd_ctx_free(ctx);

		/*
		 * Five failed reads of 0002h, the vPPB at 01h when it is read
		 * after the fifth: it is still being bound or unbound. The
		 * task is Interrupted with its op, and the switch is no longer
		 * asked; the next read of the VCSs that sees the vPPB settled
		 * ends it (test_lost_task_interrupted).
		 */
		ctx = new_ctx();
		ep = new_switch(ctx, 0x5f16 + unbind);
		task = task_on(ctx, ep, 0x5f16 + unbind, unbind, cid, &sw);
		CHECK(task, "%s: no task", what);
		if (task) {
			for (int i = 0; i < 4; i++)
				fmd_tasks_poll(ctx);
			answer_vcs(ep, 0, 0, port2, unbound);
			answer_vcs(ep, 2, 1, vppb_busy, unbound);
			fmd_tasks_poll(ctx);
			CHECK(task->state != FMD_TASK_EXCEPTION && ops_count(ctx) == 1 &&
			      conn_state(ctx, cid) == (int)during,
			      "%s lost with the vPPB at 01h: task %d (%s), %d ops, "
			      "Connection %d", what, task->state, task->message,
			      ops_count(ctx), conn_state(ctx, cid));
			CHECK(task->state == FMD_TASK_INTERRUPTED &&
			      ctx->binding_ops && ctx->binding_ops->lost,
			      "%s lost with the vPPB at 01h: task %d", what,
			      task->state);
			answer_vcs(ep, 0, 0, port2, unbound);
			answer_vcs(ep, 2, 1, unbind ? unbound : vppb_ld1, unbound);
			fmd_vcs_refresh(ctx, sw);
			CHECK(task->state == FMD_TASK_COMPLETED && !ops_count(ctx),
			      "%s, then settled: task %d (%s)", what, task->state,
			      task->message);
		}
		fmd_ctx_free(ctx);

		/*
		 * 0002h says it is over five times, and the VCSs are never
		 * read: the task is not followed for ever.
		 */
		ctx = new_ctx();
		ep = new_switch(ctx, 0x5f18 + unbind);
		task = task_on(ctx, ep, 0x5f18 + unbind, unbind, cid, &sw);
		CHECK(task, "%s: no task", what);
		if (task) {
			for (int i = 0; i < 5; i++) {
				answer_bg_status(ep, false, 100,
						 unbind ? 0x5202 : 0x5201,
						 CXLMI_RET_SUCCESS);
				fmd_tasks_poll(ctx);
			}
			CHECK(task->state == FMD_TASK_INTERRUPTED && ops_count(ctx) == 1,
			      "%s never seen: task %d, %d ops", what, task->state,
			      ops_count(ctx));
		}
		fmd_ctx_free(ctx);
	}
	report("a task is judged on a fresh read of its vPPB", before);
}

/*
 * A task whose switch does not answer Background Operation Status, while
 * its vPPB reads 01h, is Interrupted and keeps its op (Review F08): the
 * Connection stays Starting or Updating, a DELETE is still 503, and the
 * first read of the VCSs that sees the vPPB settled ends the task on it.
 */
static struct fmd_task *task_interrupted(struct fmd_ctx *ctx,
					 struct cxlmi_endpoint *ep, uint64_t serial,
					 bool unbind, char *cid,
					 struct fmd_switch **sw)
{
	struct fmd_task *task = task_on(ctx, ep, serial, unbind, cid, sw);

	if (!task)
		return NULL;
	for (int i = 0; i < 4; i++)
		fmd_tasks_poll(ctx);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_busy, unbound);
	fmd_tasks_poll(ctx);
	return task;
}

/* the switch is gone: what it did is not known */
static void task_monitor_as_sync_switch_gone(int unbind, const char *what)
{
	uint64_t serial = 0x5f60 + unbind;
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, serial);
	char cid[FMD_CONN_ID_LEN], loc[128];
	struct fmd_switch *sw;
	struct fmd_task *task;
	json_t *resp = NULL;
	const char *msg;
	int status;

	task = task_on(ctx, ep, serial, unbind, cid, &sw);
	CHECK(task, "%s: no task", what);
	if (task) {
		snprintf(task->switch_id, sizeof(task->switch_id),
			 "no_such_switch");
		fmd_tasks_poll(ctx);
		status = fmd_redfish_task_monitor(ctx, task->id, &resp,
						  loc, sizeof(loc));
		msg = json_string_value(json_object_get(
			json_object_get(resp, "error"), "message"));
		CHECK(task->state == FMD_TASK_EXCEPTION &&
		      task->outcome == FMD_TASK_UNKNOWN && status == 500 &&
		      msg && !strncmp(msg, "Outcome unknown: ", 17),
		      "%s whose switch is gone: %d, %s", what, status,
		      msg ? msg : "(no message)");
		json_decref(resp);
	}
	fmd_ctx_free(ctx);
}

/*
 * A task's monitor answers, once the task is over, "The headers and
 * response body of the initial operation, as if it had completed
 * synchronously" (DSP0266 1.25.0 Section 12.2; Review F18): a bind or
 * unbind the switch finished with a return code is answered as when the
 * switch answers with it at once (fmd_redfish_vppb_failure(), which the
 * POST and DELETE use too). Invalid Input, Unsupported and Busy were 500.
 * One whose switch is gone is 500, "Outcome unknown".
 */
static void test_task_monitor_as_sync(void)
{
	static const struct {
		uint16_t rc;
		int status;
	} cases[] = {
		{ CXLMI_RET_INPUT, 400 },
		{ CXLMI_RET_UNSUPPORTED, 501 },
		{ CXLMI_RET_BUSY, 503 },
		{ CXLMI_RET_INTERNAL, 500 },
	};
	int before = failures;

	for (int unbind = 0; unbind < 2; unbind++) {
		const char *what = unbind ? "unbind" : "bind";
		enum fmd_task_kind kind = unbind ? FMD_TASK_UNBIND : FMD_TASK_BIND;

		for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
			uint64_t serial = 0x5f40 + unbind * 8 + i;
			struct fmd_ctx *ctx = new_ctx();
			struct cxlmi_endpoint *ep = new_switch(ctx, serial);
			char cid[FMD_CONN_ID_LEN], loc[128];
			json_t *resp = NULL, *sync = NULL;
			struct fmd_switch *sw;
			struct fmd_task *task;
			unsigned int sync_status;
			int status;

			task = task_on(ctx, ep, serial, unbind, cid, &sw);
			CHECK(task, "%s: no task", what);
			if (!task) {
				fmd_ctx_free(ctx);
				continue;
			}
			/* over, with the code; the vPPB as it was */
			answer_bg_status(ep, false, 100, unbind ? 0x5202 : 0x5201,
					 cases[i].rc);
			answer_vcs(ep, 0, 0, port2, unbound);
			answer_vcs(ep, 2, 1, unbind ? vppb_ld1 : unbound, unbound);
			fmd_tasks_poll(ctx);
			CHECK(task->state == FMD_TASK_EXCEPTION &&
			      task->outcome == FMD_TASK_RC && task->rc == cases[i].rc,
			      "%s ended with %u: task %d (%s), outcome %d", what,
			      cases[i].rc, task->state, task->message, task->outcome);

			status = fmd_redfish_task_monitor(ctx, task->id, &resp, loc,
							  sizeof(loc));
			sync_status = fmd_redfish_vppb_failure(kind,
						fmd_vppb_errno(cases[i].rc), &sync);
			CHECK(status == cases[i].status &&
			      status == (int)sync_status && resp && sync &&
			      json_equal(resp, sync) && !loc[0],
			      "%s ended with %u: the monitor answers %d, not %d as "
			      "at once", what, cases[i].rc, status, cases[i].status);
			json_decref(resp);
			json_decref(sync);
			fmd_ctx_free(ctx);
		}

		task_monitor_as_sync_switch_gone(unbind, what);
	}
	report("a task monitor answers as the request would have at once", before);
}

static void test_lost_task_interrupted(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5f20);
	char cid[FMD_CONN_ID_LEN], loc[128], sw_id[FMD_MAX_ID_LEN];
	struct fmd_switch *sw;
	struct fmd_task *task;
	struct fmd_bind_key key;
	json_t *resp = NULL;
	unsigned int sent;
	int before = failures, rc;

	/* S1: a bind lost with the vPPB at 01h */
	task = task_interrupted(ctx, ep, 0x5f20, false, cid, &sw);
	CHECK(task, "no task");
	if (!task)
		goto out;
	CHECK(task->state == FMD_TASK_INTERRUPTED && ops_count(ctx) == 1 &&
	      ctx->binding_ops->lost && conn_state(ctx, cid) == FMD_CONN_STARTING &&
	      !fmd_tasks_running(ctx),
	      "a bind lost with the vPPB at 01h: task %d (%s), %d ops, Connection %d",
	      task->state, task->message, ops_count(ctx), conn_state(ctx, cid));

	/* as served: Interrupted, not complete */
	resp = fmd_redfish_task(ctx, task->id);
	CHECK(resp && !strcmp(json_string_value(json_object_get(resp, "TaskState")),
			      "Interrupted") &&
	      !json_object_get(resp, "EndTime") && !json_object_get(resp, "TaskStatus") &&
	      json_object_get(resp, "Messages") && json_object_get(resp, "Links"),
	      "an Interrupted task as served");
	json_decref(resp);
	resp = NULL;
	rc = fmd_redfish_task_monitor(ctx, task->id, &resp, loc, sizeof(loc));
	CHECK(rc == 202 && strstr(loc, "/TaskMonitors/"),
	      "the monitor of an Interrupted task: %d", rc);
	json_decref(resp);
	resp = NULL;

	/* the switch is not asked about it again */
	answer_bg_status(ep, false, 100, 0x5201, CXLMI_RET_SUCCESS);
	sent = commands_sent(ep);
	for (int i = 0; i < 3; i++)
		fmd_tasks_poll(ctx);
	CHECK(commands_sent(ep) == sent, "%u commands sent for an Interrupted task",
	      commands_sent(ep) - sent);
	cxlmi_mock_clear_responses(ep);

	/* DELETE while the vPPB still reads 01h: 503, nothing sent */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_busy, unbound);
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	CHECK(rc == -3 && last_opcode(ep) == 0x5200 &&
	      task->state == FMD_TASK_INTERRUPTED,
	      "DELETE of an Interrupted bind: %d, last %04xh", rc, last_opcode(ep));

	/*
	 * The switch's Binding Change record: no task is Running to take it,
	 * so the VCSs are read, and the vPPB, bound to what was asked, ends
	 * the task. The binding is cxl-fmd's.
	 */
	answer_event(ep, virtual_switch_event, 0x41,
		     (uint8_t[6]){ 2, 1, 0x00, 0x03, 5, 1 }, 6);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_ld1, unbound);
	fmd_switch_events_poll(ctx);
	device_id(sw_id, sizeof(sw_id), 0x5f20);
	key = bind_key(sw_id, 2, 1, 5, 1);
	CHECK(task->state == FMD_TASK_COMPLETED && task->percent == 100 &&
	      task->end && !ops_count(ctx) && conn_state(ctx, cid) >= 0 &&
	      conn_state(ctx, cid) != FMD_CONN_STARTING &&
	      fmd_binding_mark_find(ctx, &key),
	      "an Interrupted bind, then the vPPB bound: task %d (%s), %d ops, "
	      "Connection %d", task->state, task->message, ops_count(ctx),
	      conn_state(ctx, cid));
	fmd_ctx_free(ctx);

	/* one that the vPPB, read, shows did not happen */
	ctx = new_ctx();
	ep = new_switch(ctx, 0x5f21);
	task = task_interrupted(ctx, ep, 0x5f21, false, cid, &sw);
	CHECK(task && task->state == FMD_TASK_INTERRUPTED, "no Interrupted task");
	if (!task)
		goto out;
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	fmd_vcs_refresh(ctx, sw);
	CHECK(task->state == FMD_TASK_EXCEPTION && !ops_count(ctx) &&
	      conn_state(ctx, cid) < 0 && strstr(task->message, "not bound"),
	      "an Interrupted bind, then the vPPB unbound: task %d (%s)",
	      task->state, task->message);

	/* a read that fails settles nothing */
	task = task_interrupted(ctx, ep, 0x5f21, false, cid, &sw);
	CHECK(task && task->state == FMD_TASK_INTERRUPTED, "no Interrupted task");
	if (!task)
		goto out;
	answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	fmd_vcs_refresh(ctx, sw);
	CHECK(task->state == FMD_TASK_INTERRUPTED && ops_count(ctx) == 1,
	      "an Interrupted task ended by a read that failed: %d", task->state);

	/* its switch is gone: the next poll ends it, and its op */
	snprintf(task->switch_id, sizeof(task->switch_id), "no_such_switch");
	fmd_tasks_poll(ctx);
	CHECK(task->state == FMD_TASK_EXCEPTION && !ops_count(ctx),
	      "an Interrupted task whose switch is gone: %d, %d ops",
	      task->state, ops_count(ctx));
	fmd_ctx_free(ctx);

	/*
	 * An unbind lost the same way; the vPPB then still reads bound. A
	 * DELETE reads the VCSs first: the task ends, and the DELETE is sent.
	 */
	ctx = new_ctx();
	ep = new_switch(ctx, 0x5f22);
	task = task_interrupted(ctx, ep, 0x5f22, true, cid, &sw);
	CHECK(task && task->state == FMD_TASK_INTERRUPTED &&
	      conn_state(ctx, cid) == FMD_CONN_UPDATING,
	      "an unbind lost with the vPPB at 01h: %d, Connection %d",
	      task ? (int)task->state : -1, conn_state(ctx, cid));
	if (!task)
		goto out;
	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, vppb_ld1, unbound);
	}
	answer_rc(ep, 0x5202, CXLMI_RET_SUCCESS);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	CHECK(task->state == FMD_TASK_EXCEPTION && strstr(task->message, "still bound") &&
	      rc == 0 && !ops_count(ctx),
	      "DELETE once the vPPB of an Interrupted unbind settled: %d, task %d (%s)",
	      rc, task->state, task->message);
	fmd_ctx_free(ctx);

	/*
	 * #Cxl.ForceUnbind of an Interrupted managed unbind: option 2h is
	 * sent, and the task is followed again from there to its end.
	 */
	ctx = new_ctx();
	ep = new_switch(ctx, 0x5f23);
	task = task_interrupted(ctx, ep, 0x5f23, true, cid, &sw);
	CHECK(task && task->state == FMD_TASK_INTERRUPTED, "no Interrupted task");
	if (!task)
		goto out;
	/*
	 * the switch is busy: 503, and the task Interrupted as it was. The
	 * vPPB reads 01h at both reads, and the unbind under way is this
	 * Connection's: option 2h is sent all the same.
	 */
	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, vppb_busy, unbound);
	}
	answer_rc(ep, 0x5202, CXLMI_RET_BUSY);
	rc = fmd_redfish_action_force_unbind(ctx, "CXL", cid, &resp);
	CHECK(rc == -3 && task->state == FMD_TASK_INTERRUPTED && ops_count(ctx) == 1 &&
	      ctx->binding_ops->lost && ctx->binding_ops->unbind_option == 1,
	      "ForceUnbind of an Interrupted unbind, Busy: %d, task %d", rc,
	      task->state);
	json_decref(resp);
	resp = NULL;

	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, vppb_busy, unbound);
	}
	answer_rc(ep, 0x5202, CXLMI_RET_BACKGROUND);
	rc = fmd_redfish_action_force_unbind(ctx, "CXL", cid, &resp);
	CHECK(rc == FMD_OP_STARTED && resp &&
	      !strcmp(json_string_value(json_object_get(resp, "Id")), task->id) &&
	      task->state == FMD_TASK_RUNNING && ops_count(ctx) == 1 &&
	      !ctx->binding_ops->lost && ctx->binding_ops->unbind_option == 2,
	      "ForceUnbind of an Interrupted unbind: %d, task %d", rc, task->state);
	json_decref(resp);
	resp = NULL;
	task_done(ctx, ep, true);
	CHECK(task->state == FMD_TASK_COMPLETED && !ops_count(ctx) &&
	      conn_state(ctx, cid) < 0,
	      "the forced unbind, over: task %d (%s)", task->state, task->message);
out:
	json_decref(resp);
	fmd_ctx_free(ctx);
	report("a lost task is Interrupted, keeps its op, and is settled by a read",
	       before);
}

/*
 * A bind or an unbind records its vPPB as read before the command is sent
 * (Review F08.7b): the op has it, and the task carries it. A vPPB that
 * already read what was asked then, or that was not read, reads the same
 * whether or not the switch carried the command out: without the switch's
 * word, the task's outcome is not known, and a Binding Change record that
 * shows it is not taken for the end of the task.
 */
static bool seen_is(const struct fmd_vppb_seen *seen, bool read,
		    enum fmd_vppb_binding_status status, uint8_t port_id,
		    uint16_t ld_id)
{
	if (!read)
		return !seen->read;
	return seen->read && seen->status == status &&
	       seen->port_id == port_id && seen->ld_id == ld_id;
}

/* @sw's VCS 2 read with vPPB 1 as @vppb1 */
static void read_vppb1(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
		       struct fmd_switch *sw, const uint8_t *vppb1)
{
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb1, unbound);
	fmd_vcs_refresh(ctx, sw);
}

/* four polls that 0002h does not answer, and a fifth: the task is lost */
static void lose_task(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
		      const uint8_t *vppb1)
{
	for (int i = 0; i < 4; i++)
		fmd_tasks_poll(ctx);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb1, unbound);
	fmd_tasks_poll(ctx);
}

static void test_task_before_state(void)
{
	char sw_id[FMD_MAX_ID_LEN], body[512], cid[FMD_CONN_ID_LEN], loc[128];
	struct cxlmi_endpoint *ep;
	struct fmd_bind_key key;
	struct fmd_switch *sw;
	struct fmd_host *host;
	struct fmd_task *task;
	struct fmd_ctx *ctx;
	json_t *resp = NULL;
	const char *msg;
	int before = failures, rc;

	/* POST: the vPPB, read unbound, is recorded before 5201h is sent */
	ctx = new_ctx();
	ep = new_switch(ctx, 0x5f30);
	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	answer_ld_allocations(ep, 2, 0, 4);
	fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x5f30);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	host = sw ? vcs_host(ctx, sw_id, 2) : NULL;
	CHECK(sw && host, "no switch or host of VCS 2");
	if (!sw || !host)
		goto out;
	snprintf(body, sizeof(body),
		 "{\"Links\": {\"InitiatorEndpoints\": [{\"@odata.id\": \"/redfish/v1/Fabrics/CXL/Endpoints/%s\"}], "
		 "\"TargetEndpoints\": [{\"@odata.id\": \"/redfish/v1/Fabrics/CXL/Endpoints/%.32s_port5_dev_ld1\"}]}}",
		 host->base.id, sw_id);
	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, unbound, unbound);
	}
	answer_rc(ep, 0x5201, CXLMI_RET_BACKGROUND);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_busy, unbound);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	task = ctx->tasks;
	CHECK(rc == FMD_OP_STARTED && task && ops_count(ctx) == 1 &&
	      seen_is(&ctx->binding_ops->before, true, FMD_VPPB_UNBOUND, 0,
		      FMD_LD_NONE) &&
	      seen_is(&task->before, true, FMD_VPPB_UNBOUND, 0, FMD_LD_NONE),
	      "POST: %d, the vPPB before the bind not recorded unbound", rc);
	json_decref(resp);
	resp = NULL;
	cxlmi_mock_clear_responses(ep);
	if (!task)
		goto out;
	task_done(ctx, ep, false);
	CHECK(task->state == FMD_TASK_COMPLETED, "the bind: task %d (%s)",
	      task->state, task->message);

	/* DELETE: the vPPB, read bound to LD 1 of port 5, before 5202h */
	snprintf(cid, sizeof(cid), "%s_vcs2_vppb1_p5_ld1", sw_id);
	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, vppb_ld1, unbound);
	}
	answer_rc(ep, 0x5202, CXLMI_RET_BACKGROUND);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_busy, unbound);
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	task = ctx->tasks;
	CHECK(rc == FMD_OP_STARTED && task && task->kind == FMD_TASK_UNBIND &&
	      ops_count(ctx) == 1 &&
	      seen_is(&ctx->binding_ops->before, true, FMD_VPPB_BOUND_LD, 5, 1) &&
	      seen_is(&task->before, true, FMD_VPPB_BOUND_LD, 5, 1),
	      "DELETE: %d, the vPPB before the unbind not recorded bound", rc);
	json_decref(resp);
	resp = NULL;
	fmd_ctx_free(ctx);

	/*
	 * A bind of a vPPB that read bound to what was asked before it, lost:
	 * the vPPB, read bound to it, says nothing of the bind. Exception,
	 * the outcome not known, and the binding not cxl-fmd's.
	 */
	ctx = new_ctx();
	ep = new_switch(ctx, 0x5f31);
	fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x5f31);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	CHECK(sw, "no switch %s", sw_id);
	if (!sw)
		goto out;
	key = bind_key(sw_id, 2, 1, 5, 1);
	read_vppb1(ctx, ep, sw, vppb_ld1);
	task = fmd_task_start(ctx, FMD_TASK_BIND, sw, &key, 0);
	CHECK(task && seen_is(&task->before, true, FMD_VPPB_BOUND_LD, 5, 1),
	      "no task, or the vPPB before it not recorded");
	if (!task)
		goto out;
	lose_task(ctx, ep, vppb_ld1);
	CHECK(task->state == FMD_TASK_EXCEPTION &&
	      task->outcome == FMD_TASK_UNPROVEN && !ops_count(ctx) &&
	      strstr(task->message, "not known") &&
	      !fmd_binding_mark_find(ctx, &key),
	      "a lost bind of a vPPB bound before: task %d (%s)", task->state,
	      task->message);

	/* its monitor: 500, "Outcome unknown" */
	rc = fmd_redfish_task_monitor(ctx, task->id, &resp, loc, sizeof(loc));
	msg = json_string_value(json_object_get(json_object_get(resp, "error"),
						"message"));
	CHECK(rc == 500 && msg &&
	      !strncmp(msg, "Outcome unknown: The vPPB is bound", 34) &&
	      !strstr(msg, "before it went"),
	      "the monitor of a bind not shown done: %d, %s", rc,
	      msg ? msg : "(no message)");
	json_decref(resp);
	resp = NULL;

	/* an unbind of a vPPB that read unbound before it, likewise */
	read_vppb1(ctx, ep, sw, unbound);
	task = fmd_task_start(ctx, FMD_TASK_UNBIND, sw, &key, 1);
	CHECK(task && seen_is(&task->before, true, FMD_VPPB_UNBOUND, 0,
			      FMD_LD_NONE), "no task, or no before");
	if (!task)
		goto out;
	lose_task(ctx, ep, unbound);
	CHECK(task->state == FMD_TASK_EXCEPTION &&
	      task->outcome == FMD_TASK_UNPROVEN && !ops_count(ctx),
	      "a lost unbind of a vPPB unbound before: task %d (%s)",
	      task->state, task->message);

	/*
	 * A bind whose VCS could not be read before it, Interrupted with the
	 * vPPB at 01h, then read bound to what was asked (the reconcile of
	 * fmd_vcs_refresh()): not known either.
	 */
	answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	fmd_vcs_refresh(ctx, sw);
	task = fmd_task_start(ctx, FMD_TASK_BIND, sw, &key, 0);
	CHECK(task && seen_is(&task->before, false, 0, 0, 0),
	      "no task, or a vPPB not read recorded as read");
	if (!task)
		goto out;
	lose_task(ctx, ep, vppb_busy);
	CHECK(task->state == FMD_TASK_INTERRUPTED, "not Interrupted: %d (%s)",
	      task->state, task->message);
	read_vppb1(ctx, ep, sw, vppb_ld1);
	CHECK(task->state == FMD_TASK_EXCEPTION &&
	      task->outcome == FMD_TASK_UNPROVEN && !ops_count(ctx),
	      "an Interrupted bind of a vPPB not read before: task %d (%s)",
	      task->state, task->message);
	fmd_ctx_free(ctx);

	/*
	 * A successful Binding Change record that shows what the vPPB held
	 * before the bind: turned away, the VCSs read again, and the task
	 * goes on. The switch's 0002h, Success, then ends it.
	 */
	ctx = new_ctx();
	ep = new_switch(ctx, 0x5f32);
	fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x5f32);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	CHECK(sw, "no switch %s", sw_id);
	if (!sw)
		goto out;
	key = bind_key(sw_id, 2, 1, 5, 1);
	read_vppb1(ctx, ep, sw, vppb_ld1);
	task = fmd_task_start(ctx, FMD_TASK_BIND, sw, &key, 0);
	CHECK(task, "no task");
	if (!task)
		goto out;
	answer_event(ep, virtual_switch_event, 0x51,
		     (uint8_t[6]){ 2, 1, 0x00, 0x03, 5, 1 }, 6);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_ld1, unbound);
	fmd_switch_events_poll(ctx);
	CHECK(task->state == FMD_TASK_RUNNING && ops_count(ctx) == 1 &&
	      last_opcode(ep) == 0x5200,
	      "a record of what the vPPB held before was taken: task %d (%s), "
	      "last %04xh", task->state, task->message, last_opcode(ep));
	cxlmi_mock_clear_responses(ep);
	task_done(ctx, ep, false);
	CHECK(task->state == FMD_TASK_COMPLETED && !ops_count(ctx),
	      "0002h Success after the record: task %d (%s)", task->state,
	      task->message);
out:
	json_decref(resp);
	fmd_ctx_free(ctx);
	report("a bind or unbind is judged against the vPPB before it", before);
}

/* a task allocation that fails */
static void *no_task_calloc(size_t nmemb, size_t size)
{
	(void)nmemb;
	(void)size;
	return NULL;
}

/*
 * The task of a bind or unbind is made before Bind vPPB or Unbind vPPB is
 * sent (Review F08): if it cannot be, nothing is sent, and nothing is left
 * that the switch would be carrying out with no task to follow it.
 */
static void test_task_before_command(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5f24);
	char sw_id[FMD_MAX_ID_LEN], body[512], cid[FMD_CONN_ID_LEN];
	void *(*saved)(size_t, size_t) = fmd_task_calloc;
	unsigned int taken, then;
	struct fmd_switch *sw;
	struct fmd_host *host;
	json_t *resp = NULL;
	int before = failures, rc;

	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	answer_ld_allocations(ep, 2, 0, 4);
	fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x5f24);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	host = sw ? vcs_host(ctx, sw_id, 2) : NULL;
	CHECK(sw && host, "no switch or host of VCS 2");
	if (!sw || !host)
		goto out;

	/* POST: Bind vPPB answered Background Command Started, never sent */
	snprintf(body, sizeof(body),
		 "{\"Links\": {\"InitiatorEndpoints\": [{\"@odata.id\": \"/redfish/v1/Fabrics/CXL/Endpoints/%s\"}], "
		 "\"TargetEndpoints\": [{\"@odata.id\": \"/redfish/v1/Fabrics/CXL/Endpoints/%.32s_port5_dev_ld1\"}]}}",
		 host->base.id, sw_id);
	/* the POST's own read of the VCSs is taken, and nothing else */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	answer_rc(ep, 0x5201, CXLMI_RET_BACKGROUND);
	cxlmi_mock_get_stats(ep, NULL, &then);
	fmd_task_calloc = no_task_calloc;
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	fmd_task_calloc = saved;
	cxlmi_mock_get_stats(ep, NULL, &taken);
	CHECK(rc == -6 && !resp && taken - then == 2 && last_opcode(ep) != 0x5201 &&
	      !ops_count(ctx) && !ctx->tasks,
	      "POST with no task to be had: %d, %u responses taken, last %04xh, "
	      "%d ops", rc, taken - then, last_opcode(ep), ops_count(ctx));
	cxlmi_mock_clear_responses(ep);
	json_decref(resp);
	resp = NULL;

	/* DELETE of a bound one: Unbind vPPB never sent */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_ld1, unbound);
	fmd_vcs_refresh(ctx, sw);
	snprintf(cid, sizeof(cid), "%s_vcs2_vppb1_p5_ld1", sw_id);
	CHECK(conn_state(ctx, cid) >= 0, "no Connection %s", cid);
	/* the DELETE's own read of the VCSs is taken, and nothing else */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_ld1, unbound);
	answer_rc(ep, 0x5202, CXLMI_RET_BACKGROUND);
	cxlmi_mock_get_stats(ep, NULL, &then);
	fmd_task_calloc = no_task_calloc;
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	fmd_task_calloc = saved;
	cxlmi_mock_get_stats(ep, NULL, &taken);
	CHECK(rc == -9 && taken - then == 2 && last_opcode(ep) != 0x5202 &&
	      !ops_count(ctx) && conn_state(ctx, cid) == FMD_CONN_ENABLED,
	      "DELETE with no task to be had: %d, %u responses taken, last %04xh",
	      rc, taken - then, last_opcode(ep));
	cxlmi_mock_clear_responses(ep);

	/* and with one: sent, and followed */
	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, vppb_ld1, unbound);
	}
	answer_rc(ep, 0x5202, CXLMI_RET_BACKGROUND);
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	CHECK(rc == FMD_OP_STARTED && resp && ops_count(ctx) == 1 && ctx->tasks &&
	      ctx->tasks->state == FMD_TASK_RUNNING,
	      "DELETE in the background: %d", rc);
out:
	fmd_task_calloc = saved;
	json_decref(resp);
	fmd_ctx_free(ctx);
	report("a task is made before its command is sent", before);
}

/*
 * Connections computed from the switch (src/conn_view.c). Helpers.
 */

/* a chunk of @dev, in its domain (made if it has none), of LD @ld (-1: none) */
static struct fmd_mem_chunk *add_chunk(struct fmd_ctx *ctx,
				       struct fmd_component *dev,
				       const char *name, int ld)
{
	struct fmd_component *dom = fmd_first_child_type(dev, FMD_COMPONENT_DOMAIN);
	char id[FMD_MAX_ID_LEN];
	struct fmd_mem_chunk *chunk;

	if (!dom) {
		struct fmd_mem_domain *d;

		snprintf(id, sizeof(id), "%.50s_domain0", dev->id);
		d = fmd_domain_create(id);
		if (!d) {
			printf("FAIL  cannot create a domain\n");
			exit(1);
		}
		fmd_topology_add(&ctx->topology, &d->base, dev);
		dom = &d->base;
	}
	snprintf(id, sizeof(id), "%.40s_%s", dev->id, name);
	chunk = fmd_chunk_create(id);
	if (!chunk) {
		printf("FAIL  cannot create a chunk\n");
		exit(1);
	}
	chunk->size = 256 << 20;
	chunk->backing_ld = ld;
	fmd_topology_add(&ctx->topology, &chunk->base, dom);
	return chunk;
}

/* The Connections, by ID, of a walk with fmd_conn_for_each() */
struct conn_list {
	int n;
	char id[16][FMD_CONN_ID_LEN];
	enum fmd_conn_state state[16];
};

static int collect_conn(const struct fmd_conn_view *v, void *arg)
{
	struct conn_list *l = arg;

	if (l->n < 16) {
		snprintf(l->id[l->n], sizeof(l->id[0]), "%s", v->id);
		l->state[l->n] = v->state;
	}
	l->n++;
	return 0;
}

static int conn_index(const struct conn_list *l, const char *id)
{
	for (int i = 0; i < l->n && i < 16; i++) {
		if (!strcmp(l->id[i], id))
			return i;
	}
	return -1;
}

static struct conn_list list_conns(struct fmd_ctx *ctx)
{
	struct conn_list l = { 0 };

	fmd_conn_for_each(ctx, collect_conn, &l);
	return l;
}

/* the chunks of a Connection: how many, and whether @want is one */
struct chunk_count {
	int n;
	const struct fmd_mem_chunk *want;
	bool found;
};

static int count_chunk(const struct fmd_mem_chunk *chunk, void *arg)
{
	struct chunk_count *c = arg;

	c->n++;
	if (chunk == c->want)
		c->found = true;
	return 0;
}

static struct chunk_count conn_chunks(const struct fmd_conn_view *v,
				      const struct fmd_mem_chunk *want)
{
	struct chunk_count c = { .want = want };

	fmd_conn_for_each_chunk(v, count_chunk, &c);
	return c;
}

static struct fmd_bind_key bind_key(const char *sw, uint8_t vcs, uint8_t vppb,
				    uint8_t port, uint16_t ld)
{
	struct fmd_bind_key k = { .vcs_id = vcs, .vppb_id = vppb,
				  .port_id = port, .ld_id = ld };

	snprintf(k.switch_id, sizeof(k.switch_id), "%s", sw);
	return k;
}

/*
 * Bindings that were there before cxl-fmd: an SLD bound whole (02h) to a
 * vPPB of VCS 0, LD 1 of an MLD (03h) to one of VCS 2, as Get Virtual CXL
 * Switch Info reads them. Each is a Connection of the host of its VCS, to
 * the SLD with every chunk of it, or to the LD with the chunks on that LD.
 * A bind and an unbind under way show as Starting and Updating.
 */
static void test_conn_view_prebound_sld_ld(void)
{
	static const uint8_t sld4[3] = { 0x02, 4, 0xff };
	static const uint8_t ld1[3] = { 0x03, 5, 1 };
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	char sw_id[FMD_MAX_ID_LEN], want[FMD_CONN_ID_LEN];
	char host[FMD_MAX_ID_LEN + 16], ldid[2 * FMD_MAX_ID_LEN + 64];
	struct fmd_component *sld, *mld, *ld0, *ld1c;
	struct fmd_mem_chunk *s0, *s1, *c0, *c1, *c1uri;
	struct fmd_binding_op *bind_op, *unbind_op;
	struct fmd_conn_view v;
	struct fmd_bind_key key;
	struct chunk_count cc;
	struct conn_list l;
	struct fmd_switch *sw;
	int before = failures, rc, i;

	answer_identify(ep, 0x5200, 0x00);
	answer_switch_ports(ep, 6, 0x04, 0x04);	/* an SLD on port 4 */
	answer_vcs(ep, 0, 0, port2, sld4);
	answer_vcs(ep, 2, 1, ld1, unbound);
	fmd_discover(ctx);

	device_id(sw_id, sizeof(sw_id), 0x5200);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	snprintf(ldid, sizeof(ldid), "%.32s_port4_dev", sw_id);
	sld = fmd_topology_find(&ctx->topology, ldid);
	snprintf(ldid, sizeof(ldid), "%.32s_port5_dev", sw_id);
	mld = fmd_topology_find(&ctx->topology, ldid);
	CHECK(sw && sld && sld->type == FMD_COMPONENT_SLD &&
	      mld && mld->type == FMD_COMPONENT_MLD, "no switch, SLD or MLD");
	if (!sw || !sld || !mld)
		goto out;
	/* the MLD on port 5 has LD-IDs 0 and 1 */
	for (i = 0; i < 2; i++) {
		struct fmd_ld *ld;

		snprintf(ldid, sizeof(ldid), "%.40s_ld%d", mld->id, i);
		ld = fmd_ld_create(ldid, i);
		if (!ld) {
			printf("FAIL  cannot create an LD\n");
			exit(1);
		}
		fmd_topology_add(&ctx->topology, &ld->base, mld);
	}
	ld0 = &fmd_topology_find_ld(&ctx->topology, mld->id, 0)->base;
	ld1c = &fmd_topology_find_ld(&ctx->topology, mld->id, 1)->base;

	s0 = add_chunk(ctx, sld, "chunk0", -1);
	s1 = add_chunk(ctx, sld, "chunk1", -1);
	c0 = add_chunk(ctx, mld, "ld0_chunk", fmd_to_ld(ld0)->ld_id);
	c1 = add_chunk(ctx, mld, "ld1_chunk", fmd_to_ld(ld1c)->ld_id);
	/* a second chunk of LD 1, as a POST makes one */
	c1uri = add_chunk(ctx, mld, "more", 1);

	l = list_conns(ctx);
	CHECK(l.n == 2, "%d Connections, not 2", l.n);

	/* the SLD: whole port, VCS 0 vPPB 2 */
	snprintf(want, sizeof(want), "%s_vcs0_vppb2_p4", sw_id);
	CHECK(conn_index(&l, want) >= 0, "no Connection %s", want);
	rc = fmd_conn_lookup(ctx, want, &v);
	CHECK(rc == 0, "lookup %s: %d", want, rc);
	if (!rc) {
		snprintf(host, sizeof(host), "%.50s_host0", sw_id);
		CHECK(v.kind == FMD_CONN_SWITCH && v.sw == sw &&
		      v.state == FMD_CONN_ENABLED, "SLD: kind %d state %d",
		      v.kind, v.state);
		CHECK(v.host && !strcmp(v.host->base.id, host), "SLD host %s",
		      v.host ? v.host->base.id : "none");
		CHECK(v.target == sld && v.device == sld && !v.ld && !v.head,
		      "SLD target");
		CHECK(v.key.vcs_id == 0 && v.key.vppb_id == 2 &&
		      v.key.port_id == 4 && v.key.ld_id == FMD_LD_NONE,
		      "SLD key %d/%d/%d/%x", v.key.vcs_id, v.key.vppb_id,
		      v.key.port_id, v.key.ld_id);
		CHECK(!v.op && !v.made_here, "SLD op or mark");
		cc = conn_chunks(&v, s1);
		CHECK(cc.n == 2 && cc.found, "SLD chunks: %d", cc.n);
		(void)s0;
	}

	/* LD 1: VCS 2 (an ID, not an index) vPPB 1 */
	snprintf(want, sizeof(want), "%s_vcs2_vppb1_p5_ld1", sw_id);
	CHECK(conn_index(&l, want) >= 0, "no Connection %s", want);
	rc = fmd_conn_lookup(ctx, want, &v);
	CHECK(rc == 0, "lookup %s: %d", want, rc);
	if (!rc) {
		snprintf(host, sizeof(host), "%.50s_host2", sw_id);
		CHECK(v.host && !strcmp(v.host->base.id, host), "LD host %s",
		      v.host ? v.host->base.id : "none");
		CHECK(v.state == FMD_CONN_ENABLED && v.target == ld1c &&
		      v.device == mld && v.ld == fmd_to_ld(ld1c),
		      "LD 1: state %d", v.state);
		cc = conn_chunks(&v, c1uri);
		CHECK(cc.n == 2 && cc.found, "LD 1 chunks: %d", cc.n);
		cc = conn_chunks(&v, c0);
		CHECK(!cc.found, "LD 0's chunk on LD 1's Connection");
		(void)c1;
	}

	/* by target, in the VCS it is bound in only */
	rc = fmd_conn_find_target(ctx, sw, 2, 5, 1, &v);
	CHECK(rc == 0 && !strcmp(v.id, want), "find LD 1 in VCS 2: %d", rc);
	rc = fmd_conn_find_target(ctx, sw, 0, 5, 1, &v);
	CHECK(rc == -ENOENT, "LD 1 found in VCS 0: %d", rc);
	rc = fmd_conn_find_target(ctx, sw, 2, 5, 0, &v);
	CHECK(rc == -ENOENT, "LD 0 found in VCS 2: %d", rc);
	rc = fmd_conn_find_target(ctx, sw, 0, 4, FMD_LD_NONE, &v);
	CHECK(rc == 0 && v.target == sld, "find the SLD in VCS 0: %d", rc);

	/* a bind under way on unbound vPPB 2 of VCS 2: Starting, found */
	key = bind_key(sw_id, 2, 2, 5, 0);
	bind_op = fmd_binding_op_add(ctx, &key, FMD_BIND_OP_BIND, 0, "1", NULL);
	l = list_conns(ctx);
	snprintf(want, sizeof(want), "%s_vcs2_vppb2_p5_ld0", sw_id);
	i = conn_index(&l, want);
	CHECK(l.n == 3 && i >= 0 && l.state[i] == FMD_CONN_STARTING,
	      "bind under way: %d Connections, %s %s", l.n, want,
	      i >= 0 ? "listed" : "not listed");
	rc = fmd_conn_find_target(ctx, sw, 2, 5, 0, &v);
	CHECK(rc == 0 && v.op == bind_op && v.state == FMD_CONN_STARTING &&
	      v.ld == fmd_to_ld(ld0), "find the LD being bound: %d", rc);
	CHECK(fmd_binding_op_find_target(ctx, sw_id, 5, 0) == bind_op,
	      "the op by target");
	/* 01h while the switch binds: still the op's */
	fmd_vcs_find_vppb(fmd_switch_find_vcs(sw, 2), 2)->binding_status =
		FMD_VPPB_BUSY;
	rc = fmd_conn_lookup(ctx, want, &v);
	CHECK(rc == 0 && v.state == FMD_CONN_STARTING, "01h, binding: %d", rc);
	fmd_binding_op_remove(ctx, bind_op);
	rc = fmd_conn_lookup(ctx, want, &v);
	CHECK(rc == -ENOENT, "01h with no op: %d", rc);
	fmd_vcs_find_vppb(fmd_switch_find_vcs(sw, 2), 2)->binding_status =
		FMD_VPPB_UNBOUND;

	/* an unbind under way of the SLD: Updating, and gone at 00h */
	key = bind_key(sw_id, 0, 2, 4, FMD_LD_NONE);
	unbind_op = fmd_binding_op_add(ctx, &key, FMD_BIND_OP_UNBIND, 1, "2", NULL);
	snprintf(want, sizeof(want), "%s_vcs0_vppb2_p4", sw_id);
	rc = fmd_conn_lookup(ctx, want, &v);
	CHECK(rc == 0 && v.state == FMD_CONN_UPDATING && v.op == unbind_op,
	      "unbind under way: %d, state %d", rc, v.state);
	fmd_vcs_find_vppb(fmd_switch_find_vcs(sw, 0), 2)->binding_status =
		FMD_VPPB_BUSY;
	rc = fmd_conn_lookup(ctx, want, &v);
	CHECK(rc == 0 && v.state == FMD_CONN_UPDATING, "01h, unbinding: %d", rc);
	fmd_vcs_find_vppb(fmd_switch_find_vcs(sw, 0), 2)->binding_status =
		FMD_VPPB_UNBOUND;
	rc = fmd_conn_lookup(ctx, want, &v);
	CHECK(rc == -ENOENT, "unbound, the op not yet freed: %d", rc);
	fmd_binding_op_remove(ctx, unbind_op);
	CHECK(!ctx->binding_ops, "an op left");

	/* a mark: made here, until the vPPB no longer holds it */
	snprintf(want, sizeof(want), "%s_vcs2_vppb1_p5_ld1", sw_id);
	key = bind_key(sw_id, 2, 1, 5, 1);
	fmd_binding_mark_add(ctx, &key);
	rc = fmd_conn_lookup(ctx, want, &v);
	CHECK(rc == 0 && v.made_here, "marked: %d", rc);
	fmd_binding_marks_prune(ctx, sw_id);
	CHECK(fmd_binding_mark_find(ctx, &key), "a mark still held dropped");
	fmd_vcs_find_vppb(fmd_switch_find_vcs(sw, 2), 1)->bound_ld_id = 0;
	fmd_binding_marks_prune(ctx, NULL);
	CHECK(!fmd_binding_mark_find(ctx, &key), "a mark no longer held kept");
	rc = fmd_conn_lookup(ctx, want, &v);
	CHECK(rc == -ENOENT, "LD 1's ID names LD 0's binding: %d", rc);
out:
	fmd_ctx_free(ctx);
	report("Connections of bindings made before cxl-fmd", before);
}

/*
 * vPPBs that give no Connection: vPPB 0, the USP's ("the USP vPPB, then
 * the DSP vPPBs", Section 7.1.4) even bound to a memory device; one of a
 * VCS that is not enabled; one bound to a PCIe device; one with a Bound
 * PID (04h); one being bound or unbound (01h) by no one cxl-fmd knows of.
 */
static void test_conn_view_skips_vppb0_disabled_nonmemory_pid(void)
{
	static const uint8_t pid[3] = { 0x04, 0x34, 0x02 };
	static const uint8_t sld4[3] = { 0x02, 4, 0xff };
	static const uint8_t busy[3] = { 0x01, 0, 0xff };
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	char sw_id[FMD_MAX_ID_LEN], want[FMD_CONN_ID_LEN];
	char host_id[FMD_MAX_ID_LEN + 16];
	struct fmd_host *host;
	struct fmd_switch *sw;
	struct fmd_vcs *vcs;
	struct conn_list l;
	int before = failures;

	answer_identify(ep, 0x5201, 0x00);
	answer_switch_ports(ep, 6, 0x04, 0x04);	/* an SLD on port 4 */
	answer_vcs(ep, 0, 0, port2, pid);	/* PCIe device, Bound PID */
	answer_vcs_state(ep, 2, 0x00, 1, sld4, busy);	/* not enabled */
	fmd_discover(ctx);

	device_id(sw_id, sizeof(sw_id), 0x5201);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	CHECK(sw && sw->num_vcs == 2, "no switch with 2 VCSs");
	if (!sw)
		goto out;

	/*
	 * A host for VCS 2 as if it had been enabled once, so that only its
	 * state keeps it from a Connection.
	 */
	snprintf(host_id, sizeof(host_id), "%.50s_host2", sw_id);
	host = fmd_host_create(host_id);
	snprintf(host->switch_id, sizeof(host->switch_id), "%s", sw_id);
	host->vcs_id = 2;
	host->direct_attached = false;
	fmd_topology_add(&ctx->topology, &host->base, NULL);

	/* vPPB 0 of VCS 0 bound to the SLD's port, not the USP */
	vcs = fmd_switch_find_vcs(sw, 0);
	vcs->vppbs[0].bound_port_id = 4;

	l = list_conns(ctx);
	CHECK(l.n == 0, "%d Connections: %s", l.n, l.n ? l.id[0] : "");

	/* the same port on a DSP vPPB of VCS 0 is one */
	vcs->vppbs[2] = (struct fmd_vppb){ .vppb_id = 2,
		.binding_status = FMD_VPPB_BOUND_PHYSICAL_PORT,
		.bound_port_id = 4, .bound_ld_id = 0xff };
	l = list_conns(ctx);
	snprintf(want, sizeof(want), "%s_vcs0_vppb2_p4", sw_id);
	CHECK(l.n == 1 && !strcmp(l.id[0], want), "%d Connections, not %s",
	      l.n, want);
out:
	fmd_ctx_free(ctx);
	report("vPPBs that are not Connections", before);
}

/*
 * A Connection ID is the switch's ID with "_vcs{V}_vppb{P}_p{N}", and
 * "_ld{L}" for an LD, read from the right: a switch ID holds '_', and may
 * hold what looks like any of these. One spelling only.
 */
static void test_conn_id_roundtrip_underscored_switch(void)
{
	static const char *const switches[] = {
		"cxl_0000000000005202", "sw_vcs1_vppb2_p3", "a_ld3", "x_p_ld",
		"_", "sw_vcs1_vppb2_p3_ld4",
	};
	static const char *const bad[] = {
		"sw_vcs0_vppb1_p05", "sw_vcs0_vppb1_p+5", "sw_vcs0_vppb1_p256",
		"sw_vcs0_vppb1_p5_ld", "sw_vcs0_vppb1_p5_ld01", "_vcs0_vppb1_p5",
		"sw_vcs0_p5", "sw_vppb1_p5", "sw_vcs0_vppb1", "sw_vcs0_vppb1_p5_",
		"sw_vcs0_vppb1_p5_ld65535", "",
	};
	static const uint8_t sld4[3] = { 0x02, 4, 0xff };
	struct fmd_bind_key k, back;
	char id[FMD_CONN_ID_LEN], first[FMD_CONN_ID_LEN];
	struct fmd_conn_view v;
	struct conn_list l;
	int before = failures, rc;

	for (size_t s = 0; s < sizeof(switches) / sizeof(switches[0]); s++) {
		for (int ld = -1; ld <= 1; ld++) {
			k = bind_key(switches[s], 7, 31, 255,
				     ld < 0 ? FMD_LD_NONE : (uint16_t)(ld ? 4094 : 0));
			rc = fmd_conn_id_format(&k, id, sizeof(id));
			CHECK(rc == 0, "format %s: %d", switches[s], rc);
			memset(&back, 0, sizeof(back));
			rc = fmd_conn_id_parse(id, &back);
			CHECK(rc == 0 && fmd_bind_key_eq(&k, &back),
			      "%s parsed back as %s/%d/%d/%d/%x: %d", id,
			      back.switch_id, back.vcs_id, back.vppb_id,
			      back.port_id, back.ld_id, rc);
		}
	}
	for (size_t b = 0; b < sizeof(bad) / sizeof(bad[0]); b++) {
		rc = fmd_conn_id_parse(bad[b], &back);
		CHECK(rc == -EINVAL, "\"%s\" parsed: %d", bad[b], rc);
	}

	/* a switch read twice gives the same ID, as after a restart */
	for (int run = 0; run < 2; run++) {
		struct fmd_ctx *ctx = new_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		char sw_id[FMD_MAX_ID_LEN];

		answer_identify(ep, 0x5202, 0x00);
		answer_switch_ports(ep, 6, 0x04, 0x04);
		answer_vcs(ep, 0, 0, port2, sld4);
		answer_vcs(ep, 2, 1, unbound, unbound);
		fmd_discover(ctx);
		device_id(sw_id, sizeof(sw_id), 0x5202);
		CHECK(strchr(sw_id, '_'), "switch ID %s has no '_'", sw_id);

		l = list_conns(ctx);
		CHECK(l.n == 1, "run %d: %d Connections", run, l.n);
		if (l.n != 1) {
			fmd_ctx_free(ctx);
			continue;
		}
		if (!run)
			snprintf(first, sizeof(first), "%s", l.id[0]);
		else
			CHECK(!strcmp(first, l.id[0]), "%s, then %s", first, l.id[0]);
		rc = fmd_conn_lookup(ctx, l.id[0], &v);
		CHECK(rc == 0 && !strcmp(v.id, l.id[0]), "lookup %s: %d",
		      l.id[0], rc);

		/* another spelling of it is not it */
		snprintf(id, sizeof(id), "%s_vcs0_vppb2_p04", sw_id);
		rc = fmd_conn_lookup(ctx, id, &v);
		CHECK(rc == -ENOENT, "lookup %s: %d", id, rc);

		/* nor is it once its vPPB is bound to another port */
		fmd_switch_find_vcs(fmd_topology_find_switch(&ctx->topology,
							     sw_id), 0)
			->vppbs[2].bound_port_id = 5;
		rc = fmd_conn_lookup(ctx, l.id[0], &v);
		CHECK(rc == -ENOENT, "stale %s: %d", l.id[0], rc);
		fmd_ctx_free(ctx);
	}
	report("Connection IDs, and a switch ID with '_'", before);
}

/*
 * A vPPB bound to a port that has no device: "a physical port whose link
 * is down" is bound whole (Section 7.6.7.2.2), and the device on a bound
 * port may go. The Connection is Absent, reaches nothing, and keeps its
 * ID.
 */
static void test_conn_view_absent(void)
{
	static const uint8_t sld4[3] = { 0x02, 4, 0xff };
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	char sw_id[FMD_MAX_ID_LEN], want[FMD_CONN_ID_LEN];
	char dev_id[FMD_MAX_ID_LEN + 16];
	struct fmd_component *sld;
	struct fmd_conn_view v;
	struct fmd_switch *sw;
	struct fmd_port *port;
	struct conn_list l;
	int before = failures, rc;

	answer_identify(ep, 0x5203, 0x00);
	answer_switch_ports(ep, 6, 0x04, 0x04);	/* an SLD on port 4 */
	answer_vcs(ep, 0, 0, port2, sld4);
	answer_vcs(ep, 2, 1, unbound, unbound);
	fmd_discover(ctx);

	device_id(sw_id, sizeof(sw_id), 0x5203);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	snprintf(dev_id, sizeof(dev_id), "%.32s_port4_dev", sw_id);
	sld = fmd_topology_find(&ctx->topology, dev_id);
	port = fmd_topology_find_port(&ctx->topology, sw_id, 4);
	CHECK(sw && sld && port, "no switch, SLD or port 4");
	if (!sw || !sld || !port)
		goto out;
	add_chunk(ctx, sld, "chunk0", -1);

	snprintf(want, sizeof(want), "%s_vcs0_vppb2_p4", sw_id);
	rc = fmd_conn_lookup(ctx, want, &v);
	CHECK(rc == 0 && v.state == FMD_CONN_ENABLED && conn_chunks(&v, NULL).n == 1,
	      "before the removal: %d", rc);

	/* the SLD goes, and the port reports no device */
	fmd_topology_remove(&ctx->topology, sld);
	port->conn_dev_type = FMD_CONN_NONE;
	l = list_conns(ctx);
	CHECK(l.n == 1 && !strcmp(l.id[0], want) &&
	      l.state[0] == FMD_CONN_ABSENT, "%d Connections, %s state %d",
	      l.n, l.n ? l.id[0] : "", l.n ? (int)l.state[0] : -1);
	rc = fmd_conn_lookup(ctx, want, &v);
	CHECK(rc == 0 && v.state == FMD_CONN_ABSENT && !v.device &&
	      !v.target && !v.ld && conn_chunks(&v, NULL).n == 0,
	      "absent: %d, state %d", rc, v.state);
	CHECK(v.host != NULL, "an Absent Connection has no host");

	/* a port with a device cxl-fmd does not serve is none */
	port->conn_dev_type = FMD_CONN_TYPE2;
	l = list_conns(ctx);
	CHECK(l.n == 0, "%d Connections to a Type 2 device", l.n);
out:
	fmd_ctx_free(ctx);
	report("a binding to a port with no device is Absent", before);
}

/*
 * A Multi-Headed device on a switch. A head that presents an SLD, bound
 * whole, reaches the one pool LD mapped to it ("A head with one LD mapped
 * shall present itself as an SLD", Section 2.5). One that presents an
 * MLD is bound by an LD-ID "relative to that head", which "The MH-MLD maps
 * ... to the device-wide LD index" (Section 2.5.1) by no rule the FM is
 * told: that Connection reaches the head, Unresolved, with no chunks. So
 * is a binding of an MLD that is not one of its LDs (cxl-fmd's choice).
 */
static void test_conn_view_unresolved_mh_mld(void)
{
	static const char *const bodies[] = {
		"mhd_head0\"}]}}",
		"mhd_ld0\"}]}}",
		("mhd\"}]}, \"MemoryChunkInfo\": [{\"MemoryChunk\": "
		 "{\"@odata.id\": \"/redfish/v1/Chassis/mhd/MemoryDomains/"
		 "mhd_domain0/MemoryChunks/mhd_ld1_chunk\"}}]}"),
	};
	struct fmd_ctx *ctx = new_mock_ctx();
	struct fmd_switch *sw = fmd_switch_create("sw_mh");
	struct fmd_port *p4, *p5, *p3;
	struct fmd_mhd *mhd;
	struct fmd_head *h0, *h1;
	struct fmd_mld *mld;
	struct fmd_ld *lds[3], *mld_ld;
	struct fmd_mem_chunk *chunk2;
	struct fmd_host *host;
	struct fmd_conn_view v;
	struct conn_list l;
	json_t *c, *st, *t, *resp = NULL;
	int before = failures, rc;
	char id[FMD_MAX_ID_LEN], body[512];

	fmd_topology_add(&ctx->topology, &sw->base, NULL);
	add_port(ctx, sw, 0, FMD_PORT_USP);
	p3 = add_port(ctx, sw, 3, FMD_PORT_DSP);
	p4 = add_port(ctx, sw, 4, FMD_PORT_DSP);
	p5 = add_port(ctx, sw, 5, FMD_PORT_DSP);

	mhd = fmd_mhd_create("mhd");
	fmd_topology_add(&ctx->topology, &mhd->base, NULL);
	h0 = fmd_head_create("mhd_head0", 0);
	h0->presentation = FMD_HEAD_MLD;
	h1 = fmd_head_create("mhd_head1", 1);
	h1->presentation = FMD_HEAD_SLD;
	fmd_topology_add(&ctx->topology, &h0->base, &mhd->base);
	fmd_topology_add(&ctx->topology, &h1->base, &mhd->base);
	h0->port = p4;
	p4->head = h0;
	h1->port = p5;
	p5->head = h1;
	for (int i = 0; i < 3; i++) {
		snprintf(id, sizeof(id), "mhd_ld%d", i);
		lds[i] = fmd_ld_create(id, i);
		lds[i]->binding_point_id = i < 2 ? 0 : 1;
		fmd_topology_add(&ctx->topology, &lds[i]->base, &mhd->base);
	}
	add_chunk(ctx, &mhd->base, "ld0_chunk", 0);
	add_chunk(ctx, &mhd->base, "ld1_chunk", 1);
	/* as POST makes one */
	chunk2 = add_chunk(ctx, &mhd->base, "posted", 2);

	/* an MLD on port 3 with LD 0 only */
	mld = fmd_mld_create("mld3");
	fmd_topology_add(&ctx->topology, &mld->base, &p3->base);
	p3->conn_dev_type = FMD_CONN_MLD;
	mld_ld = fmd_ld_create("mld3_ld0", 0);
	fmd_topology_add(&ctx->topology, &mld_ld->base, &mld->base);

	host = fmd_host_create("sw_mh_host0");
	snprintf(host->switch_id, sizeof(host->switch_id), "sw_mh");
	host->vcs_id = 0;
	host->direct_attached = false;
	fmd_topology_add(&ctx->topology, &host->base, NULL);

	sw->num_vcs = 1;
	sw->vcs[0].vcs_id = 0;
	sw->vcs[0].state = 0x01;
	sw->vcs[0].num_vppbs = 5;
	sw->vcs[0].vppbs[0] = (struct fmd_vppb){ .vppb_id = 0,
		.binding_status = FMD_VPPB_BOUND_PHYSICAL_PORT,
		.bound_port_id = 0, .bound_ld_id = 0xff };
	/* LD-ID 1 of the head that presents an MLD */
	sw->vcs[0].vppbs[1] = (struct fmd_vppb){ .vppb_id = 1,
		.binding_status = FMD_VPPB_BOUND_LD,
		.bound_port_id = 4, .bound_ld_id = 1 };
	/* the head that presents an SLD, whole */
	sw->vcs[0].vppbs[2] = (struct fmd_vppb){ .vppb_id = 2,
		.binding_status = FMD_VPPB_BOUND_PHYSICAL_PORT,
		.bound_port_id = 5, .bound_ld_id = 0xff };
	/* LD 3 of an MLD with LD 0 only */
	sw->vcs[0].vppbs[3] = (struct fmd_vppb){ .vppb_id = 3,
		.binding_status = FMD_VPPB_BOUND_LD,
		.bound_port_id = 3, .bound_ld_id = 3 };
	sw->vcs[0].vppbs[4] = (struct fmd_vppb){ .vppb_id = 4,
		.binding_status = FMD_VPPB_UNBOUND, .bound_ld_id = 0xff };
	fmd_switch_resolve_vppb_bindings(&ctx->topology, sw);

	l = list_conns(ctx);
	CHECK(l.n == 3, "%d Connections, not 3", l.n);

	rc = fmd_conn_lookup(ctx, "sw_mh_vcs0_vppb1_p4_ld1", &v);
	CHECK(rc == 0 && v.state == FMD_CONN_UNRESOLVED, "MH-MLD head: %d, state %d",
	      rc, rc ? -1 : (int)v.state);
	if (!rc) {
		CHECK(v.target == &h0->base && v.head == h0 && !v.ld &&
		      v.device == &mhd->base, "MH-MLD head: target %s",
		      v.target ? v.target->id : "none");
		CHECK(conn_chunks(&v, NULL).n == 0, "chunks of an unresolved LD");
	}

	rc = fmd_conn_lookup(ctx, "sw_mh_vcs0_vppb2_p5", &v);
	CHECK(rc == 0 && v.state == FMD_CONN_ENABLED, "MH-SLD head: %d", rc);
	if (!rc) {
		struct chunk_count cc = conn_chunks(&v, chunk2);

		CHECK(v.target == &lds[2]->base && v.ld == lds[2] &&
		      v.head == h1 && v.device == &mhd->base,
		      "MH-SLD head: target %s", v.target ? v.target->id : "none");
		CHECK(cc.n == 1 && cc.found, "MH-SLD head: %d chunks", cc.n);
	}

	rc = fmd_conn_lookup(ctx, "sw_mh_vcs0_vppb3_p3_ld3", &v);
	CHECK(rc == 0 && v.state == FMD_CONN_UNRESOLVED && !v.target &&
	      v.device == &mld->base && conn_chunks(&v, NULL).n == 0,
	      "an LD the MLD does not have: %d", rc);

	/* the handlers' rule for a vPPB is the same */
	CHECK(fmd_bind_target(p4, 1) == &h0->base &&
	      fmd_bind_target(p5, FMD_LD_NONE) == &lds[2]->base &&
	      fmd_bind_target(p5, 0) == NULL && fmd_bind_target(p4, FMD_LD_NONE) == NULL &&
	      fmd_bind_target(p3, 0) == &mld_ld->base &&
	      fmd_bind_target(p3, FMD_LD_NONE) == NULL,
	      "fmd_bind_target");
	CHECK(fmd_ld_head(lds[0]) == h0 && fmd_ld_head(lds[2]) == h1 &&
	      fmd_head_whole_ld(h1) == lds[2] && !fmd_head_whole_ld(h0),
	      "heads and LDs");

	/* served: Enabled, Health Warning, its target the head's Endpoint */
	c = fmd_redfish_connection(ctx, "CXL", "sw_mh_vcs0_vppb1_p4_ld1");
	st = json_object_get(c, "Status");
	t = json_object_get(json_object_get(c, "Links"), "TargetEndpoints");
	CHECK(c && !strcmp(json_string_value(json_object_get(st, "State")), "Enabled") &&
	      !strcmp(json_string_value(json_object_get(st, "Health")), "Warning") &&
	      json_array_size(t) == 1 &&
	      strstr(json_string_value(json_object_get(json_array_get(t, 0),
						       "@odata.id")), "/mhd_head0") &&
	      !json_object_get(c, "MemoryChunkInfo"),
	      "the unresolved Connection as served");
	json_decref(c);

	/*
	 * POST to a head that presents an MLD, as its Endpoint, as a pool LD
	 * mapped to it, or as the device with a chunk of one: 400, and
	 * nothing is bound. The head that presents an SLD has its Connection.
	 */
	for (size_t i = 0; i < 3; i++) {
		snprintf(body, sizeof(body),
			 "{\"Links\": {\"InitiatorEndpoints\": [{\"@odata.id\": "
			 "\"/redfish/v1/Fabrics/CXL/Endpoints/sw_mh_host0\"}], \"TargetEndpoints\": [{\"@odata.id\": "
			 "\"/redfish/v1/Fabrics/CXL/Endpoints/%s", bodies[i]);
		rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
		CHECK(rc == -14 && !resp, "POST %zu to a head that presents an MLD: %d",
		      i, rc);
		json_decref(resp);
		resp = NULL;
	}
	CHECK(sw->vcs[0].vppbs[4].binding_status == FMD_VPPB_UNBOUND &&
	      !ctx->binding_ops, "something was bound for an MLD-presenting head");

	snprintf(body, sizeof(body),
		 "{\"Links\": {\"InitiatorEndpoints\": [{\"@odata.id\": "
		 "\"/redfish/v1/Fabrics/CXL/Endpoints/sw_mh_host0\"}], \"TargetEndpoints\": [{\"@odata.id\": "
		 "\"/redfish/v1/Fabrics/CXL/Endpoints/mhd_ld2\"}]}}");
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	CHECK(rc == FMD_CONN_EXISTS &&
	      !strcmp(json_string_value(json_object_get(resp, "Id")),
		      "sw_mh_vcs0_vppb2_p5"),
	      "POST of the SLD-presenting head's pool LD: %d", rc);
	json_decref(resp);

	/*
	 * Which LD-ID of head 0 pool LD 0 or 1 is, is not known: each is
	 * taken to be in use while the head has a binding, Unresolved too.
	 * The chunk of the head that presents an SLD is its Connection's.
	 */
	CHECK(fmd_redfish_delete_memory_chunk(ctx, "mhd", "mhd_domain0", "mhd_ld0_chunk") == -5 &&
	      fmd_redfish_delete_memory_chunk(ctx, "mhd", "mhd_domain0", "mhd_ld1_chunk") == -5 &&
	      fmd_redfish_delete_memory_chunk(ctx, "mhd", "mhd_domain0", "mhd_posted") == -5,
	      "a chunk of a head with a binding was deleted");

	fmd_ctx_free(ctx);
	report("a binding to a head that presents an MLD is Unresolved", before);
}

/*
 * POST and DELETE of Connections on a switch reached through a CCI. A bind
 * the switch carries out in the background is recorded before 5201h is
 * sent: a second POST of the same target is answered with its task and
 * sends no 5201h, and one of another target does not choose its vPPB,
 * which reads 00h meanwhile. Unsupported is 501. DELETE unbinds with
 * Unbind Option 1h, Simulate Managed Hot-Remove (Table 7-36).
 */
static void test_post_delete_on_a_switch(void)
{
	static const uint8_t ld0[3] = { 0x03, 5, 0 };
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5106);
	char sw_id[FMD_MAX_ID_LEN], body[512], cid[FMD_CONN_ID_LEN];
	struct fmd_switch *sw;
	struct fmd_host *host;
	struct fmd_task *task;
	json_t *resp = NULL;
	uint8_t pl[16];
	uint16_t op;
	char task_id[FMD_TASK_ID_LEN] = "";
	int before = failures, rc;

	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	answer_ld_allocations(ep, 2, 0, 4);
	fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x5106);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	host = sw ? vcs_host(ctx, sw_id, 2) : NULL;
	CHECK(sw && host, "no switch or host of VCS 2");
	if (!sw || !host)
		goto out;

#define POST_LD(n) snprintf(body, sizeof(body), \
	"{\"Links\": {\"InitiatorEndpoints\": [{\"@odata.id\": \"/redfish/v1/Fabrics/CXL/Endpoints/%s\"}], " \
	"\"TargetEndpoints\": [{\"@odata.id\": \"/redfish/v1/Fabrics/CXL/Endpoints/%.32s_port5_dev_ld%d\"}]}}", \
	host->base.id, sw_id, n)

	/*
	 * LD 0: the switch binds it in the background, to vPPB 1. The POST
	 * reads the VCSs, and the bind again before 5201h.
	 */
	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, unbound, unbound);
	}
	answer_rc(ep, 0x5201, CXLMI_RET_BACKGROUND);
	POST_LD(0);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	CHECK(rc == FMD_OP_STARTED && resp, "POST of LD 0: %d", rc);
	dc_task_id(resp, task_id);
	json_decref(resp);
	resp = NULL;
	CHECK(ops_count(ctx) == 1 && ctx->binding_ops->key.vppb_id == 1 &&
	      ctx->binding_ops->kind == FMD_BIND_OP_BIND,
	      "%d ops after the POST", ops_count(ctx));
	snprintf(cid, sizeof(cid), "%s_vcs2_vppb1_p5_ld0", sw_id);
	CHECK(conn_state(ctx, cid) == FMD_CONN_STARTING, "%s: %d", cid,
	      conn_state(ctx, cid));

	/* again: the same task, and no 5201h, which nothing would answer */
	cxlmi_mock_clear_responses(ep);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_busy, unbound);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	CHECK(rc == FMD_OP_STARTED && resp &&
	      !strcmp(json_string_value(json_object_get(resp, "Id")), task_id) &&
	      last_opcode(ep) != 0x5201 && ops_count(ctx) == 1,
	      "POST of LD 0 again: %d, last %04xh", rc, last_opcode(ep));
	json_decref(resp);
	resp = NULL;

	/*
	 * LD 1, while vPPB 1 still reads unbound: vPPB 2 is chosen. The
	 * switch answers Unsupported: 501, and nothing is left of it.
	 */
	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, unbound, unbound);
	}
	answer_rc(ep, 0x5201, CXLMI_RET_UNSUPPORTED);
	POST_LD(1);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	last_payload(ep, &op, pl, sizeof(pl));
	CHECK(rc == -17 && op == 0x5201 && pl[0] == 2 && pl[1] == 2 && pl[2] == 5 &&
	      pl[4] == 1 && pl[5] == 0,
	      "POST of LD 1: %d, %04xh to VCS %d vPPB %d port %d LD %d", rc, op,
	      pl[0], pl[1], pl[2], pl[4] | pl[5] << 8);
	CHECK(ops_count(ctx) == 1, "%d ops after a bind refused", ops_count(ctx));

	/* the one being bound cannot be deleted yet */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_busy, unbound);
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	CHECK(rc == -3 && last_opcode(ep) == 0x5200, "DELETE while binding: %d", rc);

	/* the bind is over */
	task = fmd_task_find(ctx, task_id);
	answer_bg_status(ep, false, 100, 0x5201, CXLMI_RET_SUCCESS);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld0, unbound);
	fmd_tasks_poll(ctx);
	CHECK(task && task->state == FMD_TASK_COMPLETED && !ops_count(ctx) &&
	      conn_state(ctx, cid) == FMD_CONN_ENABLED,
	      "after the bind: task %d, Connection %d", task ? (int)task->state : -1,
	      conn_state(ctx, cid));

	/* and again: 200, that Connection */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld0, unbound);
	POST_LD(0);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	CHECK(rc == FMD_CONN_EXISTS && last_opcode(ep) != 0x5201,
	      "POST of a bound LD: %d", rc);
	json_decref(resp);
	resp = NULL;

	/*
	 * DELETE: Unbind vPPB with option 1h, which the switch fails. Each
	 * DELETE reads the VCSs, and the unbind reads them again before
	 * 5202h.
	 */
#define READ_LD0_TWICE() do {					\
		for (int i = 0; i < 2; i++) {			\
			answer_vcs(ep, 0, 0, port2, unbound);	\
			answer_vcs(ep, 2, 1, ld0, unbound);	\
		}						\
	} while (0)
	READ_LD0_TWICE();
	answer_rc(ep, 0x5202, CXLMI_RET_INTERNAL);
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	last_payload(ep, &op, pl, sizeof(pl));
	CHECK(rc == -2 && op == 0x5202 && pl[0] == 2 && pl[1] == 1 && pl[2] == 0x01,
	      "DELETE: %d, %04xh VCS %d vPPB %d option %d", rc, op, pl[0], pl[1], pl[2]);
	cxlmi_mock_clear_responses(ep);
	READ_LD0_TWICE();
	answer_rc(ep, 0x5202, CXLMI_RET_UNSUPPORTED);
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	CHECK(rc == -5 && !ops_count(ctx) && conn_state(ctx, cid) == FMD_CONN_ENABLED,
	      "DELETE answered Unsupported: %d", rc);
	cxlmi_mock_clear_responses(ep);
	READ_LD0_TWICE();
	answer_rc(ep, 0x5202, CXLMI_RET_SUCCESS);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	CHECK(rc == 0 && !ops_count(ctx), "DELETE: %d", rc);
#undef READ_LD0_TWICE
#undef POST_LD
out:
	fmd_ctx_free(ctx);
	report("POST and DELETE of Connections on a switch", before);
}

/*
 * A chunk of an LD that a vPPB binds is not deleted, nor another made on
 * that LD, while the binding stands (cxl-fmd's choice: the specification
 * does not say whether Set LD Allocations may change a bound LD). Refused
 * before Get or Set LD Allocations is sent; after the unbind the DELETE
 * goes on to Set LD Allocations (5402h). Each reads the switch's VCSs
 * first (binding_coverage()).
 */
static void test_chunk_guard(void)
{
	static const uint8_t ld0[3] = { 0x03, 5, 0 };
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5107);
	char sw_id[FMD_MAX_ID_LEN], dev[FMD_MAX_ID_LEN + 16], dom[FMD_MAX_ID_LEN + 32];
	char chunk[FMD_MAX_ID_LEN + 32], body[512], cid[FMD_CONN_ID_LEN];
	uint8_t alloc[4 + 16] = { 0 }, set[4 + 16] = { 0 };
	struct fmd_switch *sw;
	struct fmd_host *host;
	json_t *resp = NULL;
	char task_id[FMD_TASK_ID_LEN] = "";
	int before = failures, rc;
	uint16_t op;

	/* 2 x 1 GiB, of 2.25 GiB: room for a chunk of 256 MiB */
	answer_ld_info(ep, (2ULL << 30) + (256ULL << 20), 2);
	answer_ld_allocations(ep, 2, 0, 4);
	fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x5107);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	host = sw ? vcs_host(ctx, sw_id, 2) : NULL;
	snprintf(dev, sizeof(dev), "%.32s_port5_dev", sw_id);
	snprintf(dom, sizeof(dom), "%s_domain0", dev);
	snprintf(chunk, sizeof(chunk), "%s_ld0_chunk", dev);
	CHECK(sw && host && fmd_topology_find_chunk(&ctx->topology, chunk),
	      "no switch, host of VCS 2 or chunk %s", chunk);
	if (!sw || !host || !fmd_topology_find_chunk(&ctx->topology, chunk))
		goto out;

	/* bind LD 0 to vPPB 1 of VCS 2, in the background */
	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, unbound, unbound);
	}
	answer_rc(ep, 0x5201, CXLMI_RET_BACKGROUND);
	snprintf(body, sizeof(body),
		 "{\"Links\": {\"InitiatorEndpoints\": [{\"@odata.id\": \"/redfish/v1/Fabrics/CXL/Endpoints/%s\"}], "
		 "\"TargetEndpoints\": [{\"@odata.id\": \"/redfish/v1/Fabrics/CXL/Endpoints/%s_ld0\"}]}}",
		 host->base.id, dev);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	dc_task_id(resp, task_id);
	json_decref(resp);
	resp = NULL;
	CHECK(rc == FMD_OP_STARTED, "POST of LD 0: %d", rc);
	snprintf(cid, sizeof(cid), "%s_vcs2_vppb1_p5_ld0", sw_id);

	/* Starting, the vPPB Busy: the chunk is already the Connection's */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_busy, unbound);
	rc = fmd_redfish_delete_memory_chunk(ctx, dev, dom, chunk);
	CHECK(rc == -5 && last_opcode(ep) == 0x5200 &&
	      fmd_topology_find_chunk(&ctx->topology, chunk),
	      "chunk DELETE while the bind is under way: %d, last %04xh", rc,
	      last_opcode(ep));

	answer_bg_status(ep, false, 100, 0x5201, CXLMI_RET_SUCCESS);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld0, unbound);
	fmd_tasks_poll(ctx);
	CHECK(conn_state(ctx, cid) == FMD_CONN_ENABLED, "%s: %d (task %s)", cid,
	      conn_state(ctx, cid), task_id);

	/* bound: DELETE and POST on LD 0 are 409, with nothing sent */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld0, unbound);
	rc = fmd_redfish_delete_memory_chunk(ctx, dev, dom, chunk);
	op = last_opcode(ep);
	CHECK(rc == -5 && op != 0x5401 && op != 0x5402 &&
	      fmd_topology_find_chunk(&ctx->topology, chunk),
	      "chunk DELETE of a bound LD: %d, last %04xh", rc, op);
	snprintf(body, sizeof(body),
		 "{\"MemoryChunkSizeMiB\": 256, \"InterleaveSets\": [{\"Memory\": "
		 "{\"@odata.id\": \"/redfish/v1/Chassis/%s/Memory/%s_ld0\"}}]}", dev, dev);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld0, unbound);
	rc = fmd_redfish_post_memory_chunk(ctx, dev, dom, body, strlen(body), &resp);
	op = last_opcode(ep);
	CHECK(rc == -7 && !resp && op != 0x5401 && op != 0x5402,
	      "chunk POST on a bound LD: %d, last %04xh", rc, op);
	json_decref(resp);
	resp = NULL;

	/* unbound: the DELETE sets LD 0's allocation */
	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, ld0, unbound);
	}
	answer_rc(ep, 0x5202, CXLMI_RET_SUCCESS);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	json_decref(resp);
	resp = NULL;
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	fmd_vcs_refresh(ctx, sw);
	CHECK(rc == 0 && conn_state(ctx, cid) < 0, "DELETE of %s: %d, then %d", cid,
	      rc, conn_state(ctx, cid));

	alloc[0] = 2;				/* Number of LDs */
	alloc[3] = 1;				/* LD Allocation List Length */
	put64(alloc + 4, 4);			/* Range 1 Allocation Multiplier */
	answer(ep, 0x5401, alloc, sizeof(alloc));
	set[0] = 1;				/* Number of LDs */
	answer(ep, 0x5402, set, sizeof(set));
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	rc = fmd_redfish_delete_memory_chunk(ctx, dev, dom, chunk);
	CHECK(rc == 0 && last_opcode(ep) == 0x5402 &&
	      !fmd_topology_find_chunk(&ctx->topology, chunk),
	      "chunk DELETE after the unbind: %d, last %04xh", rc, last_opcode(ep));
out:
	fmd_ctx_free(ctx);
	report("no chunk of a bound LD is changed", before);
}

/*
 * A Multi-Headed device on its own endpoint, which answers Get
 * Multi-Headed Info (5500h) with no tunnel: 2 heads, 4 pool LDs of 1, 2, 3
 * and 4 GiB, LD 0 and 1 mapped to head 0 (port 1), LD 2 to head 1 (port
 * 2), LD 3 to none.
 */
/*
 * An MHD of 4 pool LDs of 1 to 4 GiB, whose LD Pool CCI answers Get LD
 * Info with Memory Size @memory_size, or not at all if it is 0.
 */
static void answer_mhd(struct cxlmi_endpoint *ep, uint64_t serial)
{
	uint8_t probe[8 + 1] = { 0 }, info[8 + 4] = { 0 };
	uint8_t heads[4 + 2 * 9] = { 0 };

	answer_identify(ep, serial, 0x03);
	probe[0] = 4; probe[1] = 2; probe[5] = 1;
	answer(ep, 0x5500, probe, sizeof(probe));
	info[0] = 4; info[1] = 2; info[5] = 4;
	info[8] = 1; info[9] = 1; info[10] = 2; info[11] = 0xff;
	answer(ep, 0x5500, info, sizeof(info));
	for (int i = 0; i < 4; i++)
		answer_memdev_identify(ep, 4 * (i + 1), 4 * (i + 1), 0);
	heads[0] = 2; heads[4] = 1; heads[4 + 6] = 4; heads[4 + 9] = 2;
	answer(ep, 0x5501, heads, sizeof(heads));
}

static struct cxlmi_endpoint *new_mhd_sized(struct fmd_ctx *ctx, uint64_t serial,
					    uint64_t memory_size)
{
	struct cxlmi_endpoint *ep = new_device(ctx);

	answer_mhd(ep, serial);
	if (memory_size)
		answer_ld_info(ep, memory_size, 4);
	return ep;
}

static struct cxlmi_endpoint *new_mhd(struct fmd_ctx *ctx, uint64_t serial)
{
	return new_mhd_sized(ctx, serial, 0);
}

/*
 * Chunk POST plan (review F02). Get LD Allocations (5401h) and Set LD
 * Allocations (5402h) answers for one LD: Range 1 @r1 units of 256 MB.
 */
static void answer_get_ld(struct cxlmi_endpoint *ep, uint8_t ld, uint64_t r1)
{
	uint8_t pl[4 + 16] = { 2, 0, ld, 1 };

	put64(pl + 4, r1);
	answer(ep, 0x5401, pl, sizeof(pl));
}

static void answer_set_ld(struct cxlmi_endpoint *ep, uint8_t ld, uint64_t r1)
{
	uint8_t pl[4 + 16] = { 1, ld };

	put64(pl + 4, r1);
	answer(ep, 0x5402, pl, sizeof(pl));
}

/*
 * Follow-up review item 5 (e): when a page of Get LD Allocations after the
 * first failed, get_ld_allocations() returned the LDs of the pages before
 * it, and fmd_ld_alloc_refresh() took those and kept the rest as cached,
 * returning 0: a mixed view, reported complete. The MLD has 16 LDs of
 * 1 GiB and 256-byte messages (15 entries a page). Another FM makes each
 * 2 GiB; the re-read's second page fails. The LD not read is made
 * alloc_unknown, the refresh is -EAGAIN, and the next chunk POST, of
 * another LD, reads it first.
 */
static void test_ld_alloc_partial_page(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	uint8_t idp[0x12] = { 0 }, alloc[4 + 16 * 16] = { 0 }, one[4 + 16] = { 0 };
	char name[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16], body[512];
	struct fmd_ld *ld0, *ld14, *ld15;
	struct fmd_mem_domain *domain;
	unsigned int sent;
	json_t *rsp = NULL;
	uint16_t op = 0;
	uint8_t pl[8];
	int before = failures, rc;

	put64(idp + 0x08, 0x5e01);
	idp[0x10] = 8;			/* 256-byte messages: 15 entries a page */
	idp[0x11] = 0x03;
	answer(ep, 0x0001, idp, sizeof(idp));
	answer_ld_info(ep, 64ULL << 30, 16);
	answer_ld_info(ep, 64ULL << 30, 16);
	alloc[0] = 16; alloc[3] = 1; put64(alloc + 4, 4);
	answer(ep, 0x5401, alloc, 4 + 16);
	alloc[2] = 1; alloc[3] = 15;
	for (int i = 0; i < 15; i++)
		put64(alloc + 4 + 16 * i, 4);	/* 1 GiB each */
	answer(ep, 0x5401, alloc, 4 + 15 * 16);
	fmd_discover(ctx);
	device_id(name, sizeof(name), 0x5e01);
	snprintf(dom, sizeof(dom), "%s_domain0", name);
	domain = fmd_topology_find_domain(&ctx->topology, dom);
	ld0 = fmd_topology_find_ld(&ctx->topology, name, 0);
	ld14 = fmd_topology_find_ld(&ctx->topology, name, 14);
	ld15 = fmd_topology_find_ld(&ctx->topology, name, 15);
	CHECK(domain && ld0 && ld14 && ld15 && ld15->memory_size == 1ULL << 30,
	      "no MLD of 16 LDs of 1 GiB");
	if (!domain || !ld0 || !ld14 || !ld15)
		goto out;

	/* every LD 2 GiB now: page 1 (LDs 0 to 14) answered, page 2 fails */
	answer_ld_info(ep, 64ULL << 30, 16);
	memset(alloc, 0, sizeof(alloc));
	alloc[0] = 16; alloc[3] = 15;
	for (int i = 0; i < 15; i++)
		put64(alloc + 4 + 16 * i, 8);
	answer(ep, 0x5401, alloc, 4 + 15 * 16);
	answer_rc(ep, 0x5401, CXLMI_RET_INTERNAL);
	rc = fmd_ld_alloc_refresh(ctx, fmd_topology_find(&ctx->topology, name));
	CHECK(rc == -EAGAIN && ld0->memory_size == 2ULL << 30 &&
	      ld14->memory_size == 2ULL << 30 && !ld14->alloc_unknown &&
	      ld15->memory_size == 1ULL << 30 && ld15->alloc_unknown,
	      "partial refresh: %d, LD14 %" PRIu64 " MiB unknown %d, LD15 %" PRIu64
	      " MiB unknown %d", rc, ld14->memory_size >> 20, ld14->alloc_unknown,
	      ld15->memory_size >> 20, ld15->alloc_unknown);

	/* a chunk of LD0: LD15 is read first, then LD0, then Set LD Allocations */
	one[0] = 16; one[2] = 15; one[3] = 1; put64(one + 4, 8);
	answer(ep, 0x5401, one, sizeof(one));
	one[2] = 0;
	answer(ep, 0x5401, one, sizeof(one));
	answer_set_ld(ep, 0, 12);
	snprintf(body, sizeof(body), "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": "
		 "[{\"Memory\": {\"@odata.id\": \"/redfish/v1/Chassis/%s/Memory/%s_ld0\"}}]}",
		 name, name);
	sent = commands_sent(ep);
	rc = fmd_redfish_post_memory_chunk(ctx, name, dom, body, strlen(body), &rsp);
	json_decref(rsp);
	last_payload(ep, &op, pl, sizeof(pl));
	CHECK(rc == 0 && commands_sent(ep) == sent + 3 && op == 0x5402 &&
	      !ld15->alloc_unknown && ld15->memory_size == 2ULL << 30 &&
	      ld0->memory_size == 3ULL << 30,
	      "POST on LD0: %d, %u sent, last %04xh, LD15 %" PRIu64 " MiB unknown %d",
	      rc, commands_sent(ep) - sent, op, ld15->memory_size >> 20,
	      ld15->alloc_unknown);
out:
	fmd_ctx_free(ctx);
	report("a partial Get LD Allocations leaves the LDs not read unknown", before);
}

/* the @odata.id of member @key of @obj, or of its first array entry */
static const char *odata_of(json_t *obj, const char *key)
{
	json_t *v = json_object_get(obj, key);

	if (json_is_array(v))
		v = json_array_get(v, 0);
	return json_string_value(json_object_get(v, "@odata.id"));
}

/*
 * A chunk POST on an MLD or a Multi-Headed device names exactly one of
 * its LDs, by the URI of its Memory or of its CXLLogicalDevice, and asks
 * for nothing Set LD Allocations cannot do; anything else is refused
 * before anything is made or sent. Before, each of these was 201: the
 * ones naming no LD with nothing sent (rc 0 kept when no LD was found),
 * the canonical Memory URI of a device with a serial-derived Id too, as
 * it was cut to 63 characters; a forged URI ending in "_ld1" grew LD 1,
 * two entries grew LD 0 by both, and OffsetMiB, RegionId and MemoryLevel
 * were echoed though not sent. A DELETE took off InterleaveSets[0].
 * SizeMiB, not the size the POST added.
 */
static void test_chunk_plan(void)
{
	static const char *const refused[][2] = {
		/* rc, body (%1$s the device's Id) */
		{ "-11", "{\"MemoryChunkSizeMiB\": 1024}" },
		{ "-11", "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": [{\"Memory\": "
			 "{\"@odata.id\": \"/redfish/v1/Chassis/%1$s/Memory/%1$s_ld9\"}}]}" },
		{ "-11", "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": [{\"Memory\": "
			 "{\"@odata.id\": \"%1$s_ld0\"}}]}" },
		{ "-11", "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": [{\"Memory\": "
			 "{\"@odata.id\": \"/redfish/v1/Chassis/other/Memory/other_ld0\"}}]}" },
		{ "-11", "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": [{\"Memory\": "
			 "{\"@odata.id\": \"/not/a/redfish/uri/%1$s_ld1\"}}]}" },
		{ "-11", "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": [{\"Memory\": "
			 "{\"@odata.id\": \"/redfish/v1/Chassis/%1$s/Memory/%1$s_ld0/\"}}]}" },
		{ "-11", "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": ["
			 "{\"Memory\": {\"@odata.id\": \"/redfish/v1/Chassis/%1$s/Memory/%1$s_ld0\"}, \"SizeMiB\": 512},"
			 "{\"Memory\": {\"@odata.id\": \"/redfish/v1/Chassis/%1$s/Memory/%1$s_ld1\"}, \"SizeMiB\": 512}]}" },
		{ "-11", "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": [{\"Memory\": "
			 "\"/redfish/v1/Chassis/%1$s/Memory/%1$s_ld0\"}]}" },
		/* the Memory of LD 0, the CXLLogicalDevice of LD 1 */
		{ "-11", "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": [{\"Memory\": "
			 "{\"@odata.id\": \"/redfish/v1/Chassis/%1$s/Memory/%1$s_ld0\"}}], "
			 "\"Links\": {\"CXLLogicalDevices\": [{\"@odata.id\": "
			 "\"/redfish/v1/Chassis/%1$s/PCIeDevices/%1$s/CXLLogicalDevices/1\"}]}}" },
		/* a Memory URI given as a CXLLogicalDevice */
		{ "-11", "{\"MemoryChunkSizeMiB\": 1024, \"Links\": {\"CXLLogicalDevices\": "
			 "[{\"@odata.id\": \"/redfish/v1/Chassis/%1$s/Memory/%1$s_ld0\"}]}}" },
		{ "-12", "{\"MemoryChunkSizeMiB\": 256, \"InterleaveSets\": [{\"Memory\": "
			 "{\"@odata.id\": \"/redfish/v1/Chassis/%1$s/Memory/%1$s_ld0\"}, \"SizeMiB\": 1024}]}" },
		{ "-12", "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": [{\"Memory\": "
			 "{\"@odata.id\": \"/redfish/v1/Chassis/%1$s/Memory/%1$s_ld0\"}, \"OffsetMiB\": 777}]}" },
		{ "-12", "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": [{\"Memory\": "
			 "{\"@odata.id\": \"/redfish/v1/Chassis/%1$s/Memory/%1$s_ld0\"}, \"RegionId\": \"r9\"}]}" },
		{ "-12", "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": [{\"Memory\": "
			 "{\"@odata.id\": \"/redfish/v1/Chassis/%1$s/Memory/%1$s_ld0\"}, \"MemoryLevel\": 3}]}" },
		/* not a multiple of the Memory Granularity, 256 MB */
		{ "-6", "{\"MemoryChunkSizeMiB\": 100, \"InterleaveSets\": [{\"Memory\": "
			 "{\"@odata.id\": \"/redfish/v1/Chassis/%1$s/Memory/%1$s_ld0\"}}]}" },
	};
	struct fmd_ctx *ctx = new_ctx();
	/* 2 x 1 GiB, of 10 GiB */
	struct cxlmi_endpoint *ep = new_mld_sized(ctx, 0xf02, 2, 0, 4, 10ULL << 30);
	char id[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16], body[1024], uri[256];
	char chunk_id[FMD_MAX_ID_LEN], c0[FMD_MAX_ID_LEN + 16];
	struct fmd_mem_domain *domain;
	struct fmd_mem_chunk *c;
	struct fmd_ld *ld0, *ld1;
	uint8_t pl[64];
	int before = failures, rc, chunks;
	uint64_t rem0;
	unsigned int sent;
	json_t *resp = NULL, *j, *m;
	bool found = false;
	size_t k;
	uint16_t op;

	fmd_discover(ctx);
	device_id(id, sizeof(id), 0xf02);
	snprintf(dom, sizeof(dom), "%s_domain0", id);
	domain = fmd_topology_find_domain(&ctx->topology, dom);
	ld0 = fmd_topology_find_ld(&ctx->topology, id, 0);
	ld1 = fmd_topology_find_ld(&ctx->topology, id, 1);
	CHECK(domain && ld0 && ld1, "no domain %s or LDs", dom);
	if (!domain || !ld0 || !ld1)
		goto out;
	chunks = fmd_component_count_children(&domain->base, FMD_COMPONENT_CHUNK);

	for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
		snprintf(body, sizeof(body), refused[i][1], id);
		sent = commands_sent(ep);
		rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
		CHECK(rc == atoi(refused[i][0]) && !resp && commands_sent(ep) == sent &&
		      fmd_component_count_children(&domain->base,
						   FMD_COMPONENT_CHUNK) == chunks &&
		      ld0->memory_size == 1ULL << 30 && ld1->memory_size == 1ULL << 30,
		      "%s: %d, not %s; %u commands sent", body, rc, refused[i][0],
		      commands_sent(ep) - sent);
		json_decref(resp);
		resp = NULL;
	}

	/*
	 * The Memory URI of LD 0, 71 characters: 5402h for LD 0, which goes
	 * from 4 to 8 units; served with the URI whole, and LD 0's link.
	 */
	answer_get_ld(ep, 0, 4);
	answer_set_ld(ep, 0, 8);
	snprintf(uri, sizeof(uri), "/redfish/v1/Chassis/%s/Memory/%s_ld0", id, id);
	snprintf(body, sizeof(body), "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": "
		 "[{\"Memory\": {\"@odata.id\": \"%s\"}}]}", uri);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	last_payload(ep, &op, pl, sizeof(pl));
	CHECK(rc == 0 && op == 0x5402 && pl[0] == 1 && pl[1] == 0 && get64(pl + 4) == 8 &&
	      ld0->memory_size == 2ULL << 30,
	      "%zu-character URI of LD 0: %d, %04xh LD %u Range 1 %" PRIu64,
	      strlen(uri), rc, op, pl[1], get64(pl + 4));
	j = json_array_get(json_object_get(resp, "InterleaveSets"), 0);
	CHECK(resp && !strcmp(odata_of(j, "Memory") ? odata_of(j, "Memory") : "", uri),
	      "InterleaveSets[0].Memory is not %s", uri);
	snprintf(uri, sizeof(uri), "/redfish/v1/Chassis/%s/PCIeDevices/%s/CXLLogicalDevices/0",
		 id, id);
	j = json_object_get(resp, "Links");
	CHECK(odata_of(j, "CXLLogicalDevices") &&
	      !strcmp(odata_of(j, "CXLLogicalDevices"), uri), "Links: not LD 0");
	json_decref(resp);
	resp = NULL;

	/*
	 * LD 1 by its CXLLogicalDevice only: 5402h for LD 1. The chunk as
	 * served is LD 1's, which links it (it said LD 0 before), and the
	 * DELETE gives back what the POST added, no more.
	 */
	rem0 = domain->remaining;
	answer_get_ld(ep, 1, 4);
	answer_set_ld(ep, 1, 5);
	snprintf(body, sizeof(body), "{\"MemoryChunkSizeMiB\": 256, \"Links\": "
		 "{\"CXLLogicalDevices\": [{\"@odata.id\": "
		 "\"/redfish/v1/Chassis/%s/PCIeDevices/%s/CXLLogicalDevices/1\"}]}}", id, id);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	last_payload(ep, &op, pl, sizeof(pl));
	CHECK(rc == 0 && op == 0x5402 && pl[1] == 1 && get64(pl + 4) == 5 &&
	      domain->remaining == rem0 - (256ULL << 20),
	      "LD 1 by its CXLLogicalDevice: %d, %04xh LD %u Range 1 %" PRIu64,
	      rc, op, pl[1], get64(pl + 4));
	snprintf(chunk_id, sizeof(chunk_id), "%s",
		 resp ? json_string_value(json_object_get(resp, "Id")) : "");
	json_decref(resp);
	resp = fmd_redfish_memory_chunk(ctx, id, dom, chunk_id);
	snprintf(uri, sizeof(uri), "/redfish/v1/Chassis/%s/PCIeDevices/%s/CXLLogicalDevices/1",
		 id, id);
	j = json_object_get(resp, "Links");
	CHECK(odata_of(j, "CXLLogicalDevices") &&
	      !strcmp(odata_of(j, "CXLLogicalDevices"), uri),
	      "GET %s: links %s", chunk_id,
	      odata_of(j, "CXLLogicalDevices") ? odata_of(j, "CXLLogicalDevices") : "none");
	json_decref(resp);
	resp = fmd_redfish_cxl_logical_device(ctx, id, id, "1");
	j = json_object_get(json_object_get(resp, "Links"), "MemoryChunks");
	json_array_foreach(j, k, m)
		found |= strstr(json_string_value(json_object_get(m, "@odata.id")),
				chunk_id) != NULL;
	CHECK(found, "LD 1 does not link %s", chunk_id);
	json_decref(resp);
	resp = NULL;

	answer_get_ld(ep, 1, 5);
	answer_set_ld(ep, 1, 4);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, chunk_id);
	last_payload(ep, &op, pl, sizeof(pl));
	CHECK(rc == 0 && op == 0x5402 && pl[1] == 1 && get64(pl + 4) == 4 &&
	      domain->remaining == rem0 && ld1->memory_size == 1ULL << 30,
	      "DELETE %s: %d, %04xh LD %u Range 1 %" PRIu64, chunk_id, rc, op,
	      pl[1], get64(pl + 4));

	/* a chunk of an MLD with no LD gives nothing back: refused, kept */
	snprintf(c0, sizeof(c0), "%s_ld0_chunk", id);
	c = fmd_topology_find_chunk(&ctx->topology, c0);
	CHECK(c, "no chunk %s", c0);
	if (c) {
		c->backing_ld = -1;
		rem0 = domain->remaining;
		sent = commands_sent(ep);
		rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, c0);
		CHECK(rc == -6 && commands_sent(ep) == sent &&
		      fmd_topology_find_chunk(&ctx->topology, c0) &&
		      domain->remaining == rem0,
		      "DELETE of a chunk with no LD: %d, %u sent", rc,
		      commands_sent(ep) - sent);
	}
out:
	fmd_ctx_free(ctx);

	/* a Multi-Headed device's pool, 4 LDs, that names none, or LD 40 */
	ctx = new_ctx();
	ep = new_mhd_sized(ctx, 0xe02, 18ULL << 30);
	fmd_discover(ctx);
	device_id(id, sizeof(id), 0xe02);
	snprintf(dom, sizeof(dom), "%s_domain0", id);
	domain = fmd_topology_find_domain(&ctx->topology, dom);
	CHECK(domain, "no domain %s", dom);
	if (domain) {
		for (int i = 0; i < 2; i++) {
			if (i)
				snprintf(body, sizeof(body), "{\"MemoryChunkSizeMiB\": 1024, "
					 "\"InterleaveSets\": [{\"Memory\": {\"@odata.id\": "
					 "\"/redfish/v1/Chassis/%s/Memory/%s_ld40\"}}]}", id, id);
			else
				snprintf(body, sizeof(body), "{\"MemoryChunkSizeMiB\": 1024}");
			sent = commands_sent(ep);
			rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body),
							   &resp);
			CHECK(rc == -11 && !resp && commands_sent(ep) == sent,
			      "MHD %s: %d, %u commands sent", body, rc,
			      commands_sent(ep) - sent);
			json_decref(resp);
			resp = NULL;
		}
	}
	fmd_ctx_free(ctx);
	report("a chunk POST names one LD, and asks for what 5402h can do", before);
}

/*
 * The allocation of a pool LD is changed on the endpoint that answered
 * Get Multi-Headed Info with no tunnel, the LD Pool CCI as discovery takes
 * it, with no tunnel (review F14). It went to that endpoint (or a head's,
 * which is the same one) through a tunnel to the LD Pool CCI (Target Type
 * 1), from the LD Pool CCI. When no LD Pool CCI is known, nothing is sent:
 * 501 for a chunk POST.
 */
static void test_mhd_pool_route(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_mhd_sized(ctx, 0x14a, 18ULL << 30);
	char id[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16], body[512];
	struct fmd_mem_domain *domain;
	struct fmd_mhd *mhd;
	struct fmd_ld *ld1;
	int before = failures, rc, chunks;
	unsigned int sent;
	json_t *resp = NULL;

	fmd_discover(ctx);
	device_id(id, sizeof(id), 0x14a);
	snprintf(dom, sizeof(dom), "%s_domain0", id);
	mhd = fmd_topology_find_mhd(&ctx->topology, id);
	domain = fmd_topology_find_domain(&ctx->topology, dom);
	ld1 = fmd_topology_find_ld(&ctx->topology, id, 1);
	CHECK(mhd && domain && ld1, "no MHD %s, domain or pool LD 1", id);
	if (!mhd || !domain || !ld1)
		goto out;

	/* Get LD Allocations, which answers for another LD: nothing more */
	answer_get_ld(ep, 3, 4);
	rc = fmd_mhd_set_ld_allocation(ctx, mhd, 0, 2ULL << 30);
	CHECK(rc == -EIO && last_opcode(ep) == 0x5401 &&
	      last_tunnel_is(ep, CXLMI_NO_TUNNEL),
	      "5401h: %d, %04xh, with no tunnel %d", rc, last_opcode(ep),
	      last_tunnel_is(ep, CXLMI_NO_TUNNEL));

	/* a chunk of 1 GiB on pool LD 1, 8 to 12 units of 256 MB */
	answer_get_ld(ep, 1, 8);
	answer_set_ld(ep, 1, 12);
	snprintf(body, sizeof(body), "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": "
		 "[{\"Memory\": {\"@odata.id\": \"/redfish/v1/Chassis/%s/Memory/%s_ld1\"}}]}",
		 id, id);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == 0 && last_opcode(ep) == 0x5402 &&
	      last_tunnel_is(ep, CXLMI_NO_TUNNEL) &&
	      ld1->memory_size == 3ULL << 30,
	      "chunk POST: %d, %04xh, with no tunnel %d", rc,
	      last_opcode(ep), last_tunnel_is(ep, CXLMI_NO_TUNNEL));
	json_decref(resp);
	resp = NULL;

	/* discovery found the LD Pool CCI: one route, of that role, no tunnel */
	CHECK(mhd->nroutes == 1 && mhd->routes[0].ep == ep &&
	      mhd->routes[0].role == FMD_CCI_POOL &&
	      !fmd_path_len(&mhd->routes[0].path),
	      "%d routes, the first of role %d", mhd->nroutes,
	      mhd->nroutes ? (int)mhd->routes[0].role : -1);

	/* no LD Pool CCI known, only a head's FM-owned LD: nothing sent, 501 */
	mhd->routes[0].role = FMD_CCI_HEAD_FMLD;
	chunks = fmd_component_count_children(&domain->base, FMD_COMPONENT_CHUNK);
	sent = commands_sent(ep);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == -13 && !resp && commands_sent(ep) == sent &&
	      fmd_component_count_children(&domain->base, FMD_COMPONENT_CHUNK) == chunks,
	      "chunk POST with no LD Pool CCI: %d, %u sent", rc, commands_sent(ep) - sent);
	json_decref(resp);
	rc = fmd_mhd_set_ld_allocation(ctx, mhd, 1, 4ULL << 30);
	CHECK(rc == -EOPNOTSUPP && commands_sent(ep) == sent && ld1->memory_size == 3ULL << 30,
	      "allocation with no LD Pool CCI: %d, %u sent", rc,
	      commands_sent(ep) - sent);
out:
	fmd_ctx_free(ctx);
	report("a pool LD's allocation is changed on the LD Pool CCI", before);
}

/*
 * The commands for the pool of a Multi-Headed device go on its route to the
 * LD Pool CCI (review F14), whatever that route is: through a head's
 * Mailbox CCI, a tunnel with Target Type 1, "The LD Pool CCI in
 * Multi-Headed devices is targeted using the Target Type field" (CXL r4.0
 * Section 7.6.7.3.1). Get LD Allocations, and the DCD Management commands,
 * which went to the device's endpoint with no tunnel whatever the route.
 * Initiate Dynamic Capacity Add on pool LD 2 names Host ID 2, the pool
 * LD-ID (docs/DCD-FM-API.md, which says this is not verified). With no
 * route to the LD Pool CCI, no DC command is sent, and the action is 501.
 */
static void test_mhd_route_head_mailbox(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_mhd(ctx, 0x14d);
	char id[FMD_MAX_ID_LEN], body[256];
	uint8_t info[0x54] = { 0 }, pl[64];
	struct fmd_mhd *mhd;
	const char *msg = NULL;
	json_t *task = NULL;
	int before = failures, rc;
	unsigned int sent;
	uint16_t op = 0;

	info[0x00] = 4;				/* Number of Hosts */
	info[0x01] = 1;				/* Number of Supported DC Regions */
	put16(info + 0x04, 0x07);		/* Free, Contiguous, Prescriptive */
	put16(info + 0x08, 0x03);		/* Tag-based, Prescriptive */
	put64(info + 0x0c, 4);			/* Total Dynamic Capacity: 1 GiB */
	put64(info + 0x14, 1ULL << 28);		/* Region 0: 256 MB blocks */
	answer(ep, 0x5600, info, sizeof(info));
	fmd_discover(ctx);
	cxlmi_mock_clear_responses(ep);

	device_id(id, sizeof(id), 0x14d);
	mhd = fmd_topology_find_mhd(&ctx->topology, id);
	CHECK(mhd && fmd_memdev_dcd(&mhd->base), "no DCD MHD %s", id);
	if (!mhd || !fmd_memdev_dcd(&mhd->base))
		goto out;

	/* the LD Pool CCI is reached through a head's Mailbox CCI */
	mhd->nroutes = 0;
	fmd_mhd_add_route(mhd, ep, &FMD_PATH({ CXLMI_TUNNEL_HOP_LD_POOL, 0 }),
			  FMD_CCI_HEAD_MAILBOX, 0, 256);

	answer_get_ld(ep, 3, 4);
	rc = fmd_mhd_set_ld_allocation(ctx, mhd, 0, 2ULL << 30);
	CHECK(last_opcode(ep) == 0x5401 && last_tunnel_is(ep, CXLMI_TUNNEL_MHD),
	      "5401h: %d, %04xh, to the LD Pool CCI %d", rc, last_opcode(ep),
	      last_tunnel_is(ep, CXLMI_TUNNEL_MHD));

	/* the host is read for the task's baseline, then 5604h is sent */
	answer_dc_regions(ep, 1ULL << 30, 4, 1ULL << 30, 0x08);
	answer_dc_extents(ep, 1, 0, 0, NULL, 0);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	answer_rc(ep, 0x5604, CXLMI_RET_INPUT);
	snprintf(body, sizeof(body), "{\"Policy\": \"Free\", \"RegionNumber\": 0, "
		 "\"Length\": 256, \"Tag\": \"6f1a2c3e-0000-4000-8000-0000000000aa\"}");
	rc = fmd_redfish_action_dc_add(ctx, id, id, "2", body, strlen(body), &msg, &task);
	last_payload(ep, &op, pl, sizeof(pl));
	CHECK(rc == -EINVAL && op == 0x5604 && last_tunnel_is(ep, CXLMI_TUNNEL_MHD) &&
	      (pl[0] | pl[1] << 8) == 2,
	      "DC add on pool LD 2: %d (%s), %04xh, to the LD Pool CCI %d, Host ID %d",
	      rc, msg ? msg : "", op, last_tunnel_is(ep, CXLMI_TUNNEL_MHD),
	      pl[0] | pl[1] << 8);

	/* no route to the LD Pool CCI: no DC command is sent */
	mhd->routes[0].role = FMD_CCI_HEAD_FMLD;
	sent = commands_sent(ep);
	msg = NULL;
	rc = fmd_redfish_action_dc_add(ctx, id, id, "2", body, strlen(body), &msg, &task);
	CHECK(rc == -EOPNOTSUPP && msg && commands_sent(ep) == sent,
	      "DC add with no LD Pool CCI: %d, %u sent", rc, commands_sent(ep) - sent);
out:
	fmd_ctx_free(ctx);
	report("a Multi-Headed device's pool commands go on its route", before);
}

/* The route of @mhd on @ep, or NULL */
static struct fmd_route *mhd_route_on(struct fmd_mhd *mhd, struct cxlmi_endpoint *ep)
{
	for (int i = 0; i < mhd->nroutes; i++) {
		if (mhd->routes[i].ep == ep)
			return &mhd->routes[i];
	}
	return NULL;
}

/*
 * One Multi-Headed device on two endpoints (review F14): its LD Pool CCI,
 * which answers Get Multi-Headed Info, and the FM-owned LD of its head 0,
 * which presents an MLD and answers Get LD Info, not Get Multi-Headed
 * Info. Both have the device's serial number, its "unique identifier"
 * (Table 8-216). Found head first, the device was an MLD, the LD Pool CCI
 * left unasked; found pool first, the head's endpoint was dropped. Either
 * way it is now one MHD with both routes, each of its role; the pool's
 * commands go to the LD Pool CCI. libcxlmi lists endpoints newest first.
 */
static void test_mhd_two_routes(bool pool_first)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *pool, *head, *ep = NULL;
	struct cxlmi_tunnel_info *ti = NULL, tbuf;
	struct fmd_route *rp, *rh;
	char id[FMD_MAX_ID_LEN];
	struct fmd_mhd *mhd;
	int before = failures, invalid;

	if (pool_first) {
		head = new_device(ctx);
		pool = new_device(ctx);
	} else {
		pool = new_device(ctx);
		head = new_device(ctx);
	}
	answer_mhd(pool, 0x14b);
	answer_identify(head, 0x14b, 0x03);
	answer_rc(head, 0x5500, CXLMI_RET_UNSUPPORTED);
	answer_ld_info(head, 2ULL << 30, 2);
	answer_ld_info(head, 2ULL << 30, 2);
	answer_ld_allocations(head, 2, 0, 4);

	fmd_discover(ctx);

	device_id(id, sizeof(id), 0x14b);
	mhd = fmd_topology_find_mhd(&ctx->topology, id);
	CHECK(mhd && !fmd_topology_find_mld(&ctx->topology, id) &&
	      ctx->topology.root->device_count == 1,
	      "%s: MHD %s, MLD %s, %d devices", id, mhd ? "yes" : "no",
	      fmd_topology_find_mld(&ctx->topology, id) ? "yes" : "no",
	      ctx->topology.root->device_count);
	if (!mhd)
		goto out;
	rp = mhd_route_on(mhd, pool);
	rh = mhd_route_on(mhd, head);
	CHECK(mhd->nroutes == 2 && rp && rp->role == FMD_CCI_POOL &&
	      !fmd_path_len(&rp->path) && rh && rh->role == FMD_CCI_HEAD_FMLD &&
	      !fmd_path_len(&rh->path) && rh->head == 0,
	      "%d routes: pool CCI role %d, head's role %d, its head %d", mhd->nroutes,
	      rp ? (int)rp->role : -1, rh ? (int)rh->role : -1, rh ? rh->head : -2);
	CHECK(!fmd_mhd_pool_route(mhd, &ep, &ti, &tbuf) && ep == pool && !ti,
	      "the pool's commands do not go to the LD Pool CCI");
	CHECK(mhd->base.ep == pool && mhd->total_lds == 4 &&
	      fmd_component_count_children(&mhd->base, FMD_COMPONENT_LD) == 4,
	      "not read on the LD Pool CCI: %d pool LDs", mhd->total_lds);
	invalid = fmd_topology_validate(ctx);
	CHECK(invalid == 0, "%d rule(s) broken", invalid);
out:
	fmd_ctx_free(ctx);
	report(pool_first ? "an MHD found on its LD Pool CCI, then on a head" :
			    "an MHD found on a head, then on its LD Pool CCI", before);
}

/*
 * The LD Pool CCI of a device known as an MLD, found by a re-scan: the MLD
 * becomes the Multi-Headed device, under the same ID, and the re-scan's
 * refreshes of what was there before it (allocations, health) take the ID
 * for what it is now.
 */
static void test_mhd_promoted_on_rescan(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *head = new_device(ctx), *pool;
	char id[FMD_MAX_ID_LEN];
	struct fmd_route *rh;
	struct fmd_mhd *mhd;
	int before = failures, invalid;

	answer_identify(head, 0x14f, 0x03);
	answer_rc(head, 0x5500, CXLMI_RET_UNSUPPORTED);
	answer_ld_info(head, 2ULL << 30, 2);
	answer_ld_info(head, 2ULL << 30, 2);
	answer_ld_allocations(head, 2, 0, 4);
	fmd_discover(ctx);
	device_id(id, sizeof(id), 0x14f);
	CHECK(fmd_topology_find_mld(&ctx->topology, id), "no MLD %s first", id);

	pool = new_device(ctx);
	answer_mhd(pool, 0x14f);
	fmd_rescan(ctx);

	mhd = fmd_topology_find_mhd(&ctx->topology, id);
	rh = mhd ? mhd_route_on(mhd, head) : NULL;
	invalid = fmd_topology_validate(ctx);
	CHECK(mhd && !fmd_topology_find_mld(&ctx->topology, id) && mhd->nroutes == 2 &&
	      rh && rh->role == FMD_CCI_HEAD_FMLD && rh->head == 0 &&
	      fmd_component_count_children(&mhd->base, FMD_COMPONENT_LD) == 4 &&
	      ctx->topology.root->device_count == 1 && invalid == 0,
	      "after the re-scan: MHD %s, %d routes, %d devices, %d rule(s) broken",
	      mhd ? "yes" : "no", mhd ? mhd->nroutes : -1,
	      ctx->topology.root->device_count, invalid);
	fmd_ctx_free(ctx);
	report("an MLD whose LD Pool CCI a re-scan finds is an MHD", before);
}

/*
 * What another endpoint of a known Multi-Headed device is, is decided only
 * on what it says (see enum fmd_probe): Get Multi-Headed Info that fails
 * for the moment says nothing of it. The endpoint is asked again later,
 * and not kept as a route whose role is not known.
 */
static void test_mhd_route_not_ready(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *head = new_device(ctx), *pool = new_device(ctx);
	char id[FMD_MAX_ID_LEN];
	struct fmd_route *rh;
	struct fmd_mhd *mhd;
	int before = failures;

	answer_mhd(pool, 0x14e);
	answer_identify(head, 0x14e, 0x03);
	answer_rc(head, 0x5500, CXLMI_RET_RETRY);
	fmd_discover(ctx);

	device_id(id, sizeof(id), 0x14e);
	mhd = fmd_topology_find_mhd(&ctx->topology, id);
	CHECK(mhd && mhd->nroutes == 1 && !mhd_route_on(mhd, head),
	      "a route kept from Retry Required: %d routes", mhd ? mhd->nroutes : -1);
	if (!mhd)
		goto out;

	/* asked again, after the one rescan the backoff lets pass */
	answer_identify(head, 0x14e, 0x03);
	answer_rc(head, 0x5500, CXLMI_RET_UNSUPPORTED);
	answer_ld_info(head, 2ULL << 30, 2);
	fmd_discover(ctx);
	fmd_discover(ctx);
	rh = mhd_route_on(mhd, head);
	CHECK(mhd->nroutes == 2 && rh && rh->role == FMD_CCI_HEAD_FMLD,
	      "not asked again: %d routes, role %d", mhd->nroutes, rh ? (int)rh->role : -1);
out:
	fmd_ctx_free(ctx);
	report("another endpoint of an MHD that is not ready is asked again", before);
}

/*
 * A head of a Multi-Headed device on a switch port (review F14): head 0,
 * which presents an MLD, is on port 5 of a switch, whose tunnelled
 * Identify of the port's FM-owned LD gives the device's serial number, and
 * the LD Pool CCI is on an endpoint of its own. Switches are discovered
 * first, so the device was an MLD on port 5, and its LD Pool CCI was left
 * unasked. Now it is one MHD with its head 0 on port 5 and two routes;
 * the head presents an MLD, so a pool LD mapped to it is still not bound
 * (which of the head's LD-IDs it is, is not known, Section 2.5.1).
 * When the port then reports no device, the head is on no port, and the
 * route through the port is dropped.
 *
 * @order: 0, the switch is found first; 1, the switch is found after the
 * MHD (as on a rescan); 2, as 1, with head 0's FM-owned LD found on an
 * endpoint of its own before the switch: the same head, reached two ways.
 */
static void test_mhd_head_on_switch(int order)
{
	static const char *const names[] = {
		"an MHD's head on a switch port, found before it",
		"an MHD's head found on a switch port after it",
		"an MHD's head found on its own endpoint, then on a switch port",
	};
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *pool = new_device(ctx), *sw = NULL, *own;
	char id[FMD_MAX_ID_LEN], sw_id[FMD_MAX_ID_LEN], body[512];
	uint8_t ports[4 + 16];
	struct fmd_component *comp;
	struct fmd_route *rs;
	struct fmd_port *port;
	struct fmd_head *head0;
	struct fmd_mhd *mhd;
	json_t *resp = NULL;
	int before = failures, invalid, rc;

	answer_mhd(pool, 0x14c);
	if (order == 2) {
		own = new_device(ctx);
		answer_identify(own, 0x14c, 0x03);
		answer_rc(own, 0x5500, CXLMI_RET_UNSUPPORTED);
		answer_ld_info(own, 2ULL << 30, 2);
	}
	if (order)
		fmd_discover(ctx);
	sw = new_switch(ctx, 0x5014);
	answer_identify(sw, 0x14c, 0x03);	/* tunnelled to port 5 */
	fmd_discover(ctx);

	device_id(id, sizeof(id), 0x14c);
	device_id(sw_id, sizeof(sw_id), 0x5014);
	comp = fmd_topology_find(&ctx->topology, id);
	port = fmd_topology_find_port(&ctx->topology, sw_id, 5);
	CHECK(comp && comp->type == FMD_COMPONENT_MHD && port,
	      "%s is %s", id, !comp ? "not there" :
	      comp->type == FMD_COMPONENT_MLD ? "an MLD" : "not an MHD");
	if (!comp || comp->type != FMD_COMPONENT_MHD || !port)
		goto out;
	mhd = fmd_to_mhd(comp);
	head0 = fmd_topology_find_head(&ctx->topology, id, 0);
	CHECK(comp->parent == &ctx->topology.root->base && head0 &&
	      port->head == head0 && head0->port == port && !port->base.first_child,
	      "head 0 is not on port 5, or the port has a device of its own");
	rs = mhd_route_on(mhd, sw);
	CHECK(mhd->nroutes == (order == 2 ? 3 : 2) && mhd_route_on(mhd, pool) && rs &&
	      rs->role == FMD_CCI_HEAD_FMLD &&
	      fmd_path_equal(&rs->path,
			     &FMD_PATH({ CXLMI_TUNNEL_HOP_PORT, 5 })) &&
	      rs->head == 0,
	      "%d routes; through the switch: role %d, through port 5 %d, head %d",
	      mhd->nroutes, rs ? (int)rs->role : -1,
	      rs ? fmd_path_equal(&rs->path,
				  &FMD_PATH({ CXLMI_TUNNEL_HOP_PORT, 5 })) : -1,
	      rs ? rs->head : -2);
	invalid = fmd_topology_validate(ctx);
	CHECK(invalid == 0, "%d rule(s) broken", invalid);

	/* pool LD 0 is mapped to head 0, which presents an MLD */
	snprintf(body, sizeof(body),
		 "{\"Links\": {\"InitiatorEndpoints\": [{\"@odata.id\": "
		 "\"/redfish/v1/Fabrics/CXL/Endpoints/%s_host0\"}], \"TargetEndpoints\": "
		 "[{\"@odata.id\": \"/redfish/v1/Fabrics/CXL/Endpoints/%s_ld0\"}]}}",
		 sw_id, id);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	CHECK(rc == -14 && !resp && !ctx->binding_ops,
	      "a pool LD of a head that presents an MLD: %d", rc);
	json_decref(resp);

	/* port 5 reports no device: the head has left it */
	memset(ports, 0, sizeof(ports));
	ports[0] = 1;
	port_block(ports + 4, 5, 0x03, 0, 0x00, 0x00, 0x0000);
	answer(sw, 0x5101, ports, sizeof(ports));
	fmd_switch_refresh_ports(ctx, fmd_topology_find_switch(&ctx->topology, sw_id),
				 (uint8_t[]){ 5 }, 1);
	invalid = fmd_topology_validate(ctx);
	CHECK(!port->head && !head0->port && !mhd_route_on(mhd, sw) &&
	      mhd->nroutes == (order == 2 ? 2 : 1) && invalid == 0,
	      "port 5 reports no device: head %s, port %s, %d routes, %d rule(s) broken",
	      head0->port ? "placed" : "not placed", port->head ? "has it" : "does not",
	      mhd->nroutes, invalid);
out:
	fmd_ctx_free(ctx);
	report(names[order], before);
}

/*
 * The same head on port 1 of a switch that is reached along a path
 * (answer_remote_mld_switch()): the route kept for it is the path to the
 * switch and then the port, as the command that found it went, not the
 * port alone, which from the endpoint is a port of another switch.
 *
 * @mode: 0, the Multi-Headed device is known when the switch is read; 1,
 * the switch is read first and has the device as an MLD, which becomes the
 * Multi-Headed device when its LD Pool CCI is found, with the way the MLD
 * was reached as a route; 2, as 1, and the switch is a hop further by
 * then, so the MLD has no path: it was not reached, and no route is kept.
 *
 * When the port then reports no device, the head is on no port and that
 * route is dropped.
 */
static void test_mhd_head_on_remote_switch(int mode)
{
	static const char *const names[] = {
		"an MHD's head found on a port of a switch along a path",
		"an MLD on a switch along a path found to be an MHD's head",
		"an MLD with no path found to be an MHD's head: no route",
	};
	DEFINE_CXLMI_TUNNEL(to_port, { CXLMI_TUNNEL_HOP_PBR_PID, 0x20 },
			    { CXLMI_TUNNEL_HOP_PORT, 1 });
	const struct fmd_path want = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 },
					      { CXLMI_TUNNEL_HOP_PORT, 1 });
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *pool, *ep;
	struct fmd_switch *sw = fmd_switch_create("sw_remote");
	int before = failures, rc;
	char id[FMD_MAX_ID_LEN];
	struct fmd_head *head0;
	struct fmd_port *port;
	struct fmd_route *rs;
	struct fmd_mhd *mhd;
	uint8_t ports[4 + 16];

	if (!sw) {
		printf("FAIL  cannot create a switch\n");
		exit(1);
	}
	device_id(id, sizeof(id), 0x3121);
	if (mode == 0) {
		pool = new_device(ctx);
		answer_mhd(pool, 0x3121);
		fmd_discover(ctx);
	}

	ep = new_device(ctx);
	sw->base.ep = ep;
	sw->path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 });
	fmd_topology_add(&ctx->topology, &sw->base, NULL);
	answer_remote_mld_switch(ep);
	answer_identify(ep, 0x3121, 0x03);	/* tunnelled to port 1 */
	if (mode) {
		answer_ld_info(ep, 2ULL * 4 << 28, 2);
		answer_ld_allocations(ep, 2, 0, 4);
	}
	rc = fmd_switch_rediscover(ctx, sw);
	CHECK(rc == 0, "the switch is not discovered: %d", rc);
	if (mode == 0)
		CHECK(last_opcode(ep) == 0x0001 && last_tunnel_is(ep, &to_port),
		      "Identify of the device on port 1: last command %04xh, "
		      "not along the switch's path and through the port",
		      last_opcode(ep));

	if (mode) {
		struct fmd_component *mld = fmd_topology_find(&ctx->topology, id);

		CHECK(mld && mld->type == FMD_COMPONENT_MLD, "no MLD %s on "
		      "port 1", id);
		if (mode == 2)
			sw->path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 2 },
					    { CXLMI_TUNNEL_HOP_PBR_PID, 0x20 });
		/*
		 * The LD Pool CCI appears. The endpoint the switch is
		 * reached through is asked to identify itself too, being
		 * the endpoint of nothing here, and does not.
		 */
		cxlmi_mock_clear_responses(ep);
		answer_rc(ep, 0x0001, CXLMI_RET_RETRY);
		pool = new_device(ctx);
		answer_mhd(pool, 0x3121);
		fmd_discover(ctx);
	}

	mhd = fmd_topology_find_mhd(&ctx->topology, id);
	port = fmd_topology_find_port(&ctx->topology, "sw_remote", 1);
	CHECK(mhd && port, "no MHD %s, or no port 1", id);
	if (!mhd || !port)
		goto out;
	head0 = fmd_topology_find_head(&ctx->topology, id, 0);
	rs = mhd_route_on(mhd, ep);
	if (mode == 2) {
		CHECK(mhd->nroutes == 1 && mhd_route_on(mhd, pool) && !rs &&
		      !port->head && head0 && !head0->port,
		      "%d route(s), one of them through the switch %d, head 0 "
		      "%s", mhd->nroutes, rs != NULL,
		      head0 && head0->port ? "placed" : "not placed");
		goto out;
	}
	CHECK(mhd->nroutes == 2 && mhd_route_on(mhd, pool) && rs &&
	      rs->role == FMD_CCI_HEAD_FMLD && rs->head == 0 &&
	      fmd_path_equal(&rs->path, &want),
	      "%d routes; through the switch: role %d, along the switch's "
	      "path and through port 1 %d, head %d", mhd->nroutes,
	      rs ? (int)rs->role : -1, rs ? fmd_path_equal(&rs->path, &want) : -1,
	      rs ? rs->head : -2);
	CHECK(head0 && port->head == head0 && head0->port == port &&
	      !port->base.first_child,
	      "head 0 is not on port 1, or the port has a device of its own");
	if (!head0)
		goto out;

	/*
	 * Port 1 reports no device: the head has left it, and the route
	 * through it, the switch's path and then the port, is dropped, as
	 * the route through a port of a switch with an endpoint of its own
	 * is (test_mhd_head_on_switch()).
	 */
	memset(ports, 0, sizeof(ports));
	ports[0] = 1;
	port_block(ports + 4, 1, 0x03, 0, 0x00, 0x00, 0x0000);
	answer(ep, 0x5101, ports, sizeof(ports));
	fmd_switch_refresh_ports(ctx, sw, (uint8_t[]){ 1 }, 1);
	CHECK(!port->head && !head0->port && !mhd_route_on(mhd, ep) &&
	      mhd->nroutes == 1 && mhd_route_on(mhd, pool),
	      "port 1 reports no device: head %s, port %s, %d route(s), one "
	      "of them through the switch %d",
	      head0->port ? "placed" : "not placed",
	      port->head ? "has it" : "does not", mhd->nroutes,
	      mhd_route_on(mhd, ep) != NULL);
out:
	fmd_ctx_free(ctx);
	report(names[mode], before);
}

/*
 * A chunk DELETE of a Multi-Headed device gives back its allocation (review
 * F03). It had no branch for an MHD: on hardware the chunk went and its
 * size was counted free with nothing sent, so a later POST of 1 GiB on
 * pool LD 0 asked for 2 GiB, more than the device has. Now Set LD
 * Allocations shrinks the LD by the chunk, on the LD Pool CCI; a failure
 * leaves everything as it was; and no chunk of a pool LD is changed while
 * the head it is mapped to has a host (direct-attached here).
 */
static void test_mhd_chunk_delete(void)
{
	struct fmd_ctx *ctx = new_ctx();
	/* 10 GiB in the pool LDs, of 11 GiB */
	struct cxlmi_endpoint *ep = new_mhd_sized(ctx, 0xf03, 11ULL << 30);
	char id[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16], chunk[FMD_MAX_ID_LEN + 16];
	char body[512];
	struct fmd_mem_domain *domain;
	struct fmd_head *head0 = NULL;
	struct fmd_component *c;
	struct fmd_host *host;
	struct fmd_mhd *mhd;
	struct fmd_ld *ld0;
	uint8_t pl[64];
	int before = failures, rc;
	unsigned int sent;
	uint64_t rem0;
	json_t *resp = NULL;
	uint16_t op;

	fmd_discover(ctx);
	device_id(id, sizeof(id), 0xf03);
	snprintf(dom, sizeof(dom), "%s_domain0", id);
	snprintf(chunk, sizeof(chunk), "%s_ld0_chunk", id);
	mhd = fmd_topology_find_mhd(&ctx->topology, id);
	domain = fmd_topology_find_domain(&ctx->topology, dom);
	ld0 = fmd_topology_find_ld(&ctx->topology, id, 0);
	CHECK(mhd && domain && ld0 && fmd_topology_find_chunk(&ctx->topology, chunk),
	      "no MHD %s, domain, pool LD 0 or chunk %s", id, chunk);
	if (!mhd || !domain || !ld0)
		goto out;
	rem0 = domain->remaining;

	/*
	 * Set LD Allocations fails, and the LD read back has what it had:
	 * the chunk, the domain and the LD stay
	 */
	answer_get_ld(ep, 0, 4);
	answer_rc(ep, 0x5402, CXLMI_RET_INTERNAL);
	answer_get_ld(ep, 0, 4);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, chunk);
	CHECK(rc == -3 && last_opcode(ep) == 0x5401 &&
	      fmd_topology_find_chunk(&ctx->topology, chunk) &&
	      domain->remaining == rem0 && ld0->memory_size == 1ULL << 30,
	      "DELETE answered Internal Error: %d", rc);

	/* LD 0, 4 units of 256 MB, goes to 0, with no tunnel */
	answer_get_ld(ep, 0, 4);
	answer_set_ld(ep, 0, 0);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, chunk);
	last_payload(ep, &op, pl, sizeof(pl));
	CHECK(rc == 0 && op == 0x5402 && pl[1] == 0 && get64(pl + 4) == 0 &&
	      last_tunnel_is(ep, CXLMI_NO_TUNNEL) &&
	      !fmd_topology_find_chunk(&ctx->topology, chunk) &&
	      domain->remaining == rem0 + (1ULL << 30) && ld0->memory_size == 0,
	      "DELETE: %d, %04xh LD %u Range 1 %" PRIu64 ", with no tunnel %d", rc,
	      op, pl[1], get64(pl + 4), last_tunnel_is(ep, CXLMI_NO_TUNNEL));

	/* the 1 GiB is LD 0's again: 0 to 4 units, not 4 to 8 */
	answer_get_ld(ep, 0, 0);
	answer_set_ld(ep, 0, 4);
	snprintf(body, sizeof(body), "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": "
		 "[{\"Memory\": {\"@odata.id\": \"/redfish/v1/Chassis/%s/Memory/%s_ld0\"}}]}",
		 id, id);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	last_payload(ep, &op, pl, sizeof(pl));
	CHECK(rc == 0 && op == 0x5402 && get64(pl + 4) == 4 &&
	      domain->remaining == rem0 && ld0->memory_size == 1ULL << 30,
	      "POST after the DELETE: %d, Range 1 %" PRIu64, rc, get64(pl + 4));
	json_decref(resp);
	resp = NULL;

	/* head 0 (pool LDs 0 and 1) attached to a host: 409, nothing sent */
	fmd_for_each_child_type(&mhd->base, c, FMD_COMPONENT_HEAD)
		if (fmd_to_head(c)->head_id == 0)
			head0 = fmd_to_head(c);
	host = fmd_host_create("f03_host0");
	CHECK(head0 && host, "no head 0 or host");
	if (!head0 || !host)
		goto out;
	host->direct_attached = true;
	fmd_topology_add(&ctx->topology, &host->base, NULL);
	snprintf(head0->attached_host_id, sizeof(head0->attached_host_id), "%s",
		 host->base.id);
	snprintf(chunk, sizeof(chunk), "%s_ld1_chunk", id);
	sent = commands_sent(ep);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, chunk);
	CHECK(rc == -5 && commands_sent(ep) == sent &&
	      fmd_topology_find_chunk(&ctx->topology, chunk),
	      "DELETE of a chunk of head 0: %d, %u sent", rc, commands_sent(ep) - sent);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == -7 && !resp && commands_sent(ep) == sent,
	      "POST on a pool LD of head 0: %d, %u sent", rc, commands_sent(ep) - sent);
	json_decref(resp);
	resp = NULL;

	/* LD 3 is mapped to no head: its chunk goes, 16 units to 0 */
	snprintf(chunk, sizeof(chunk), "%s_ld3_chunk", id);
	answer_get_ld(ep, 3, 16);
	answer_set_ld(ep, 3, 0);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, chunk);
	CHECK(rc == 0 && last_opcode(ep) == 0x5402 &&
	      !fmd_topology_find_chunk(&ctx->topology, chunk),
	      "DELETE of the chunk of LD 3: %d", rc);
out:
	fmd_ctx_free(ctx);
	report("a Multi-Headed device's chunk DELETE gives back its allocation", before);
}

/*
 * A chunk DELETE gives the domain what the LD gave back, as Set LD
 * Allocations answers it (review F03): a device that answers Success with
 * the allocation unchanged, or shrunk by half the chunk, gave the domain
 * the whole chunk before. Now the chunk keeps what was not given back.
 */
static void test_mld_chunk_delete_partial(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_mld(ctx, 0xf3, 2, 0, 4);	/* 2 x 1 GiB */
	char id[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16], chunk[FMD_MAX_ID_LEN + 16];
	struct fmd_mem_domain *domain;
	struct fmd_mem_chunk *c;
	struct fmd_ld *ld;
	int before = failures, rc;
	uint64_t rem0;

	fmd_discover(ctx);
	device_id(id, sizeof(id), 0xf3);
	snprintf(dom, sizeof(dom), "%s_domain0", id);
	snprintf(chunk, sizeof(chunk), "%s_ld0_chunk", id);
	domain = fmd_topology_find_domain(&ctx->topology, dom);
	ld = fmd_topology_find_ld(&ctx->topology, id, 0);
	c = fmd_topology_find_chunk(&ctx->topology, chunk);
	CHECK(domain && ld && c, "no domain, LD 0 or chunk %s", chunk);
	if (!domain || !ld || !c)
		goto out;
	rem0 = domain->remaining;

	/* Success, but LD 0 still has 4 units of 256 MB */
	answer_get_ld(ep, 0, 4);
	answer_set_ld(ep, 0, 4);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, chunk);
	CHECK(rc == -3 && fmd_topology_find_chunk(&ctx->topology, chunk) == c &&
	      c->size == 1ULL << 30 && domain->remaining == rem0,
	      "nothing given back: %d, domain %" PRIu64 " MB more", rc,
	      (domain->remaining - rem0) >> 20);

	/* Success, LD 0 down to 2 units: 512 MB back, the chunk keeps 512 */
	answer_get_ld(ep, 0, 4);
	answer_set_ld(ep, 0, 2);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, chunk);
	CHECK(rc == -3 && fmd_topology_find_chunk(&ctx->topology, chunk) == c &&
	      c->size == 512ULL << 20 && domain->remaining == rem0 + (512ULL << 20) &&
	      ld->memory_size == 512ULL << 20,
	      "half given back: %d, chunk %" PRIu64 " MB, domain %" PRIu64 " MB more",
	      rc, c->size >> 20, (domain->remaining - rem0) >> 20);

	/* the rest: the chunk goes, and the domain has all of it back */
	answer_get_ld(ep, 0, 2);
	answer_set_ld(ep, 0, 0);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, chunk);
	CHECK(rc == 0 && !fmd_topology_find_chunk(&ctx->topology, chunk) &&
	      domain->remaining == rem0 + (1ULL << 30) && ld->memory_size == 0,
	      "the rest: %d", rc);
out:
	fmd_ctx_free(ctx);
	report("a chunk DELETE gives the domain what the LD gave back", before);
}

/* Oem.Cxl.Origin of Connection @id as served, "" if it has none */
static const char *conn_origin(struct fmd_ctx *ctx, const char *id, char *buf,
			       size_t len)
{
	json_t *c = fmd_redfish_connection(ctx, "CXL", id);
	const char *o = json_string_value(json_object_get(json_object_get(
				json_object_get(c, "Oem"), "Cxl"), "Origin"));

	snprintf(buf, len, "%s", o ? o : "");
	json_decref(c);
	return buf;
}

/*
 * ForceUnbind sends Unbind vPPB with Unbind Option 2h, Simulate Surprise
 * Hot-Remove (Table 7-36), on its own or while a DELETE's managed unbind
 * (1h) is under way, which the task of that unbind then follows; a switch
 * still running the first answers Busy, and nothing changes. Origin is
 * "Service" for a binding this run made and "Discovered" for one it found.
 */
static void test_force_unbind(void)
{
	static const uint8_t ld0[3] = { 0x03, 5, 0 }, ld1[3] = { 0x03, 5, 1 };
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	char sw_id[FMD_MAX_ID_LEN], body[512], c0[FMD_CONN_ID_LEN], c1[FMD_CONN_ID_LEN];
	char origin[32];
	struct fmd_switch *sw;
	struct fmd_host *host;
	struct fmd_task *task;
	json_t *resp = NULL, *c;
	char task_id[FMD_TASK_ID_LEN] = "";
	int before = failures, rc;
	uint8_t pl[16];
	uint16_t op;

	/* LD 1 of the MLD on port 5 is bound to vPPB 2 of VCS 2 already */
	answer_identify(ep, 0x5108, 0x00);
	answer_switch_ports(ep, 6, 0x00, 0x00);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, ld1);
	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	answer_ld_allocations(ep, 2, 0, 4);
	fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x5108);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	host = sw ? vcs_host(ctx, sw_id, 2) : NULL;
	CHECK(sw && host, "no switch or host of VCS 2");
	if (!sw || !host)
		goto out;
	snprintf(c0, sizeof(c0), "%s_vcs2_vppb1_p5_ld0", sw_id);
	snprintf(c1, sizeof(c1), "%s_vcs2_vppb2_p5_ld1", sw_id);

	/* found bound: Discovered, and the action is offered */
	c = fmd_redfish_connection(ctx, "CXL", c1);
	CHECK(c && !strcmp(conn_origin(ctx, c1, origin, sizeof(origin)), "Discovered") &&
	      strstr(json_string_value(json_object_get(json_object_get(json_object_get(
			json_object_get(c, "Actions"), "Oem"), "#Cxl.ForceUnbind"), "target")),
		     "/Connections/") &&
	      strstr(json_string_value(json_object_get(json_object_get(json_object_get(
			json_object_get(c, "Actions"), "Oem"), "#Cxl.ForceUnbind"), "target")),
		     "/Actions/Oem/Cxl.ForceUnbind"),
	      "%s as served: Origin %s", c1, origin);
	json_decref(c);

	/* LD 0, bound by cxl-fmd in the background: Service once it is done */
	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, unbound, ld1);
	}
	answer_rc(ep, 0x5201, CXLMI_RET_BACKGROUND);
	snprintf(body, sizeof(body),
		 "{\"Links\": {\"InitiatorEndpoints\": [{\"@odata.id\": \"/redfish/v1/Fabrics/CXL/Endpoints/%s\"}], "
		 "\"TargetEndpoints\": [{\"@odata.id\": \"/redfish/v1/Fabrics/CXL/Endpoints/%.32s_port5_dev_ld0\"}]}}",
		 host->base.id, sw_id);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	json_decref(resp);
	resp = NULL;
	answer_bg_status(ep, false, 100, 0x5201, CXLMI_RET_SUCCESS);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld0, ld1);
	fmd_tasks_poll(ctx);
	CHECK(rc == FMD_OP_STARTED && conn_state(ctx, c0) == FMD_CONN_ENABLED &&
	      !strcmp(conn_origin(ctx, c0, origin, sizeof(origin)), "Service") &&
	      !strcmp(conn_origin(ctx, c1, origin, sizeof(origin)), "Discovered"),
	      "after the bind: %d, %d, Origin %s", rc, conn_state(ctx, c0), origin);

	/*
	 * ForceUnbind of the discovered one: 5202h, option 2h. A success is
	 * followed by a 5200h, so the payload is looked at on a failure.
	 * The action reads the VCSs, and the unbind again before 5202h.
	 */
#define READ_TWICE(v1, v2) do {					\
		for (int i = 0; i < 2; i++) {			\
			answer_vcs(ep, 0, 0, port2, unbound);	\
			answer_vcs(ep, 2, 1, v1, v2);		\
		}						\
	} while (0)
	READ_TWICE(ld0, ld1);
	answer_rc(ep, 0x5202, CXLMI_RET_INTERNAL);
	rc = fmd_redfish_action_force_unbind(ctx, "CXL", c1, &resp);
	last_payload(ep, &op, pl, sizeof(pl));
	CHECK(rc == -2 && op == 0x5202 && pl[0] == 2 && pl[1] == 2 && pl[2] == 0x02 &&
	      !ops_count(ctx),
	      "ForceUnbind: %d, %04xh VCS %d vPPB %d option %d", rc, op, pl[0], pl[1], pl[2]);
	cxlmi_mock_clear_responses(ep);
	READ_TWICE(ld0, ld1);
	answer_rc(ep, 0x5202, CXLMI_RET_SUCCESS);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld0, unbound);
	rc = fmd_redfish_action_force_unbind(ctx, "CXL", c1, &resp);
	CHECK(rc == 0 && !resp && !ops_count(ctx), "ForceUnbind: %d", rc);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, ld0, unbound);
	fmd_vcs_refresh(ctx, sw);

	/* DELETE of LD 0 goes on in the background, option 1h: Updating */
	READ_TWICE(ld0, unbound);
	answer_rc(ep, 0x5202, CXLMI_RET_BACKGROUND);
	rc = fmd_redfish_delete_connection(ctx, "CXL", c0, &resp);
	dc_task_id(resp, task_id);
	json_decref(resp);
	resp = NULL;
	CHECK(rc == FMD_OP_STARTED && conn_state(ctx, c0) == FMD_CONN_UPDATING &&
	      ops_count(ctx) == 1 && ctx->binding_ops->unbind_option == 1,
	      "DELETE in the background: %d, %d", rc, conn_state(ctx, c0));

	/*
	 * forced meanwhile: Busy, 503, and the managed unbind stands. The
	 * vPPB reads 01h, for the unbind of this Connection under way.
	 */
	cxlmi_mock_clear_responses(ep);
	READ_TWICE(vppb_busy, unbound);
	answer_rc(ep, 0x5202, CXLMI_RET_BUSY);
	rc = fmd_redfish_action_force_unbind(ctx, "CXL", c0, &resp);
	last_payload(ep, &op, pl, sizeof(pl));
	CHECK(rc == -3 && !resp && op == 0x5202 && pl[2] == 0x02 && ops_count(ctx) == 1 &&
	      ctx->binding_ops->unbind_option == 1,
	      "ForceUnbind while the switch is busy: %d, option %d", rc, pl[2]);

	/* taken: the same task, which the vPPB unbound ends */
	cxlmi_mock_clear_responses(ep);
	READ_TWICE(vppb_busy, unbound);
	answer_rc(ep, 0x5202, CXLMI_RET_BACKGROUND);
	rc = fmd_redfish_action_force_unbind(ctx, "CXL", c0, &resp);
	CHECK(rc == FMD_OP_STARTED && resp &&
	      !strcmp(json_string_value(json_object_get(resp, "Id")), task_id) &&
	      ops_count(ctx) == 1 && ctx->binding_ops->unbind_option == 2,
	      "ForceUnbind of a managed unbind: %d", rc);
	json_decref(resp);
	resp = NULL;

	/* forced already: 503, nothing sent */
	cxlmi_mock_clear_responses(ep);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_busy, unbound);
	rc = fmd_redfish_action_force_unbind(ctx, "CXL", c0, &resp);
	CHECK(rc == -3 && last_opcode(ep) == 0x5200, "ForceUnbind twice: %d", rc);

	task = fmd_task_find(ctx, task_id);
	answer_bg_status(ep, false, 100, 0x5202, CXLMI_RET_SUCCESS);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	fmd_tasks_poll(ctx);
	CHECK(task && task->state == FMD_TASK_COMPLETED && !ops_count(ctx) &&
	      conn_state(ctx, c0) < 0,
	      "after the forced unbind: task %d, Connection %d",
	      task ? (int)task->state : -1, conn_state(ctx, c0));

	/* a stale ID: nothing to force */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	rc = fmd_redfish_action_force_unbind(ctx, "CXL", c0, &resp);
	CHECK(rc == -1, "ForceUnbind of an unbound vPPB: %d", rc);
#undef READ_TWICE
out:
	fmd_ctx_free(ctx);
	report("ForceUnbind is Unbind vPPB option 2h, and Origin", before);
}

/* the domain of device @serial, and how many chunks it has */
static struct fmd_mem_domain *dev_domain(struct fmd_ctx *ctx, uint64_t serial,
					 int *chunks)
{
	char id[FMD_MAX_ID_LEN], did[FMD_MAX_ID_LEN + 16];
	struct fmd_mem_domain *d;

	device_id(id, sizeof(id), serial);
	snprintf(did, sizeof(did), "%s_domain0", id);
	d = fmd_topology_find_domain(&ctx->topology, did);
	*chunks = d ? fmd_component_count_children(&d->base, FMD_COMPONENT_CHUNK) : -1;
	return d;
}

/*
 * A MemoryDomain of an MLD or MHD is the device's Memory Size, "Total
 * device memory capacity" (Get LD Info, Table 7-46), and what its LDs have
 * not been allocated of it is left (review F01). It was the sum of the
 * allocations, all of it taken: an MLD of 128 GiB with 2 LDs of 16 GiB had
 * a domain of 32 GiB with nothing left, and one with nothing allocated had
 * no domain at all.
 */
static void test_pool_capacity(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep;
	struct fmd_mem_domain *d;
	struct fmd_ld *ld;
	char id[FMD_MAX_ID_LEN];
	int before = failures, chunks;
	uint8_t pl[4 + 2 * 16] = { 2, 2, 0, 1 };

	/* 128 GiB, 2 LDs enabled of 4, 16 GiB each (16 units of 1 GB) */
	new_mld_sized(ctx, 0xf01, 2, 2, 16, 128ULL << 30);
	/* 128 GiB, 4 LDs, nothing allocated */
	new_mld_sized(ctx, 0xf02, 4, 2, 0, 128ULL << 30);
	/* 1 GiB of Memory Size, less than the 32 GiB its LDs have */
	new_mld_sized(ctx, 0xf03, 2, 2, 16, 1ULL << 30);
	/* MHDs of 10 GiB in pool LDs, with Get LD Info of 64 GiB, or none */
	new_mhd_sized(ctx, 0xf04, 64ULL << 30);
	new_mhd(ctx, 0xf05);
	fmd_discover(ctx);

	d = dev_domain(ctx, 0xf01, &chunks);
	CHECK(d && d->capacity == 128ULL << 30 && d->remaining == 96ULL << 30 &&
	      chunks == 2, "128 GiB, 32 GiB allocated: capacity %" PRIu64
	      " MiB, remaining %" PRIu64 " MiB, %d chunks",
	      d ? d->capacity >> 20 : 0, d ? d->remaining >> 20 : 0, chunks);
	d = dev_domain(ctx, 0xf02, &chunks);
	CHECK(d && d->capacity == 128ULL << 30 && d->remaining == 128ULL << 30 &&
	      chunks == 0, "128 GiB, nothing allocated: %s, remaining %" PRIu64
	      " MiB, %d chunks", d ? "a domain" : "no domain",
	      d ? d->remaining >> 20 : 0, chunks);
	d = dev_domain(ctx, 0xf03, &chunks);
	CHECK(d && d->capacity == 32ULL << 30 && d->remaining == 0 && chunks == 2,
	      "Memory Size below the allocations: capacity %" PRIu64 " MiB, "
	      "remaining %" PRIu64 " MiB", d ? d->capacity >> 20 : 0,
	      d ? d->remaining >> 20 : 0);
	d = dev_domain(ctx, 0xf04, &chunks);
	CHECK(d && d->capacity == 64ULL << 30 && d->remaining == 54ULL << 30 &&
	      chunks == 4, "MHD with Get LD Info: capacity %" PRIu64 " MiB, "
	      "remaining %" PRIu64 " MiB", d ? d->capacity >> 20 : 0,
	      d ? d->remaining >> 20 : 0);
	d = dev_domain(ctx, 0xf05, &chunks);
	CHECK(d && d->capacity == 10ULL << 30 && d->remaining == 0 && chunks == 4,
	      "MHD with no Get LD Info: capacity %" PRIu64 " MiB, remaining %"
	      PRIu64 " MiB", d ? d->capacity >> 20 : 0, d ? d->remaining >> 20 : 0);
	fmd_ctx_free(ctx);

	/*
	 * Allocation multipliers past 64 bits, as a sum of the two ranges or
	 * times the granularity: LD 0 of Range 1 FFFF..FFh and Range 2 2,
	 * LD 1 of 2^34 + 1 units of 1 GB. Each wrapped to 1 GiB.
	 */
	ctx = new_ctx();
	ep = new_device(ctx);
	answer_identify(ep, 0xf06, 0x03);
	answer_ld_info(ep, 128ULL << 30, 2);
	answer_ld_info(ep, 128ULL << 30, 2);
	put64(pl + 4, UINT64_MAX);
	put64(pl + 12, 2);
	answer(ep, 0x5401, pl, 4 + 16);
	pl[2] = 1;
	put64(pl + 4, (1ULL << 34) + 1);
	put64(pl + 12, 0);
	answer(ep, 0x5401, pl, 4 + 16);
	fmd_discover(ctx);
	device_id(id, sizeof(id), 0xf06);
	for (int i = 0; i < 2; i++) {
		ld = fmd_topology_find_ld(&ctx->topology, id, i);
		CHECK(ld && ld->memory_size == 0, "LD %d past 64 bits: %" PRIu64
		      " bytes", i, ld ? ld->memory_size : 0);
	}
	d = dev_domain(ctx, 0xf06, &chunks);
	CHECK(d && d->remaining == 128ULL << 30 && chunks == 0,
	      "domain of LDs past 64 bits: remaining %" PRIu64 " MiB, %d chunks",
	      d ? d->remaining >> 20 : 0, chunks);
	fmd_ctx_free(ctx);
	report("a domain is the device's Memory Size, less what its LDs have", before);
}

/* the sum of the chunks of LD @ld of @domain, and how many there are */
static uint64_t ld_chunks(struct fmd_mem_domain *domain, int ld, int *n)
{
	struct fmd_component *c;
	uint64_t sum = 0;

	*n = 0;
	fmd_for_each_child_type(&domain->base, c, FMD_COMPONENT_CHUNK) {
		if (fmd_to_chunk(c)->backing_ld == ld) {
			sum += fmd_to_chunk(c)->size;
			(*n)++;
		}
	}
	return sum;
}

/*
 * Get LD Allocations (5401h) for LDs 0 to @nr - 1, all in one response:
 * LD i of Range 1 @units[i] of 256 MB.
 */
static void answer_lds(struct cxlmi_endpoint *ep, uint8_t nr, const uint64_t *units)
{
	uint8_t pl[4 + 16 * 16] = { nr, 0, 0, nr };

	for (int i = 0; i < nr; i++)
		put64(pl + 4 + 16 * i, units[i]);
	answer(ep, 0x5401, pl, 4 + 16 * nr);
}

/*
 * Allocations changed by others than cxl-fmd are read again (review F01):
 * on a rescan, Get LD Info and Get LD Allocations for every MLD and MHD
 * there was, and before a chunk POST or DELETE, Get LD Allocations for
 * its LD. Nothing re-read them: the LDs and the domain kept what discovery
 * found until a restart, and a POST asked Set LD Allocations for the LD's
 * old size plus the chunk, which took from the LD what it had been given.
 */
static void test_ld_alloc_refresh(void)
{
	struct fmd_ctx *ctx = new_ctx();
	/* 2 LDs of 1 GiB, of 10 GiB */
	struct cxlmi_endpoint *ep = new_mld_sized(ctx, 0xf61, 2, 0, 4, 10ULL << 30);
	struct cxlmi_endpoint *mep = new_mhd_sized(ctx, 0xf62, 18ULL << 30);
	char id[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16], body[512], c0[FMD_MAX_ID_LEN + 16];
	struct fmd_mem_domain *domain, *mdomain;
	struct fmd_ld *ld0, *ld1;
	int before = failures, rc, n0, n1, chunks;
	uint8_t pl[64];
	uint16_t op;
	json_t *resp = NULL;

	fmd_discover(ctx);
	device_id(id, sizeof(id), 0xf61);
	snprintf(dom, sizeof(dom), "%s_domain0", id);
	domain = fmd_topology_find_domain(&ctx->topology, dom);
	ld0 = fmd_topology_find_ld(&ctx->topology, id, 0);
	ld1 = fmd_topology_find_ld(&ctx->topology, id, 1);
	mdomain = dev_domain(ctx, 0xf62, &chunks);
	CHECK(domain && ld0 && ld1 && mdomain, "no domain %s or LDs", dom);
	if (!domain || !ld0 || !ld1 || !mdomain)
		goto out;

	/* a rescan the device does not answer: nothing changes */
	rc = fmd_rescan(ctx);
	CHECK(rc == 0 && ld0->memory_size == 1ULL << 30 && ld1->memory_size == 1ULL << 30 &&
	      domain->capacity == 10ULL << 30 && domain->remaining == 8ULL << 30,
	      "rescan with no answers: %d, LD 0 %" PRIu64 " MiB, remaining %" PRIu64 " MiB",
	      rc, ld0->memory_size >> 20, domain->remaining >> 20);

	/* another FM gave LD 0 2 GiB, took LD 1's, and the device is 12 GiB */
	answer_ld_info(ep, 12ULL << 30, 2);
	answer_lds(ep, 2, (const uint64_t[]){ 8, 0 });
	/* and the MHD's pool LD 3 went from 4 GiB to 1 GiB, of 20 GiB */
	answer_ld_info(mep, 20ULL << 30, 4);
	answer_lds(mep, 4, (const uint64_t[]){ 4, 8, 12, 4 });
	rc = fmd_rescan(ctx);
	CHECK(rc == 0 && ld0->memory_size == 2ULL << 30 && ld1->memory_size == 0,
	      "rescan: %d, LD 0 %" PRIu64 " MiB, LD 1 %" PRIu64 " MiB", rc,
	      ld0->memory_size >> 20, ld1->memory_size >> 20);
	CHECK(domain->capacity == 12ULL << 30 && domain->remaining == 10ULL << 30,
	      "domain after the rescan: %" PRIu64 " MiB, %" PRIu64 " MiB left",
	      domain->capacity >> 20, domain->remaining >> 20);
	CHECK(ld_chunks(domain, 0, &n0) == 2ULL << 30 && ld_chunks(domain, 1, &n1) == 0 &&
	      n0 == 2 && n1 == 0, "chunks of LD 0: %d, of LD 1: %d", n0, n1);
	snprintf(c0, sizeof(c0), "%s_ld1_chunk", id);
	CHECK(!fmd_topology_find_chunk(&ctx->topology, c0), "%s is still there", c0);
	CHECK(mdomain->capacity == 20ULL << 30 && mdomain->remaining == 13ULL << 30 &&
	      ld_chunks(mdomain, 3, &n0) == 1ULL << 30,
	      "MHD domain after the rescan: %" PRIu64 " MiB, %" PRIu64 " MiB left",
	      mdomain->capacity >> 20, mdomain->remaining >> 20);

	/*
	 * LD 1 given 3 GiB by another FM since: a POST of 1 GiB on it asks
	 * for 4 GiB (16 units), not 1 GiB, and the domain counts the 3 GiB.
	 */
	answer_get_ld(ep, 1, 12);
	answer_set_ld(ep, 1, 16);
	snprintf(body, sizeof(body), "{\"MemoryChunkSizeMiB\": 1024, \"InterleaveSets\": "
		 "[{\"Memory\": {\"@odata.id\": \"/redfish/v1/Chassis/%s/Memory/%s_ld1\"}}]}",
		 id, id);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	last_payload(ep, &op, pl, sizeof(pl));
	CHECK(rc == 0 && op == 0x5402 && pl[1] == 1 && get64(pl + 4) == 16 &&
	      ld1->memory_size == 4ULL << 30,
	      "POST on LD 1: %d, %04xh Range 1 %" PRIu64 ", LD 1 %" PRIu64 " MiB", rc, op,
	      get64(pl + 4), ld1->memory_size >> 20);
	CHECK(ld_chunks(domain, 1, &n1) == 4ULL << 30 && domain->remaining == 6ULL << 30,
	      "LD 1's chunks %" PRIu64 " MiB, %" PRIu64 " MiB left",
	      ld_chunks(domain, 1, &n1) >> 20, domain->remaining >> 20);
	json_decref(resp);
	resp = NULL;

	/* LD 0 taken by another FM: its chunk is gone, and nothing is set */
	snprintf(c0, sizeof(c0), "%s_ld0_chunk", id);
	answer_get_ld(ep, 0, 0);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, c0);
	CHECK(rc == -1 && last_opcode(ep) == 0x5401 && ld0->memory_size == 0 &&
	      ld_chunks(domain, 0, &n0) == 0 && domain->remaining == 8ULL << 30,
	      "DELETE of %s once LD 0 has nothing: %d, last %04xh", c0, rc,
	      last_opcode(ep));

	/* and the read fails: refused, nothing set, nothing changed */
	answer_rc(ep, 0x5401, CXLMI_RET_INTERNAL);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == -5 && !resp && last_opcode(ep) == 0x5401 &&
	      ld1->memory_size == 4ULL << 30 && domain->remaining == 8ULL << 30,
	      "POST when Get LD Allocations fails: %d, last %04xh", rc, last_opcode(ep));
	fmd_ctx_free(ctx);

	/*
	 * 3 LDs of 1 GiB, of 4 GiB, laid out LD 2, LD 1, LD 0: LD 1 loses
	 * its 1 GiB and LD 0 gains 2 GiB, which no free range is as large
	 * as: two chunks, in the 1 GiB LD 1 left and the 1 GiB at the end.
	 */
	ctx = new_ctx();
	ep = new_mld_sized(ctx, 0xf63, 3, 0, 4, 4ULL << 30);
	fmd_discover(ctx);
	domain = dev_domain(ctx, 0xf63, &chunks);
	CHECK(domain && chunks == 3, "no domain of 3 chunks");
	if (!domain)
		goto out;
	answer_ld_info(ep, 4ULL << 30, 3);
	answer_lds(ep, 3, (const uint64_t[]){ 12, 0, 4 });
	fmd_rescan(ctx);
	CHECK(ld_chunks(domain, 0, &n0) == 3ULL << 30 && n0 == 3 &&
	      ld_chunks(domain, 1, &n1) == 0 && domain->remaining == 0,
	      "LD 0 in %d chunks of %" PRIu64 " MiB, %" PRIu64 " MiB left", n0,
	      ld_chunks(domain, 0, &n0) >> 20, domain->remaining >> 20);
out:
	fmd_ctx_free(ctx);
	report("allocations others made are read again", before);
}

/*
 * An outcome of Set LD Allocations (5402h) that is not a refusal is read
 * back with Get LD Allocations before a chunk is rolled back (review F06).
 * The daemon took any error, a response it could not read, or a Success
 * for another LD to mean nothing was done: it removed the new chunk, or
 * kept the deleted one, with no read, though "The allocations provided in
 * the response reflect the state of the LD allocations after the command
 * is processed" (CXL r4.0 Section 7.6.7.4.3) and an error need not mean
 * nothing changed. Each case on an MLD of 2 LDs of 1 GiB, of 10 GiB: a
 * POST of 256 MiB on LD 0 (4 units to 5), a DELETE of its chunk; then a
 * POST and DELETE on a pool LD of an MHD.
 */
static void test_set_ld_read_back(void)
{
	static const char post[] = "{\"MemoryChunkSizeMiB\": 256, \"InterleaveSets\": "
		"[{\"Memory\": {\"@odata.id\": \"/redfish/v1/Chassis/%s/Memory/%s_ld%d\"}}]}";
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_mld_sized(ctx, 0xf06, 2, 0, 4, 10ULL << 30);
	char id[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16], body[512], cid[FMD_MAX_ID_LEN + 32];
	struct fmd_mem_domain *domain;
	struct fmd_ld *ld0, *ld1;
	int before = failures, rc, chunks, n;
	unsigned int sent;
	uint64_t rem;
	json_t *resp = NULL;

	fmd_discover(ctx);
	device_id(id, sizeof(id), 0xf06);
	snprintf(dom, sizeof(dom), "%s_domain0", id);
	domain = fmd_topology_find_domain(&ctx->topology, dom);
	ld0 = fmd_topology_find_ld(&ctx->topology, id, 0);
	ld1 = fmd_topology_find_ld(&ctx->topology, id, 1);
	CHECK(domain && ld0 && ld1, "no domain %s or LDs", dom);
	if (!domain || !ld0 || !ld1)
		goto out;
	snprintf(body, sizeof(body), post, id, id, 0);

	/* Internal Error, and LD 0 read back as it was: rolled back, 500 */
	chunks = fmd_component_count_children(&domain->base, FMD_COMPONENT_CHUNK);
	rem = domain->remaining;
	answer_get_ld(ep, 0, 4);
	answer_rc(ep, 0x5402, CXLMI_RET_INTERNAL);
	answer_get_ld(ep, 0, 4);
	sent = commands_sent(ep);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == -5 && commands_sent(ep) == sent + 3 && last_opcode(ep) == 0x5401 &&
	      fmd_component_count_children(&domain->base, FMD_COMPONENT_CHUNK) == chunks &&
	      domain->remaining == rem && ld0->memory_size == 1ULL << 30,
	      "Internal Error, read back as it was: %d, %u sent, last %04xh", rc,
	      commands_sent(ep) - sent, last_opcode(ep));
	json_decref(resp);
	resp = NULL;

	/* Invalid Input: nothing was done, and nothing is read back */
	answer_get_ld(ep, 0, 4);
	answer_rc(ep, 0x5402, CXLMI_RET_INPUT);
	sent = commands_sent(ep);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == -5 && commands_sent(ep) == sent + 2 && last_opcode(ep) == 0x5402 &&
	      fmd_component_count_children(&domain->base, FMD_COMPONENT_CHUNK) == chunks,
	      "Invalid Input: %d, %u sent", rc, commands_sent(ep) - sent);

	/* Internal Error, and LD 0 read back grown: the chunk is made, 201 */
	answer_get_ld(ep, 0, 4);
	answer_rc(ep, 0x5402, CXLMI_RET_INTERNAL);
	answer_get_ld(ep, 0, 5);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == 0 && resp && ld0->memory_size == 5ULL << 28 &&
	      domain->remaining == rem - (256ULL << 20) &&
	      ld_chunks(domain, 0, &n) == 5ULL << 28,
	      "Internal Error, read back grown: %d, LD 0 %" PRIu64 " MiB", rc,
	      ld0->memory_size >> 20);
	snprintf(cid, sizeof(cid), "%s", resp ? json_string_value(json_object_get(resp, "Id")) : "");
	json_decref(resp);
	resp = NULL;

	/* a Success for LD 1, asked for LD 0: read back, as it was */
	answer_get_ld(ep, 0, 5);
	answer_set_ld(ep, 1, 6);
	answer_get_ld(ep, 0, 5);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == -5 && last_opcode(ep) == 0x5401 && ld0->memory_size == 5ULL << 28 &&
	      ld_chunks(domain, 0, &n) == 5ULL << 28 && ld1->memory_size == 1ULL << 30,
	      "Success for LD 1: %d, last %04xh, LD 0 %" PRIu64 " MiB", rc,
	      last_opcode(ep), ld0->memory_size >> 20);
	json_decref(resp);
	resp = NULL;

	/* a Success libcxlmi cannot read (2 LDs for 1): read back, grown */
	answer_get_ld(ep, 0, 5);
	cxlmi_mock_set_response(ep, 0x54, 0x02, CXLMI_RET_SUCCESS,
				(uint8_t[4 + 16]){ 2, 0, 0, 0, 6 }, 4 + 16);
	answer_get_ld(ep, 0, 6);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == 0 && ld0->memory_size == 6ULL << 28 &&
	      ld_chunks(domain, 0, &n) == 6ULL << 28,
	      "unreadable Success, read back grown: %d, LD 0 %" PRIu64 " MiB", rc,
	      ld0->memory_size >> 20);
	json_decref(resp);
	resp = NULL;

	/* read back as neither: the domain is what LD 0 has (8 units), 500 */
	answer_get_ld(ep, 0, 6);
	answer_rc(ep, 0x5402, CXLMI_RET_INTERNAL);
	answer_get_ld(ep, 0, 8);
	rem = domain->remaining;
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == -5 && ld0->memory_size == 2ULL << 30 &&
	      ld_chunks(domain, 0, &n) == 2ULL << 30 && domain->remaining == rem - (512ULL << 20),
	      "read back as neither: %d, LD 0 %" PRIu64 " MiB, chunks %" PRIu64 " MiB", rc,
	      ld0->memory_size >> 20, ld_chunks(domain, 0, &n) >> 20);
	json_decref(resp);
	resp = NULL;

	/*
	 * Internal Error and no read back: outcome unknown, 500. The chunk
	 * stays, counted allocated, and LD 0 is not known: a POST on LD 1
	 * reads LD 0 first, and changes nothing while it cannot.
	 */
	answer_get_ld(ep, 0, 8);
	answer_rc(ep, 0x5402, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5401, CXLMI_RET_INTERNAL);
	chunks = fmd_component_count_children(&domain->base, FMD_COMPONENT_CHUNK);
	rem = domain->remaining;
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == -14 && ld0->alloc_unknown &&
	      fmd_component_count_children(&domain->base, FMD_COMPONENT_CHUNK) == chunks + 1 &&
	      domain->remaining == rem - (256ULL << 20),
	      "no read back: %d, unknown %d", rc, ld0->alloc_unknown);
	json_decref(resp);
	resp = NULL;
	snprintf(body, sizeof(body), post, id, id, 1);
	answer_rc(ep, 0x5401, CXLMI_RET_INTERNAL);
	sent = commands_sent(ep);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == -5 && commands_sent(ep) == sent + 1 && ld0->alloc_unknown &&
	      ld1->memory_size == 1ULL << 30,
	      "POST on LD 1 while LD 0 is not known: %d, %u sent", rc,
	      commands_sent(ep) - sent);
	/* LD 0 read as it was (8 units): its chunk goes, LD 1 grows */
	answer_get_ld(ep, 0, 8);
	answer_get_ld(ep, 1, 4);
	answer_set_ld(ep, 1, 5);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == 0 && !ld0->alloc_unknown && ld_chunks(domain, 0, &n) == 2ULL << 30 &&
	      ld1->memory_size == 5ULL << 28 && domain->remaining == rem - (256ULL << 20),
	      "POST on LD 1 once LD 0 is read: %d, unknown %d, %" PRIu64 " MiB left",
	      rc, ld0->alloc_unknown, domain->remaining >> 20);
	json_decref(resp);
	resp = NULL;

	/* DELETE of the chunk made above: Internal Error, read back shrunk */
	rem = domain->remaining;
	answer_get_ld(ep, 0, 8);
	answer_rc(ep, 0x5402, CXLMI_RET_INTERNAL);
	answer_get_ld(ep, 0, 7);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, cid);
	CHECK(rc == 0 && !fmd_topology_find_chunk(&ctx->topology, cid) &&
	      ld0->memory_size == 7ULL << 28 && domain->remaining == rem + (256ULL << 20),
	      "DELETE, read back shrunk: %d", rc);

	/* DELETE, Internal Error and no read back: kept, 500, LD 0 not known */
	snprintf(cid, sizeof(cid), "%s_ld0_chunk", id);
	rem = domain->remaining;
	answer_get_ld(ep, 0, 7);
	answer_rc(ep, 0x5402, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5401, CXLMI_RET_INTERNAL);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, cid);
	CHECK(rc == -8 && fmd_topology_find_chunk(&ctx->topology, cid) &&
	      ld0->alloc_unknown && domain->remaining == rem,
	      "DELETE, no read back: %d", rc);
out:
	fmd_ctx_free(ctx);

	/* an MHD's pool LD 3 (16 units), on its LD Pool CCI: read back grown */
	ctx = new_ctx();
	ep = new_mhd_sized(ctx, 0xf07, 18ULL << 30);
	fmd_discover(ctx);
	device_id(id, sizeof(id), 0xf07);
	snprintf(dom, sizeof(dom), "%s_domain0", id);
	ld0 = fmd_topology_find_ld(&ctx->topology, id, 3);
	snprintf(body, sizeof(body), post, id, id, 3);
	answer_get_ld(ep, 3, 16);
	answer_rc(ep, 0x5402, CXLMI_RET_INTERNAL);
	answer_get_ld(ep, 3, 17);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == 0 && ld0 && ld0->memory_size == 17ULL << 28,
	      "MHD, read back grown: %d", rc);
	snprintf(cid, sizeof(cid), "%s", resp ? json_string_value(json_object_get(resp, "Id")) : "");
	json_decref(resp);
	/* and its DELETE: Internal Error, read back shrunk, 204 */
	answer_get_ld(ep, 3, 17);
	answer_rc(ep, 0x5402, CXLMI_RET_INTERNAL);
	answer_get_ld(ep, 3, 16);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, cid);
	CHECK(rc == 0 && !fmd_topology_find_chunk(&ctx->topology, cid) && ld0 &&
	      ld0->memory_size == 16ULL << 28, "MHD DELETE, read back shrunk: %d", rc);
	fmd_ctx_free(ctx);
	report("an unclear Set LD Allocations is read back", before);
}

/*
 * Follow-up review item 2: the switch's VCSs as the chunk guard is to see
 * them. A VCS of more vPPBs, or a switch of more active VCSs, than cxl-fmd
 * keeps is a read of part of it: fmd_vcs_refresh() says so (-E2BIG), and
 * the switch is incomplete. The chunk DELETE halves are the guard's: it
 * reads the switch again, finds it incomplete again, and refuses with
 * nothing sent (follow-up review item 2).
 */
static const uint8_t w2_ld0[3] = { 0x03, 5, 0 };

/* Get LD Allocations then Set LD Allocations of LD 0, for a chunk DELETE */
static void w2_answer_delete(struct cxlmi_endpoint *ep)
{
	uint8_t alloc[4 + 16] = { 0 }, set[4 + 16] = { 0 };

	alloc[0] = 2;				/* Number of LDs */
	alloc[3] = 1;				/* LD Allocation List Length */
	put64(alloc + 4, 4);			/* Range 1: 4 x 256 MB */
	answer(ep, 0x5401, alloc, sizeof(alloc));
	set[0] = 1;
	answer(ep, 0x5402, set, sizeof(set));
}

static void w2_ids(uint64_t serial, char *sw_id, char *dev, char *dom,
		   char *chunk, char *cid)
{
	device_id(sw_id, FMD_MAX_ID_LEN, serial);
	snprintf(dev, FMD_MAX_ID_LEN + 16, "%.32s_port5_dev", sw_id);
	snprintf(dom, FMD_MAX_ID_LEN + 32, "%s_domain0", dev);
	snprintf(chunk, FMD_MAX_ID_LEN + 32, "%s_ld0_chunk", dev);
	snprintf(cid, FMD_CONN_ID_LEN, "%s_vcs2_vppb1_p5_ld0", sw_id);
}

/*
 * 5200h for an enabled VCS whose Number of vPPBs is @nvppbs: 32 entries
 * (or @nvppbs if fewer), min(vPPB List Limit 32, Number of vPPBs) (Table
 * 7-34), vPPB 0 bound to the USP and the others unbound.
 */
static void w2_answer_vcs_wide(struct cxlmi_endpoint *ep, uint8_t vcs_id,
			       uint8_t usp, uint8_t nvppbs)
{
	uint8_t pl[4 + 4 + 32 * 4] = { 0 }, *b = pl + 4;
	int entries = nvppbs < 32 ? nvppbs : 32;

	pl[0] = 1;
	b[0] = vcs_id;
	b[1] = 0x01;
	b[2] = usp;
	b[3] = nvppbs;
	b[4] = 0x02;
	b[5] = usp;
	b[6] = 0xff;
	for (int i = 1; i < entries; i++)
		b[4 + 4 * i + 2] = 0xff;
	answer(ep, 0x5200, pl, 4 + 4 + entries * 4);
}

/* VCS 2 has 33 vPPBs; vPPB 32, which is not read, may bind port 5 LD 0 */
static void test_w2_vppb_truncation(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	char sw_id[FMD_MAX_ID_LEN], dev[FMD_MAX_ID_LEN + 16], dom[FMD_MAX_ID_LEN + 32];
	char chunk[FMD_MAX_ID_LEN + 32], cid[FMD_CONN_ID_LEN];
	struct fmd_switch *sw;
	struct fmd_vcs *vcs;
	uint8_t pl[16];
	int before = failures, rc;
	uint16_t op;

	answer_identify(ep, 0x5209, 0x00);
	answer_switch_ports(ep, 6, 0x00, 0x00);
	answer_vcs(ep, 0, 0, port2, unbound);
	w2_answer_vcs_wide(ep, 2, 1, 33);
	answer_ld_info(ep, (2ULL << 30) + (256ULL << 20), 2);
	answer_ld_allocations(ep, 2, 0, 4);
	fmd_discover(ctx);
	w2_ids(0x5209, sw_id, dev, dom, chunk, cid);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	CHECK(sw && fmd_topology_find_chunk(&ctx->topology, chunk),
	      "setup: switch and chunk");
	if (!sw)
		goto out;

	answer_vcs(ep, 0, 0, port2, unbound);
	w2_answer_vcs_wide(ep, 2, 1, 33);
	rc = fmd_vcs_refresh(ctx, sw);
	last_payload(ep, &op, pl, sizeof(pl));
	vcs = fmd_switch_find_vcs(sw, 2);
	CHECK(rc == -E2BIG, "a VCS of 33 vPPBs read as 32 is a complete read: %d", rc);
	CHECK(op == 0x5200 && pl[0] == 0 && pl[1] == 32,
	      "not one read from vPPB 0 of at most 32: %04xh %u %u", op, pl[0], pl[1]);
	CHECK(vcs && vcs->num_vppbs == 32 && vcs->truncated && !vcs->stale,
	      "VCS 2 is not kept with its first 32 vPPBs, truncated");
	CHECK(fmd_vcs_check(sw, 2) == FMD_VCS_TRUNCATED && !fmd_vcs_fresh(sw, 2),
	      "VCS 2 is fresh: %d", fmd_vcs_check(sw, 2));
	CHECK(fmd_vcs_fresh(sw, 0) && !fmd_switch_complete(sw),
	      "VCS 0 is not fresh, or the switch is complete");

	answer_vcs(ep, 0, 0, port2, unbound);
	w2_answer_vcs_wide(ep, 2, 1, 33);
	w2_answer_delete(ep);
	rc = fmd_redfish_delete_memory_chunk(ctx, dev, dom, chunk);
	op = last_opcode(ep);
	CHECK(rc == -10 && op == 0x5200 &&
	      fmd_topology_find_chunk(&ctx->topology, chunk),
	      "chunk DELETE with vPPB 32 of VCS 2 unread: %d, last %04xh", rc, op);

	/* the VCS shrinks to 32 vPPBs: read whole again */
	answer_vcs(ep, 0, 0, port2, unbound);
	w2_answer_vcs_wide(ep, 2, 1, 32);
	rc = fmd_vcs_refresh(ctx, sw);
	vcs = fmd_switch_find_vcs(sw, 2);
	CHECK(rc == 0 && vcs && !vcs->truncated && fmd_vcs_fresh(sw, 2) &&
	      fmd_switch_complete(sw), "a VCS of 32 vPPBs is not read whole: %d", rc);
out:
	fmd_ctx_free(ctx);
	report("a VCS of more than 32 vPPBs is read as incomplete", before);
}

/* nine active VCSs; VCS 8, which is not read, binds port 5 LD 0 */
static void test_w2_vcs_truncation(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	char sw_id[FMD_MAX_ID_LEN], dev[FMD_MAX_ID_LEN + 16], dom[FMD_MAX_ID_LEN + 32];
	char chunk[FMD_MAX_ID_LEN + 32], cid[FMD_CONN_ID_LEN];
	uint8_t id[0x49] = { 0 }, ports[4 + 6 * 16] = { 0 };
	struct fmd_switch *sw;
	unsigned int sent;
	int before = failures, rc;
	uint16_t op;

	answer_identify(ep, 0x520a, 0x00);
	/* answer_switch_ports(), with VCSs 0 to 8 active */
	id[0x02] = 6;
	id[0x03] = 9;				/* Number of VCSs */
	id[0x04] = 0x3f;
	id[0x24] = 0xff;			/* Active VCS Bitmask: 0 to 8 */
	id[0x25] = 0x01;
	put16(id + 0x44, 32);
	put16(id + 0x46, 4);
	id[0x48] = 2;
	answer(ep, 0x5100, id, sizeof(id));
	ports[0] = 6;
	port_block(ports + 4 + 0 * 16, 0, 0x04, 0, 0x00, 0x04, 0x0004);
	port_block(ports + 4 + 1 * 16, 1, 0x04, 0, 0x00, 0x04, 0x0004);
	port_block(ports + 4 + 2 * 16, 2, 0x03, 0x02, 0x01, 0x04, 0x0004);
	port_block(ports + 4 + 3 * 16, 3, 0x00, 0, 0x00, 0x00, 0x0004);
	port_block(ports + 4 + 4 * 16, 4, 0x03, 0, 0x00, 0x00, 0x0000);
	port_block(ports + 4 + 5 * 16, 5, 0x03, 0x02, 0x05, 0x04, 0x0004);
	ports[4 + 5 * 16 + 0xf] = 1;
	answer(ep, 0x5101, ports, sizeof(ports));
	answer(ep, 0x5101, ports, sizeof(ports));
	answer_vcs(ep, 0, 0, port2, unbound);
	for (int i = 1; i < 8; i++)
		answer_vcs_state(ep, i, 0x00, 0, unbound, unbound);
	answer_ld_info(ep, (2ULL << 30) + (256ULL << 20), 2);
	answer_ld_allocations(ep, 2, 0, 4);
	fmd_discover(ctx);
	w2_ids(0x520a, sw_id, dev, dom, chunk, cid);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	CHECK(sw && fmd_topology_find_chunk(&ctx->topology, chunk),
	      "setup: switch and chunk");
	if (!sw)
		goto out;

	/* every active VCS would answer, VCS 8 with port 5 LD 0 bound */
	answer_vcs(ep, 0, 0, port2, unbound);
	for (int i = 1; i < 8; i++)
		answer_vcs_state(ep, i, 0x00, 0, unbound, unbound);
	answer_vcs(ep, 8, 1, w2_ld0, unbound);
	sent = commands_sent(ep);
	rc = fmd_vcs_refresh(ctx, sw);
	CHECK(rc == -E2BIG, "nine active VCSs read as eight is a complete read: %d", rc);
	CHECK(commands_sent(ep) - sent == 8 && sw->num_vcs == 8 &&
	      !fmd_switch_find_vcs(sw, 8), "%u 5200h, %d VCSs",
	      commands_sent(ep) - sent, sw->num_vcs);
	CHECK(sw->vcs_incomplete && !sw->vcs_unread && !fmd_switch_complete(sw),
	      "the switch is not incomplete");
	CHECK(fmd_vcs_check(sw, 8) == FMD_VCS_TRUNCATED && fmd_vcs_fresh(sw, 0),
	      "VCS 8 is %d, VCS 0 fresh %d", fmd_vcs_check(sw, 8),
	      fmd_vcs_fresh(sw, 0));

	cxlmi_mock_clear_responses(ep);
	answer_vcs(ep, 0, 0, port2, unbound);
	for (int i = 1; i < 8; i++)
		answer_vcs_state(ep, i, 0x00, 0, unbound, unbound);
	w2_answer_delete(ep);
	rc = fmd_redfish_delete_memory_chunk(ctx, dev, dom, chunk);
	op = last_opcode(ep);
	CHECK(rc == -10 && op == 0x5200 &&
	      fmd_topology_find_chunk(&ctx->topology, chunk),
	      "chunk DELETE with VCS 8 unread: %d, last %04xh", rc, op);
out:
	fmd_ctx_free(ctx);
	report("a switch of more than 8 active VCSs is read as incomplete", before);
}

/*
 * A chunk POST or DELETE reads, just before it, the VCSs of the switch the
 * chunk's LD is on (binding_coverage()), and looks at every vPPB as read,
 * not only at the Connections as last read (follow-up review item 2). VCS
 * 2 vPPB 1 is bound to port 5 LD 0 by another FM since discovery, which
 * read it unbound.
 *  @post: a chunk POST of 256 MiB on LD 0 instead of a DELETE of its chunk
 *  @how: 0 the binding is read: 409, nothing sent, and the Connection is
 *        there; 1 VCS 2 cannot be read: 503, nothing sent; 2 VCS 2 reads
 *        unbound: the request goes on to Set LD Allocations
 */
static void test_w2_stale(bool post, int how)
{
	static const char *const what[2][3] = {
		{ "a chunk DELETE reads the switch: an LD bound since",
		  "a chunk DELETE with the switch unread is 503",
		  "a chunk DELETE reads the switch: unbound, it goes on" },
		{ "a chunk POST reads the switch: an LD bound since",
		  "a chunk POST with the switch unread is 503",
		  "a chunk POST reads the switch: unbound, it goes on" },
	};
	uint64_t serial = 0x5207 + (post ? 3 : 0) + how;
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, serial);
	char sw_id[FMD_MAX_ID_LEN], dev[FMD_MAX_ID_LEN + 16], dom[FMD_MAX_ID_LEN + 32];
	char chunk[FMD_MAX_ID_LEN + 32], cid[FMD_CONN_ID_LEN], body[512];
	struct fmd_switch *sw;
	json_t *resp = NULL;
	unsigned int sent;
	int before = failures, rc, want;
	uint16_t op;

	answer_ld_info(ep, (2ULL << 30) + (256ULL << 20), 2);
	answer_ld_allocations(ep, 2, 0, 4);
	fmd_discover(ctx);
	w2_ids(serial, sw_id, dev, dom, chunk, cid);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	CHECK(sw && fmd_topology_find_chunk(&ctx->topology, chunk) &&
	      conn_state(ctx, cid) < 0, "setup: LD 0 unbound with a chunk");
	if (!sw)
		goto out;

	answer_vcs(ep, 0, 0, port2, unbound);
	if (how == 0)
		answer_vcs(ep, 2, 1, w2_ld0, unbound);
	else if (how == 1)
		answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	else
		answer_vcs(ep, 2, 1, unbound, unbound);
	if (post) {
		answer_get_ld(ep, 0, 4);
		answer_set_ld(ep, 0, 5);
	} else {
		w2_answer_delete(ep);
	}
	sent = commands_sent(ep);
	if (post) {
		snprintf(body, sizeof(body),
			 "{\"MemoryChunkSizeMiB\": 256, \"InterleaveSets\": [{\"Memory\": "
			 "{\"@odata.id\": \"/redfish/v1/Chassis/%s/Memory/%s_ld0\"}}]}",
			 dev, dev);
		rc = fmd_redfish_post_memory_chunk(ctx, dev, dom, body, strlen(body),
						   &resp);
		json_decref(resp);
		want = how == 0 ? -7 : how == 1 ? -17 : 0;
	} else {
		rc = fmd_redfish_delete_memory_chunk(ctx, dev, dom, chunk);
		want = how == 0 ? -5 : how == 1 ? -9 : 0;
	}
	op = last_opcode(ep);
	CHECK(rc == want && (how == 2 ? op == 0x5402 : op == 0x5200),
	      "%s: %d (not %d), last %04xh after %u commands",
	      post ? "POST" : "DELETE", rc, want, op, commands_sent(ep) - sent);
	if (!post)
		CHECK(!fmd_topology_find_chunk(&ctx->topology, chunk) == (how == 2),
		      "the chunk is %s", how == 2 ? "kept" : "gone");
	/* the read the request made is the switch's */
	if (how == 0)
		CHECK(conn_state(ctx, cid) == FMD_CONN_ENABLED, "%s: %d", cid,
		      conn_state(ctx, cid));
out:
	fmd_ctx_free(ctx);
	report(what[post][how], before);
}

/*
 * A chunk of a pool LD of a Multi-Headed device, the device reached
 * through switch port 5 as well, VCS 2 vPPB 1 bound to port 5 LD 0 (the
 * fabric of test_m7_fmld_head()). Which head a binding there reaches must
 * be told for the guard to say which pool LDs it holds (follow-up review
 * items 2 and 7). @mode:
 *  0  both heads present an MLD, so no head is placed on port 5: the
 *     binding there is of a head that cannot be told. Before, it was an
 *     Absent Connection and held nothing. 409 (incomplete), nothing sent
 *     to the device.
 *  1  the LD Map not read whole, so no head's presentation is known: 409
 *     before the switch is read.
 *  2  head 0, the one that presents an MLD, placed on port 5: LD 0's
 *     chunk is held by the vPPB (409), and LD 63's, of head 1 on no
 *     switch, goes; with VCS 2 not readable, LD 0's chunk is 503.
 */
static void test_w2_mhd(int mode)
{
	static const char *const what[] = {
		"a binding on a switch port of no known head holds the MHD's chunks",
		"no MHD chunk is changed while a head's presentation is not known",
		"an MHD chunk is held by its head's vPPB, as the switch reads now",
	};
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *pool = new_device(ctx), *sw;
	uint8_t probe[8 + 1] = { 0 }, info[8 + 66] = { 0 };
	uint8_t heads[4 + 2 * 9] = { 0 };
	int before = failures, nlds = mode == 2 ? 64 : 66, rc;
	char id[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16];
	char chunk[FMD_MAX_ID_LEN + 32];
	unsigned int sent_sw, sent_pool;

	answer_identify(pool, 0x24d + mode, 0x03);
	probe[0] = nlds;
	probe[1] = 2;
	probe[5] = 1;
	answer(pool, 0x5500, probe, sizeof(probe));
	info[0] = nlds;
	info[1] = 2;
	info[5] = mode == 1 ? 64 : nlds;
	memset(info + 8, 0xff, nlds);
	info[8 + 0] = 1;			/* head 0: LDs 0, 1 */
	info[8 + 1] = 1;
	info[8 + 63] = 2;			/* head 1: LD 63 (64, 65) */
	if (mode != 2) {
		info[8 + 64] = 2;
		info[8 + 65] = 2;
	}
	answer(pool, 0x5500, info, 8 + info[5]);
	for (int i = 0; i < 64; i++)
		answer_memdev_identify(pool, 4, 4, 0);
	heads[0] = 2;
	heads[4] = 1;
	heads[4 + 6] = 4;
	heads[4 + 9] = 2;
	heads[4 + 9 + 6] = 4;
	answer(pool, 0x5501, heads, sizeof(heads));
	fmd_discover(ctx);

	sw = new_device(ctx);
	answer_identify(sw, 0x5115 + mode, 0x00);
	answer_switch_ports(sw, 6, 0x00, 0x00);
	answer_vcs(sw, 0, 0, port2, unbound);
	answer_vcs(sw, 2, 1, (const uint8_t[]){ 0x03, 5, 0 }, unbound);
	answer_identify(sw, 0x24d + mode, 0x03);
	fmd_discover(ctx);

	device_id(id, sizeof(id), 0x24d + mode);
	snprintf(dom, sizeof(dom), "%s_domain0", id);
	snprintf(chunk, sizeof(chunk), "%s_ld0_chunk", id);
	CHECK(fmd_topology_find_chunk(&ctx->topology, chunk), "no chunk %s", chunk);

	/* the switch reads as at discovery */
	answer_vcs(sw, 0, 0, port2, unbound);
	answer_vcs(sw, 2, 1, (const uint8_t[]){ 0x03, 5, 0 }, unbound);
	answer_get_ld(pool, 0, 4);
	answer_set_ld(pool, 0, 0);
	sent_sw = commands_sent(sw);
	sent_pool = commands_sent(pool);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, chunk);
	CHECK(rc == (mode == 2 ? -5 : -10) && commands_sent(pool) == sent_pool &&
	      commands_sent(sw) - sent_sw == (mode == 1 ? 0u : 2u) &&
	      fmd_topology_find_chunk(&ctx->topology, chunk),
	      "DELETE of LD 0's chunk: %d, %u to the switch, %u to the device",
	      rc, commands_sent(sw) - sent_sw, commands_sent(pool) - sent_pool);

	if (mode == 2) {
		/* VCS 2 not readable: 503 */
		cxlmi_mock_clear_responses(sw);
		cxlmi_mock_clear_responses(pool);
		answer_vcs(sw, 0, 0, port2, unbound);
		answer_rc(sw, 0x5200, CXLMI_RET_INTERNAL);
		rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, chunk);
		CHECK(rc == -9 && commands_sent(pool) == sent_pool,
		      "DELETE of LD 0's chunk, VCS 2 unread: %d", rc);

		/* LD 63 is head 1's, on no switch port */
		snprintf(chunk, sizeof(chunk), "%s_ld63_chunk", id);
		answer_vcs(sw, 0, 0, port2, unbound);
		answer_vcs(sw, 2, 1, (const uint8_t[]){ 0x03, 5, 0 }, unbound);
		answer_get_ld(pool, 63, 4);
		answer_set_ld(pool, 63, 0);
		rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, chunk);
		CHECK(rc == 0 && last_opcode(pool) == 0x5402 &&
		      !fmd_topology_find_chunk(&ctx->topology, chunk),
		      "DELETE of LD 63's chunk: %d, last %04xh", rc,
		      last_opcode(pool));
	}
	fmd_ctx_free(ctx);
	report(what[mode], before);
}

/*
 * VCS 2 is disabled at discovery, so it has no host, and none of its
 * vPPBs is a Connection (build_view()). Another FM enables it and binds
 * vPPB 1 to port 5 LD 0: the chunk DELETE reads it, and refuses on the
 * vPPB though no Connection is made of it (follow-up review item 2, F2d).
 */
static void test_w2_hostless_vcs(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	char sw_id[FMD_MAX_ID_LEN], dev[FMD_MAX_ID_LEN + 16], dom[FMD_MAX_ID_LEN + 32];
	char chunk[FMD_MAX_ID_LEN + 32], cid[FMD_CONN_ID_LEN];
	struct fmd_switch *sw;
	int before = failures, rc;
	uint16_t op;

	answer_identify(ep, 0x520b, 0x00);
	answer_switch_ports(ep, 6, 0x00, 0x00);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs_state(ep, 2, 0x00, 1, unbound, unbound);
	answer_ld_info(ep, (2ULL << 30) + (256ULL << 20), 2);
	answer_ld_allocations(ep, 2, 0, 4);
	fmd_discover(ctx);
	w2_ids(0x520b, sw_id, dev, dom, chunk, cid);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	CHECK(sw && !vcs_host(ctx, sw_id, 2) &&
	      fmd_topology_find_chunk(&ctx->topology, chunk),
	      "setup: VCS 2 with no host, and the chunk");
	if (!sw)
		goto out;

	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, w2_ld0, unbound);
	w2_answer_delete(ep);
	rc = fmd_redfish_delete_memory_chunk(ctx, dev, dom, chunk);
	op = last_opcode(ep);
	CHECK(rc == -5 && op == 0x5200 && conn_state(ctx, cid) < 0 &&
	      fmd_topology_find_chunk(&ctx->topology, chunk),
	      "chunk DELETE of an LD bound in a VCS with no host: %d, last %04xh, "
	      "Connection %d", rc, op, conn_state(ctx, cid));
out:
	fmd_ctx_free(ctx);
	report("a binding in a VCS with no host holds the chunk", before);
}


/*
 * A VCS that could not be read is UNREAD, kept stale if it was read before;
 * one the switch calls invalid after a whole read is GONE.
 */
static void test_vcs_check_unread_gone(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x520c);
	char sw_id[FMD_MAX_ID_LEN];
	struct fmd_switch *sw;
	/* Number of VCSs 1; VCS 2, VCS State FFh: Invalid VCS ID */
	uint8_t invalid[8] = { 1, 0, 0, 0, 2, 0xff };
	int before = failures, rc;

	fmd_discover(ctx);
	device_id(sw_id, FMD_MAX_ID_LEN, 0x520c);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	CHECK(sw && fmd_vcs_fresh(sw, 2) && fmd_switch_complete(sw),
	      "setup: VCS 2 fresh");
	if (!sw)
		goto out;

	answer_vcs(ep, 0, 0, port2, unbound);
	answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	rc = fmd_vcs_refresh(ctx, sw);
	CHECK(rc == -EIO && fmd_vcs_check(sw, 2) == FMD_VCS_UNREAD &&
	      !fmd_switch_complete(sw), "VCS 2 unread: %d, %d", rc,
	      fmd_vcs_check(sw, 2));

	/* Invalid VCS ID (FFh): VCS 2 is not there */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer(ep, 0x5200, invalid, sizeof(invalid));
	rc = fmd_vcs_refresh(ctx, sw);
	CHECK(rc == 0 && fmd_vcs_check(sw, 2) == FMD_VCS_GONE &&
	      fmd_switch_complete(sw) && sw->num_vcs == 1,
	      "VCS 2 invalid: %d, %d, %d VCSs", rc, fmd_vcs_check(sw, 2),
	      sw->num_vcs);
out:
	fmd_ctx_free(ctx);
	report("a VCS not read, or not there", before);
}

/*
 * Follow-up review item 1: a Connection DELETE, or #Cxl.ForceUnbind, sends
 * Unbind vPPB only for the binding its ID names, as the read just before
 * 5202h shows it. Unbind vPPB names only the VCS and the vPPB (Table 7-36),
 * so the switch would unbind whatever it holds.
 */
static const uint8_t w1_ld0[3] = { 0x03, 5, 0 };
static const uint8_t w1_port4[3] = { 0x02, 4, 0xff };

static struct fmd_switch *w1_setup(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
				   uint64_t serial, char *sw_id, struct fmd_host **host)
{
	struct fmd_switch *sw;

	answer_ld_info(ep, 2ULL * 4 << 28, 2);
	answer_ld_allocations(ep, 2, 0, 4);
	fmd_discover(ctx);
	cxlmi_mock_clear_responses(ep);
	device_id(sw_id, FMD_MAX_ID_LEN, serial);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	*host = sw ? vcs_host(ctx, sw_id, 2) : NULL;
	return sw;
}

enum w1_vcs2 {
	W1_READ,		/* both reads answer */
	W1_UNREAD_LAST,		/* the read before 5202h fails */
	W1_UNREAD_BOTH,		/* both fail */
};

/*
 * DELETE (or, @force, #Cxl.ForceUnbind) of Connection ..._vcs2_vppb1_p5_ld1.
 * The request's own read shows LD 1 of port 5; the read just before 5202h
 * shows @second. Expected: @want, with @taken responses taken.
 */
static void w1_delete_case(const char *what, uint64_t serial, bool force,
			   const uint8_t *second, enum w1_vcs2 vcs2,
			   int want, unsigned int taken)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, serial);
	char sw_id[FMD_MAX_ID_LEN], cid[FMD_CONN_ID_LEN];
	unsigned int r0, r1;
	struct fmd_switch *sw;
	struct fmd_host *host;
	json_t *resp = NULL;
	int rc;

	sw = w1_setup(ctx, ep, serial, sw_id, &host);
	CHECK(sw, "%s: no switch", what);
	if (!sw)
		goto out;
	read_vppb1(ctx, ep, sw, vppb_ld1);
	snprintf(cid, sizeof(cid), "%s_vcs2_vppb1_p5_ld1", sw_id);
	CHECK(conn_state(ctx, cid) >= 0, "%s: no Connection %s", what, cid);

	/* the request's read */
	answer_vcs(ep, 0, 0, port2, unbound);
	if (vcs2 == W1_UNREAD_BOTH)
		answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	else
		answer_vcs(ep, 2, 1, vppb_ld1, unbound);
	/* fmd_vppb_unbind()'s, the last before 5202h */
	answer_vcs(ep, 0, 0, port2, unbound);
	if (vcs2 != W1_READ)
		answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	else
		answer_vcs(ep, 2, 1, second, unbound);
	answer_rc(ep, 0x5202, CXLMI_RET_SUCCESS);

	cxlmi_mock_get_stats(ep, NULL, &r0);
	if (force)
		rc = fmd_redfish_action_force_unbind(ctx, "CXL", cid, &resp);
	else
		rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	cxlmi_mock_get_stats(ep, NULL, &r1);
	CHECK(rc == want && r1 - r0 == taken && last_opcode(ep) == 0x5200 &&
	      !ops_count(ctx) && !ctx->tasks,
	      "%s: %d (want %d), %u responses taken (want %u), last %04xh, "
	      "%d ops", what, rc, want, r1 - r0, taken, last_opcode(ep),
	      ops_count(ctx));
	json_decref(resp);
out:
	fmd_ctx_free(ctx);
}

static void test_w1_delete_replaced_target(void)
{
	int before = failures;

	/* replaced at the last read: 404, nothing sent */
	w1_delete_case("LD 1 -> LD 0", 0x5f60, false, w1_ld0, W1_READ, -1, 4);
	w1_delete_case("LD 1 -> port 4", 0x5f61, false, w1_port4, W1_READ, -1, 4);
	w1_delete_case("LD 1 -> unbound", 0x5f62, false, unbound, W1_READ, -1, 4);
	w1_delete_case("ForceUnbind, LD 1 -> LD 0", 0x5f63, true, w1_ld0,
		       W1_READ, -1, 4);
	w1_delete_case("ForceUnbind, LD 1 -> port 4", 0x5f64, true, w1_port4,
		       W1_READ, -1, 4);
	/* 01h, for no operation of cxl-fmd's: 503, nothing sent */
	w1_delete_case("LD 1 -> 01h", 0x5f65, false, vppb_busy, W1_READ, -3, 4);
	w1_delete_case("ForceUnbind, LD 1 -> 01h", 0x5f66, true, vppb_busy,
		       W1_READ, -3, 4);
	/* VCS 2 could not be read: 503, nothing sent */
	w1_delete_case("VCS 2 unread twice", 0x5f67, false, NULL,
		       W1_UNREAD_BOTH, -7, 2);
	w1_delete_case("ForceUnbind, VCS 2 unread twice", 0x5f68, true, NULL,
		       W1_UNREAD_BOTH, -7, 2);
	w1_delete_case("VCS 2 unread before 5202h", 0x5f69, false, NULL,
		       W1_UNREAD_LAST, -7, 4);
	w1_delete_case("ForceUnbind, VCS 2 unread before 5202h", 0x5f6a, true,
		       NULL, W1_UNREAD_LAST, -7, 4);
	report("a DELETE unbinds only the binding its ID names, as last read",
	       before);
}

/* fmd_vppb_unbind() checks port and LD itself, and sends on a match */
static void test_vppb_unbind_target(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5f6b);
	char sw_id[FMD_MAX_ID_LEN];
	struct fmd_switch *sw;
	struct fmd_host *host;
	int before = failures, rc;

	sw = w1_setup(ctx, ep, 0x5f6b, sw_id, &host);
	CHECK(sw, "no switch");
	if (!sw)
		goto out;

	/* LD 1 of port 5, asked for as LD 0, as port 5 whole, as port 4 */
	for (int i = 0; i < 3; i++) {
		static const struct { uint8_t port; uint16_t ld; } asked[3] = {
			{ 5, 0 }, { 5, FMD_LD_NONE }, { 4, FMD_LD_NONE } };

		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, vppb_ld1, unbound);
		answer_rc(ep, 0x5202, CXLMI_RET_SUCCESS);
		rc = fmd_vppb_unbind(ctx, sw, 2, 1, asked[i].port, asked[i].ld,
				     FMD_UNBIND_MANAGED_HOT_REMOVE);
		CHECK(rc == -ENOENT && last_opcode(ep) == 0x5200,
		      "port %d LD %d: %d, last %04xh", asked[i].port,
		      asked[i].ld, rc, last_opcode(ep));
		cxlmi_mock_clear_responses(ep);
	}
	/* port 4 whole, asked for as LD 0 of port 4 */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, w1_port4, unbound);
	rc = fmd_vppb_unbind(ctx, sw, 2, 1, 4, 0, FMD_UNBIND_MANAGED_HOT_REMOVE);
	CHECK(rc == -ENOENT && last_opcode(ep) == 0x5200,
	      "port 4 asked as LD 0: %d", rc);
	cxlmi_mock_clear_responses(ep);

	/* a match is sent */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, w1_port4, unbound);
	answer_rc(ep, 0x5202, CXLMI_RET_INPUT);
	rc = fmd_vppb_unbind(ctx, sw, 2, 1, 4, FMD_LD_NONE,
			     FMD_UNBIND_MANAGED_HOT_REMOVE);
	CHECK(rc == -EPROTO && last_opcode(ep) == 0x5202,
	      "port 4 asked as port 4: %d, last %04xh", rc, last_opcode(ep));
out:
	fmd_ctx_free(ctx);
	report("Unbind vPPB is sent only for the port and LD asked for", before);
}

/*
 * Follow-up review items 1 and 6: a bind POST is answered only from a VCS
 * just read whole, and a Success the read after it does not show is
 * followed by a task, Interrupted, not answered from the table.
 */
static void w1_post_body(char *body, size_t len, const struct fmd_host *host,
			 const char *sw_id)
{
	snprintf(body, len,
		 "{\"Links\": {\"InitiatorEndpoints\": [{\"@odata.id\": \"/redfish/v1/Fabrics/CXL/Endpoints/%s\"}], "
		 "\"TargetEndpoints\": [{\"@odata.id\": \"/redfish/v1/Fabrics/CXL/Endpoints/%.32s_port5_dev_ld1\"}]}}",
		 host->base.id, sw_id);
}

/* a duplicate bind POST, its VCS unread, or wider than read */
static void test_w1_duplicate_bind_stale(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5f70);
	char sw_id[FMD_MAX_ID_LEN], body[512];
	unsigned int r0, r1;
	struct fmd_switch *sw;
	struct fmd_host *host;
	json_t *resp = NULL;
	int before = failures, rc;

	sw = w1_setup(ctx, ep, 0x5f70, sw_id, &host);
	CHECK(sw && host, "no switch or host");
	if (!sw || !host)
		goto out;
	read_vppb1(ctx, ep, sw, vppb_ld1);
	w1_post_body(body, sizeof(body), host, sw_id);

	/* VCS 2 cannot be read: the switch may have unbound vPPB 1 since */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	cxlmi_mock_get_stats(ep, NULL, &r0);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	cxlmi_mock_get_stats(ep, NULL, &r1);
	CHECK(rc == -26 && !resp && r1 - r0 == 2 && last_opcode(ep) == 0x5200,
	      "a duplicate bind POST of an unread VCS: %d, %u responses taken",
	      rc, r1 - r0);
	json_decref(resp);
	resp = NULL;

	/* read again: 200, the Connection */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_ld1, unbound);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	CHECK(rc == FMD_CONN_EXISTS && resp, "the duplicate, read: %d", rc);
	json_decref(resp);
	resp = NULL;

	/* VCS 2 of 33 vPPBs: not read whole, 409, nothing sent */
	answer_vcs(ep, 0, 0, port2, unbound);
	w2_answer_vcs_wide(ep, 2, 1, 33);
	answer_rc(ep, 0x5201, CXLMI_RET_SUCCESS);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	CHECK(rc == -27 && !resp && last_opcode(ep) == 0x5200 && !ops_count(ctx),
	      "a bind POST in a truncated VCS: %d, last %04xh", rc,
	      last_opcode(ep));
	json_decref(resp);
out:
	fmd_ctx_free(ctx);
	report("a bind POST is answered from a VCS just read whole", before);
}

/*
 * The VCS is read whole by the POST, and not by the bind's own read just
 * before 5201h: 503, nothing sent; read wider than kept there: 409.
 */
static void test_bind_gate_last_read(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5f71);
	char sw_id[FMD_MAX_ID_LEN], body[512];
	struct fmd_switch *sw;
	struct fmd_host *host;
	json_t *resp = NULL;
	int before = failures, rc;

	sw = w1_setup(ctx, ep, 0x5f71, sw_id, &host);
	CHECK(sw && host, "no switch or host");
	if (!sw || !host)
		goto out;
	w1_post_body(body, sizeof(body), host, sw_id);

	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5201, CXLMI_RET_SUCCESS);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	CHECK(rc == -26 && last_opcode(ep) == 0x5200 && !ops_count(ctx) &&
	      !ctx->tasks, "VCS 2 unread before 5201h: %d, last %04xh", rc,
	      last_opcode(ep));
	json_decref(resp);
	resp = NULL;
	cxlmi_mock_clear_responses(ep);

	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, unbound, unbound);
	answer_vcs(ep, 0, 0, port2, unbound);
	w2_answer_vcs_wide(ep, 2, 1, 33);
	answer_rc(ep, 0x5201, CXLMI_RET_SUCCESS);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	CHECK(rc == -27 && last_opcode(ep) == 0x5200 && !ops_count(ctx) &&
	      !ctx->tasks, "VCS 2 truncated before 5201h: %d, last %04xh", rc,
	      last_opcode(ep));
	json_decref(resp);
out:
	fmd_ctx_free(ctx);
	report("a bind is sent only on the VCS read whole just before it", before);
}

/* the switch answers 5201h Success, and the read after it fails */
static void test_w1_bind_success_refresh_fails(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5f72);
	char sw_id[FMD_MAX_ID_LEN], body[512], cid[FMD_CONN_ID_LEN];
	unsigned int s0, s1;
	struct fmd_bind_key key;
	struct fmd_switch *sw;
	struct fmd_host *host;
	struct fmd_task *task;
	json_t *resp = NULL;
	int before = failures, rc;

	sw = w1_setup(ctx, ep, 0x5f72, sw_id, &host);
	CHECK(sw && host, "no switch or host");
	if (!sw || !host)
		goto out;
	read_vppb1(ctx, ep, sw, unbound);
	w1_post_body(body, sizeof(body), host, sw_id);
	snprintf(cid, sizeof(cid), "%s_vcs2_vppb1_p5_ld1", sw_id);
	key = bind_key(sw_id, 2, 1, 5, 1);

	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, unbound, unbound);
	}
	answer_rc(ep, 0x5201, CXLMI_RET_SUCCESS);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	task = ctx->tasks;
	CHECK(rc == FMD_OP_STARTED && resp && task &&
	      task->state == FMD_TASK_INTERRUPTED && ops_count(ctx) == 1 &&
	      ctx->binding_ops->lost && conn_state(ctx, cid) == FMD_CONN_STARTING &&
	      !fmd_binding_mark_find(ctx, &key),
	      "a Success not read back: %d, task %d, %d ops, Connection %d, mark %d",
	      rc, task ? (int)task->state : -1, ops_count(ctx),
	      conn_state(ctx, cid), !!fmd_binding_mark_find(ctx, &key));
	CHECK(resp && !strcmp(json_string_value(json_object_get(resp, "TaskState")),
			      "Interrupted"), "the 202 is not of the Interrupted task");
	json_decref(resp);
	resp = NULL;
	if (!task)
		goto out;

	/* the client retries; VCS 2 still cannot be read: 503, no 5201h */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5201, CXLMI_RET_INPUT);
	s0 = commands_sent(ep);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	s1 = commands_sent(ep);
	CHECK(rc == -26 && s1 - s0 == 2 && last_opcode(ep) == 0x5200 &&
	      task->state == FMD_TASK_INTERRUPTED,
	      "a retry while unread: %d, %u sent, last %04xh", rc, s1 - s0,
	      last_opcode(ep));
	json_decref(resp);
	resp = NULL;
	cxlmi_mock_clear_responses(ep);

	/* a read of the vPPB bound ends the task, and the bind is cxl-fmd's */
	read_vppb1(ctx, ep, sw, vppb_ld1);
	CHECK(task->state == FMD_TASK_COMPLETED && !ops_count(ctx) &&
	      conn_state(ctx, cid) == FMD_CONN_ENABLED &&
	      fmd_binding_mark_find(ctx, &key),
	      "after the read: task %d (%s), %d ops, Connection %d", task->state,
	      task->message, ops_count(ctx), conn_state(ctx, cid));

	/* and the POST again: 200 */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_ld1, unbound);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	CHECK(rc == FMD_CONN_EXISTS, "POST once bound: %d", rc);
	json_decref(resp);
	resp = NULL;
	fmd_ctx_free(ctx);

	/* Success, and the vPPB read whole after it still unbound */
	ctx = new_ctx();
	ep = new_switch(ctx, 0x5f73);
	sw = w1_setup(ctx, ep, 0x5f73, sw_id, &host);
	CHECK(sw && host, "no switch or host");
	if (!sw || !host)
		goto out;
	read_vppb1(ctx, ep, sw, unbound);
	w1_post_body(body, sizeof(body), host, sw_id);
	snprintf(cid, sizeof(cid), "%s_vcs2_vppb1_p5_ld1", sw_id);
	for (int i = 0; i < 3; i++) {
		if (i == 2)
			answer_rc(ep, 0x5201, CXLMI_RET_SUCCESS);
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, unbound, unbound);
	}
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	task = ctx->tasks;
	CHECK(rc == FMD_OP_STARTED && task && task->state == FMD_TASK_INTERRUPTED,
	      "a Success read back unbound: %d, task %d", rc,
	      task ? (int)task->state : -1);
	json_decref(resp);
	resp = NULL;
	if (!task)
		goto out;
	/* settled by the next read: not bound */
	read_vppb1(ctx, ep, sw, unbound);
	CHECK(task->state == FMD_TASK_EXCEPTION && !ops_count(ctx) &&
	      conn_state(ctx, cid) < 0,
	      "a Success read back unbound, read again: task %d (%s)",
	      task->state, task->message);
out:
	json_decref(resp);
	fmd_ctx_free(ctx);
	report("an immediate bind Success that cannot be read back is a task",
	       before);
}

/* the switch answers 5202h Success, and the read after it fails */
static void test_unbind_success_refresh_fails(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5f74);
	char sw_id[FMD_MAX_ID_LEN], cid[FMD_CONN_ID_LEN];
	struct fmd_switch *sw;
	struct fmd_host *host;
	struct fmd_task *task;
	json_t *resp = NULL;
	int before = failures, rc;

	sw = w1_setup(ctx, ep, 0x5f74, sw_id, &host);
	CHECK(sw, "no switch");
	if (!sw)
		goto out;
	read_vppb1(ctx, ep, sw, vppb_ld1);
	snprintf(cid, sizeof(cid), "%s_vcs2_vppb1_p5_ld1", sw_id);

	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, vppb_ld1, unbound);
	}
	answer_rc(ep, 0x5202, CXLMI_RET_SUCCESS);
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	task = ctx->tasks;
	CHECK(rc == FMD_OP_STARTED && resp && task &&
	      task->state == FMD_TASK_INTERRUPTED && ops_count(ctx) == 1 &&
	      conn_state(ctx, cid) == FMD_CONN_UPDATING,
	      "an unbind Success not read back: %d, task %d, Connection %d", rc,
	      task ? (int)task->state : -1, conn_state(ctx, cid));
	json_decref(resp);
	resp = NULL;
	if (!task)
		goto out;

	/* a DELETE meanwhile, its VCS still unread: 503, nothing sent */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	CHECK(rc == -7 && last_opcode(ep) == 0x5200, "DELETE while unread: %d", rc);
	cxlmi_mock_clear_responses(ep);

	/* read unbound: done, and the Connection gone */
	read_vppb1(ctx, ep, sw, unbound);
	CHECK(task->state == FMD_TASK_COMPLETED && !ops_count(ctx) &&
	      conn_state(ctx, cid) < 0, "after the read: task %d (%s)",
	      task->state, task->message);
out:
	json_decref(resp);
	fmd_ctx_free(ctx);
	report("an immediate unbind Success that cannot be read back is a task",
	       before);
}

/*
 * Follow-up review item 6 (F6b): a bind or unbind whose response cannot be
 * read (libcxlmi's rc < 0: a 4-byte Success payload trips its length check)
 * may or may not have been carried out. It is an Interrupted task that
 * keeps its op, not a failure, and the next read of the VCS settles it.
 */
static const uint8_t r6_lost[4];

/* a bind POST whose 5201h response is lost; @then: what the vPPB reads after */
static void r6_post_bind_lost(uint64_t serial, const uint8_t *then)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, serial);
	char sw_id[FMD_MAX_ID_LEN], body[512], cid[FMD_CONN_ID_LEN];
	unsigned int s0, s1;
	struct fmd_bind_key key;
	struct fmd_switch *sw;
	struct fmd_host *host;
	struct fmd_task *task;
	json_t *resp = NULL;
	int rc;

	sw = w1_setup(ctx, ep, serial, sw_id, &host);
	CHECK(sw && host, "no switch or host");
	if (!sw || !host)
		goto out;
	read_vppb1(ctx, ep, sw, unbound);
	w1_post_body(body, sizeof(body), host, sw_id);
	snprintf(cid, sizeof(cid), "%s_vcs2_vppb1_p5_ld1", sw_id);
	key = bind_key(sw_id, 2, 1, 5, 1);

	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, unbound, unbound);
	}
	answer(ep, 0x5201, (void *)r6_lost, sizeof(r6_lost));
	s0 = commands_sent(ep);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	s1 = commands_sent(ep);
	task = ctx->tasks;
	CHECK(rc == FMD_OP_STARTED && resp && task && s1 - s0 == 5 &&
	      last_opcode(ep) == 0x5201 && task->state == FMD_TASK_INTERRUPTED &&
	      ops_count(ctx) == 1 && ctx->binding_ops->lost &&
	      conn_state(ctx, cid) == FMD_CONN_STARTING &&
	      !strncmp(task->message, "Outcome unknown", 15) &&
	      !fmd_binding_mark_find(ctx, &key),
	      "POST, 5201h lost: %d, %u sent, task %d, %d ops, Connection %d",
	      rc, s1 - s0, task ? (int)task->state : -1, ops_count(ctx),
	      conn_state(ctx, cid));
	CHECK(resp && !strcmp(json_string_value(json_object_get(resp, "TaskState")),
			      "Interrupted"), "the 202 is not of the Interrupted task");
	json_decref(resp);
	resp = NULL;
	if (!task)
		goto out;

	/* a blind retry, the vPPB at 01h: the same task, no second 5201h */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_busy, unbound);
	answer_rc(ep, 0x5201, CXLMI_RET_INPUT);
	s0 = commands_sent(ep);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	s1 = commands_sent(ep);
	CHECK(rc == FMD_OP_STARTED && s1 - s0 == 2 && last_opcode(ep) == 0x5200 &&
	      task->state == FMD_TASK_INTERRUPTED && ops_count(ctx) == 1,
	      "a retry at 01h: %d, %u sent, last %04xh", rc, s1 - s0,
	      last_opcode(ep));
	json_decref(resp);
	resp = NULL;
	/* the VCS unread: 503, no 5201h */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	s0 = commands_sent(ep);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	s1 = commands_sent(ep);
	CHECK(rc == -26 && s1 - s0 == 2 && last_opcode(ep) == 0x5200 &&
	      task->state == FMD_TASK_INTERRUPTED,
	      "a retry while unread: %d, %u sent", rc, s1 - s0);
	json_decref(resp);
	resp = NULL;
	cxlmi_mock_clear_responses(ep);

	/* the next read settles it */
	read_vppb1(ctx, ep, sw, then);
	if (then == vppb_ld1)
		CHECK(task->state == FMD_TASK_COMPLETED && !ops_count(ctx) &&
		      conn_state(ctx, cid) == FMD_CONN_ENABLED &&
		      fmd_binding_mark_find(ctx, &key),
		      "read bound: task %d (%s), %d ops", task->state,
		      task->message, ops_count(ctx));
	else
		CHECK(task->state == FMD_TASK_EXCEPTION && !ops_count(ctx) &&
		      conn_state(ctx, cid) < 0 && !fmd_binding_mark_find(ctx, &key),
		      "read unbound: task %d (%s), %d ops", task->state,
		      task->message, ops_count(ctx));
out:
	json_decref(resp);
	fmd_ctx_free(ctx);
}

/*
 * A DELETE (or, @force, #Cxl.ForceUnbind) whose 5202h response is lost;
 * @then: what the vPPB reads after
 */
static void r6_unbind_lost(uint64_t serial, bool force, const uint8_t *then)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, serial);
	char sw_id[FMD_MAX_ID_LEN], cid[FMD_CONN_ID_LEN];
	unsigned int s0, s1;
	struct fmd_switch *sw;
	struct fmd_host *host;
	struct fmd_task *task;
	json_t *resp = NULL;
	int rc;

	sw = w1_setup(ctx, ep, serial, sw_id, &host);
	CHECK(sw, "no switch");
	if (!sw)
		goto out;
	read_vppb1(ctx, ep, sw, vppb_ld1);
	snprintf(cid, sizeof(cid), "%s_vcs2_vppb1_p5_ld1", sw_id);

	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, vppb_ld1, unbound);
	}
	answer(ep, 0x5202, (void *)r6_lost, sizeof(r6_lost));
	s0 = commands_sent(ep);
	rc = force ? fmd_redfish_action_force_unbind(ctx, "CXL", cid, &resp) :
		     fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	s1 = commands_sent(ep);
	task = ctx->tasks;
	CHECK(rc == FMD_OP_STARTED && resp && task && s1 - s0 == 5 &&
	      last_opcode(ep) == 0x5202 && task->kind == FMD_TASK_UNBIND &&
	      task->state == FMD_TASK_INTERRUPTED && ops_count(ctx) == 1 &&
	      ctx->binding_ops->lost && conn_state(ctx, cid) == FMD_CONN_UPDATING &&
	      !strncmp(task->message, "Outcome unknown", 15),
	      "%s, 5202h lost: %d, %u sent, task %d, %d ops, Connection %d",
	      force ? "ForceUnbind" : "DELETE", rc, s1 - s0,
	      task ? (int)task->state : -1, ops_count(ctx), conn_state(ctx, cid));
	json_decref(resp);
	resp = NULL;
	if (!task)
		goto out;

	/* a blind DELETE, the vPPB at 01h: 503, no second 5202h */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_busy, unbound);
	answer_rc(ep, 0x5202, CXLMI_RET_SUCCESS);
	s0 = commands_sent(ep);
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	s1 = commands_sent(ep);
	CHECK(rc == -3 && s1 - s0 == 2 && last_opcode(ep) == 0x5200 &&
	      task->state == FMD_TASK_INTERRUPTED && ops_count(ctx) == 1,
	      "a DELETE at 01h: %d, %u sent, last %04xh", rc, s1 - s0,
	      last_opcode(ep));
	/* the VCS unread: 503, no 5202h */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_rc(ep, 0x5200, CXLMI_RET_INTERNAL);
	s0 = commands_sent(ep);
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	s1 = commands_sent(ep);
	CHECK(rc == -7 && s1 - s0 == 2 && last_opcode(ep) == 0x5200 &&
	      task->state == FMD_TASK_INTERRUPTED && ops_count(ctx) == 1,
	      "a DELETE while unread: %d, %u sent", rc, s1 - s0);
	cxlmi_mock_clear_responses(ep);

	/* the next read settles it */
	read_vppb1(ctx, ep, sw, then);
	if (then == unbound) {
		CHECK(task->state == FMD_TASK_COMPLETED && !ops_count(ctx) &&
		      conn_state(ctx, cid) < 0, "read unbound: task %d (%s)",
		      task->state, task->message);
	} else {
		CHECK(task->state == FMD_TASK_EXCEPTION && !ops_count(ctx) &&
		      conn_state(ctx, cid) == FMD_CONN_ENABLED,
		      "read still bound: task %d (%s)", task->state, task->message);
		/* settled: a DELETE is sent again */
		for (int i = 0; i < 2; i++) {
			answer_vcs(ep, 0, 0, port2, unbound);
			answer_vcs(ep, 2, 1, vppb_ld1, unbound);
		}
		answer_rc(ep, 0x5202, CXLMI_RET_BACKGROUND);
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, vppb_busy, unbound);
		rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
		CHECK(rc == FMD_OP_STARTED && ctx->tasks != task,
		      "a DELETE once settled: %d", rc);
		json_decref(resp);
		resp = NULL;
	}
out:
	json_decref(resp);
	fmd_ctx_free(ctx);
}

/* the Resolution of fmd_redfish_vppb_failure()'s answer to @err */
static const char *r6_resolution(enum fmd_task_kind kind, int err,
				 unsigned int *st, json_t **body)
{
	*st = fmd_redfish_vppb_failure(kind, err, body);
	return json_string_value(json_object_get(json_array_get(json_object_get(
		json_object_get(*body, "error"), "@Message.ExtendedInfo"), 0),
		"Resolution"));
}

/* fmd_vppb_bind() itself: -EREMOTEIO, not -EIO */
static void r6_vppb_bind_lost(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5f85);
	char sw_id[FMD_MAX_ID_LEN];
	struct fmd_switch *sw;
	struct fmd_host *host;
	int rc;

	sw = w1_setup(ctx, ep, 0x5f85, sw_id, &host);
	if (sw) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, unbound, unbound);
		answer(ep, 0x5201, (void *)r6_lost, sizeof(r6_lost));
		rc = fmd_vppb_bind(ctx, sw, 2, 1, 5, 1);
		CHECK(rc == -EREMOTEIO, "fmd_vppb_bind, 5201h lost: %d", rc);
	}
	fmd_ctx_free(ctx);
}

static void test_r6_switch_lost_reply(void)
{
	int before = failures;
	json_t *body = NULL;
	const char *res;
	unsigned int st;

	r6_post_bind_lost(0x5f80, vppb_ld1);
	r6_post_bind_lost(0x5f81, unbound);
	r6_unbind_lost(0x5f82, false, unbound);
	r6_unbind_lost(0x5f83, false, vppb_ld1);
	r6_unbind_lost(0x5f84, true, unbound);
	r6_vppb_bind_lost();

	/* only a switch's return code is answered as the device failing */
	res = r6_resolution(FMD_TASK_BIND, -EREMOTEIO, &st, &body);
	CHECK(st == 500 && res && !strcmp(res, FMD_RES_OUTCOME_UNKNOWN),
	      "-EREMOTEIO: %u %s", st, res ? res : "");
	json_decref(body);
	res = r6_resolution(FMD_TASK_UNBIND, -ENOMEM, &st, &body);
	CHECK(st == 500 && res && !strstr(res, "the device failed"),
	      "-ENOMEM: %u %s", st, res ? res : "");
	json_decref(body);
	res = r6_resolution(FMD_TASK_UNBIND, -EIO, &st, &body);
	CHECK(st == 500 && res && !strcmp(res, FMD_RES_FAILED),
	      "-EIO: %u %s", st, res ? res : "");
	json_decref(body);
	report("a bind or unbind whose response is lost is Interrupted, not failed",
	       before);
}

/*
 * Follow-up review items 6 (F6e) and 8 (F10): Task Ids are "{boot}-{n}",
 * {boot} drawn at random when cxl-fmd starts, so that an Id, and a
 * monitor URI, of an earlier run names nothing in this one; "1" is not a
 * Task. Two contexts stand for two runs.
 */
static void test_task_ids_per_boot(void)
{
	struct fmd_ctx *a = new_ctx(), *b = new_ctx();
	struct fmd_task *ta, *tb;
	char loc[256], want[FMD_TASK_ID_LEN];
	json_t *resp = NULL;
	int before = failures, status;
	size_t n;

	n = strspn(a->topology.boot_id, "0123456789abcdef");
	CHECK(n == 8 && strlen(a->topology.boot_id) == 8 &&
	      strcmp(a->topology.boot_id, b->topology.boot_id),
	      "boot ids %s, %s", a->topology.boot_id, b->topology.boot_id);
	ta = fmd_dc_task_new(a, FMD_TASK_DC_ADD);
	tb = fmd_dc_task_new(b, FMD_TASK_DC_ADD);
	if (!ta || !tb) {
		fmd_task_discard(ta);
		fmd_task_discard(tb);
		CHECK(0, "no task");
		goto out;
	}
	fmd_dc_task_list(a, ta);
	fmd_dc_task_list(b, tb);
	snprintf(want, sizeof(want), "%s-1", a->topology.boot_id);
	CHECK(!strcmp(ta->id, want) && strcmp(ta->id, tb->id),
	      "Task Ids %s and %s", ta->id, tb->id);
	CHECK(fmd_task_find(a, ta->id) == ta && !fmd_task_find(a, tb->id) &&
	      !fmd_task_find(a, "1"), "a Task found by another run's Id");
	resp = fmd_redfish_task(a, "1");
	CHECK(!resp, "Task 1 served");
	json_decref(resp);
	resp = NULL;
	status = fmd_redfish_task_monitor(a, tb->id, &resp, loc, sizeof(loc));
	CHECK(status == 404, "another run's monitor: %d", status);
	json_decref(resp);
	resp = NULL;
	status = fmd_redfish_task_monitor(a, ta->id, &resp, loc, sizeof(loc));
	CHECK(status == 202 && strstr(loc, ta->id), "the monitor: %d %s", status, loc);
	json_decref(resp);
out:
	fmd_ctx_free(a);
	fmd_ctx_free(b);
	report("a Task Id carries the boot id", before);
}

/*
 * Follow-up review item 6 (F6a): a DC add, release or MemoryExtent DELETE
 * whose response cannot be read (a 4-byte Success payload trips libcxlmi's
 * length check) may or may not have been carried out. Its Task, and with
 * it the hold on the host and Tag, is kept: 202, a retry refused with
 * nothing sent, and the task ends on what the host shows, after
 * FMD_DC_QUIET_READS reads that show nothing, or on a DELETE of its monitor.
 */
static const char *const r6_tag_add =
	"{\"Policy\": \"Free\", \"RegionNumber\": 0, \"Length\": 256, "
	"\"Tag\": \"6f1a2c3e-0000-4000-8000-0000000000bb\"}";
static const char *const r6_rel =
	"{\"Policy\": \"TagBased\", \"ForcedRemoval\": false, "
	"\"SanitizeOnRelease\": false, \"Length\": 256, "
	"\"Tag\": \"6f1a2c3e-0000-4000-8000-000000000001\"}";
static const uint8_t r6_tag_bb[16] = {
	0x6f, 0x1a, 0x2c, 0x3e, 0, 0, 0x40, 0, 0x80, 0, 0, 0, 0, 0, 0, 0xbb,
};

static int r6_dc_tasks(struct fmd_ctx *ctx, enum fmd_task_kind kind)
{
	int n = 0;

	for (struct fmd_task *t = ctx->tasks; t; t = t->next)
		n += fmd_task_is_dc(t) && t->kind == kind;
	return n;
}

/* a lost 5604h of r6_tag_add on hw_dcd(@serial, 08h): its task */
static struct fmd_task *r6_lost_add(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
				    const char *id)
{
	const char *msg = NULL;
	json_t *task = NULL;
	unsigned int sent;
	int rc;

	cxlmi_mock_clear_responses(ep);
	answer(ep, 0x5604, (void *)r6_lost, sizeof(r6_lost));
	sent = commands_sent(ep);
	rc = fmd_redfish_action_dc_add(ctx, id, id, "0", r6_tag_add,
				       strlen(r6_tag_add), &msg, &task);
	CHECK(rc == FMD_OP_STARTED && task && commands_sent(ep) - sent == 1 &&
	      last_opcode(ep) == 0x5604 && r6_dc_tasks(ctx, FMD_TASK_DC_ADD) == 1 &&
	      ctx->tasks->dc->unknown_send && ctx->tasks->state == FMD_TASK_RUNNING &&
	      !strncmp(dc_task_msg(task), "Outcome unknown", 15),
	      "A1, 5604h lost: %d, %u sent, %d add tasks", rc,
	      commands_sent(ep) - sent, r6_dc_tasks(ctx, FMD_TASK_DC_ADD));
	json_decref(task);
	return rc == FMD_OP_STARTED ? ctx->tasks : NULL;
}

static void test_r6_dc_lost_reply(void)
{
	struct dc_ext seed = { 1ULL << 30, 1ULL << 28, dc_tag, 0 };
	struct dc_ext with_bb[2] = {
		{ 1ULL << 30, 1ULL << 28, dc_tag, 0 },
		{ (1ULL << 30) + (1ULL << 28), 1ULL << 28, r6_tag_bb, 0 },
	};
	char id[FMD_MAX_ID_LEN], tid[FMD_TASK_ID_LEN];
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev;
	struct fmd_task *t;
	struct fmd_ctx *ctx;
	const char *msg = NULL;
	json_t *task = NULL;
	unsigned int sent;
	int before = failures, rc;

	/* A1, A2: the same add again is refused, nothing sent */
	ctx = new_ctx();
	ep = new_device(ctx);
	dev = hw_dcd(ctx, ep, 0xf6, 0x08);
	device_id(id, sizeof(id), 0xf6);
	t = dev ? r6_lost_add(ctx, ep, id) : NULL;
	if (t) {
		answer_dc_refresh(ep, 0x08);
		answer_rc(ep, 0x5604, CXLMI_RET_SUCCESS);
		answer_dc_refresh(ep, 0x08);
		sent = commands_sent(ep);
		rc = fmd_redfish_action_dc_add(ctx, id, id, "0", r6_tag_add,
					       strlen(r6_tag_add), &msg, &task);
		CHECK(rc == -EALREADY && commands_sent(ep) == sent &&
		      r6_dc_tasks(ctx, FMD_TASK_DC_ADD) == 1,
		      "A2, the add again: %d, %u sent", rc, commands_sent(ep) - sent);
		json_decref(task);
		task = NULL;

		/*
		 * F1: the host's list gains 256 MB of the tag: the one task
		 * completes on it, and no second add was sent to take it
		 */
		cxlmi_mock_clear_responses(ep);
		answer_dcd_host_nt(ep, 3, with_bb, 2);
		answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
		fmd_dcd_retry_stale(ctx);
		CHECK(t->state == FMD_TASK_COMPLETED && r6_dc_tasks(ctx, FMD_TASK_DC_ADD) == 1,
		      "F1, the capacity listed: task %d (%s)", t->state, t->message);
	}
	fmd_ctx_free(ctx);

	/* nothing observed: three reads, and the task ends; the hold with it */
	ctx = new_ctx();
	ep = new_device(ctx);
	dev = hw_dcd(ctx, ep, 0xf7, 0x08);
	device_id(id, sizeof(id), 0xf7);
	t = dev ? r6_lost_add(ctx, ep, id) : NULL;
	if (t) {
		const char *m, *again;
		char loc[256];
		int monitor;
		json_t *v;

		snprintf(tid, sizeof(tid), "%s", t->id);
		for (int i = 1; i <= 3; i++) {
			answer_dc_refresh(ep, 0x08);
			CHECK(fmd_dcd_retry_stale(ctx) == 1, "tick %d read nothing", i);
			if (i < 3)
				CHECK(t->state == FMD_TASK_RUNNING && t->dc->quiet_reads == i,
				      "after %d quiet reads: task %d, %d", i, t->state,
				      t->dc->quiet_reads);
		}
		CHECK(t->state == FMD_TASK_EXCEPTION && t->outcome == FMD_TASK_UNKNOWN &&
		      strstr(t->message, "nothing observed"),
		      "after 3 quiet reads: task %d (%s)", t->state, t->message);
		v = dc_task_now(ctx, tid, &monitor);
		CHECK(monitor == 500, "the monitor of an add that ended unobserved: %d",
		      monitor);
		json_decref(v);
		v = NULL;
		fmd_redfish_task_monitor(ctx, tid, &v, loc, sizeof(loc));
		m = json_string_value(json_object_get(json_object_get(v, "error"),
						      "message"));
		again = m ? strstr(m, "Outcome unknown") : NULL;
		CHECK(again && !strstr(again + 1, "Outcome unknown"),
		      "the monitor's message: %s", m ? m : "(none)");
		json_decref(v);
		CHECK(fmd_redfish_task_monitor_delete(ctx, tid) == 405,
		      "a DELETE of the monitor of an ended task");
		/* the hold is gone: the add is sent again */
		answer_rc(ep, 0x5604, CXLMI_RET_SUCCESS);
		answer_dc_refresh(ep, 0x08);
		rc = fmd_redfish_action_dc_add(ctx, id, id, "0", r6_tag_add,
					       strlen(r6_tag_add), &msg, &task);
		CHECK(rc == FMD_OP_STARTED && commands_sent(ep) > 0 &&
		      ctx->tasks != t && !ctx->tasks->dc->unknown_send,
		      "the add after the task ended: %d, last %04xh", rc,
		      last_opcode(ep));
		json_decref(task);
		task = NULL;
		/* a task the device accepted is not cancelled */
		CHECK(fmd_redfish_task_monitor_delete(ctx, ctx->tasks->id) == 405 &&
		      fmd_redfish_task_monitor_delete(ctx, "1") == 404,
		      "a DELETE of the monitor of an accepted add, or of no task");
	}
	fmd_ctx_free(ctx);

	/* the operator ends it with a DELETE of its monitor */
	ctx = new_ctx();
	ep = new_device(ctx);
	dev = hw_dcd(ctx, ep, 0xf8, 0x08);
	device_id(id, sizeof(id), 0xf8);
	t = dev ? r6_lost_add(ctx, ep, id) : NULL;
	if (t) {
		snprintf(tid, sizeof(tid), "%s", t->id);
		CHECK(fmd_redfish_task_monitor_delete(ctx, tid) == 204 &&
		      !fmd_task_find(ctx, tid) && !ctx->tasks,
		      "a DELETE of the monitor of an add whose response was lost");
		answer_dc_refresh(ep, 0x08);
		answer_rc(ep, 0x5604, CXLMI_RET_SUCCESS);
		answer_dc_refresh(ep, 0x08);
		rc = fmd_redfish_action_dc_add(ctx, id, id, "0", r6_tag_add,
					       strlen(r6_tag_add), &msg, &task);
		CHECK(rc == FMD_OP_STARTED, "the add after the DELETE: %d", rc);
		json_decref(task);
		task = NULL;
	}
	fmd_ctx_free(ctx);

	/* R1, R2: a release; the same again, and one of another tag, refused */
	ctx = new_ctx();
	ep = new_device(ctx);
	dev = hw_dcd(ctx, ep, 0xf9, 0x08);
	device_id(id, sizeof(id), 0xf9);
	if (dev) {
		static const char *other =
			"{\"Policy\": \"TagBased\", \"ForcedRemoval\": false, "
			"\"SanitizeOnRelease\": false, \"Length\": 256, "
			"\"Tag\": \"6f1a2c3e-0000-4000-8000-0000000000cc\"}";

		cxlmi_mock_clear_responses(ep);
		answer(ep, 0x5605, (void *)r6_lost, sizeof(r6_lost));
		rc = fmd_redfish_action_dc_release(ctx, id, id, "0", r6_rel,
						   strlen(r6_rel), &msg, &task);
		CHECK(rc == FMD_OP_STARTED && task &&
		      r6_dc_tasks(ctx, FMD_TASK_DC_RELEASE) == 1 &&
		      ctx->tasks->dc->unknown_send, "R1, 5605h lost: %d", rc);
		json_decref(task);
		task = NULL;
		answer_dc_refresh(ep, 0x08);
		answer_rc(ep, 0x5605, CXLMI_RET_SUCCESS);
		answer_dc_refresh(ep, 0x08);
		sent = commands_sent(ep);
		rc = fmd_redfish_action_dc_release(ctx, id, id, "0", r6_rel,
						   strlen(r6_rel), &msg, &task);
		CHECK(rc == -EALREADY && commands_sent(ep) == sent,
		      "R2, the release again: %d, %u sent", rc, commands_sent(ep) - sent);
		json_decref(task);
		task = NULL;
		rc = fmd_redfish_action_dc_release(ctx, id, id, "0", other,
						   strlen(other), &msg, &task);
		CHECK(rc == -EALREADY && commands_sent(ep) == sent &&
		      r6_dc_tasks(ctx, FMD_TASK_DC_RELEASE) == 1,
		      "a release of another tag of the host: %d", rc);
		json_decref(task);
		task = NULL;
	}
	fmd_ctx_free(ctx);

	/* D1: the DELETE of an extent */
	ctx = new_ctx();
	ep = new_device(ctx);
	dev = hw_dcd(ctx, ep, 0xfa, 0x08);
	device_id(id, sizeof(id), 0xfa);
	if (dev) {
		cxlmi_mock_clear_responses(ep);
		answer(ep, 0x5605, (void *)r6_lost, sizeof(r6_lost));
		rc = fmd_redfish_delete_dc_memory_extent(ctx, id, id, "ext_0_40000000",
							 &msg, &task);
		CHECK(rc == FMD_OP_STARTED && task &&
		      r6_dc_tasks(ctx, FMD_TASK_DC_RELEASE) == 1 &&
		      ctx->tasks->dc->unknown_send, "D1, 5605h lost: %d", rc);
		json_decref(task);
		task = NULL;
		sent = commands_sent(ep);
		rc = fmd_redfish_delete_dc_memory_extent(ctx, id, id, "ext_0_40000000",
							 &msg, &task);
		CHECK(rc == -EALREADY && commands_sent(ep) == sent,
		      "D1, the DELETE again: %d", rc);
		json_decref(task);
		task = NULL;
		/* the extent leaves the host's list: released */
		cxlmi_mock_clear_responses(ep);
		answer_dcd_host_nt(ep, 3, NULL, 0);
		answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
		fmd_dcd_retry_stale(ctx);
		CHECK(ctx->tasks && ctx->tasks->state == FMD_TASK_COMPLETED,
		      "D1, the extent gone: %d", ctx->tasks ? (int)ctx->tasks->state : -1);
	}
	fmd_ctx_free(ctx);

	/*
	 * A read whose tag list (5608h) fails does not count: on a device with
	 * a tag list, the add of tag B lost, one tick with 5608h failing, then
	 * three with it read and host 0 not pending
	 */
	ctx = new_ctx();
	ep = new_device(ctx);
	dev = hw_dcd(ctx, ep, 0xfb, 0x00);
	device_id(id, sizeof(id), 0xfb);
	if (dev) {
		struct dc_tag_row none[1] = { { dc_tag, false, { 0 }, 1, { 0 }, 0 } };

		cxlmi_mock_clear_responses(ep);
		answer(ep, 0x5604, (void *)r6_lost, sizeof(r6_lost));
		rc = dc_task_add(ctx, id, TAG_B, 256, &task);
		json_decref(task);
		task = NULL;
		t = ctx->tasks;
		CHECK(rc == FMD_OP_STARTED && t && t->dc->unknown_send,
		      "an add of tag B, 5604h lost: %d", rc);
		if (t) {
			answer_dcd_host_nt(ep, 2, &seed, 1);
			answer_rc(ep, 0x5608, CXLMI_RET_INTERNAL);
			fmd_dcd_retry_stale(ctx);
			CHECK(t->state == FMD_TASK_RUNNING && t->dc->quiet_reads == 0,
			      "a read with the tag list failing: %d, %d", t->state,
			      t->dc->quiet_reads);
			for (int i = 0; i < 3; i++) {
				answer_dcd_host_nt(ep, 2, &seed, 1);
				answer_dc_tags(ep, 110 + i, 1, 0x03, none, 1);
				fmd_dcd_retry_stale(ctx);
			}
			CHECK(t->state == FMD_TASK_EXCEPTION && t->dc->quiet_reads == 3,
			      "three reads with the tag list read: %d, %d", t->state,
			      t->dc->quiet_reads);
		}
	}
	fmd_ctx_free(ctx);

	/* the same for a release of dc_tag whose 5605h response is lost */
	ctx = new_ctx();
	ep = new_device(ctx);
	dev = hw_dcd(ctx, ep, 0xfc, 0x00);
	device_id(id, sizeof(id), 0xfc);
	if (dev) {
		struct dc_tag_row held[1] = { { dc_tag, false, { 0 }, 1, { 0 }, 0 } };

		cxlmi_mock_clear_responses(ep);
		answer(ep, 0x5605, (void *)r6_lost, sizeof(r6_lost));
		rc = fmd_redfish_action_dc_release(ctx, id, id, "0", r6_rel,
						   strlen(r6_rel), &msg, &task);
		json_decref(task);
		task = NULL;
		t = ctx->tasks;
		CHECK(rc == FMD_OP_STARTED && t && t->kind == FMD_TASK_DC_RELEASE &&
		      t->dc->unknown_send, "a release of dc_tag, 5605h lost: %d", rc);
		if (t && t->kind == FMD_TASK_DC_RELEASE) {
			answer_dcd_host_nt(ep, 2, &seed, 1);
			answer_rc(ep, 0x5608, CXLMI_RET_INTERNAL);
			fmd_dcd_retry_stale(ctx);
			CHECK(t->state == FMD_TASK_RUNNING && t->dc->quiet_reads == 0,
			      "a release, a read with the tag list failing: %d, %d",
			      t->state, t->dc->quiet_reads);
			for (int i = 0; i < 3; i++) {
				answer_dcd_host_nt(ep, 2, &seed, 1);
				answer_dc_tags(ep, 120 + i, 1, 0x03, held, 1);
				fmd_dcd_retry_stale(ctx);
			}
			CHECK(t->state == FMD_TASK_EXCEPTION && t->dc->quiet_reads == 3,
			      "a release, three reads with the tag list read: %d, %d",
			      t->state, t->dc->quiet_reads);
		}
	}
	fmd_ctx_free(ctx);
	report("a DC request whose response is lost keeps its task and hold", before);
}

/*
 * Follow-up review item 6 (page 12): an Add Capacity Response record names
 * no request (Table 8-229), so a zero-length one is taken as an add's
 * answer only where it can be no other's. hw_dcd(.., 08h) answers 5608h
 * Unsupported.
 */
static const char *const r6_zero_add =
	"{\"Policy\": \"Free\", \"RegionNumber\": 0, \"Length\": 256, "
	"\"Tag\": \"00000000-0000-0000-0000-000000000000\"}";

/* a page of one zero-length Add Capacity Response of host 0, Tag @tag */
static void r6_answer_record(struct cxlmi_endpoint *ep, uint16_t handle,
			     const uint8_t *tag)
{
	uint8_t page[0x20 + 0x80] = { 0 };

	put16(page + 0x14, 1);			/* Event Record Count */
	put_dc_record(page + 0x20, handle, 0x04, 0, 0, 0, 0);
	if (tag)
		memcpy(page + 0x20 + 0x48, tag, 16);	/* the extent's Tag */
	answer(ep, 0x0100, page, sizeof(page));
}

/* a drain of that record: cleared (@cleared) or not, then host 0 read */
static void r6_drain(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep, uint16_t handle,
		     const uint8_t *tag, bool cleared)
{
	r6_answer_record(ep, handle, tag);
	answer_rc(ep, 0x0101, cleared ? CXLMI_RET_SUCCESS : CXLMI_RET_INTERNAL);
	if (cleared)
		answer_no_events(ep, false);
	answer_dc_refresh(ep, 0x08);
	fmd_dcd_poll_events(ctx);
}

/* an add of @body, the device accepting it: its task */
static struct fmd_task *r6_add(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
			       const char *id, const char *body)
{
	const char *msg = NULL;
	json_t *task = NULL;
	int rc;

	answer_rc(ep, 0x5604, CXLMI_RET_SUCCESS);
	answer_dc_refresh(ep, 0x08);
	rc = fmd_redfish_action_dc_add(ctx, id, id, "0", body, strlen(body), &msg, &task);
	json_decref(task);
	CHECK(rc == FMD_OP_STARTED && ctx->tasks, "the add: %d (%s)", rc, msg ? msg : "");
	return rc == FMD_OP_STARTED ? ctx->tasks : NULL;
}

static void test_r6_add_response_attribution(void)
{
	char id[FMD_MAX_ID_LEN];
	struct cxlmi_endpoint *ep;
	struct fmd_component *dev;
	struct fmd_task *t;
	struct fmd_ctx *ctx;
	const char *msg = NULL;
	json_t *task = NULL;
	unsigned int sent;
	int before = failures, rc;

	/*
	 * E3: a zero-length, zero-Tag record read before the add and not
	 * cleared, read again after it: not the add's answer. One read after
	 * it, of another handle, is.
	 */
	ctx = new_ctx();
	ep = new_device(ctx);
	dev = hw_dcd(ctx, ep, 0xe1, 0x08);
	device_id(id, sizeof(id), 0xe1);
	if (dev) {
		cxlmi_mock_clear_responses(ep);
		r6_drain(ctx, ep, 0x91, NULL, false);
		CHECK(fmd_memdev_dcd(dev)->n_dc_uncleared == 1 &&
		      fmd_memdev_dcd(dev)->dc_uncleared[0] == 0x91,
		      "the record not cleared is not kept: %d",
		      fmd_memdev_dcd(dev)->n_dc_uncleared);
		t = r6_add(ctx, ep, id, r6_zero_add);
		if (t) {
			CHECK(t->dc->n_pre_handles == 1 && t->dc->pre_handles[0] == 0x91,
			      "the add did not keep the record read before it");
			r6_drain(ctx, ep, 0x91, NULL, true);
			CHECK(t->state == FMD_TASK_RUNNING && !t->dc->none_record &&
			      !fmd_memdev_dcd(dev)->n_dc_uncleared,
			      "E3, the record from before the add: task %d, none_record %d",
			      t->state, t->dc->none_record);
			r6_drain(ctx, ep, 0x92, NULL, true);
			CHECK(t->state == FMD_TASK_EXCEPTION && t->dc->none_record,
			      "a record after the add: task %d (%s)", t->state, t->message);
		}
	}
	fmd_ctx_free(ctx);

	/* the same with a Tag */
	ctx = new_ctx();
	ep = new_device(ctx);
	dev = hw_dcd(ctx, ep, 0xe2, 0x08);
	device_id(id, sizeof(id), 0xe2);
	if (dev) {
		cxlmi_mock_clear_responses(ep);
		r6_drain(ctx, ep, 0x93, r6_tag_bb, false);
		t = r6_add(ctx, ep, id, r6_tag_add);
		if (t) {
			r6_drain(ctx, ep, 0x93, r6_tag_bb, true);
			CHECK(t->state == FMD_TASK_RUNNING && !t->dc->none_record,
			      "a tagged record from before the add: task %d", t->state);
			r6_drain(ctx, ep, 0x94, r6_tag_bb, true);
			CHECK(t->state == FMD_TASK_EXCEPTION && t->dc->none_record,
			      "a tagged record after the add: task %d", t->state);
		}
	}
	fmd_ctx_free(ctx);

	/*
	 * A zero-length, zero-Tag record while a release whose response was
	 * lost is followed on the host: it may be the answer to something
	 * else; the add runs on, saying so
	 */
	ctx = new_ctx();
	ep = new_device(ctx);
	dev = hw_dcd(ctx, ep, 0xe3, 0x08);
	device_id(id, sizeof(id), 0xe3);
	if (dev) {
		cxlmi_mock_clear_responses(ep);
		answer(ep, 0x5605, (void *)r6_lost, sizeof(r6_lost));
		rc = fmd_redfish_action_dc_release(ctx, id, id, "0", r6_rel,
						   strlen(r6_rel), &msg, &task);
		json_decref(task);
		task = NULL;
		CHECK(rc == FMD_OP_STARTED, "the release, 5605h lost: %d", rc);
		answer_dc_refresh(ep, 0x08);	/* the host, owed a read */
		t = r6_add(ctx, ep, id, r6_zero_add);
		if (t) {
			r6_drain(ctx, ep, 0x95, NULL, true);
			CHECK(t->state == FMD_TASK_RUNNING && !t->dc->none_record &&
			      strstr(t->message, "ambiguous"),
			      "a zero-Tag record beside a lost release: task %d (%s)",
			      t->state, t->message);
		}
	}
	fmd_ctx_free(ctx);

	/* an add of no Tag is not sent while another add is followed there */
	ctx = new_ctx();
	ep = new_device(ctx);
	dev = hw_dcd(ctx, ep, 0xe4, 0x08);
	device_id(id, sizeof(id), 0xe4);
	if (dev) {
		cxlmi_mock_clear_responses(ep);
		t = r6_add(ctx, ep, id, r6_tag_add);
		if (t) {
			sent = commands_sent(ep);
			rc = fmd_redfish_action_dc_add(ctx, id, id, "0", r6_zero_add,
						       strlen(r6_zero_add), &msg, &task);
			json_decref(task);
			task = NULL;
			CHECK(rc == -EALREADY && commands_sent(ep) == sent,
			      "an add of no Tag beside another add: %d, %u sent", rc,
			      commands_sent(ep) - sent);
		}
	}
	fmd_ctx_free(ctx);
	report("an Add Capacity Response is not taken for an add sent after it",
	       before);
}

/*
 * Follow-up review item 8: the DC event drain and the DC retry reach every
 * DCD. They picked at most 64, with no cursor, so on 65 the same one was
 * left out of every tick: its hosts stayed stale, its event log undrained,
 * and a task on one of its hosts was not read on the tick. 65 hardware DCD
 * MLDs of 2 hosts (the verifier's reproduction, d8-repro.diff).
 */
#define D8_NDEV 65
static void test_d8_dc_device_ceiling(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *eps[D8_NDEV];
	struct fmd_component *devs[D8_NDEV];
	unsigned int sent[D8_NDEV];
	char id[FMD_MAX_ID_LEN];
	struct fmd_task *t;
	int before = failures;

	for (int i = 0; i < D8_NDEV; i++) {
		devs[i] = hw_dcd_mld(ctx, &eps[i], 0xd8000 + i, 2);
		if (!devs[i]) {
			CHECK(0, "device %d not made", i);
			goto out;
		}
	}

	/* every device's host 1 stale: one tick sends to each of them */
	for (int tick = 0; tick < 2; tick++) {
		int touched = 0, missed = -1;

		for (int i = 0; i < D8_NDEV; i++) {
			device_id(id, sizeof(id), 0xd8000 + i);
			fmd_topology_find_ld(&ctx->topology, id, 1)->dc_sync = FMD_DC_SYNC_STALE;
			cxlmi_mock_clear_responses(eps[i]);
			answer_rc(eps[i], 0x5601, CXLMI_RET_RETRY);
			answer_rc(eps[i], 0x5601, CXLMI_RET_RETRY);
			answer_rc(eps[i], 0x5608, CXLMI_RET_UNSUPPORTED);
			sent[i] = commands_sent(eps[i]);
		}
		fmd_dcd_retry_stale(ctx);
		for (int i = 0; i < D8_NDEV; i++) {
			if (commands_sent(eps[i]) != sent[i])
				touched++;
			else
				missed = i;
		}
		CHECK(touched == D8_NDEV, "retry tick %d reached %d of %d stale DCDs "
		      "(device %d missed)", tick, touched, D8_NDEV, missed);
	}

	/* every device's DC event log read on one drain */
	for (int tick = 0; tick < 2; tick++) {
		int touched = 0, rc;

		for (int i = 0; i < D8_NDEV; i++) {
			cxlmi_mock_clear_responses(eps[i]);
			answer_no_events(eps[i], false);
			sent[i] = commands_sent(eps[i]);
		}
		rc = fmd_dcd_poll_events(ctx);
		for (int i = 0; i < D8_NDEV; i++)
			touched += commands_sent(eps[i]) != sent[i];
		CHECK(rc == 0 && touched == D8_NDEV, "drain tick %d read %d of %d DC "
		      "event logs: %d", tick, touched, D8_NDEV, rc);
	}

	/* only device 63 stale: it is read */
	for (int i = 0; i < D8_NDEV; i++) {
		device_id(id, sizeof(id), 0xd8000 + i);
		for (int h = 0; h < 2; h++)
			fmd_topology_find_ld(&ctx->topology, id, h)->dc_sync = FMD_DC_SYNC_OK;
		fmd_memdev_dcd(devs[i])->tags.unsupported = true;
		cxlmi_mock_clear_responses(eps[i]);
	}
	device_id(id, sizeof(id), 0xd8000 + 63);
	fmd_topology_find_ld(&ctx->topology, id, 1)->dc_sync = FMD_DC_SYNC_STALE;
	answer_rc(eps[63], 0x5601, CXLMI_RET_RETRY);
	answer_rc(eps[63], 0x5601, CXLMI_RET_RETRY);
	sent[63] = commands_sent(eps[63]);
	CHECK(fmd_dcd_retry_stale(ctx) != 0 && commands_sent(eps[63]) != sent[63],
	      "the only stale DCD, device 63, was not retried");
	cxlmi_mock_clear_responses(eps[63]);
	fmd_topology_find_ld(&ctx->topology, id, 1)->dc_sync = FMD_DC_SYNC_OK;

	/*
	 * a DC task on host 1 of device 63, the one left out, nothing stale:
	 * that host is read on the tick
	 */
	t = fmd_dc_task_new(ctx, FMD_TASK_DC_ADD);
	CHECK(t, "no task");
	if (t) {
		device_id(id, sizeof(id), 0xd8000 + 63);
		snprintf(t->dc->dev_id, sizeof(t->dc->dev_id), "%s", id);
		t->dc->host_id = 1;
		fmd_dc_task_list(ctx, t);
		answer_rc(eps[63], 0x5601, CXLMI_RET_RETRY);
		answer_rc(eps[63], 0x5601, CXLMI_RET_RETRY);
		sent[63] = commands_sent(eps[63]);
		fmd_dcd_retry_stale(ctx);
		CHECK(commands_sent(eps[63]) != sent[63],
		      "the host of the DC task on device 63 was not read on the tick: %u sent, last %04xh",
		      commands_sent(eps[63]) - sent[63], last_opcode(eps[63]));
	}
out:
	fmd_ctx_free(ctx);
	report("every DCD's hosts are retried and every DC event log drained", before);
}

/*
 * What a head of a Multi-Headed device presents is read from the whole LD
 * Map, and is not known without it (follow-up review item 7). "A head
 * with one LD mapped shall present itself as an SLD and a head with more
 * than one LD mapped shall present itself as an MLD" (CXL r4.0 Section
 * 2.5); "LD Map Length = Min (LD Map List Limit, (Number of LDs - Start LD
 * ID))" (Table 7-61), so a map of more entries than fit a response is read
 * from Start LD ID a page at a time (Table 7-60).
 *
 * Two heads, ports 1 and 2. @mode:
 *  0  250 LDs: LD 0 on port 1, LDs 63, 248 and 249 on port 2. 248 entries
 *     fit 256 bytes, so the map is two pages: head 1 has 3 LDs and
 *     presents an MLD, of which LDs 248 and 249 are only on the second
 *     page. Head 0 presents an SLD. The device is an MH_MLD.
 *  1  the same, the second page failing: neither head's presentation is
 *     known, DeviceClass is left out, and the device is not blamed.
 *  2  4 LDs, LDs 0 and 1 on port 1, LD 2 on port 2, Get Head Info (5501h)
 *     failing: no head's port is known, so no LD is placed, and neither
 *     head's presentation is known; the device is not blamed.
 *  3  4 LDs, all on port 1: head 1 has none, which "A head ... shall have
 *     at least one" does not allow. Not known, and the device is blamed.
 */
static void test_m7_head_presentation(int mode)
{
	static const char *const what[] = {
		"a head's presentation over an LD Map of two pages",
		"a head's presentation with a page of the LD Map unread",
		"a head's presentation with no head's port known",
		"a head with no LD mapped",
	};
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	uint8_t probe[8 + 1] = { 0 }, info[8 + 248] = { 0 };
	uint8_t head_info[4 + 2 * 9] = { 0 };
	int before = failures, nlds = mode < 2 ? 250 : 4, kept = mode < 2 ? 64 : 4;
	char id[FMD_MAX_ID_LEN];
	struct fmd_component *child;
	struct fmd_mhd *mhd;
	json_t *j, *c;
	const char *dc;
	int invalid;

	answer_identify(ep, 0x77 + mode, 0x03);
	probe[0] = nlds;			/* Number of LDs */
	probe[1] = 2;				/* Number of Heads */
	probe[5] = 1;				/* LD Map Length */
	answer(ep, 0x5500, probe, sizeof(probe));

	info[0] = nlds;
	info[1] = 2;
	if (mode < 2) {
		/* LDs 0 to 247: 248 of 250 asked for */
		info[5] = 248;
		memset(info + 8, 0xff, 248);
		info[8 + 0] = 1;		/* LD 0: head 0 */
		info[8 + 63] = 2;		/* LD 63: head 1 */
		answer(ep, 0x5500, info, 8 + 248);
		if (mode == 0) {
			/* LDs 248 and 249, from Start LD ID 248 */
			memset(info + 8, 0, 248);
			info[4] = 248;		/* Start LD ID */
			info[5] = 2;
			info[8 + 0] = 2;
			info[8 + 1] = 2;
			answer(ep, 0x5500, info, 8 + 2);
		} else {
			answer_rc(ep, 0x5500, CXLMI_RET_INTERNAL);
		}
	} else {
		info[5] = 4;
		info[8 + 0] = 1;
		info[8 + 1] = 1;
		info[8 + 2] = mode == 2 ? 2 : 1;
		info[8 + 3] = mode == 2 ? 0xff : 1;
		answer(ep, 0x5500, info, 8 + 4);
	}
	for (int i = 0; i < kept; i++)
		answer_memdev_identify(ep, 4, 4, 0);

	if (mode != 2) {
		head_info[0] = 2;		/* Number of Heads */
		head_info[4 + 0] = 1;		/* head 0: port 1, L0 */
		head_info[4 + 6] = 0x04;
		head_info[4 + 9] = 2;		/* head 1: port 2, L0 */
		head_info[4 + 9 + 6] = 0x04;
		answer(ep, 0x5501, head_info, sizeof(head_info));
	} else {
		answer_rc(ep, 0x5501, CXLMI_RET_INTERNAL);
	}

	fmd_discover(ctx);
	device_id(id, sizeof(id), 0x77 + mode);
	mhd = fmd_topology_find_mhd(&ctx->topology, id);
	CHECK(mhd, "no MHD %s", id);
	if (!mhd)
		goto out;

	CHECK(mhd->ld_map_complete == (mode != 1), "LD Map read whole: %d",
	      mhd->ld_map_complete);
	fmd_for_each_child_type(&mhd->base, child, FMD_COMPONENT_HEAD) {
		struct fmd_head *h = fmd_to_head(child);
		struct fmd_ld *w = fmd_head_whole_ld(h);
		enum fmd_head_type want;

		if (mode == 0)
			want = h->head_id ? FMD_HEAD_MLD : FMD_HEAD_SLD;
		else if (mode == 3)
			want = h->head_id ? FMD_HEAD_UNKNOWN : FMD_HEAD_MLD;
		else
			want = FMD_HEAD_UNKNOWN;
		CHECK(h->presentation == want, "head %d (%d LDs) presents %s",
		      h->head_id, h->ld_count,
		      fmd_head_presentation_name(h->presentation));
		if (mode == 0)
			CHECK(h->ld_count == (h->head_id ? 3 : 1),
			      "head %d: %d LDs", h->head_id, h->ld_count);
		/* the one LD of a head that presents an SLD, and no other */
		if (mode == 0 && h->head_id == 0)
			CHECK(w && w->ld_id == 0, "head 0's LD: %d", w ? w->ld_id : -1);
		else
			CHECK(!w, "head %d (%s) reaches pool LD %d whole",
			      h->head_id,
			      fmd_head_presentation_name(h->presentation), w->ld_id);
	}

	j = fmd_redfish_pcie_device(ctx, id, id);
	c = j ? json_object_get(j, "CXLDevice") : NULL;
	dc = json_string_value(json_object_get(c, "DeviceClass"));
	CHECK(c, "no CXLDevice");
	if (mode == 0 || mode == 3)
		CHECK(dc && !strcmp(dc, "MH_MLD"), "DeviceClass %s",
		      dc ? dc : "(none)");
	else
		CHECK(!dc, "DeviceClass %s with no head's presentation "
		      "known", dc);
	json_decref(j);

	/* the device is blamed only for what it reported */
	invalid = fmd_topology_validate(ctx);
	CHECK(invalid == (mode == 3), "%d rule(s) broken", invalid);
out:
	fmd_ctx_free(ctx);
	report(what[mode], before);
}

/*
 * The FM-owned LD of a head, found on a switch port by the Multi-Headed
 * device's serial number, places on that port the one head that presents
 * an MLD, if there is only one (fmld_route_head()). Two heads, ports 1
 * and 2, and switch port 5 reaching an FM-owned LD, with vPPB 1 of VCS 2
 * bound to port 5, LD 0. @mode:
 *  0  66 LDs, LDs 0 and 1 on head 0, LDs 63 to 65 on head 1, the map read
 *     whole: both heads present an MLD, so neither is placed. Before the
 *     map was read whole, LDs 64 and 65 were not seen, head 1 was taken
 *     for an SLD, and head 0 was placed on port 5: the binding there was
 *     taken for head 0's, and the chunk guard protected head 0's LDs and
 *     not head 1's.
 *  1  the same, the map answered with only its first 64 entries: neither
 *     head's presentation is known, so neither is placed. A Connection
 *     POST to a pool LD of head 0 is refused, and nothing is sent.
 *  2  64 LDs, LDs 0 and 1 on head 0, LD 63 on head 1, read whole: head 0
 *     is the only one that presents an MLD, and is placed on port 5.
 */
static const struct fmd_head *m7_guard_head;

static int m7_conn_head(const struct fmd_conn_view *v, void *arg)
{
	(void)arg;
	if (v->state != FMD_CONN_ABSENT && v->head)
		m7_guard_head = v->head;
	return 0;
}

/*
 * The route through port 5, with no head placed there, is through a port
 * of the switch whose endpoint @sw is, and a chunk of a pool LD is not
 * changed while a vPPB of that switch is bound to the port
 * (cover_ports()). Another switch reached through the same endpoint,
 * along a path, is not that switch: a path that starts at the endpoint
 * with a port does not start at one of its ports. It has no VCS, so taken
 * for the route's switch it would let the chunk be changed.
 */
static void m7_route_switch(struct fmd_ctx *ctx, struct cxlmi_endpoint *sw,
			    struct cxlmi_endpoint *pool, const char *id)
{
	char dom[FMD_MAX_ID_LEN + 16], chunk[FMD_MAX_ID_LEN + 16], body[512];
	unsigned int sent_pool = commands_sent(pool);
	struct fmd_component *comp, *first = NULL;
	json_t *resp = NULL;
	int rc;

	/*
	 * Switches reached along a path from the same endpoint, until one
	 * comes before the endpoint's own where the switches are looked
	 * through, which is in the order of the hash of their IDs
	 */
	for (int i = 0; i < 64; i++) {
		struct fmd_switch *remote;
		char name[32];

		snprintf(name, sizeof(name), "sw_remote%d", i);
		remote = fmd_switch_create(name);
		if (!remote) {
			printf("FAIL  cannot create a switch\n");
			exit(1);
		}
		remote->base.ep = sw;
		remote->path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID,
					  (uint16_t)(0x20 + i) });
		fmd_topology_add(&ctx->topology, &remote->base, NULL);

		first = NULL;
		fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_SWITCH) {
			if (!first)
				first = comp;
		}
		if (first && fmd_path_len(&fmd_to_switch(first)->path))
			break;
	}
	CHECK(first && fmd_path_len(&fmd_to_switch(first)->path),
	      "no switch along a path comes before the endpoint's own");

	snprintf(dom, sizeof(dom), "%s_domain0", id);
	snprintf(chunk, sizeof(chunk), "%s_ld0_chunk", id);
	CHECK(fmd_topology_find_chunk(&ctx->topology, chunk), "no chunk %s",
	      chunk);

	/* VCS 2 vPPB 1 still bound to port 5, LD 0, as the switch reads now */
	answer_vcs(sw, 0, 0, port2, unbound);
	answer_vcs(sw, 2, 1, (const uint8_t[]){ 0x03, 5, 0 }, unbound);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, chunk);
	CHECK(rc == -10 && last_opcode(sw) == 0x5200 &&
	      last_tunnel_is(sw, CXLMI_NO_TUNNEL) &&
	      fmd_topology_find_chunk(&ctx->topology, chunk),
	      "chunk DELETE with port 5 bound and a switch along a path on "
	      "the same endpoint: %d, last %04xh", rc, last_opcode(sw));

	snprintf(body, sizeof(body),
		 "{\"MemoryChunkSizeMiB\": 256, \"InterleaveSets\": [{\"Memory\": "
		 "{\"@odata.id\": \"/redfish/v1/Chassis/%s/Memory/%s_ld0\"}}]}",
		 id, id);
	answer_vcs(sw, 0, 0, port2, unbound);
	answer_vcs(sw, 2, 1, (const uint8_t[]){ 0x03, 5, 0 }, unbound);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body),
					   &resp);
	CHECK(rc == -18 && !resp && last_tunnel_is(sw, CXLMI_NO_TUNNEL),
	      "chunk POST with port 5 bound and a switch along a path on the "
	      "same endpoint: %d", rc);
	json_decref(resp);
	CHECK(commands_sent(pool) == sent_pool, "%u command(s) to the device",
	      commands_sent(pool) - sent_pool);
}

static void test_m7_fmld_head(int mode)
{
	static const char *const what[] = {
		"no head placed with two that present an MLD",
		"no head placed while a head's presentation is not known",
		"the one head that presents an MLD placed on its switch port",
	};
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *pool = new_device(ctx), *sw;
	uint8_t probe[8 + 1] = { 0 }, info[8 + 66] = { 0 };
	uint8_t heads[4 + 2 * 9] = { 0 };
	int before = failures, nlds = mode == 2 ? 64 : 66;
	char id[FMD_MAX_ID_LEN], sw_id[FMD_MAX_ID_LEN];
	const struct fmd_head *placed;
	struct fmd_port *port;
	struct fmd_mhd *mhd;

	answer_identify(pool, 0x14d + mode, 0x03);
	probe[0] = nlds;
	probe[1] = 2;
	probe[5] = 1;
	answer(pool, 0x5500, probe, sizeof(probe));
	info[0] = nlds;
	info[1] = 2;
	info[5] = mode == 1 ? 64 : nlds;	/* 248 asked for */
	memset(info + 8, 0xff, nlds);
	info[8 + 0] = 1;			/* head 0: LDs 0, 1 */
	info[8 + 1] = 1;
	info[8 + 63] = 2;			/* head 1: LD 63 (64, 65) */
	if (mode != 2) {
		info[8 + 64] = 2;
		info[8 + 65] = 2;
	}
	answer(pool, 0x5500, info, 8 + info[5]);
	for (int i = 0; i < 64; i++)
		answer_memdev_identify(pool, 4, 4, 0);
	heads[0] = 2;
	heads[4] = 1;
	heads[4 + 6] = 4;
	heads[4 + 9] = 2;
	heads[4 + 9 + 6] = 4;
	answer(pool, 0x5501, heads, sizeof(heads));
	fmd_discover(ctx);

	/* VCS 2 vPPB 1 bound to port 5, LD 0; port 5's tunnelled Identify */
	sw = new_device(ctx);
	answer_identify(sw, 0x5015 + mode, 0x00);
	answer_switch_ports(sw, 6, 0x00, 0x00);
	answer_vcs(sw, 0, 0, port2, unbound);
	answer_vcs(sw, 2, 1, (const uint8_t[]){ 0x03, 5, 0 }, unbound);
	answer_identify(sw, 0x14d + mode, 0x03);
	fmd_discover(ctx);

	device_id(id, sizeof(id), 0x14d + mode);
	device_id(sw_id, sizeof(sw_id), 0x5015 + mode);
	mhd = fmd_topology_find_mhd(&ctx->topology, id);
	port = fmd_topology_find_port(&ctx->topology, sw_id, 5);
	CHECK(mhd && port, "MHD %p, switch port 5 %p", (void *)mhd, (void *)port);
	if (!mhd || !port)
		goto out;

	placed = port->head;
	if (mode == 2)
		CHECK(placed && placed->head_id == 0, "switch port 5 has head %d",
		      placed ? placed->head_id : -1);
	else
		CHECK(!placed, "head %d placed on switch port 5", placed->head_id);

	/* chunk_user_conn(): a pool LD is held by a Connection of its head */
	if (mode != 2) {
		struct fmd_ld *l0 = fmd_topology_find_ld(&ctx->topology, id, 0);

		m7_guard_head = NULL;
		fmd_topology_rdlock(&ctx->topology);
		fmd_conn_for_each(ctx, m7_conn_head, NULL);
		fmd_topology_rdunlock(&ctx->topology);
		CHECK(!l0 || !m7_guard_head || fmd_ld_head(l0) != m7_guard_head,
		      "the binding on port 5 taken for head %d's",
		      m7_guard_head->head_id);
	}

	if (mode == 0)
		m7_route_switch(ctx, sw, pool, id);

	if (mode == 1) {
		struct fmd_host *host = vcs_host(ctx, sw_id, 2);
		unsigned int sent_sw = commands_sent(sw);
		unsigned int sent_pool = commands_sent(pool);
		json_t *resp = NULL;
		char body[512];
		int rc;

		CHECK(host, "no host of VCS 2");
		if (!host)
			goto out;
		snprintf(body, sizeof(body),
			 "{\"Links\": {\"InitiatorEndpoints\": [{\"@odata.id\": "
			 "\"/redfish/v1/Fabrics/CXL/Endpoints/%s\"}], "
			 "\"TargetEndpoints\": [{\"@odata.id\": "
			 "\"/redfish/v1/Fabrics/CXL/Endpoints/%s_ld0\"}]}}",
			 host->base.id, id);
		rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body),
						 &resp);
		CHECK(rc == -28 && !resp, "POST to a pool LD of a head not known: %d",
		      rc);
		CHECK(commands_sent(sw) == sent_sw && commands_sent(pool) == sent_pool,
		      "%u commands to the switch, %u to the device",
		      commands_sent(sw) - sent_sw, commands_sent(pool) - sent_pool);
		json_decref(resp);
	}
out:
	fmd_ctx_free(ctx);
	report(what[mode], before);
}

/*
 * The chunk guard (cover_ports()) with the switch along a path: two heads
 * that both present an MLD, as in test_m7_fmld_head() mode 0, so the
 * FM-owned LD found on port 1 of a switch reached along a path places
 * neither, and the route kept is the switch's path and then the port. A
 * chunk of a pool LD is not changed while a vPPB of that switch, read
 * along its path, is bound to the port. Another switch, whose own the
 * endpoint is, has a port 1 too and no VCS: the route does not end at a
 * port of it, and taken for the route's switch it would let the chunk be
 * changed.
 */
static void test_cover_remote_switch(void)
{
	static const uint8_t port1_ld0[3] = { 0x03, 1, 0 };
	DEFINE_CXLMI_TUNNEL(to_sw, { CXLMI_TUNNEL_HOP_PBR_PID, 0x20 });
	const struct fmd_path want = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 },
					      { CXLMI_TUNNEL_HOP_PORT, 1 });
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *pool = new_device(ctx), *ep;
	struct fmd_switch *sw = fmd_switch_create("sw_remote");
	struct fmd_switch *own = fmd_switch_create("sw_own");
	struct fmd_port *own_port = fmd_port_create("sw_own_dsp1", 1);
	uint8_t probe[8 + 1] = { 0 }, info[8 + 66] = { 0 };
	uint8_t heads[4 + 2 * 9] = { 0 };
	uint8_t swid[0x49] = { 0 }, ports[4 + 2 * 16] = { 0 };
	char id[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16];
	char chunk[FMD_MAX_ID_LEN + 16], body[512];
	int before = failures, rc;
	unsigned int sent_pool;
	struct fmd_port *port;
	struct fmd_route *rs;
	struct fmd_mhd *mhd;
	json_t *resp = NULL;

	if (!sw || !own || !own_port) {
		printf("FAIL  cannot create a switch\n");
		exit(1);
	}

	/* 66 LDs, LDs 0 and 1 on head 0, LDs 63 to 65 on head 1 */
	answer_identify(pool, 0x3122, 0x03);
	probe[0] = 66;
	probe[1] = 2;
	probe[5] = 1;
	answer(pool, 0x5500, probe, sizeof(probe));
	info[0] = 66;
	info[1] = 2;
	info[5] = 66;
	memset(info + 8, 0xff, 66);
	info[8 + 0] = 1;
	info[8 + 1] = 1;
	info[8 + 63] = 2;
	info[8 + 64] = 2;
	info[8 + 65] = 2;
	answer(pool, 0x5500, info, sizeof(info));
	for (int i = 0; i < 64; i++)
		answer_memdev_identify(pool, 4, 4, 0);
	heads[0] = 2;
	heads[4] = 1;
	heads[4 + 6] = 4;
	heads[4 + 9] = 2;
	heads[4 + 9 + 6] = 4;
	answer(pool, 0x5501, heads, sizeof(heads));
	fmd_discover(ctx);

	/*
	 * The switch along the path: port 0 a USP, port 1 a DSP with an
	 * MLD, and VCS 0, whose vPPB 1 is bound to port 1, LD 0
	 */
	ep = new_device(ctx);
	sw->base.ep = ep;
	sw->path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 });
	fmd_topology_add(&ctx->topology, &sw->base, NULL);
	/* Identify Switch Device (5100h), Table 7-18 */
	swid[0x02] = 2;				/* Number of Physical Ports */
	swid[0x03] = 1;				/* Number of VCSs */
	swid[0x04] = 0x03;			/* Active Port Bitmask */
	swid[0x24] = 0x01;			/* Active VCS Bitmask: 0 */
	put16(swid + 0x44, 3);			/* Total Number of vPPBs */
	put16(swid + 0x46, 2);			/* Number of Bound vPPBs */
	answer(ep, 0x5100, swid, sizeof(swid));
	/* Get Physical Port State (5101h), Table 7-20 */
	ports[0] = 2;				/* Number of Ports */
	port_block(ports + 4 + 0 * 16, 0, 0x04, 0, 0x00, 0x04, 0x0004);
	port_block(ports + 4 + 1 * 16, 1, 0x03, 0x02, 0x05, 0x04, 0x0004);
	ports[4 + 1 * 16 + 0xf] = 1;		/* Supported LD Count: 1 more */
	answer(ep, 0x5101, ports, sizeof(ports));
	answer_vcs(ep, 0, 0, port1_ld0, unbound);
	answer_identify(ep, 0x3122, 0x03);	/* tunnelled to port 1 */
	rc = fmd_switch_rediscover(ctx, sw);
	CHECK(rc == 0, "the switch is not discovered: %d", rc);

	/* the endpoint's own switch: a port 1, and no VCS */
	own->base.ep = ep;
	fmd_topology_add(&ctx->topology, &own->base, NULL);
	own_port->base.ep = ep;
	fmd_topology_add(&ctx->topology, &own_port->base, &own->base);

	device_id(id, sizeof(id), 0x3122);
	mhd = fmd_topology_find_mhd(&ctx->topology, id);
	port = fmd_topology_find_port(&ctx->topology, "sw_remote", 1);
	CHECK(mhd && port, "no MHD %s, or no port 1", id);
	if (!mhd || !port)
		goto out;
	rs = mhd_route_on(mhd, ep);
	CHECK(!port->head && rs && fmd_path_equal(&rs->path, &want) &&
	      sw->num_vcs == 1,
	      "head %d placed on port 1, or no route along the switch's path "
	      "and through the port (%d), or %d VCS(s)",
	      port->head ? port->head->head_id : -1,
	      rs ? fmd_path_equal(&rs->path, &want) : -1, sw->num_vcs);

	snprintf(dom, sizeof(dom), "%s_domain0", id);
	snprintf(chunk, sizeof(chunk), "%s_ld0_chunk", id);
	CHECK(fmd_topology_find_chunk(&ctx->topology, chunk), "no chunk %s",
	      chunk);
	sent_pool = commands_sent(pool);

	/* vPPB 1 still bound to port 1, LD 0, as the switch reads now */
	answer_vcs(ep, 0, 0, port1_ld0, unbound);
	rc = fmd_redfish_delete_memory_chunk(ctx, id, dom, chunk);
	CHECK(rc == -10 && last_opcode(ep) == 0x5200 &&
	      last_tunnel_is(ep, &to_sw) &&
	      fmd_topology_find_chunk(&ctx->topology, chunk),
	      "chunk DELETE with port 1 of the switch along a path bound: %d, "
	      "last %04xh, along the switch's path %d", rc, last_opcode(ep),
	      last_tunnel_is(ep, &to_sw));

	snprintf(body, sizeof(body),
		 "{\"MemoryChunkSizeMiB\": 256, \"InterleaveSets\": [{\"Memory\": "
		 "{\"@odata.id\": \"/redfish/v1/Chassis/%s/Memory/%s_ld0\"}}]}",
		 id, id);
	answer_vcs(ep, 0, 0, port1_ld0, unbound);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body),
					   &resp);
	CHECK(rc == -18 && !resp && last_opcode(ep) == 0x5200 &&
	      last_tunnel_is(ep, &to_sw),
	      "chunk POST with port 1 of the switch along a path bound: %d, "
	      "last %04xh", rc, last_opcode(ep));
	json_decref(resp);
	CHECK(commands_sent(pool) == sent_pool, "%u command(s) to the device",
	      commands_sent(pool) - sent_pool);
out:
	fmd_ctx_free(ctx);
	report("no chunk of an MHD is changed while a switch along a path "
	       "binds a port it was found through", before);
}

/* the build renames main() so that the daemon's own can be linked in */
#undef main

/*
 * Follow-up review item 6 (F6d), decision 13: the operation journal. Each
 * test runs an operation whose response is lost, frees the context (the
 * daemon stops: nothing is ended), and makes a new one on the same state
 * directory and the same device (the restart): the operation is made
 * again under its Id, holds what it held, and ends on what the device
 * shows.
 */
static void journal_tmpdir(char *dir, size_t len)
{
	snprintf(dir, len, "/tmp/cxl-fmd-journal-XXXXXX");
	if (!mkdtemp(dir)) {
		printf("FAIL  cannot make a state directory\n");
		exit(1);
	}
}

static void journal_rmdir(const char *dir)
{
	static const char *const files[] = {
		FMD_JOURNAL_FILE, FMD_JOURNAL_LOCK, "journal.tmp",
	};
	char path[512];

	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
		unlink(path);
	}
	rmdir(dir);
}

static struct fmd_ctx *journal_ctx(const char *dir)
{
	struct fmd_ctx *ctx = new_ctx();
	int rc = fmd_journal_open(ctx, dir);

	CHECK(rc == 0 && ctx->journal, "the journal in %s: %d", dir, rc);
	return ctx;
}

/* what Task @id serves: TaskState, and Oem.Cxl.OperatorDecision or "" */
static bool journal_served(struct fmd_ctx *ctx, const char *id, const char *state,
			   bool decision)
{
	json_t *t = fmd_redfish_task(ctx, id);
	const char *s = json_string_value(json_object_get(t, "TaskState"));
	const char *d = json_string_value(json_object_get(json_object_get(
		json_object_get(t, "Oem"), "Cxl"), "OperatorDecision"));
	bool ok = s && !strcmp(s, state) &&
		  (decision ? d && !strcmp(d, "Required") : !d);

	if (!ok)
		printf("      Task %s: %s, OperatorDecision %s\n", id, s ? s : "(none)",
		       d ? d : "(none)");
	json_decref(t);
	return ok;
}

/*
 * A bind POST whose 5201h response is lost, and a restart. The read of the
 * VCSs at the restart shows vPPB 1 as @at_start: at 01h the task stays
 * Interrupted, a retry is answered with it and sends no 5201h, and the
 * next read settles it; bound, it is settled at once. With no switch at
 * the restart (@at_start NULL) it waits, holding the vPPB, until a DELETE
 * of its monitor.
 */
static void journal_bind(uint64_t serial, const uint8_t *at_start)
{
	char dir[64], sw_id[FMD_MAX_ID_LEN], body[512], cid[FMD_CONN_ID_LEN];
	char tid[FMD_TASK_ID_LEN] = "";
	struct cxlmi_endpoint *ep;
	struct fmd_switch *sw;
	struct fmd_host *host;
	struct fmd_task *task;
	struct fmd_ctx *ctx;
	json_t *resp = NULL;
	unsigned int s0;
	int rc;

	journal_tmpdir(dir, sizeof(dir));
	ctx = journal_ctx(dir);
	ep = new_switch(ctx, serial);
	sw = w1_setup(ctx, ep, serial, sw_id, &host);
	CHECK(sw && host, "no switch or host");
	if (!sw || !host)
		goto out;
	read_vppb1(ctx, ep, sw, unbound);
	w1_post_body(body, sizeof(body), host, sw_id);
	snprintf(cid, sizeof(cid), "%s_vcs2_vppb1_p5_ld1", sw_id);
	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, unbound, unbound);
	}
	answer(ep, 0x5201, (void *)r6_lost, sizeof(r6_lost));
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	task = ctx->tasks;
	CHECK(rc == FMD_OP_STARTED && task && task->state == FMD_TASK_INTERRUPTED &&
	      fmd_journal_open_ops(ctx) == 1,
	      "the bind, 5201h lost: %d, %d records open", rc, fmd_journal_open_ops(ctx));
	json_decref(resp);
	resp = NULL;
	if (!task)
		goto out;
	snprintf(tid, sizeof(tid), "%s", task->id);
	fmd_ctx_free(ctx);

	/* the restart */
	ctx = journal_ctx(dir);
	if (!at_start) {
		fmd_journal_recover(ctx);
		task = fmd_task_find(ctx, tid);
		fmd_tasks_poll(ctx);
		CHECK(task && task->recovered && task->unseen &&
		      task->state == FMD_TASK_INTERRUPTED && ops_count(ctx) == 1 &&
		      fmd_journal_open_ops(ctx) == 1 && fmd_task_cancellable(task) &&
		      journal_served(ctx, tid, "Interrupted", true),
		      "no switch: task %d, %d ops", task ? (int)task->state : -1,
		      ops_count(ctx));
		CHECK(fmd_redfish_task_monitor_delete(ctx, tid) == 204 &&
		      !fmd_task_find(ctx, tid) && !ops_count(ctx) &&
		      !fmd_journal_open_ops(ctx), "no switch: a DELETE of the monitor");
		goto out;
	}
	ep = new_switch(ctx, serial);
	sw = w1_setup(ctx, ep, serial, sw_id, &host);
	if (!sw || !host)
		goto out;
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, at_start, unbound);
	fmd_journal_recover(ctx);
	task = fmd_task_find(ctx, tid);
	if (at_start == vppb_ld1) {
		CHECK(task && task->state == FMD_TASK_COMPLETED && !ops_count(ctx) &&
		      !fmd_journal_open_ops(ctx) && conn_state(ctx, cid) == FMD_CONN_ENABLED &&
		      journal_served(ctx, tid, "Completed", false),
		      "bound at the restart: task %d (%s)", task ? (int)task->state : -1,
		      task ? task->message : "");
		goto out;
	}
	CHECK(task && task->recovered && task->state == FMD_TASK_INTERRUPTED &&
	      ops_count(ctx) == 1 && ctx->binding_ops->lost &&
	      conn_state(ctx, cid) == FMD_CONN_STARTING &&
	      fmd_journal_open_ops(ctx) == 1 &&
	      journal_served(ctx, tid, "Interrupted", true),
	      "at 01h at the restart: task %d, %d ops, Connection %d",
	      task ? (int)task->state : -1, ops_count(ctx), conn_state(ctx, cid));
	if (!task)
		goto out;
	/* a retry: the same task, no 5201h */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_busy, unbound);
	answer_rc(ep, 0x5201, CXLMI_RET_INPUT);
	s0 = commands_sent(ep);
	rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
	CHECK(rc == FMD_OP_STARTED && commands_sent(ep) - s0 == 2 &&
	      last_opcode(ep) == 0x5200 && resp &&
	      !strcmp(json_string_value(json_object_get(resp, "Id")), tid),
	      "a retry after the restart: %d, %u sent, last %04xh", rc,
	      commands_sent(ep) - s0, last_opcode(ep));
	json_decref(resp);
	resp = NULL;
	cxlmi_mock_clear_responses(ep);
	/* the read that settles it */
	read_vppb1(ctx, ep, sw, vppb_ld1);
	CHECK(task->state == FMD_TASK_COMPLETED && !ops_count(ctx) &&
	      !fmd_journal_open_ops(ctx) && journal_served(ctx, tid, "Completed", false),
	      "read bound: task %d (%s)", task->state, task->message);
out:
	json_decref(resp);
	fmd_ctx_free(ctx);
	journal_rmdir(dir);
}

/* an unbind (DELETE) whose 5202h response is lost, and a restart */
static void journal_unbind(uint64_t serial)
{
	char dir[64], sw_id[FMD_MAX_ID_LEN], cid[FMD_CONN_ID_LEN];
	char tid[FMD_TASK_ID_LEN] = "";
	struct cxlmi_endpoint *ep;
	struct fmd_switch *sw;
	struct fmd_host *host;
	struct fmd_task *task;
	struct fmd_ctx *ctx;
	json_t *resp = NULL;
	unsigned int s0;
	int rc;

	journal_tmpdir(dir, sizeof(dir));
	ctx = journal_ctx(dir);
	ep = new_switch(ctx, serial);
	sw = w1_setup(ctx, ep, serial, sw_id, &host);
	if (!sw)
		goto out;
	read_vppb1(ctx, ep, sw, vppb_ld1);
	snprintf(cid, sizeof(cid), "%s_vcs2_vppb1_p5_ld1", sw_id);
	for (int i = 0; i < 2; i++) {
		answer_vcs(ep, 0, 0, port2, unbound);
		answer_vcs(ep, 2, 1, vppb_ld1, unbound);
	}
	answer(ep, 0x5202, (void *)r6_lost, sizeof(r6_lost));
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	task = ctx->tasks;
	CHECK(rc == FMD_OP_STARTED && task && task->kind == FMD_TASK_UNBIND &&
	      fmd_journal_open_ops(ctx) == 1, "the unbind, 5202h lost: %d", rc);
	json_decref(resp);
	resp = NULL;
	if (!task)
		goto out;
	snprintf(tid, sizeof(tid), "%s", task->id);
	fmd_ctx_free(ctx);

	ctx = journal_ctx(dir);
	ep = new_switch(ctx, serial);
	sw = w1_setup(ctx, ep, serial, sw_id, &host);
	if (!sw)
		goto out;
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_busy, unbound);
	fmd_journal_recover(ctx);
	task = fmd_task_find(ctx, tid);
	CHECK(task && task->kind == FMD_TASK_UNBIND && task->recovered &&
	      task->state == FMD_TASK_INTERRUPTED && ops_count(ctx) == 1 &&
	      conn_state(ctx, cid) == FMD_CONN_UPDATING &&
	      journal_served(ctx, tid, "Interrupted", true),
	      "the unbind at the restart: task %d, Connection %d",
	      task ? (int)task->state : -1, conn_state(ctx, cid));
	if (!task)
		goto out;
	/* a retry: 503, no 5202h */
	answer_vcs(ep, 0, 0, port2, unbound);
	answer_vcs(ep, 2, 1, vppb_busy, unbound);
	answer_rc(ep, 0x5202, CXLMI_RET_SUCCESS);
	s0 = commands_sent(ep);
	rc = fmd_redfish_delete_connection(ctx, "CXL", cid, &resp);
	CHECK(rc == -3 && commands_sent(ep) - s0 == 2 && last_opcode(ep) == 0x5200,
	      "a DELETE after the restart: %d, %u sent", rc, commands_sent(ep) - s0);
	json_decref(resp);
	resp = NULL;
	cxlmi_mock_clear_responses(ep);
	read_vppb1(ctx, ep, sw, unbound);
	CHECK(task->state == FMD_TASK_COMPLETED && !ops_count(ctx) &&
	      conn_state(ctx, cid) < 0 && !fmd_journal_open_ops(ctx),
	      "read unbound: task %d (%s)", task->state, task->message);
out:
	json_decref(resp);
	fmd_ctx_free(ctx);
	journal_rmdir(dir);
}

/*
 * A Set LD Allocations (chunk POST on LD 0) whose response is lost and
 * cannot be read back, and a restart: LD 0 is read at once (@read), and
 * the record ends; or that read fails, and LD 0 is fenced, its record open,
 * until a read of it.
 */
static void journal_ld_alloc(uint64_t serial, bool read)
{
	static const char post[] = "{\"MemoryChunkSizeMiB\": 256, \"InterleaveSets\": "
		"[{\"Memory\": {\"@odata.id\": \"/redfish/v1/Chassis/%s/Memory/%s_ld%d\"}}]}";
	char dir[64], id[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16], body[512];
	struct cxlmi_endpoint *ep;
	struct fmd_ld *ld0, *ld1;
	struct fmd_ctx *ctx;
	json_t *resp = NULL;
	unsigned int s0;
	int rc;

	journal_tmpdir(dir, sizeof(dir));
	ctx = journal_ctx(dir);
	ep = new_mld_sized(ctx, serial, 2, 0, 4, 10ULL << 30);
	fmd_discover(ctx);
	device_id(id, sizeof(id), serial);
	snprintf(dom, sizeof(dom), "%s_domain0", id);
	snprintf(body, sizeof(body), post, id, id, 0);
	ld0 = fmd_topology_find_ld(&ctx->topology, id, 0);
	if (!ld0) {
		CHECK(0, "no LD 0");
		goto out;
	}
	answer_get_ld(ep, 0, 4);
	answer_rc(ep, 0x5402, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x5401, CXLMI_RET_INTERNAL);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == -14 && ld0->alloc_unknown && fmd_journal_open_ops(ctx) == 1,
	      "5402h lost: %d, %d records open", rc, fmd_journal_open_ops(ctx));
	json_decref(resp);
	resp = NULL;
	fmd_ctx_free(ctx);

	ctx = journal_ctx(dir);
	ep = new_mld_sized(ctx, serial, 2, 0, 4, 10ULL << 30);
	fmd_discover(ctx);
	cxlmi_mock_clear_responses(ep);
	ld0 = fmd_topology_find_ld(&ctx->topology, id, 0);
	ld1 = fmd_topology_find_ld(&ctx->topology, id, 1);
	if (!ld0 || !ld1)
		goto out;
	CHECK(!ld0->alloc_unknown, "LD 0 not known after discovery");
	if (read)
		answer_get_ld(ep, 0, 5);
	else
		answer_rc(ep, 0x5401, CXLMI_RET_INTERNAL);
	fmd_journal_recover(ctx);
	if (read) {
		CHECK(!ld0->alloc_unknown && ld0->memory_size == 5ULL << 28 &&
		      !fmd_journal_open_ops(ctx) && last_opcode(ep) == 0x5401,
		      "read at the restart: unknown %d, %" PRIu64 " MiB, %d open",
		      ld0->alloc_unknown, ld0->memory_size >> 20,
		      fmd_journal_open_ops(ctx));
		goto out;
	}
	CHECK(ld0->alloc_unknown && ld0->journal_id[0] && fmd_journal_open_ops(ctx) == 1,
	      "not read at the restart: unknown %d, %d open", ld0->alloc_unknown,
	      fmd_journal_open_ops(ctx));
	/* a POST on LD 1 reads LD 0 first, and sends nothing while it cannot */
	snprintf(body, sizeof(body), post, id, id, 1);
	answer_rc(ep, 0x5401, CXLMI_RET_INTERNAL);
	s0 = commands_sent(ep);
	rc = fmd_redfish_post_memory_chunk(ctx, id, dom, body, strlen(body), &resp);
	CHECK(rc == -5 && commands_sent(ep) - s0 == 1 && ld0->alloc_unknown,
	      "a POST on LD 1 while LD 0 is not known: %d, %u sent", rc,
	      commands_sent(ep) - s0);
	json_decref(resp);
	resp = NULL;
	answer_get_ld(ep, 0, 4);
	rc = fmd_ld_alloc_refresh_ld(ctx, fmd_topology_find(&ctx->topology, id), ld0);
	CHECK(rc == 0 && !ld0->alloc_unknown && !ld0->journal_id[0] &&
	      !fmd_journal_open_ops(ctx), "LD 0 read: %d, %d open", rc,
	      fmd_journal_open_ops(ctx));
out:
	json_decref(resp);
	fmd_ctx_free(ctx);
	journal_rmdir(dir);
}

/*
 * A Volatile SLD chunk POST whose Set Partition Info response is lost and
 * cannot be read back, and a restart. The read of the partition then shows
 * Next Volatile @next (units of 256 MB; 20 is what the POST asked for), or
 * fails (@next 0): the chunk is made again, staged, under its Id, if the
 * device has it staged, and not otherwise; while the read fails, the SLD
 * is fenced.
 */
static void journal_sld_post(uint64_t serial, uint64_t next)
{
	char dir[64], id[FMD_MAX_ID_LEN], dom[FMD_MAX_ID_LEN + 16], a[64], b[64];
	struct cxlmi_endpoint *ep;
	struct fmd_mem_chunk *ca;
	struct fmd_component *c;
	struct fmd_sld *sld;
	struct fmd_ctx *ctx;
	unsigned int s0;
	int rc;

	journal_tmpdir(dir, sizeof(dir));
	ctx = journal_ctx(dir);
	sld = sld_partitionable(ctx, &ep, serial, id, dom);
	if (!sld) {
		CHECK(0, "no SLD");
		goto out;
	}
	answer_4101_lost(ep);
	answer_rc(ep, 0x4100, CXLMI_RET_INTERNAL);
	rc = sld_vol_post(ctx, id, dom, a, sizeof(a));
	c = fmd_first_child_type(&fmd_topology_find_domain(&ctx->topology, dom)->base,
				 FMD_COMPONENT_CHUNK);
	CHECK(rc == -19 && c && sld->partition_unknown && fmd_journal_open_ops(ctx) == 1,
	      "4101h lost: %d, %d open", rc, fmd_journal_open_ops(ctx));
	if (!c)
		goto out;
	snprintf(a, sizeof(a), "%s", c->id);
	fmd_ctx_free(ctx);

	ctx = journal_ctx(dir);
	sld = sld_partitionable(ctx, &ep, serial, id, dom);
	if (!sld)
		goto out;
	if (next)
		answer_partition(ep, 16, 48, next, 64 - next);
	else
		answer_rc(ep, 0x4100, CXLMI_RET_INTERNAL);
	fmd_journal_recover(ctx);
	ca = fmd_topology_find_chunk(&ctx->topology, a);
	if (next == 20) {
		CHECK(ca && ca->staged && ca->staged_vmem == 20 && !sld->partition_unknown &&
		      !fmd_journal_open_ops(ctx) && domain_chunks(ctx, dom) == 1,
		      "staged at the restart: chunk %s, %d open", ca ? "made" : "not made",
		      fmd_journal_open_ops(ctx));
	} else if (next) {
		CHECK(!ca && !sld->partition_unknown && !fmd_journal_open_ops(ctx) &&
		      domain_chunks(ctx, dom) == 0,
		      "not staged at the restart: chunk %s, %d open",
		      ca ? "made" : "not made", fmd_journal_open_ops(ctx));
	} else {
		CHECK(!ca && sld->partition_unknown && fmd_journal_open_ops(ctx) == 1,
		      "not read at the restart: unknown %d, %d open",
		      sld->partition_unknown, fmd_journal_open_ops(ctx));
		/* nothing that changes the partition is sent until it is read */
		answer_rc(ep, 0x4100, CXLMI_RET_INTERNAL);
		s0 = commands_sent(ep);
		rc = sld_vol_post(ctx, id, dom, b, sizeof(b));
		CHECK(rc == -5 && commands_sent(ep) - s0 == 1 && last_opcode(ep) == 0x4100,
		      "a POST while not known: %d, %u sent", rc, commands_sent(ep) - s0);
		answer_partition(ep, 16, 48, 20, 44);
		rc = fmd_sld_partition_refresh(ctx, sld);
		ca = fmd_topology_find_chunk(&ctx->topology, a);
		CHECK(rc == 0 && ca && ca->staged && !fmd_journal_open_ops(ctx),
		      "read later: %d, chunk %s", rc, ca ? "made" : "not made");
	}
out:
	fmd_ctx_free(ctx);
	journal_rmdir(dir);
}

/*
 * A DC add whose 5604h response is lost, and a restart: its task, under its
 * Id, holds the host and Tag, and ends on what the host shows (@how 0: the
 * capacity listed; 1: three reads that show nothing; 2: the device not
 * found at the restart, and a DELETE of the monitor).
 */
static void journal_dc_add(uint64_t serial, int how)
{
	struct dc_ext with_bb[2] = {
		{ 1ULL << 30, 1ULL << 28, dc_tag, 0 },
		{ (1ULL << 30) + (1ULL << 28), 1ULL << 28, r6_tag_bb, 0 },
	};
	char dir[64], id[FMD_MAX_ID_LEN], tid[FMD_TASK_ID_LEN] = "";
	struct cxlmi_endpoint *ep;
	struct fmd_task *t;
	struct fmd_ctx *ctx;
	const char *msg = NULL;
	json_t *task = NULL;
	unsigned int s0;
	int rc;

	journal_tmpdir(dir, sizeof(dir));
	ctx = journal_ctx(dir);
	ep = new_device(ctx);
	device_id(id, sizeof(id), serial);
	t = hw_dcd(ctx, ep, serial, 0x08) ? r6_lost_add(ctx, ep, id) : NULL;
	CHECK(t && fmd_journal_open_ops(ctx) == 1, "the add: %d open",
	      fmd_journal_open_ops(ctx));
	if (!t)
		goto out;
	snprintf(tid, sizeof(tid), "%s", t->id);
	fmd_ctx_free(ctx);

	ctx = journal_ctx(dir);
	ep = new_device(ctx);
	if (how == 2) {
		fmd_journal_recover(ctx);
		t = fmd_task_find(ctx, tid);
		fmd_dc_tasks_poll(ctx);
		CHECK(t && t->recovered && t->unseen && t->state == FMD_TASK_RUNNING &&
		      fmd_journal_open_ops(ctx) == 1 &&
		      journal_served(ctx, tid, "Interrupted", true),
		      "no device: task %d", t ? (int)t->state : -1);
		CHECK(fmd_redfish_task_monitor_delete(ctx, tid) == 204 &&
		      !fmd_journal_open_ops(ctx), "no device: a DELETE of the monitor");
		goto out;
	}
	if (!hw_dcd(ctx, ep, serial, 0x08))
		goto out;
	fmd_journal_recover(ctx);
	t = fmd_task_find(ctx, tid);
	CHECK(t && t->recovered && t->state == FMD_TASK_RUNNING && t->dc->unknown_send &&
	      t->kind == FMD_TASK_DC_ADD && t->dc->n_base == 1 &&
	      fmd_journal_open_ops(ctx) == 1 &&
	      journal_served(ctx, tid, "Interrupted", true),
	      "the add at the restart: task %d", t ? (int)t->state : -1);
	if (!t)
		goto out;
	/* the same add again: refused, nothing sent */
	answer_dc_refresh(ep, 0x08);
	answer_rc(ep, 0x5604, CXLMI_RET_SUCCESS);
	answer_dc_refresh(ep, 0x08);
	s0 = commands_sent(ep);
	rc = fmd_redfish_action_dc_add(ctx, id, id, "0", r6_tag_add, strlen(r6_tag_add),
				       &msg, &task);
	CHECK(rc == -EALREADY && commands_sent(ep) == s0,
	      "the add again after the restart: %d, %u sent", rc, commands_sent(ep) - s0);
	json_decref(task);
	task = NULL;
	cxlmi_mock_clear_responses(ep);
	if (how == 0) {
		answer_dcd_host_nt(ep, 3, with_bb, 2);
		answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
		fmd_dcd_retry_stale(ctx);
		CHECK(t->state == FMD_TASK_COMPLETED && !fmd_journal_open_ops(ctx) &&
		      journal_served(ctx, tid, "Completed", false),
		      "the capacity listed: task %d (%s)", t->state, t->message);
	} else {
		for (int i = 0; i < 3; i++) {
			answer_dc_refresh(ep, 0x08);
			fmd_dcd_retry_stale(ctx);
		}
		CHECK(t->state == FMD_TASK_EXCEPTION && !fmd_journal_open_ops(ctx),
		      "three quiet reads: task %d (%s)", t->state, t->message);
	}
out:
	json_decref(task);
	fmd_ctx_free(ctx);
	journal_rmdir(dir);
}

/* a MemoryExtent DELETE (a release) whose 5605h response is lost, and a restart */
static void journal_dc_release(uint64_t serial)
{
	char dir[64], id[FMD_MAX_ID_LEN], tid[FMD_TASK_ID_LEN] = "";
	struct cxlmi_endpoint *ep;
	struct fmd_task *t;
	struct fmd_ctx *ctx;
	const char *msg = NULL;
	json_t *task = NULL;
	unsigned int s0;
	int rc;

	journal_tmpdir(dir, sizeof(dir));
	ctx = journal_ctx(dir);
	ep = new_device(ctx);
	device_id(id, sizeof(id), serial);
	if (!hw_dcd(ctx, ep, serial, 0x08))
		goto out;
	cxlmi_mock_clear_responses(ep);
	answer(ep, 0x5605, (void *)r6_lost, sizeof(r6_lost));
	rc = fmd_redfish_delete_dc_memory_extent(ctx, id, id, "ext_0_40000000", &msg, &task);
	CHECK(rc == FMD_OP_STARTED && ctx->tasks && fmd_journal_open_ops(ctx) == 1,
	      "the DELETE, 5605h lost: %d", rc);
	json_decref(task);
	task = NULL;
	if (rc != FMD_OP_STARTED)
		goto out;
	snprintf(tid, sizeof(tid), "%s", ctx->tasks->id);
	fmd_ctx_free(ctx);

	ctx = journal_ctx(dir);
	ep = new_device(ctx);
	if (!hw_dcd(ctx, ep, serial, 0x08))
		goto out;
	fmd_journal_recover(ctx);
	t = fmd_task_find(ctx, tid);
	CHECK(t && t->recovered && t->kind == FMD_TASK_DC_RELEASE &&
	      t->state == FMD_TASK_RUNNING && t->dc->ext_id[0] &&
	      journal_served(ctx, tid, "Interrupted", true),
	      "the release at the restart: task %d", t ? (int)t->state : -1);
	if (!t)
		goto out;
	s0 = commands_sent(ep);
	rc = fmd_redfish_delete_dc_memory_extent(ctx, id, id, "ext_0_40000000", &msg, &task);
	CHECK(rc == -EALREADY && commands_sent(ep) == s0,
	      "the DELETE again after the restart: %d", rc);
	json_decref(task);
	task = NULL;
	cxlmi_mock_clear_responses(ep);
	answer_dcd_host_nt(ep, 3, NULL, 0);
	answer_rc(ep, 0x5608, CXLMI_RET_UNSUPPORTED);
	fmd_dcd_retry_stale(ctx);
	CHECK(t->state == FMD_TASK_COMPLETED && !fmd_journal_open_ops(ctx),
	      "the extent gone: task %d (%s)", t->state, t->message);
out:
	json_decref(task);
	fmd_ctx_free(ctx);
	journal_rmdir(dir);
}

static void test_journal_restart(void)
{
	int before = failures;

	journal_bind(0x5fa0, vppb_busy);
	journal_bind(0x5fa1, vppb_ld1);
	journal_bind(0x5fa2, NULL);
	journal_unbind(0x5fa3);
	journal_ld_alloc(0xfa4, true);
	journal_ld_alloc(0xfa5, false);
	journal_sld_post(0x5fa6, 20);
	journal_sld_post(0x5fa7, 16);
	journal_sld_post(0x5fa8, 0);
	journal_dc_add(0xfa9, 0);
	journal_dc_add(0xfaa, 1);
	journal_dc_add(0xfab, 2);
	journal_dc_release(0xfac);
	report("an operation under way is made again after a restart", before);
}

/* the journal's file in @dir, as @text */
static void journal_write(const char *dir, const char *text)
{
	char path[512];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, FMD_JOURNAL_FILE);
	f = fopen(path, "w");
	if (f) {
		fputs(text, f);
		fclose(f);
	}
}

static long journal_size(const char *dir, char *text, size_t len)
{
	char path[512];
	long n = -1;
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, FMD_JOURNAL_FILE);
	f = fopen(path, "r");
	if (f) {
		n = (long)fread(text, 1, len - 1, f);
		text[n > 0 ? n : 0] = '\0';
		fseek(f, 0, SEEK_END);
		n = ftell(f);
		fclose(f);
	}
	return n;
}

/* @text as the FM UUID file of @dir, or no such file if NULL */
static void fm_uuid_write(const char *dir, const char *text)
{
	char path[512];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, FMD_FM_UUID_FILE);
	unlink(path);
	if (!text)
		return;
	f = fopen(path, "w");
	if (f) {
		fputs(text, f);
		fclose(f);
	}
}

/* the FM UUID file of @dir into @text; its size, -1 if there is none */
static long fm_uuid_read(const char *dir, char *text, size_t len, mode_t *mode)
{
	char path[512];
	struct stat st;
	long n = -1;
	FILE *f;

	text[0] = '\0';
	snprintf(path, sizeof(path), "%s/%s", dir, FMD_FM_UUID_FILE);
	f = fopen(path, "r");
	if (f) {
		n = (long)fread(text, 1, len - 1, f);
		text[n > 0 ? n : 0] = '\0';
		fclose(f);
		if (mode && !stat(path, &st))
			*mode = st.st_mode & 07777;
	}
	return n;
}

static bool fm_uuid_tmp_left(const char *dir)
{
	char path[512];

	snprintf(path, sizeof(path), "%s/%s.tmp", dir, FMD_FM_UUID_FILE);
	return !access(path, F_OK);
}

static void fm_uuid_rmdir(const char *dir)
{
	char path[512];

	fm_uuid_write(dir, NULL);
	snprintf(path, sizeof(path), "%s/%s.tmp", dir, FMD_FM_UUID_FILE);
	unlink(path);
	journal_rmdir(dir);
}

static int j_sync_fails(int fd);

/*
 * The FM UUID (design section 2.2). A PBR component keeps the UUID of the
 * FM registered as its primary (CXL r4.0 Table 8-303 Identify PBR
 * Component: Primary FM UUID at 04h, 10h bytes; Table 8-304 Claim
 * Ownership: UUID at 3h, 10h bytes), and Table 8-304 has Operations
 * 00h-03h, none of which gives a registration up: so cxl-fmd draws one
 * UUID, once, and keeps it in the state directory. The file and its format
 * are cxl-fmd's; a UUID is "as defined in the IETF RFC 4122 Specification"
 * (CXL r4.0 Terminology).
 */
static void test_fm_identity(void)
{
	static const uint8_t known[16] = {
		0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
		0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff,
	};
	static const uint8_t zero[16];
	static const struct {
		const char *what, *text;
	} bad[] = {
		{ "an empty file", "" },
		{ "a line cut short", "00112233-4455-6677-8899-aabbccddeef\n" },
		{ "a character too many", "00112233-4455-6677-8899-aabbccddeeff0\n" },
		{ "no hyphens", "00112233445566778899aabbccddeeff\n" },
		{ "a hyphen out of place", "0011223-34455-6677-8899-aabbccddeeff\n" },
		{ "not hex", "00112233-4455-6677-8899-aabbccddeefg\n" },
		{ "a sign for a digit", "+0112233-4455-6677-8899-aabbccddeeff\n" },
		{ "braces", "{00112233-4455-6677-8899-aabbccddeeff}\n" },
		{ "a leading space", " 00112233-4455-6677-8899-aabbccddeeff\n" },
		{ "a second line", "00112233-4455-6677-8899-aabbccddeeff\n"
				   "00112233-4455-6677-8899-aabbccddeeff\n" },
		{ "an empty second line", "00112233-4455-6677-8899-aabbccddeeff\n\n" },
		{ "the nil UUID", "00000000-0000-0000-0000-000000000000\n" },
	};
	char dir[64], text[128], again[128], str[FMD_UUID_STR_LEN];
	uint8_t first[16];
	struct fmd_ctx *ctx;
	int before = failures, rc;
	mode_t mode = 0;
	long size;

	/* the defaults: nothing is managed, and no PID is this FM's */
	ctx = new_ctx();
	CHECK(!ctx->config.pbr_manage && ctx->config.fm_pid == FMD_PID_NONE &&
	      ctx->config.pid_first == 0x001 && ctx->config.pid_last == 0xffe &&
	      ctx->config.pbr_probe && !ctx->pbr.fm_uuid_valid,
	      "the defaults: manage %d, FM PID %03xh, PIDs %03xh-%03xh, probe %d",
	      ctx->config.pbr_manage, ctx->config.fm_pid, ctx->config.pid_first,
	      ctx->config.pid_last, ctx->config.pbr_probe);

	/* no file, and none asked for: no identity, and nothing is written */
	journal_tmpdir(dir, sizeof(dir));
	rc = fmd_fm_identity_load(ctx, dir, false);
	CHECK(rc == 0 && !ctx->pbr.fm_uuid_valid &&
	      fm_uuid_read(dir, text, sizeof(text), NULL) < 0 && !fm_uuid_tmp_left(dir),
	      "no file, not made: %d, valid %d", rc, ctx->pbr.fm_uuid_valid);

	/* a directory that is not there */
	rc = fmd_fm_identity_load(ctx, "/nonexistent/cxl-fmd", true);
	CHECK(rc == -ENOENT && !ctx->pbr.fm_uuid_valid, "no directory: %d", rc);

	/* the record that cannot be synced is no identity, and leaves no file */
	fmd_journal_sync = j_sync_fails;
	rc = fmd_fm_identity_load(ctx, dir, true);
	fmd_journal_sync = fdatasync;
	CHECK(rc == -EIO && !ctx->pbr.fm_uuid_valid &&
	      fm_uuid_read(dir, text, sizeof(text), NULL) < 0 && !fm_uuid_tmp_left(dir),
	      "a sync that fails: %d, valid %d, file \"%s\"", rc,
	      ctx->pbr.fm_uuid_valid, text);

	/*
	 * Made: a version 4 UUID (RFC 4122 Section 4.4: the version in the
	 * four most significant bits of octet 6, the variant 10b in the two
	 * most significant of octet 8), one line of 36 characters, mode 0600
	 */
	rc = fmd_fm_identity_load(ctx, dir, true);
	size = fm_uuid_read(dir, text, sizeof(text), &mode);
	fmd_uuid_format(ctx->pbr.fm_uuid, str, sizeof(str));
	CHECK(rc == 0 && ctx->pbr.fm_uuid_valid && size == 37 && text[36] == '\n' &&
	      strlen(str) == 36 && !strncmp(text, str, 36) && mode == 0600 &&
	      !fm_uuid_tmp_left(dir),
	      "made: %d, valid %d, %ld bytes, mode %o, \"%s\" for %s", rc,
	      ctx->pbr.fm_uuid_valid, size, (unsigned int)mode, text, str);
	CHECK((ctx->pbr.fm_uuid[6] & 0xf0) == 0x40 &&
	      (ctx->pbr.fm_uuid[8] & 0xc0) == 0x80 && text[14] == '4' &&
	      strchr("89ab", text[19]) && text[8] == '-' && text[13] == '-' &&
	      text[18] == '-' && text[23] == '-' &&
	      memcmp(ctx->pbr.fm_uuid, zero, 16),
	      "a version 4 UUID: %s", str);
	memcpy(first, ctx->pbr.fm_uuid, sizeof(first));
	fmd_ctx_free(ctx);

	/* a restart reads it, whether it would have made one or not */
	for (int create = 0; create < 2; create++) {
		ctx = new_ctx();
		rc = fmd_fm_identity_load(ctx, dir, create);
		size = fm_uuid_read(dir, again, sizeof(again), NULL);
		CHECK(rc == 0 && ctx->pbr.fm_uuid_valid &&
		      !memcmp(ctx->pbr.fm_uuid, first, 16) && size == 37 &&
		      !strcmp(again, text) && !fm_uuid_tmp_left(dir),
		      "read again (create %d): %d, valid %d, \"%s\"", create, rc,
		      ctx->pbr.fm_uuid_valid, again);
		fmd_ctx_free(ctx);
	}

	/* two draws differ */
	fm_uuid_write(dir, NULL);
	ctx = new_ctx();
	rc = fmd_fm_identity_load(ctx, dir, true);
	CHECK(rc == 0 && ctx->pbr.fm_uuid_valid && memcmp(ctx->pbr.fm_uuid, first, 16),
	      "another draw: %d", rc);
	fmd_ctx_free(ctx);

	/*
	 * The octets are in the order of the text (RFC 4122 Section 4.1.2:
	 * "each field encoded with the Most Significant Byte first"); either
	 * case is read, and so is a file with no newline at its end
	 */
	for (int i = 0; i < 3; i++) {
		static const char *const good[] = {
			"00112233-4455-6677-8899-aabbccddeeff\n",
			"00112233-4455-6677-8899-AABBCCDDEEFF\n",
			"00112233-4455-6677-8899-aabbccddeeff",
		};

		fm_uuid_write(dir, good[i]);
		ctx = new_ctx();
		rc = fmd_fm_identity_load(ctx, dir, i == 1);
		fmd_uuid_format(ctx->pbr.fm_uuid, str, sizeof(str));
		fm_uuid_read(dir, again, sizeof(again), NULL);
		CHECK(rc == 0 && ctx->pbr.fm_uuid_valid &&
		      !memcmp(ctx->pbr.fm_uuid, known, 16) &&
		      !strcmp(str, "00112233-4455-6677-8899-aabbccddeeff") &&
		      !strcmp(again, good[i]),
		      "a UUID written by hand (%d): %d, %s", i, rc, str);
		fmd_ctx_free(ctx);
	}

	/*
	 * A file that does not hold one UUID stops the start, and is left as
	 * it is, with the option that would make one too: a new UUID in its
	 * place would leave the switches of the old one to no FM
	 */
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		for (int create = 0; create < 2; create++) {
			fm_uuid_write(dir, bad[i].text);
			ctx = new_ctx();
			rc = fmd_fm_identity_load(ctx, dir, create);
			fm_uuid_read(dir, again, sizeof(again), NULL);
			CHECK(rc == -EPROTO && !ctx->pbr.fm_uuid_valid &&
			      !memcmp(ctx->pbr.fm_uuid, zero, 16) &&
			      !strcmp(again, bad[i].text) && !fm_uuid_tmp_left(dir),
			      "%s (create %d): %d, valid %d, left as \"%s\"",
			      bad[i].what, create, rc, ctx->pbr.fm_uuid_valid, again);
			fmd_ctx_free(ctx);
		}
	}

	/* a file that cannot be read is not taken for no file */
	if (geteuid()) {
		char path[512];

		fm_uuid_write(dir, "00112233-4455-6677-8899-aabbccddeeff\n");
		snprintf(path, sizeof(path), "%s/%s", dir, FMD_FM_UUID_FILE);
		chmod(path, 0);
		ctx = new_ctx();
		rc = fmd_fm_identity_load(ctx, dir, true);
		chmod(path, 0600);
		fm_uuid_read(dir, again, sizeof(again), NULL);
		CHECK(rc == -EACCES && !ctx->pbr.fm_uuid_valid &&
		      !strcmp(again, "00112233-4455-6677-8899-aabbccddeeff\n"),
		      "a file that cannot be read: %d, \"%s\"", rc, again);
		fmd_ctx_free(ctx);
	}

	fm_uuid_rmdir(dir);
	report("the FM UUID is drawn once, kept in the state directory, read at "
	       "each start, and never replaced", before);
}

#define J_OP(id) "{\"t\":\"op\",\"id\":\"" id "\",\"kind\":\"ld_alloc\"," \
	"\"dev\":{\"type\":\"mld\",\"serial\":\"0x0\",\"id\":\"none\"}," \
	"\"scope\":{\"ld\":0}}\n"

static int j_sync_calls;

static int j_sync_fails(int fd)
{
	(void)fd;
	j_sync_calls++;
	errno = EIO;
	return -1;
}

static int j_sync_counts(int fd)
{
	(void)fd;
	j_sync_calls++;
	return 0;
}

static void test_journal_file(void)
{
	char dir[64], text[8192], id[FMD_TASK_ID_LEN];
	struct fmd_ctx *ctx, *other;
	struct fmd_mld *mld;
	struct fmd_ld *ld;
	bool grew = false, synced = true;
	int before = failures, rc;
	long size;

	/* a last line cut short by a crash is cut off; the rest is read */
	journal_tmpdir(dir, sizeof(dir));
	journal_write(dir, "{\"t\":\"boot\",\"v\":1}\n" J_OP("aa-1") J_OP("aa-2")
		      "{\"t\":\"end\",\"id\":\"aa-2\"}\n{\"t\":\"op\",\"id\":\"aa-3\",\"ki");
	ctx = new_ctx();
	rc = fmd_journal_open(ctx, dir);
	size = journal_size(dir, text, sizeof(text));
	CHECK(rc == 0 && fmd_journal_open_ops(ctx) == 1 && size > 0 &&
	      !strstr(text, "aa-3") && text[size - 1] == '\n' &&
	      strstr(text, "\"t\":\"end\",\"id\":\"aa-2\"}\n{\"t\":\"boot\""),
	      "a torn last line: %d, %d open, %s", rc, fmd_journal_open_ops(ctx), text);
	/* compaction: the boot record and the one record not ended */
	rc = fmd_journal_compact(ctx);
	journal_size(dir, text, sizeof(text));
	CHECK(rc == 0 && strstr(text, "aa-1") && !strstr(text, "aa-2") &&
	      !strncmp(text, "{\"t\":\"boot\"", 11) && strchr(text, '\n') &&
	      !strchr(strchr(text, '\n') + 1, '\n')[1],
	      "compacted: %d, %s", rc, text);
	fmd_ctx_free(ctx);
	/* and read again so: what was not ended is still there */
	ctx = new_ctx();
	rc = fmd_journal_open(ctx, dir);
	CHECK(rc == 0 && fmd_journal_open_ops(ctx) == 1, "read again: %d, %d open", rc,
	      fmd_journal_open_ops(ctx));
	/* a second cxl-fmd on the state directory is refused */
	other = new_ctx();
	rc = fmd_journal_open(other, dir);
	CHECK(rc == -EBUSY && !other->journal, "a second one: %d", rc);
	fmd_ctx_free(other);
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/* a line before the last that cannot be read: not started on it */
	journal_tmpdir(dir, sizeof(dir));
	journal_write(dir, "{\"t\":\"boot\",\"v\":1}\n{\"t\":\"op\",\"id\n" J_OP("bb-1"));
	ctx = new_ctx();
	rc = fmd_journal_open(ctx, dir);
	CHECK(rc == -EPROTO && !ctx->journal, "a bad line in the middle: %d", rc);
	fmd_ctx_free(ctx);
	/* nor on a file of another version */
	journal_write(dir, "{\"t\":\"boot\",\"v\":2}\n" J_OP("bb-1"));
	ctx = new_ctx();
	rc = fmd_journal_open(ctx, dir);
	CHECK(rc == -EPROTO && !ctx->journal, "version 2: %d", rc);
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/* past FMD_JOURNAL_COMPACT_BYTES the file is written again */
	journal_tmpdir(dir, sizeof(dir));
	ctx = journal_ctx(dir);
	fmd_journal_sync = j_sync_counts;
	mld = fmd_mld_create("cxl_00000000000000fd");
	ld = fmd_ld_create("cxl_00000000000000fd_ld0", 0);
	rc = 0;
	for (int i = 0; mld && ld && i < 20000; i++) {
		fmd_op_id(ctx, id, sizeof(id));
		j_sync_calls = 0;
		rc = fmd_journal_ld_alloc(ctx, id, &mld->base, ld, 0, 1, "c");
		synced &= j_sync_calls >= 1;
		if (rc)
			break;
		fmd_journal_end(ctx, id, "Completed");
		size = journal_size(dir, text, sizeof(text));
		if (size > FMD_JOURNAL_COMPACT_BYTES)
			grew = true;
		if (grew && size < 4096)
			break;
	}
	size = journal_size(dir, text, sizeof(text));
	CHECK(rc == 0 && synced, "a record not written, or not synced: %d", rc);
	CHECK(grew && size < 4096 && !fmd_journal_open_ops(ctx),
	      "compacted past %d bytes: %ld bytes now", FMD_JOURNAL_COMPACT_BYTES,
	      size);
	if (ld)
		fmd_component_free(&ld->base);
	if (mld)
		fmd_component_free(&mld->base);
	fmd_journal_sync = fdatasync;
	fmd_ctx_free(ctx);
	journal_rmdir(dir);
	report("the journal's file: a torn tail, a bad line, compaction", before);
}

/*
 * A record that cannot be synced: 503 (FMD_JOURNAL_UNAVAILABLE), nothing
 * sent, and nothing more is written until a restart
 */
/*
 * A run's boot id is not one the journal has: neither an earlier run's nor
 * the prefix of a recovered operation, so no Task of this run can take the
 * Id of one recovered.
 */
static void test_journal_boot_id(void)
{
	char dir[64];
	struct fmd_ctx *ctx;
	int before = failures, rc;

	/* this run drew an earlier run's boot id */
	journal_tmpdir(dir, sizeof(dir));
	journal_write(dir, "{\"t\":\"boot\",\"v\":1,\"boot\":\"0badcafe\"}\n");
	ctx = new_ctx();
	snprintf(ctx->topology.boot_id, FMD_BOOT_ID_LEN, "0badcafe");
	rc = fmd_journal_open(ctx, dir);
	CHECK(rc == 0 && strcmp(ctx->topology.boot_id, "0badcafe") &&
	      strlen(ctx->topology.boot_id) == 8,
	      "an earlier run's boot id is drawn again: %d, %s", rc,
	      ctx->topology.boot_id);
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/* or the prefix of an operation not ended */
	journal_tmpdir(dir, sizeof(dir));
	journal_write(dir, "{\"t\":\"boot\",\"v\":1,\"boot\":\"11111111\"}\n"
		      J_OP("feedf00d-3"));
	ctx = new_ctx();
	snprintf(ctx->topology.boot_id, FMD_BOOT_ID_LEN, "feedf00d");
	rc = fmd_journal_open(ctx, dir);
	CHECK(rc == 0 && strcmp(ctx->topology.boot_id, "feedf00d") &&
	      fmd_journal_open_ops(ctx) == 1,
	      "a recovered operation's prefix is drawn again: %d, %s", rc,
	      ctx->topology.boot_id);
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/* one that no run in the journal had is kept */
	journal_tmpdir(dir, sizeof(dir));
	journal_write(dir, "{\"t\":\"boot\",\"v\":1,\"boot\":\"11111111\"}\n"
		      J_OP("11111111-1"));
	ctx = new_ctx();
	snprintf(ctx->topology.boot_id, FMD_BOOT_ID_LEN, "22222222");
	rc = fmd_journal_open(ctx, dir);
	CHECK(rc == 0 && !strcmp(ctx->topology.boot_id, "22222222"),
	      "an unused boot id is kept: %d, %s", rc, ctx->topology.boot_id);
	fmd_ctx_free(ctx);
	journal_rmdir(dir);
	if (failures == before)
		printf("  ok: a run's boot id is not one the journal has\n");
}

static void test_journal_fail_closed(void)
{
	char dir[64], sw_id[FMD_MAX_ID_LEN], body[512], id[FMD_MAX_ID_LEN];
	struct cxlmi_endpoint *ep;
	struct fmd_switch *sw;
	struct fmd_host *host;
	struct fmd_ctx *ctx;
	const char *msg = NULL;
	json_t *resp = NULL;
	int before = failures, rc;
	unsigned int s0;

	journal_tmpdir(dir, sizeof(dir));
	ctx = journal_ctx(dir);
	ep = new_switch(ctx, 0x5fb0);
	sw = w1_setup(ctx, ep, 0x5fb0, sw_id, &host);
	if (!sw || !host) {
		CHECK(0, "no switch or host");
		goto out;
	}
	read_vppb1(ctx, ep, sw, unbound);
	w1_post_body(body, sizeof(body), host, sw_id);
	fmd_journal_sync = j_sync_fails;
	for (int pass = 0; pass < 2; pass++) {
		for (int i = 0; i < 2; i++) {
			answer_vcs(ep, 0, 0, port2, unbound);
			answer_vcs(ep, 2, 1, unbound, unbound);
		}
		answer_rc(ep, 0x5201, CXLMI_RET_SUCCESS);
		s0 = commands_sent(ep);
		rc = fmd_redfish_post_connection(ctx, "CXL", body, strlen(body), &resp);
		CHECK(rc == FMD_JOURNAL_UNAVAILABLE && last_opcode(ep) == 0x5200 &&
		      commands_sent(ep) - s0 == 2 && !ctx->tasks && !ops_count(ctx) &&
		      !fmd_journal_open_ops(ctx),
		      "pass %d: %d, %u sent, last %04xh", pass, rc,
		      commands_sent(ep) - s0, last_opcode(ep));
		json_decref(resp);
		resp = NULL;
		cxlmi_mock_clear_responses(ep);
		/* a sync that works again does not make the journal trusted */
		fmd_journal_sync = fdatasync;
	}
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/* a DC add */
	journal_tmpdir(dir, sizeof(dir));
	ctx = journal_ctx(dir);
	ep = new_device(ctx);
	device_id(id, sizeof(id), 0xfb1);
	if (hw_dcd(ctx, ep, 0xfb1, 0x08)) {
		cxlmi_mock_clear_responses(ep);
		answer_rc(ep, 0x5604, CXLMI_RET_SUCCESS);
		fmd_journal_sync = j_sync_fails;
		s0 = commands_sent(ep);
		rc = fmd_redfish_action_dc_add(ctx, id, id, "0", r6_tag_add,
					       strlen(r6_tag_add), &msg, &resp);
		CHECK(rc == FMD_JOURNAL_UNAVAILABLE && commands_sent(ep) == s0 &&
		      !ctx->tasks, "a DC add: %d, %u sent", rc, commands_sent(ep) - s0);
		json_decref(resp);
		resp = NULL;
		fmd_journal_sync = fdatasync;
	}
out:
	fmd_journal_sync = fdatasync;
	fmd_ctx_free(ctx);
	journal_rmdir(dir);
	report("a command whose journal record cannot be synced is not sent", before);
}

/*
 * A sysfs of the tests' own, under a directory made for it: a PCI function
 * at devices/pci with a memory device at devices/pci/mem0, as the kernel
 * makes them, and dev/char for the character devices.
 */
struct sysfs_tree {
	char root[64];
	char pci[128];
	char mem[PATH_MAX];
};

static void sysfs_mkdir(const char *dir)
{
	if (mkdir(dir, 0755) && errno != EEXIST) {
		printf("FAIL  cannot make %s: %s\n", dir, strerror(errno));
		exit(1);
	}
}

static void sysfs_tree_new(struct sysfs_tree *t)
{
	char dir[PATH_MAX];

	(void)snprintf(t->root, sizeof(t->root), "/tmp/cxl-fmd-sysfs-XXXXXX");
	if (!mkdtemp(t->root)) {
		printf("FAIL  cannot make a sysfs tree: %s\n", strerror(errno));
		exit(1);
	}
	(void)snprintf(dir, sizeof(dir), "%s/devices", t->root);
	sysfs_mkdir(dir);
	(void)snprintf(t->pci, sizeof(t->pci), "%s/devices/pci", t->root);
	sysfs_mkdir(t->pci);
	(void)snprintf(t->mem, sizeof(t->mem), "%s/mem0", t->pci);
	sysfs_mkdir(t->mem);
	(void)snprintf(dir, sizeof(dir), "%s/dev", t->root);
	sysfs_mkdir(dir);
	(void)snprintf(dir, sizeof(dir), "%s/dev/char", t->root);
	sysfs_mkdir(dir);
}

/* @dir/@file holds @text; NULL @text removes it */
static void sysfs_put(const char *dir, const char *file, const char *text)
{
	char path[PATH_MAX];
	FILE *f;

	(void)snprintf(path, sizeof(path), "%s/%s", dir, file);
	if (!text) {
		(void)unlink(path);
		return;
	}
	f = fopen(path, "w");
	if (!f) {
		printf("FAIL  cannot write %s: %s\n", path, strerror(errno));
		exit(1);
	}
	fputs(text, f);
	fclose(f);
}

static int sysfs_rm(const char *path, const struct stat *st, int flag,
		    struct FTW *ftw)
{
	(void)st; (void)flag; (void)ftw;
	return remove(path);
}

static void sysfs_tree_free(struct sysfs_tree *t)
{
	(void)nftw(t->root, sysfs_rm, 16, FTW_DEPTH | FTW_PHYS);
}

/*
 * The PCI function of a memory device as QEMU's Type 3 device has it
 * (class 0x050210, Intel 0x0d93), of class @class; and its memory device
 * of @serial and @payload_max, as the kernel prints them. NULL leaves a
 * file out.
 */
static void sysfs_memdev(struct sysfs_tree *t, const char *class,
			 const char *serial, const char *payload_max)
{
	sysfs_put(t->pci, "class", class);
	sysfs_put(t->pci, "vendor", "0x8086\n");
	sysfs_put(t->pci, "device", "0x0d93\n");
	sysfs_put(t->pci, "subsystem_vendor", "0x1af4\n");
	sysfs_put(t->pci, "subsystem_device", "0x1100\n");
	sysfs_put(t->mem, "serial", serial);
	sysfs_put(t->mem, "payload_max", payload_max);
}

/*
 * Put @ep among the endpoints opened through the kernel's mailbox, as the
 * scan of /dev/cxl does, from /dev/cxl/@name whose device is at @dir in
 * sysfs (NULL: not found). Before fmd_discover(), so that it is discovered
 * as such.
 */
static void ioctl_node_at(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep,
			  const char *name, const char *dir)
{
	if (fmd_endpoint_attach_ioctl(ctx, ep, name, dir)) {
		printf("FAIL  out of memory\n");
		exit(1);
	}
}

/*
 * What would tell that Identify (0001h) or Get Response Message Limit
 * (0003h) was sent to @ep: a switch of serial 0x1111, and a limit of 2^8.
 */
static void answer_poisoned(struct cxlmi_endpoint *ep)
{
	answer_identify(ep, 0x1111, 0x00);
	answer(ep, 0x0003, (uint8_t[1]){ 8 }, 1);
}

/*
 * A memory device opened through the kernel (/dev/cxl/mem0). Identify and
 * Get Response Message Limit are "PMB = Prohibited on the primary and
 * secondary mailboxes" (Table 8-215), and QEMU answers neither: what they
 * would say is read from sysfs, and they are not sent.
 */
static void test_ioctl_memdev_no_identify(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct sysfs_tree t;
	int before = failures;
	struct fmd_sld *sld;
	char id[FMD_MAX_ID_LEN];

	sysfs_tree_new(&t);
	sysfs_memdev(&t, "0x050210\n", "0xdeadbeef\n", "2048\n");
	ioctl_node_at(ctx, ep, "mem0", t.mem);
	answer_poisoned(ep);
	answer_memdev_identify(ep, 64, 64, 0);

	fmd_discover(ctx);

	device_id(id, sizeof(id), 0xdeadbeef);
	sld = fmd_topology_find_sld(&ctx->topology, id);
	CHECK(sld, "no SLD %s", id);
	if (sld) {
		CHECK(sld->base.ep == ep, "SLD is not on its endpoint");
		CHECK(sld->identify.serial_num == 0xdeadbeef, "serial %" PRIx64,
		      (uint64_t)sld->identify.serial_num);
		CHECK(sld->identify.vendor_id == 0x8086 &&
		      sld->identify.device_id == 0x0d93, "%04x:%04x",
		      sld->identify.vendor_id, sld->identify.device_id);
		CHECK(sld->identify.subsys_vendor_id == 0x1af4 &&
		      sld->identify.subsys_id == 0x1100, "subsystem %04x:%04x",
		      sld->identify.subsys_vendor_id, sld->identify.subsys_id);
		CHECK(sld->identify.component_type == 0x03, "component type %d",
		      sld->identify.component_type);
		CHECK(sld->base.msg_limit == 1024, "msg_limit %u",
		      sld->base.msg_limit);
		CHECK(sld->memory_size == 64ULL << 28, "total capacity %" PRIu64,
		      sld->memory_size);
	}
	CHECK(ctx->topology.root->device_count == 1, "%d devices",
	      ctx->topology.root->device_count);
	CHECK(ctx->topology.root->switch_count == 0, "%d switches",
	      ctx->topology.root->switch_count);
	device_id(id, sizeof(id), 0x1111);
	CHECK(!fmd_topology_find(&ctx->topology, id), "%s: Identify was sent", id);

	fmd_ctx_free(ctx);
	sysfs_tree_free(&t);
	report("ioctl memory device: no Identify", before);
}

/*
 * The Maximum Supported Message Size read from payload_max is 2^8 to 2^10
 * (Table 8-216): what is more is held to 2^10, and what is not a number is
 * 2^8, as is no payload_max at all.
 */
static void test_ioctl_memdev_payload_max(void)
{
	static const struct {
		const char *payload_max;
		uint16_t msg_limit;
	} cases[] = {
		{ "512\n", 512 },
		{ "4096\n", 1024 },
		{ "1048576\n", 1024 },
		{ "garbage\n", 256 },
		{ "128\n", 256 },
		{ NULL, 256 },
	};
	int before = failures;

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct fmd_ctx *ctx = new_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct sysfs_tree t;
		struct fmd_sld *sld;
		char id[FMD_MAX_ID_LEN];

		sysfs_tree_new(&t);
		sysfs_memdev(&t, "0x050210\n", "0xdeadbeef\n", cases[i].payload_max);
		ioctl_node_at(ctx, ep, "mem0", t.mem);
		answer_poisoned(ep);
		answer_memdev_identify(ep, 64, 64, 0);

		fmd_discover(ctx);

		device_id(id, sizeof(id), 0xdeadbeef);
		sld = fmd_topology_find_sld(&ctx->topology, id);
		CHECK(sld && sld->base.msg_limit == cases[i].msg_limit,
		      "payload_max %s: msg_limit %u, not %u",
		      cases[i].payload_max ? cases[i].payload_max : "(none)",
		      sld ? sld->base.msg_limit : 0, cases[i].msg_limit);

		fmd_ctx_free(ctx);
		sysfs_tree_free(&t);
	}
	report("ioctl memory device: message size from payload_max", before);
}

/*
 * A memory device of no Device Serial Number (QEMU's, without sn=): the
 * kernel prints "0x0", which identifies nothing. It is named after its
 * endpoint, as one that said so in Identify is.
 */
static void test_ioctl_memdev_serial_zero(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct sysfs_tree t;
	int before = failures;
	struct fmd_sld *sld;

	sysfs_tree_new(&t);
	sysfs_memdev(&t, "0x050210\n", "0x0\n", "2048\n");
	ioctl_node_at(ctx, ep, "mem0", t.mem);
	answer_poisoned(ep);
	answer_memdev_identify(ep, 64, 64, 0);

	fmd_discover(ctx);

	sld = fmd_topology_find_sld(&ctx->topology, "cxl_ep0");
	CHECK(sld, "no SLD cxl_ep0");
	if (sld) {
		CHECK(sld->identify.serial_num == 0, "serial %" PRIx64,
		      (uint64_t)sld->identify.serial_num);
		CHECK(sld->identify.vendor_id == 0x8086, "vendor %04x",
		      sld->identify.vendor_id);
		CHECK(sld->base.msg_limit == 1024, "msg_limit %u",
		      sld->base.msg_limit);
	}
	CHECK(ctx->topology.root->device_count == 1 &&
	      ctx->topology.root->switch_count == 0, "%d devices, %d switches",
	      ctx->topology.root->device_count, ctx->topology.root->switch_count);

	fmd_ctx_free(ctx);
	sysfs_tree_free(&t);
	report("ioctl memory device: serial 0x0", before);
}

/*
 * cxl_test: the memory device's parent is a platform device, with no PCI
 * files, and it has a serial, which only a Type 3 memory device has. A
 * Type 3 device, of no PCI IDs.
 */
static void test_ioctl_memdev_cxl_test(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	static const char *const pci_files[] = {
		"class", "vendor", "device", "subsystem_vendor", "subsystem_device",
	};
	struct sysfs_tree t;
	int before = failures;
	struct fmd_sld *sld;
	char id[FMD_MAX_ID_LEN];

	sysfs_tree_new(&t);
	sysfs_memdev(&t, NULL, "0x8a34567890abcdef\n", "4096\n");
	for (size_t i = 0; i < sizeof(pci_files) / sizeof(pci_files[0]); i++)
		sysfs_put(t.pci, pci_files[i], NULL);
	ioctl_node_at(ctx, ep, "mem0", t.mem);
	answer_poisoned(ep);
	answer_memdev_identify(ep, 64, 64, 0);

	fmd_discover(ctx);

	device_id(id, sizeof(id), 0x8a34567890abcdefULL);
	sld = fmd_topology_find_sld(&ctx->topology, id);
	CHECK(sld, "no SLD %s", id);
	if (sld) {
		CHECK(!sld->identify.vendor_id && !sld->identify.device_id &&
		      !sld->identify.subsys_vendor_id && !sld->identify.subsys_id,
		      "IDs %04x:%04x %04x:%04x", sld->identify.vendor_id,
		      sld->identify.device_id, sld->identify.subsys_vendor_id,
		      sld->identify.subsys_id);
		CHECK(sld->identify.component_type == 0x03, "component type %d",
		      sld->identify.component_type);
	}
	CHECK(ctx->topology.root->device_count == 1, "%d devices",
	      ctx->topology.root->device_count);

	fmd_ctx_free(ctx);
	sysfs_tree_free(&t);
	report("ioctl memory device under cxl_test", before);
}

/*
 * A /dev/cxl node of a memory device that is not a Type 3 one: a Type 2
 * device's (of the class of what it is, a NIC's here), or of no class at
 * all, and with no serial, which only a Type 3 memory device has. It is
 * not discovered, is sent nothing, and is not looked at again.
 */
static void test_ioctl_memdev_not_type3(void)
{
	static const char *const classes[] = { NULL, "0x020000\n" };
	int before = failures;

	for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) {
		struct fmd_ctx *ctx = new_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct sysfs_tree t;
		unsigned int sent;

		sysfs_tree_new(&t);
		sysfs_memdev(&t, classes[i], NULL, NULL);
		ioctl_node_at(ctx, ep, "mem0", t.mem);
		answer_poisoned(ep);
		answer_memdev_identify(ep, 64, 64, 0);

		fmd_discover(ctx);
		sent = commands_sent(ep);
		CHECK(sent == 0, "class %s: %u commands sent",
		      classes[i] ? classes[i] : "(none)", sent);
		CHECK(ctx->topology.root->device_count == 0 &&
		      ctx->topology.root->switch_count == 0,
		      "%d devices, %d switches", ctx->topology.root->device_count,
		      ctx->topology.root->switch_count);
		CHECK(ctx->nknown_eps == 1 && ctx->nretry_eps == 0,
		      "%d known, %d to retry", ctx->nknown_eps, ctx->nretry_eps);

		fmd_rescan(ctx);
		sent = commands_sent(ep);
		CHECK(sent == 0, "after a re-scan: %u commands sent", sent);
		CHECK(ctx->topology.root->device_count == 0, "after a re-scan: "
		      "%d devices", ctx->topology.root->device_count);

		fmd_ctx_free(ctx);
		sysfs_tree_free(&t);
	}
	report("ioctl memory device that is not Type 3", before);
}

/*
 * A /dev/cxl node whose PCI function is a "CXL Fabric Management Host
 * Interface controller" (Section 8.1.13.1), a switch's mailbox CCI, where
 * Identify is not prohibited: it is sent, as is Get Response Message
 * Limit, and the switch is discovered. A serial file, which a memory
 * device has, does not make it one.
 */
static void test_ioctl_switch_cci(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_switch(ctx, 0x5005);
	struct sysfs_tree t;
	int before = failures;
	struct fmd_switch *sw;
	char id[FMD_MAX_ID_LEN];

	sysfs_tree_new(&t);
	sysfs_memdev(&t, "0x0c0b00\n", "0x5005\n", NULL);
	ioctl_node_at(ctx, ep, "switch0", t.mem);
	/* not Identify's 2^9: a limit of 2^8 tells that it was sent */
	answer(ep, 0x0003, (uint8_t[1]){ 8 }, 1);	/* Response Message Limit */

	fmd_discover(ctx);

	device_id(id, sizeof(id), 0x5005);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(sw, "no switch %s", id);
	if (sw) {
		CHECK(sw->base.ep == ep, "switch is not on its endpoint");
		/* Identify said 2^9, Get Response Message Limit 2^8 */
		CHECK(sw->base.msg_limit == 256, "msg_limit %u: Get Response "
		      "Message Limit was not sent", sw->base.msg_limit);
	}

	fmd_ctx_free(ctx);
	sysfs_tree_free(&t);
	report("ioctl switch mailbox CCI: Identify", before);
}

/*
 * A memory device that could not be discovered for the moment (Get LD
 * Info Retry Required), and whose sysfs has gone by the time it is tried
 * again (unbound): what it is was read when it was opened, and it is
 * discovered as that, not taken for one that is not a Type 3 device.
 */
static void test_ioctl_memdev_retry(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct sysfs_tree t;
	int before = failures, added;
	struct fmd_sld *sld;
	char id[FMD_MAX_ID_LEN];

	sysfs_tree_new(&t);
	sysfs_memdev(&t, "0x050210\n", "0xdeadbeef\n", "2048\n");
	ioctl_node_at(ctx, ep, "mem0", t.mem);
	answer_rc(ep, 0x5400, CXLMI_RET_RETRY);

	fmd_discover(ctx);
	CHECK(ctx->topology.root->device_count == 0, "%d devices",
	      ctx->topology.root->device_count);
	CHECK(ctx->nretry_eps == 1 && ctx->nknown_eps == 0,
	      "%d to retry, %d known", ctx->nretry_eps, ctx->nknown_eps);

	sysfs_tree_free(&t);
	cxlmi_mock_clear_responses(ep);
	answer_poisoned(ep);
	answer_memdev_identify(ep, 64, 64, 0);

	added = fmd_rescan(ctx);
	CHECK(added == 1, "a re-scan added %d", added);
	device_id(id, sizeof(id), 0xdeadbeef);
	sld = fmd_topology_find_sld(&ctx->topology, id);
	CHECK(sld, "no SLD %s", id);
	if (sld)
		CHECK(sld->base.msg_limit == 1024, "msg_limit %u",
		      sld->base.msg_limit);
	CHECK(ctx->nretry_eps == 0 && ctx->nknown_eps == 1,
	      "%d to retry, %d known", ctx->nretry_eps, ctx->nknown_eps);

	fmd_ctx_free(ctx);
	report("ioctl memory device retried after its sysfs has gone", before);
}

/*
 * No sysfs (not mounted, or the node's device not in it): a node the
 * kernel names as a memory device (mem<N>) is a Type 3 device of which
 * nothing more is known, named after its endpoint, and not asked again;
 * any other is sent Identify.
 */
static void test_ioctl_no_sysfs(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *mem = new_device(ctx);
	struct cxlmi_endpoint *sw_ep = new_switch(ctx, 0x5006);
	int before = failures, added;
	struct fmd_sld *sld;
	char id[FMD_MAX_ID_LEN];

	ioctl_node_at(ctx, mem, "mem0", NULL);
	answer_poisoned(mem);
	answer_memdev_identify(mem, 64, 64, 0);
	ioctl_node_at(ctx, sw_ep, "switch0", NULL);

	fmd_discover(ctx);

	/* the switch is discovered first: the memory device is endpoint 1 */
	sld = fmd_topology_find_sld(&ctx->topology, "cxl_ep1");
	CHECK(sld, "no SLD cxl_ep1");
	if (sld) {
		CHECK(sld->base.ep == mem, "SLD is not on its endpoint");
		CHECK(sld->identify.serial_num == 0 &&
		      sld->identify.vendor_id == 0, "serial %" PRIx64
		      ", vendor %04x", (uint64_t)sld->identify.serial_num,
		      sld->identify.vendor_id);
		CHECK(sld->base.msg_limit == 256, "msg_limit %u",
		      sld->base.msg_limit);
	}
	device_id(id, sizeof(id), 0x1111);
	CHECK(!fmd_topology_find(&ctx->topology, id), "%s: Identify was sent", id);
	device_id(id, sizeof(id), 0x5006);
	CHECK(fmd_topology_find_switch(&ctx->topology, id),
	      "no switch %s: Identify was not sent", id);
	CHECK(ctx->nretry_eps == 0, "%d endpoints to retry", ctx->nretry_eps);

	added = fmd_rescan(ctx);
	CHECK(added == 0, "a re-scan added %d", added);

	fmd_ctx_free(ctx);
	report("ioctl nodes with no sysfs", before);
}

/*
 * A memory device reached by MCTP and through the kernel, whose serial is
 * the same in Identify on the one and in sysfs on the other: one device,
 * on its MCTP endpoint. The kernel's is opened after it, and libcxlmi
 * lists it before (an endpoint is added at the head): it is discovered
 * after it all the same, as when its Identify failed, so that the device
 * is held where its event logs are the FM's (fmd_endpoint_owns_events()).
 */
static void test_ioctl_memdev_and_mctp(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *mctp = new_device(ctx);
	struct cxlmi_endpoint *ioctl = new_device(ctx);
	struct sysfs_tree t;
	int before = failures;
	struct fmd_sld *sld;
	char id[FMD_MAX_ID_LEN];

	answer_identify(mctp, 0xdeadbeef, 0x03);
	answer_memdev_identify(mctp, 64, 64, 0);

	sysfs_tree_new(&t);
	sysfs_memdev(&t, "0x050210\n", "0xdeadbeef\n", "2048\n");
	ioctl_node_at(ctx, ioctl, "mem0", t.mem);
	answer_poisoned(ioctl);
	answer_memdev_identify(ioctl, 64, 64, 0);

	fmd_discover(ctx);

	device_id(id, sizeof(id), 0xdeadbeef);
	sld = fmd_topology_find_sld(&ctx->topology, id);
	CHECK(sld, "no SLD %s", id);
	if (sld)
		CHECK(sld->base.ep == mctp, "SLD is on the kernel's mailbox, "
		      "not on MCTP");
	CHECK(ctx->topology.root->device_count == 1 &&
	      ctx->topology.root->switch_count == 0, "%d devices, %d switches",
	      ctx->topology.root->device_count, ctx->topology.root->switch_count);
	device_id(id, sizeof(id), 0x1111);
	CHECK(!fmd_topology_find(&ctx->topology, id), "%s: Identify was sent", id);
	CHECK(ctx->nknown_eps == 2, "%d endpoints known", ctx->nknown_eps);

	fmd_ctx_free(ctx);
	sysfs_tree_free(&t);
	report("memory device on MCTP and through the kernel", before);
}

/*
 * As test_ioctl_memdev_and_mctp(), of an MLD, one of whose LDs is this
 * host's /dev/cxl/mem0, with the MLD's serial: the MLD is discovered on
 * MCTP, with its LDs. On the kernel's mailbox Get LD Info (5400h) is not
 * answered, where it would be an SLD.
 */
static void test_ioctl_ld_and_mctp_mld(void)
{
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *mctp = new_mld(ctx, 0xfeed, 2, 0, 4);
	struct cxlmi_endpoint *ioctl = new_device(ctx);
	struct sysfs_tree t;
	int before = failures;
	struct fmd_mld *mld;
	char id[FMD_MAX_ID_LEN];

	sysfs_tree_new(&t);
	sysfs_memdev(&t, "0x050210\n", "0xfeed\n", "2048\n");
	ioctl_node_at(ctx, ioctl, "mem0", t.mem);
	answer_poisoned(ioctl);
	answer_memdev_identify(ioctl, 8, 8, 0);

	fmd_discover(ctx);

	device_id(id, sizeof(id), 0xfeed);
	mld = fmd_topology_find_mld(&ctx->topology, id);
	CHECK(mld, "no MLD %s", id);
	if (mld) {
		CHECK(mld->base.ep == mctp, "MLD is not on MCTP");
		CHECK(mld->ld_count == 2, "%d LDs", mld->ld_count);
	}
	CHECK(!fmd_topology_find_sld(&ctx->topology, id), "%s is an SLD", id);
	CHECK(fmd_topology_find_ld(&ctx->topology, id, 0) &&
	      fmd_topology_find_ld(&ctx->topology, id, 1), "LDs not discovered");
	CHECK(ctx->nknown_eps == 2, "%d endpoints known", ctx->nknown_eps);

	fmd_ctx_free(ctx);
	sysfs_tree_free(&t);
	report("LD through the kernel of an MLD on MCTP", before);
}

/* A number as sysfs prints it, and what is not one */
static void test_sysfs_parse(void)
{
	static const struct {
		const char *s;
		int rc;
		uint64_t v;
	} cases[] = {
		{ "0x0\n", 0, 0 },
		{ "0xdeadbeef\n", 0, 0xdeadbeef },
		{ "0x8a34567890abcdef\n", 0, 0x8a34567890abcdefULL },
		{ "2048\n", 0, 2048 },
		{ "2048", 0, 2048 },
		{ "0x050210\n", 0, 0x050210 },
		{ "", -1, 0 },
		{ "\n", -1, 0 },
		{ " 1\n", -1, 0 },
		{ "-1\n", -1, 0 },
		{ "0x\n", -1, 0 },
		{ "12x\n", -1, 0 },
		{ "1\n\n", -1, 0 },
		{ "1 \n", -1, 0 },
		{ "0x10000000000000000\n", -1, 0 },
	};
	int before = failures;

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		uint64_t v = 0x5a5a;
		int rc = fmd_sysfs_parse_u64(cases[i].s, &v);

		CHECK(rc == cases[i].rc, "\"%s\": %d", cases[i].s, rc);
		if (!rc && !cases[i].rc)
			CHECK(v == cases[i].v, "\"%s\": %" PRIx64, cases[i].s, v);
		if (rc)
			CHECK(v == 0x5a5a, "\"%s\": set on failure", cases[i].s);
	}
	CHECK(fmd_sysfs_parse_u64(NULL, &(uint64_t){ 0 }) == -1, "NULL");
	report("sysfs numbers", before);
}

/*
 * A character device's directory in sysfs: the link <root>/dev/char/M:m,
 * resolved, if the device's dev file is that number, or it has none.
 */
static void test_sysfs_char_dir(void)
{
	struct sysfs_tree t;
	char link[PATH_MAX], *dir, *want;
	int before = failures;

	sysfs_tree_new(&t);
	want = realpath(t.mem, NULL);
	(void)snprintf(link, sizeof(link), "%s/dev/char/250:0", t.root);
	if (!want || symlink("../../devices/pci/mem0", link)) {
		printf("FAIL  cannot make %s\n", link);
		exit(1);
	}

	/* no dev file */
	dir = fmd_sysfs_char_dir(t.root, makedev(250, 0));
	CHECK(dir && !strcmp(dir, want), "250:0: %s, not %s", dir ? dir : "(none)",
	      want);
	free(dir);

	sysfs_put(t.mem, "dev", "250:0\n");
	dir = fmd_sysfs_char_dir(t.root, makedev(250, 0));
	CHECK(dir && !strcmp(dir, want), "250:0 with its dev file: %s",
	      dir ? dir : "(none)");
	free(dir);

	/* the link is not to this device: the number of another */
	sysfs_put(t.mem, "dev", "250:1\n");
	dir = fmd_sysfs_char_dir(t.root, makedev(250, 0));
	CHECK(!dir, "250:0 of a device that is 250:1: %s", dir);
	free(dir);

	/* no link */
	dir = fmd_sysfs_char_dir(t.root, makedev(250, 7));
	CHECK(!dir, "250:7: %s", dir);
	free(dir);

	free(want);
	sysfs_tree_free(&t);
	report("sysfs directory of a character device", before);
}

/*
 * The path helpers. A layer of tunnelling is one hop: a Tunnel Management
 * Command (5300h) for a PORT, LD or LD_POOL hop, which puts 4 bytes (CXL
 * r4.0 Table 7-39) and the 12-byte header of the command it carries before
 * that command's payload, or a Fabric Crawl Out (5701h) for a PBR_PORT or
 * PBR_PID hop, which puts 6 (Table 7-115) and the same 12. A request of
 * more than two layers is refused by a PBR component (Section 7.7.13.2)
 * and one of more than three by a Multi-Headed device (Section 7.6.7.3.1).
 */
static void test_path_helpers(void)
{
	static const struct {
		struct fmd_path path;
		int len;
		bool has_pbr, ok;
		size_t overhead;
		const char *text;
	} cases[] = {
		{ FMD_PATH(), 0, false, true, 0, "" },
		{ FMD_PATH({ CXLMI_TUNNEL_HOP_PORT, 3 }),
		  1, false, true, 16, "PORT 3" },
		{ FMD_PATH({ CXLMI_TUNNEL_HOP_LD, 1 }),
		  1, false, true, 16, "LD 1" },
		{ FMD_PATH({ CXLMI_TUNNEL_HOP_LD_POOL, 0 }),
		  1, false, true, 16, "LD_POOL" },
		{ FMD_PATH({ CXLMI_TUNNEL_HOP_PORT, 5 },
			   { CXLMI_TUNNEL_HOP_LD, 2 }),
		  2, false, true, 32, "PORT 5 > LD 2" },
		/* Figure 7-24, behind a switch port: three layers */
		{ FMD_PATH({ CXLMI_TUNNEL_HOP_PORT, 5 },
			   { CXLMI_TUNNEL_HOP_LD_POOL, 0 },
			   { CXLMI_TUNNEL_HOP_LD, 2 }),
		  3, false, true, 48, "PORT 5 > LD_POOL > LD 2" },
		{ FMD_PATH({ CXLMI_TUNNEL_HOP_PORT, 5 },
			   { CXLMI_TUNNEL_HOP_PORT, 6 },
			   { CXLMI_TUNNEL_HOP_LD_POOL, 0 },
			   { CXLMI_TUNNEL_HOP_LD, 2 }),
		  4, false, false, 64, "PORT 5 > PORT 6 > LD_POOL > LD 2" },
		{ FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 }),
		  1, true, true, 18, "PBR_PID 020h" },
		{ FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 4 }),
		  1, true, true, 18, "PBR_PORT 4" },
		/* Figure 7-56 */
		{ FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 },
			   { CXLMI_TUNNEL_HOP_PBR_PORT, 4 }),
		  2, true, true, 36, "PBR_PID 020h > PBR_PORT 4" },
		{ FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 },
			   { CXLMI_TUNNEL_HOP_PORT, 3 }),
		  2, true, true, 34, "PBR_PID 020h > PORT 3" },
		/* a PBR hop anywhere makes it two layers at most */
		{ FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0xffe },
			   { CXLMI_TUNNEL_HOP_PORT, 3 },
			   { CXLMI_TUNNEL_HOP_LD, 1 }),
		  3, true, false, 50, "PBR_PID FFEh > PORT 3 > LD 1" },
		{ FMD_PATH({ CXLMI_TUNNEL_HOP_PORT, 3 },
			   { CXLMI_TUNNEL_HOP_LD, 1 },
			   { CXLMI_TUNNEL_HOP_PBR_PORT, 255 }),
		  3, true, false, 50, "PORT 3 > LD 1 > PBR_PORT 255" },
	};
	static const struct {
		size_t root;
		struct fmd_path path;
		unsigned int limit;
	} limits[] = {
		/* held to the minimum, which the path costs nothing of */
		{ 256, FMD_PATH(), 256 },
		{ 1024, FMD_PATH(), 256 },
		{ 256, FMD_PATH({ CXLMI_TUNNEL_HOP_PORT, 3 }), 240 },
		{ 256, FMD_PATH({ CXLMI_TUNNEL_HOP_LD, 0 }), 240 },
		{ 256, FMD_PATH({ CXLMI_TUNNEL_HOP_LD_POOL, 0 }), 240 },
		{ 256, FMD_PATH({ CXLMI_TUNNEL_HOP_PORT, 3 },
				{ CXLMI_TUNNEL_HOP_LD, 0 }), 224 },
		{ 256, FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 }), 238 },
		{ 256, FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 4 }), 238 },
		{ 256, FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 },
				{ CXLMI_TUNNEL_HOP_PBR_PORT, 4 }), 220 },
		{ 256, FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 },
				{ CXLMI_TUNNEL_HOP_PORT, 3 }), 222 },
		/* a root that carries more leaves the minimum whole */
		{ 512, FMD_PATH({ CXLMI_TUNNEL_HOP_PORT, 3 }), 256 },
		{ 1024, FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 },
				 { CXLMI_TUNNEL_HOP_PBR_PORT, 4 }), 256 },
		/* 256 + 18 - 1: one byte short of it */
		{ 273, FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 }), 255 },
		/* a root that cannot carry the headers carries nothing */
		{ 16, FMD_PATH({ CXLMI_TUNNEL_HOP_PORT, 3 }), 0 },
		{ 17, FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 }), 0 },
	};
	struct cxlmi_tunnel_info buf;
	struct fmd_path p = FMD_PATH(), full;
	int before = failures;
	char text[64];
	int rc;

	CHECK(FMD_PID_MASK == 0xfff && FMD_PID_NONE == 0xfff,
	      "PID mask %#x, none %#x", FMD_PID_MASK, FMD_PID_NONE);
	CHECK(FMD_PBR_MAX_LAYERS == 2 && FMD_MHD_MAX_LAYERS == 3,
	      "layers: PBR %d, MHD %d", FMD_PBR_MAX_LAYERS, FMD_MHD_MAX_LAYERS);

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		const struct fmd_path *path = &cases[i].path;

		CHECK(fmd_path_len(path) == cases[i].len, "case %zu: len %d",
		      i, fmd_path_len(path));
		CHECK(fmd_path_has_pbr(path) == cases[i].has_pbr,
		      "case %zu: has_pbr %d", i, fmd_path_has_pbr(path));
		CHECK(fmd_path_ok(path) == cases[i].ok, "case %zu: ok %d", i,
		      fmd_path_ok(path));
		CHECK(fmd_path_overhead(path) == cases[i].overhead,
		      "case %zu: overhead %zu, not %zu", i,
		      fmd_path_overhead(path), cases[i].overhead);
		memset(text, 'x', sizeof(text));
		rc = fmd_path_format(path, text, sizeof(text));
		CHECK(rc == (int)strlen(cases[i].text) &&
		      !strcmp(text, cases[i].text),
		      "case %zu: format %d \"%.63s\", not \"%s\"", i, rc, text,
		      cases[i].text);
	}

	for (size_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
		unsigned int got = fmd_path_msg_limit(limits[i].root,
						      &limits[i].path);

		CHECK(got == limits[i].limit, "limit %zu: %u, not %u", i, got,
		      limits[i].limit);
	}

	/* a buffer too small: cut, ended, and the whole length returned */
	memset(text, 'x', sizeof(text));
	rc = fmd_path_format(&FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 },
				       { CXLMI_TUNNEL_HOP_PORT, 3 }), text, 10);
	CHECK(rc == 21 && !strcmp(text, "PBR_PID 0") && text[10] == 'x',
	      "cut: %d \"%.9s\"", rc, text);
	rc = fmd_path_format(&FMD_PATH({ CXLMI_TUNNEL_HOP_PORT, 3 }), NULL, 0);
	CHECK(rc == 6, "no buffer: %d", rc);

	/* append: one hop after the last, as fmd_path_tunnel() sends them */
	rc = fmd_path_append(&p, CXLMI_TUNNEL_HOP_PBR_PID, 0x20);
	CHECK(rc == 0 && fmd_path_len(&p) == 1 &&
	      fmd_path_equal(&p, &FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 })),
	      "append 1: %d, len %d", rc, fmd_path_len(&p));
	rc = fmd_path_append(&p, CXLMI_TUNNEL_HOP_PORT, 3);
	CHECK(rc == 0 && fmd_path_len(&p) == 2 &&
	      fmd_path_equal(&p, &FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 },
					   { CXLMI_TUNNEL_HOP_PORT, 3 })),
	      "append 2: %d, len %d", rc, fmd_path_len(&p));
	{
		DEFINE_CXLMI_TUNNEL(want, { CXLMI_TUNNEL_HOP_PBR_PID, 0x20 },
				    { CXLMI_TUNNEL_HOP_PORT, 3 });

		CHECK(fmd_path_tunnel(&p, &buf) == &buf &&
		      !memcmp(&buf, &want, sizeof(buf)),
		      "the tunnel of an appended path is not [PBR_PID 20h][PORT 3]");
	}

	/* no hop is not a hop to append */
	full = p;
	rc = fmd_path_append(&p, CXLMI_TUNNEL_HOP_NONE, 7);
	CHECK(rc == -EINVAL && fmd_path_equal(&p, &full),
	      "append of no hop: %d, len %d", rc, fmd_path_len(&p));

	/* as many hops as a libcxlmi tunnel has, and no more */
	for (int i = 2; i < CXLMI_TUNNEL_MAX_HOPS; i++) {
		rc = fmd_path_append(&p, CXLMI_TUNNEL_HOP_PORT, (uint16_t)i);
		CHECK(rc == 0 && fmd_path_len(&p) == i + 1,
		      "append %d: %d, len %d", i + 1, rc, fmd_path_len(&p));
	}
	full = p;
	rc = fmd_path_append(&p, CXLMI_TUNNEL_HOP_LD, 9);
	CHECK(rc == -E2BIG && fmd_path_equal(&p, &full) &&
	      fmd_path_len(&p) == CXLMI_TUNNEL_MAX_HOPS,
	      "append past the last hop: %d, len %d", rc, fmd_path_len(&p));
	CHECK(!fmd_path_ok(&p) && fmd_path_has_pbr(&p) &&
	      fmd_path_overhead(&p) == 18 + 7 * 16,
	      "full path: ok %d, has_pbr %d, overhead %zu", fmd_path_ok(&p),
	      fmd_path_has_pbr(&p), fmd_path_overhead(&p));

	report("path helpers: layers, overhead, message limit, append, format",
	       before);
}

/*
 * Identify PBR Component (0700h), Table 8-303: the component's PID, and
 * the PID and UUID of the FMs registered as its primary and its
 * secondary. A PID of FFFh is none; a NULL UUID is sent as zeros.
 */
static void answer_pbr_identify(struct cxlmi_endpoint *ep, uint16_t pid,
				uint16_t primary_pid, const uint8_t *primary_uuid,
				uint16_t secondary_pid,
				const uint8_t *secondary_uuid)
{
	uint8_t pl[0x26] = { 0 };

	put16(pl + 0x00, pid);			/* PID, Bits[11:0] */
	put16(pl + 0x02, primary_pid);		/* Primary FM PID */
	if (primary_uuid)
		memcpy(pl + 0x04, primary_uuid, 0x10);	/* Primary FM UUID */
	put16(pl + 0x14, secondary_pid);	/* Secondary FM PID */
	if (secondary_uuid)
		memcpy(pl + 0x16, secondary_uuid, 0x10); /* Secondary FM UUID */
	answer(ep, 0x0700, pl, sizeof(pl));
}

/* Identify PBR Switch (5700h), Table 7-114 */
static void answer_pbr_switch(struct cxlmi_endpoint *ep, uint64_t gae_map,
			      uint8_t drts, uint8_t rgts, uint8_t modes)
{
	uint8_t pl[0x0c] = { 0 };

	put64(pl + 0x0, gae_map);		/* GAE Support Map */
	pl[0x8] = drts;				/* Number of DRTs */
	pl[0x9] = rgts;				/* Number of RGTs */
	pl[0xb] = modes;			/* dynamic routing modes supported */
	answer(ep, 0x5700, pl, sizeof(pl));
}

/*
 * Target @i of the tests' PID Target List: every field from its index, the
 * reserved bits of the two fields that have some set for the odd ones, and
 * target 5 with no PID assigned
 */
static uint8_t target_type(int i) { return i % 3; }
static uint16_t target_pid(int i) { return i == 5 ? 0xfff : 0x100 + i; }

/*
 * Get PID Target List (5703h): the response of Table 7-121 with @n targets
 * of Table 7-122, 8 bytes each, the first of them target @first of @total
 */
static void answer_pid_targets(struct cxlmi_endpoint *ep, uint16_t total,
			       int first, int n)
{
	uint8_t pl[4 + 64 * 8] = { 0 };

	put16(pl + 0x0, total);			/* Total Number of Targets */
	put16(pl + 0x2, n);			/* Number of Targets */
	for (int k = 0; k < n; k++) {
		uint8_t *b = pl + 4 + k * 8;
		int i = first + k;

		put16(b + 0x0, 0x0a00 + i);	/* Target ID */
		/* Bits[2:0] Target Type, Bits[7:3] reserved */
		b[0x2] = target_type(i) | (i & 1 ? 0xf8 : 0);
		b[0x3] = i % 4;			/* Instance ID */
		b[0x4] = i % 5;			/* VCS ID */
		b[0x5] = 0x80 + i;		/* Physical Port ID */
		/* Bits[11:0] PID, Bits[15:12] reserved */
		put16(b + 0x6, target_pid(i) | (i & 1 ? 0xf000 : 0));
	}
	answer(ep, 0x5703, pl, 4 + n * 8);
}

/*
 * Get Table Descriptors (5707h): the response of Table 7-129 with @n
 * descriptors of Table 7-130, 27h bytes each, from descriptor @first. The
 * first @drts descriptors of the list are of DRTs, the rest of RGTs.
 * Descriptor i has the Table Index 1200h + i, and the ports i and 255 - i
 * in its Active Port Mask.
 */
static void answer_table_desc(struct cxlmi_endpoint *ep, int drts, int first,
			      int n)
{
	uint8_t pl[4 + 16 * 0x27] = { 0 };

	put16(pl + 0x0, first);			/* Start Index */
	put16(pl + 0x2, n);			/* Number of Descriptors */
	for (int k = 0; k < n; k++) {
		uint8_t *b = pl + 4 + k * 0x27;
		int i = first + k;

		/* Bits[1:0] Table Type: 00b DRT, 01b RGT; Bits[7:2] reserved */
		b[0x00] = (i < drts ? 0x0 : 0x1) | (i & 1 ? 0xfc : 0);
		put16(b + 0x01, 0x1200 + i);	/* Table Index */
		/* Active Port Mask: a bit for each physical port number */
		b[0x03 + i / 8] |= 1 << (i % 8);
		b[0x03 + (255 - i) / 8] |= 1 << ((255 - i) % 8);
		memset(b + 0x23, 0xff, 4);	/* Reserved */
	}
	answer(ep, 0x5707, pl, 4 + n * 0x27);
}

/*
 * What a PBR switch with @tables tables, @drts of them DRTs, answers when
 * its primary FM reads its lists: no PID target, and a descriptor of each
 * table, which fit one response
 */
static void answer_pbr_lists(struct cxlmi_endpoint *ep, int drts, int tables)
{
	answer_pid_targets(ep, 0, 0, 0);
	answer_table_desc(ep, drts, 0, tables);
}

/*
 * Get Supported Logs (0400h, Tables 8-249 and 8-250) with the CEL alone,
 * and Get Log (0401h) of it: a CEL Entry is the Opcode and the Command
 * Effect, 2 bytes each (Table 8-254). Up to 32 opcodes.
 */
static void answer_cel(struct cxlmi_endpoint *ep, const uint16_t *opcodes,
		       size_t n)
{
	static const uint8_t cel_uuid[16] = {
		0x0d, 0xa9, 0xc0, 0xb5, 0xbf, 0x41, 0x4b, 0x78,
		0x8f, 0x79, 0x96, 0xb1, 0x62, 0x3b, 0x3f, 0x17
	};
	uint8_t logs[8 + 20] = { 0 }, cel[4 * 32] = { 0 };

	logs[0] = 1;				/* Number of Supported Log Entries */
	memcpy(logs + 8, cel_uuid, 16);		/* Log Identifier */
	logs[8 + 16] = 4 * n;			/* Log Size */
	for (size_t i = 0; i < n; i++)
		put16(cel + 4 * i, opcodes[i]);	/* Opcode */
	answer(ep, 0x0400, logs, sizeof(logs));
	answer(ep, 0x0401, cel, 4 * n);
}

/* the UUID the tests' FM registers with, and another FM's */
static const uint8_t pbr_our_uuid[16] = {
	0x4f, 0x1d, 0x0b, 0x52, 0x8c, 0x1e, 0x4a, 0x7b,
	0x9d, 0x35, 0x6e, 0x02, 0x11, 0xc8, 0x5a, 0x90
};
static const uint8_t pbr_other_uuid[16] = {
	0x4f, 0x1d, 0x0b, 0x52, 0x8c, 0x1e, 0x4a, 0x7b,
	0x9d, 0x35, 0x6e, 0x02, 0x11, 0xc8, 0x5a, 0x91
};

/* a context whose FM has the PID 001h and pbr_our_uuid */
static struct fmd_ctx *new_pbr_ctx(void)
{
	struct fmd_ctx *ctx = new_ctx();

	memcpy(ctx->pbr.fm_uuid, pbr_our_uuid, sizeof(ctx->pbr.fm_uuid));
	ctx->pbr.fm_uuid_valid = true;
	ctx->config.fm_pid = 0x001;
	return ctx;
}

/*
 * What a PBR switch lists to its primary FM in these tests: 5700h and
 * 5709h of the PBR Switch command set, not 570Ah
 */
static const uint16_t pbr_cel[] = {
	0x0001, 0x0400, 0x0401, 0x0700, 0x0701, 0x0702, 0x5100, 0x5101,
	0x5200, 0x5700, 0x5701, 0x5702, 0x5703, 0x5708, 0x5709, 0x5716,
};

/*
 * A switch that is not a PBR switch is discovered as it was, after one
 * Identify PBR Component (0700h): one that answers it Unsupported, and one
 * that answers it with no PID at all (it is not prohibited to a component
 * that is not a PBR component, Table 8-215) and then answers Identify
 * Switch Device (5100h), which a PBR switch "shall" refuse an FM that is
 * not its primary (Section 7.7.12.2). That answer is the one the discovery
 * of the switch uses: 5100h is not sent again. With --no-pbr no 0700h is
 * sent. Returns how many commands the first of them was sent.
 */
static unsigned int test_pbr_detect_hbr(void)
{
	unsigned int sent[3] = { 0 };
	int before = failures;

	for (int mode = 0; mode < 3; mode++) {
		struct fmd_ctx *ctx = new_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct fmd_switch *sw;
		char id[FMD_MAX_ID_LEN];
		int rc;

		answer_identify(ep, 0x7000 + mode, 0x00);
		if (mode == 0)
			answer_rc(ep, 0x0700, CXLMI_RET_UNSUPPORTED);
		else if (mode == 1)
			answer_pbr_identify(ep, 0xfff, 0xfff, NULL, 0xfff, NULL);
		else
			ctx->config.pbr_probe = false;
		/* one 5100h: a second would be answered Unsupported */
		answer_remote_switch(ep, true);
		answer_vcs(ep, 0, 0, unbound, unbound);

		rc = fmd_discover(ctx);
		CHECK(rc == 1, "mode %d: fmd_discover: %d", mode, rc);
		device_id(id, sizeof(id), 0x7000 + mode);
		sw = fmd_topology_find_switch(&ctx->topology, id);
		CHECK(sw, "mode %d: no switch", mode);
		if (sw) {
			CHECK(sw->pbr.owner == FMD_PBR_NOT &&
			      sw->pbr.state == FMD_PBR_STATE_NONE &&
			      !fmd_pbr_observe_only(sw),
			      "mode %d: owner %d, state %d", mode,
			      sw->pbr.owner, sw->pbr.state);
			CHECK(sw->num_usps == 1 && sw->num_dsps == 1 &&
			      sw->num_vcs == 1,
			      "mode %d: %d USP(s), %d DSP(s), %d VCS(s)", mode,
			      sw->num_usps, sw->num_dsps, sw->num_vcs);
			CHECK(ctx->topology.root->host_count == 1,
			      "mode %d: %d host(s)", mode,
			      ctx->topology.root->host_count);
		}
		sent[mode] = commands_sent(ep);
		fmd_ctx_free(ctx);
	}
	CHECK(sent[1] == sent[0], "no PID and 5100h answered: %u commands, not "
	      "the %u of 0700h Unsupported", sent[1], sent[0]);
	CHECK(sent[2] == sent[0] - 1, "--no-pbr: %u commands, not one fewer "
	      "than %u", sent[2], sent[0]);

	report("PBR detection: a switch that is not one is discovered as before",
	       before);
	return sent[0];
}

/*
 * A PBR switch with no primary FM is kept, and only observed: nothing is
 * sent to it but what it accepts from an FM that is not its primary
 * ("Identify, Get Supported Logs, Get Log, Identify PBR Component, Claim
 * Ownership", Section 7.7.12.2), and the one 5100h that tells it from a
 * switch that is not a PBR switch when it has no PID. One that has a PID
 * and no primary FM (as a fabric initialized statically has, Section
 * 7.7.12.1.1) is not sent that 5100h. A re-scan sends 0700h and no more.
 */
static void test_pbr_detect_unowned(void)
{
	int before = failures;

	for (int mode = 0; mode < 2; mode++) {
		struct fmd_ctx *ctx = new_pbr_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct fmd_switch *sw;
		char id[FMD_MAX_ID_LEN];
		unsigned int sent;
		int rc;

		answer_identify(ep, 0x7100 + mode, 0x00);
		if (mode == 0) {
			answer_pbr_identify(ep, 0xfff, 0xfff, NULL, 0xfff, NULL);
			answer_rc(ep, 0x5100, CXLMI_RET_UNSUPPORTED);
		} else {
			/* Bits[15:12] of a PID are reserved: not read */
			answer_pbr_identify(ep, 0xa020, 0xffff, NULL, 0xffff,
					    NULL);
		}

		rc = fmd_discover(ctx);
		CHECK(rc == 1, "mode %d: fmd_discover: %d", mode, rc);
		device_id(id, sizeof(id), 0x7100 + mode);
		sw = fmd_topology_find_switch(&ctx->topology, id);
		CHECK(sw, "mode %d: no switch", mode);
		if (!sw) {
			fmd_ctx_free(ctx);
			continue;
		}
		CHECK(sw->pbr.owner == FMD_PBR_UNOWNED &&
		      sw->pbr.state == FMD_PBR_STATE_IDENTIFIED &&
		      fmd_pbr_observe_only(sw),
		      "mode %d: owner %d, state %d", mode, sw->pbr.owner,
		      sw->pbr.state);
		CHECK(sw->pbr.id.pid == (mode ? 0x020 : 0xfff) &&
		      sw->pbr.id.primary_fm_pid == 0xfff &&
		      sw->pbr.id.secondary_fm_pid == 0xfff,
		      "mode %d: PID %03xh, primary %03xh, secondary %03xh",
		      mode, sw->pbr.id.pid, sw->pbr.id.primary_fm_pid,
		      sw->pbr.id.secondary_fm_pid);
		if (mode == 0)
			CHECK(commands_sent(ep) == 3 && last_opcode(ep) == 0x5100,
			      "no PID: %u commands, the last %04xh: not 0001h, "
			      "0700h and 5100h", commands_sent(ep),
			      last_opcode(ep));
		else
			CHECK(commands_sent(ep) == 2 && last_opcode(ep) == 0x0700,
			      "a PID: %u commands, the last %04xh: not 0001h "
			      "and 0700h", commands_sent(ep), last_opcode(ep));
		CHECK(!sw->base.first_child && sw->num_vcs == 0 &&
		      ctx->topology.root->port_count == 0 &&
		      ctx->topology.root->host_count == 0,
		      "mode %d: %d port(s), %d VCS(s), %d host(s)", mode,
		      ctx->topology.root->port_count, sw->num_vcs,
		      ctx->topology.root->host_count);

		/* nothing reads it: not its logs, nor a rediscovery */
		sent = commands_sent(ep);
		fmd_switch_events_poll(ctx);
		rc = fmd_switch_rediscover(ctx, sw);
		fmd_vcs_refresh(ctx, sw);
		CHECK(rc == 0 && commands_sent(ep) == sent,
		      "mode %d: rediscover %d, %u command(s) to a switch that "
		      "is only observed, the last %04xh", mode, rc,
		      commands_sent(ep) - sent, last_opcode(ep));
		/* nor are the ports an event names read */
		rc = fmd_switch_refresh_ports(ctx, sw, (const uint8_t[]){ 0, 1 },
					      2);
		CHECK(rc == 0 && commands_sent(ep) == sent,
		      "mode %d: a read of two ports: %d, %u command(s) to a "
		      "switch that is only observed, the last %04xh", mode, rc,
		      commands_sent(ep) - sent, last_opcode(ep));

		/* a re-scan asks who its primary FM is now, and no more */
		if (mode == 0)
			answer_pbr_identify(ep, 0xfff, 0xfff, NULL, 0xfff, NULL);
		else
			answer_pbr_identify(ep, 0x020, 0x003, pbr_other_uuid,
					    0xfff, NULL);
		fmd_rescan(ctx);
		CHECK(commands_sent(ep) == sent + 1 && last_opcode(ep) == 0x0700,
		      "mode %d: a re-scan sent %u command(s), the last %04xh: "
		      "not 0700h alone", mode, commands_sent(ep) - sent,
		      last_opcode(ep));
		CHECK(sw->pbr.owner == (mode ? FMD_PBR_OTHER : FMD_PBR_UNOWNED),
		      "mode %d: owner %d after the re-scan", mode,
		      sw->pbr.owner);
		fmd_ctx_free(ctx);
	}

	/*
	 * Only the device's own Unsupported to 5100h is the refusal of a
	 * PBR switch: with no PID in any field, a 5100h the mailbox or the
	 * CCI does not support says nothing of one, and the component is
	 * left to the discovery of a switch, which sends 5100h itself
	 */
	{
		struct fmd_ctx *ctx = new_pbr_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct fmd_switch *sw;
		char id[FMD_MAX_ID_LEN];

		answer_identify(ep, 0x7102, 0x00);
		answer_pbr_identify(ep, 0xfff, 0xfff, NULL, 0xfff, NULL);
		answer_rc(ep, 0x5100, CXLMI_RET_MBUNSUPPORTED);
		answer_rc(ep, 0x5100, CXLMI_RET_MBUNSUPPORTED);
		fmd_discover(ctx);
		device_id(id, sizeof(id), 0x7102);
		sw = fmd_topology_find_switch(&ctx->topology, id);
		CHECK(sw && sw->pbr.owner == FMD_PBR_NOT &&
		      sw->pbr.state == FMD_PBR_STATE_NONE &&
		      !fmd_pbr_observe_only(sw),
		      "5100h Unsupported Mailbox or CCI: %s, owner %d: not a "
		      "switch that is no PBR switch", sw ? "a switch" :
		      "no switch", sw ? (int)sw->pbr.owner : -1);
		CHECK(commands_sent(ep) > 3 && last_opcode(ep) == 0x5100,
		      "5100h Unsupported Mailbox or CCI: %u commands, the last "
		      "%04xh: not 0001h, 0700h, 5100h, and its discovery to "
		      "5100h again", commands_sent(ep), last_opcode(ep));
		fmd_ctx_free(ctx);
	}

	report("PBR detection: a switch with no primary FM is only observed",
	       before);
}

/*
 * A PBR switch another FM is the primary of is kept and only observed:
 * the primary's UUID is not this FM's, this FM has no UUID at all, or this
 * FM is the secondary.
 */
static void test_pbr_detect_other(void)
{
	int before = failures;

	for (int mode = 0; mode < 3; mode++) {
		struct fmd_ctx *ctx = mode == 1 ? new_ctx() : new_pbr_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct fmd_switch *sw;
		char id[FMD_MAX_ID_LEN];
		int rc;

		answer_identify(ep, 0x7200 + mode, 0x00);
		if (mode == 0)
			answer_pbr_identify(ep, 0x020, 0x003, pbr_other_uuid,
					    0xfff, NULL);
		else if (mode == 1)	/* a primary FM whose UUID is zeros */
			answer_pbr_identify(ep, 0x020, 0x003, NULL, 0xfff, NULL);
		else
			answer_pbr_identify(ep, 0x020, 0x003, pbr_other_uuid,
					    0x001, pbr_our_uuid);

		rc = fmd_discover(ctx);
		CHECK(rc == 1, "mode %d: fmd_discover: %d", mode, rc);
		device_id(id, sizeof(id), 0x7200 + mode);
		sw = fmd_topology_find_switch(&ctx->topology, id);
		CHECK(sw, "mode %d: no switch", mode);
		if (sw) {
			CHECK(sw->pbr.owner == FMD_PBR_OTHER &&
			      sw->pbr.state == FMD_PBR_STATE_IDENTIFIED &&
			      fmd_pbr_observe_only(sw) &&
			      !sw->pbr.fm_pid_mismatch,
			      "mode %d: owner %d, state %d", mode,
			      sw->pbr.owner, sw->pbr.state);
			CHECK(sw->pbr.id.primary_fm_pid == 0x003 &&
			      !memcmp(sw->pbr.id.primary_fm_uuid,
				      mode == 1 ? (const uint8_t[16]){ 0 } :
				      pbr_other_uuid, 16),
			      "mode %d: primary FM %03xh, or its UUID", mode,
			      sw->pbr.id.primary_fm_pid);
			CHECK(commands_sent(ep) == 2 && last_opcode(ep) == 0x0700,
			      "mode %d: %u commands, the last %04xh: not 0001h "
			      "and 0700h", mode, commands_sent(ep),
			      last_opcode(ep));
			CHECK(ctx->topology.root->port_count == 0,
			      "mode %d: %d port(s)", mode,
			      ctx->topology.root->port_count);
		}
		fmd_ctx_free(ctx);
	}

	report("PBR detection: another FM's switch is only observed", before);
}

/*
 * A PBR switch whose primary FM has this FM's UUID is its own: the CEL is
 * read, now that it lists more than the five commands, then Identify PBR
 * Switch (5700h), and the switch is discovered. @hbr: the commands a
 * switch that is not a PBR switch is sent. A registered FM PID that is not
 * --fm-pid is marked, and the switch read all the same.
 */
static void test_pbr_detect_self(unsigned int hbr)
{
	int before = failures;

	for (int mode = 0; mode < 2; mode++) {
		struct fmd_ctx *ctx = new_pbr_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct fmd_switch *sw;
		char id[FMD_MAX_ID_LEN];
		int rc;

		answer_identify(ep, 0x7300 + mode, 0x00);
		answer_pbr_identify(ep, 0x020, mode ? 0x005 : 0x001,
				    pbr_our_uuid, 0xfff, NULL);
		answer_cel(ep, pbr_cel, sizeof(pbr_cel) / sizeof(pbr_cel[0]));
		answer_pbr_switch(ep, 0x8000000000000005ULL, 2, 1, 0xc3);
		answer_pbr_lists(ep, 2, 3);
		answer_remote_switch(ep, true);
		answer_vcs(ep, 0, 0, unbound, unbound);

		rc = fmd_discover(ctx);
		CHECK(rc == 1, "mode %d: fmd_discover: %d", mode, rc);
		device_id(id, sizeof(id), 0x7300 + mode);
		sw = fmd_topology_find_switch(&ctx->topology, id);
		CHECK(sw, "mode %d: no switch", mode);
		if (!sw) {
			fmd_ctx_free(ctx);
			continue;
		}
		CHECK(sw->pbr.owner == FMD_PBR_SELF &&
		      sw->pbr.state == FMD_PBR_STATE_READ &&
		      !fmd_pbr_observe_only(sw) && !sw->pbr.incomplete,
		      "mode %d: owner %d, state %d, incomplete %d", mode,
		      sw->pbr.owner, sw->pbr.state, sw->pbr.incomplete);
		CHECK(sw->pbr.fm_pid_mismatch == (mode == 1),
		      "mode %d: FM PID mismatch %d", mode,
		      sw->pbr.fm_pid_mismatch);
		CHECK(sw->pbr.id.pid == 0x020, "mode %d: PID %03xh", mode,
		      sw->pbr.id.pid);
		CHECK(sw->pbr.ident_valid &&
		      sw->pbr.ident.gae_support_map == 0x8000000000000005ULL &&
		      sw->pbr.ident.num_drts == 2 && sw->pbr.ident.num_rgts == 1 &&
		      sw->pbr.ident.routing_modes_supported == 0xc3,
		      "mode %d: 5700h valid %d: GAE map %" PRIx64 ", %d DRT(s), "
		      "%d RGT(s), modes %02xh", mode, sw->pbr.ident_valid,
		      (uint64_t)sw->pbr.ident.gae_support_map,
		      sw->pbr.ident.num_drts, sw->pbr.ident.num_rgts,
		      sw->pbr.ident.routing_modes_supported);
		CHECK(sw->pbr.cel_valid && fmd_pbr_cel_has(sw, 0x0700) &&
		      fmd_pbr_cel_has(sw, 0x0702) &&
		      fmd_pbr_cel_has(sw, 0x5700) &&
		      fmd_pbr_cel_has(sw, 0x5709) &&
		      fmd_pbr_cel_has(sw, 0x5716),
		      "mode %d: the CEL after the claim lacks a command it "
		      "lists (valid %d)", mode, sw->pbr.cel_valid);
		CHECK(!fmd_pbr_cel_has(sw, 0x570a) &&
		      !fmd_pbr_cel_has(sw, 0x570b) &&
		      !fmd_pbr_cel_has(sw, 0x5704) &&
		      !fmd_pbr_cel_has(sw, 0x5100) &&
		      !fmd_pbr_cel_has(sw, 0x0001),
		      "mode %d: the CEL after the claim has a command it does "
		      "not list, or one that is no PBR command", mode);
		CHECK(sw->num_usps == 1 && sw->num_dsps == 1 && sw->num_vcs == 1,
		      "mode %d: %d USP(s), %d DSP(s), %d VCS(s)", mode,
		      sw->num_usps, sw->num_dsps, sw->num_vcs);
		/*
		 * 0400h, 0401h and 5700h more than a switch that is not PBR,
		 * and one 5703h and one 5707h when it has been read
		 */
		CHECK(commands_sent(ep) == hbr + 5,
		      "mode %d: %u commands, not %u", mode, commands_sent(ep),
		      hbr + 5);
		fmd_ctx_free(ctx);
	}

	report("PBR detection: its own switch: the CEL, 5700h, then the switch",
	       before);
}

/*
 * Its own PBR switch that answers Identify PBR Switch (5700h) Unsupported
 * is incomplete, and 5100h says why. Unsupported as well: the switch lists
 * this FM as its primary and refuses it as one that is not, and nothing
 * more is sent to it. Answered: the PBR Switch command set is not there,
 * and the switch is read with the commands of a switch that is not PBR,
 * from that 5100h answer.
 */
static void test_pbr_self_incomplete(unsigned int hbr)
{
	/* what a PBR device lists to an FM that is not its primary */
	static const uint16_t five[] = { 0x0001, 0x0400, 0x0401, 0x0700, 0x0701 };
	int before = failures;

	for (int mode = 0; mode < 2; mode++) {
		struct fmd_ctx *ctx = new_pbr_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct fmd_switch *sw;
		char id[FMD_MAX_ID_LEN];
		unsigned int sent;
		int rc;

		answer_identify(ep, 0x7400 + mode, 0x00);
		answer_pbr_identify(ep, 0x020, 0x001, pbr_our_uuid, 0xfff, NULL);
		answer_cel(ep, five, 5);
		answer_rc(ep, 0x5700, CXLMI_RET_UNSUPPORTED);
		if (mode == 0) {
			answer_rc(ep, 0x5100, CXLMI_RET_UNSUPPORTED);
		} else {
			answer_remote_switch(ep, true);
			answer_vcs(ep, 0, 0, unbound, unbound);
		}

		rc = fmd_discover(ctx);
		CHECK(rc == 1, "mode %d: fmd_discover: %d", mode, rc);
		device_id(id, sizeof(id), 0x7400 + mode);
		sw = fmd_topology_find_switch(&ctx->topology, id);
		CHECK(sw, "mode %d: no switch", mode);
		if (!sw) {
			fmd_ctx_free(ctx);
			continue;
		}
		CHECK(sw->pbr.owner == FMD_PBR_SELF && sw->pbr.incomplete &&
		      !sw->pbr.ident_valid,
		      "mode %d: owner %d, incomplete %d, 5700h valid %d", mode,
		      sw->pbr.owner, sw->pbr.incomplete, sw->pbr.ident_valid);
		CHECK(sw->pbr.last_error.opcode == 0x5700 &&
		      sw->pbr.last_error.rc == CXLMI_RET_UNSUPPORTED,
		      "mode %d: last error of %04xh, return code %d", mode,
		      sw->pbr.last_error.opcode, sw->pbr.last_error.rc);
		CHECK(!fmd_pbr_cel_has(sw, 0x5700), "mode %d: 5700h in a CEL "
		      "that does not list it", mode);
		if (mode == 0) {
			CHECK(!strcmp(sw->pbr.last_error.msg, "lists this FM as "
				      "primary but refuses it"),
			      "last error \"%s\"", sw->pbr.last_error.msg);
			CHECK(fmd_pbr_observe_only(sw), "a switch that refuses "
			      "its primary FM is not only observed");
			CHECK(commands_sent(ep) == 6 && last_opcode(ep) == 0x5100,
			      "%u commands, the last %04xh: not 0001h, 0700h, "
			      "0400h, 0401h, 5700h and 5100h", commands_sent(ep),
			      last_opcode(ep));
			CHECK(ctx->topology.root->port_count == 0, "%d port(s)",
			      ctx->topology.root->port_count);
			sent = commands_sent(ep);
			fmd_switch_events_poll(ctx);
			fmd_switch_rediscover(ctx, sw);
			CHECK(commands_sent(ep) == sent, "%u command(s) to a "
			      "switch that refuses this FM, the last %04xh",
			      commands_sent(ep) - sent, last_opcode(ep));
			/* nor does a re-scan ask it who its primary FM is */
			fmd_rescan(ctx);
			CHECK(commands_sent(ep) == sent &&
			      sw->pbr.owner == FMD_PBR_SELF && sw->pbr.refused,
			      "a re-scan sent %u command(s) to a switch that "
			      "refuses this FM, the last %04xh; owner %d",
			      commands_sent(ep) - sent, last_opcode(ep),
			      sw->pbr.owner);
		} else {
			CHECK(!strcmp(sw->pbr.last_error.msg, "PBR switch "
				      "commands (57xxh, MPSW) not implemented"),
			      "last error \"%s\"", sw->pbr.last_error.msg);
			CHECK(!fmd_pbr_observe_only(sw), "a switch without the "
			      "PBR Switch command set is only observed");
			CHECK(sw->num_usps == 1 && sw->num_dsps == 1 &&
			      sw->num_vcs == 1, "%d USP(s), %d DSP(s), %d VCS(s)",
			      sw->num_usps, sw->num_dsps, sw->num_vcs);
			CHECK(commands_sent(ep) == hbr + 3,
			      "%u commands, not %u: 5100h is sent once",
			      commands_sent(ep), hbr + 3);
		}
		fmd_ctx_free(ctx);
	}

	report("PBR detection: its own switch without 5700h, for either cause",
	       before);
}

/*
 * A command of the detection that fails for the moment says nothing of
 * the switch: it is not added, and is discovered at the next re-scan.
 */
static void test_pbr_detect_transient(void)
{
	int before = failures;

	for (int mode = 0; mode < 3; mode++) {
		struct fmd_ctx *ctx = new_pbr_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct fmd_switch *sw;
		char id[FMD_MAX_ID_LEN];
		int rc;

		answer_identify(ep, 0x7500 + mode, 0x00);
		if (mode == 0) {
			answer_rc(ep, 0x0700, CXLMI_RET_RETRY);
		} else if (mode == 1) {
			answer_pbr_identify(ep, 0xfff, 0xfff, NULL, 0xfff, NULL);
			answer_rc(ep, 0x5100, CXLMI_RET_INTERNAL);
		} else {
			answer_pbr_identify(ep, 0x020, 0x001, pbr_our_uuid,
					    0xfff, NULL);
			answer_cel(ep, pbr_cel, 16);
			answer_rc(ep, 0x5700, CXLMI_RET_BUSY);
		}

		rc = fmd_discover(ctx);
		device_id(id, sizeof(id), 0x7500 + mode);
		CHECK(rc == 0 && !fmd_topology_find_switch(&ctx->topology, id),
		      "mode %d: fmd_discover %d, the switch %s", mode, rc,
		      fmd_topology_find_switch(&ctx->topology, id) ? "added" :
		      "not added");
		CHECK(last_opcode(ep) == (mode == 0 ? 0x0700 : mode == 1 ?
					  0x5100 : 0x5700),
		      "mode %d: last command %04xh", mode, last_opcode(ep));

		/* the next time it answers as a switch that is not PBR */
		answer_identify(ep, 0x7500 + mode, 0x00);
		answer_rc(ep, 0x0700, CXLMI_RET_UNSUPPORTED);
		answer_remote_switch(ep, true);
		answer_vcs(ep, 0, 0, unbound, unbound);
		fmd_rescan(ctx);
		sw = fmd_topology_find_switch(&ctx->topology, id);
		CHECK(sw && sw->pbr.owner == FMD_PBR_NOT && sw->num_dsps == 1,
		      "mode %d: the switch is %s after the re-scan", mode,
		      sw ? "not read" : "not there");
		fmd_ctx_free(ctx);
	}

	report("PBR detection: a failure of the moment is tried again", before);
}

/* Oem.Cxl of @j, as text with its keys sorted: the caller frees it */
static char *oem_cxl_text(json_t *j)
{
	json_t *cxl = json_object_get(json_object_get(j, "Oem"), "Cxl");

	return cxl ? json_dumps(cxl, JSON_COMPACT | JSON_SORT_KEYS) : NULL;
}

/* One switch of test_pbr_redfish(), discovered and served */
static void pbr_redfish_case(const char *what, int kind, const char *state,
			     const char *health, const char *pbr)
{
	static const uint16_t five[] = { 0x0001, 0x0400, 0x0401, 0x0700, 0x0701 };
	struct fmd_ctx *ctx = kind == 3 ? new_ctx() : new_pbr_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	char id[FMD_MAX_ID_LEN], want[1024], *text;
	json_t *j, *st, *coll;
	int rc;

	answer_identify(ep, 0x7600 + kind, 0x00);
	switch (kind) {
	case 0:		/* not a PBR switch */
		answer_rc(ep, 0x0700, CXLMI_RET_UNSUPPORTED);
		answer_remote_switch(ep, true);
		answer_vcs(ep, 0, 0, unbound, unbound);
		break;
	case 1:		/* no primary FM, and no PID */
		answer_pbr_identify(ep, 0xfff, 0xfff, NULL, 0xfff, NULL);
		answer_rc(ep, 0x5100, CXLMI_RET_UNSUPPORTED);
		break;
	case 2:		/* another FM's, this FM its secondary */
		answer_pbr_identify(ep, 0x020, 0x003, pbr_other_uuid, 0x001,
				    pbr_our_uuid);
		break;
	case 3:		/* another FM's, registered with a UUID of zeros */
		answer_pbr_identify(ep, 0x020, 0x003, NULL, 0xfff, NULL);
		break;
	case 4:		/* its own, registered with a PID that is not --fm-pid */
		answer_pbr_identify(ep, 0x020, 0x005, pbr_our_uuid, 0xfff, NULL);
		answer_cel(ep, pbr_cel, sizeof(pbr_cel) / sizeof(pbr_cel[0]));
		answer_pbr_switch(ep, 0x8000000000000005ULL, 2, 1, 0xc3);
		answer_pbr_lists(ep, 2, 3);
		answer_remote_switch(ep, true);
		answer_vcs(ep, 0, 0, unbound, unbound);
		break;
	case 5:		/* its own, and it refuses this FM */
	case 6:		/* its own, without the PBR Switch command set */
		answer_pbr_identify(ep, 0x020, 0x001, pbr_our_uuid, 0xfff, NULL);
		answer_cel(ep, five, 5);
		answer_rc(ep, 0x5700, CXLMI_RET_UNSUPPORTED);
		if (kind == 5) {
			answer_rc(ep, 0x5100, CXLMI_RET_UNSUPPORTED);
		} else {
			answer_remote_switch(ep, true);
			answer_vcs(ep, 0, 0, unbound, unbound);
		}
		break;
	}

	rc = fmd_discover(ctx);
	CHECK(rc == 1, "%s: fmd_discover: %d", what, rc);
	device_id(id, sizeof(id), 0x7600 + kind);
	j = fmd_redfish_switch(ctx, "CXL", id);
	CHECK(j, "%s: no Switch", what);
	if (!j) {
		fmd_ctx_free(ctx);
		return;
	}

	CHECK(!strcmp(json_string_value(json_object_get(j, "@odata.type")) ?: "",
		      "#Switch.v1_11_0.Switch"), "%s: @odata.type %s", what,
	      json_string_value(json_object_get(j, "@odata.type")) ?: "none");
	st = json_object_get(j, "Status");
	CHECK(!strcmp(json_string_value(json_object_get(st, "State")) ?: "",
		      state) &&
	      !strcmp(json_string_value(json_object_get(st, "Health")) ?: "",
		      health) && json_object_size(st) == 2,
	      "%s: Status %s/%s, not %s/%s alone", what,
	      json_string_value(json_object_get(st, "State")) ?: "none",
	      json_string_value(json_object_get(st, "Health")) ?: "none",
	      state, health);

	text = oem_cxl_text(j);
	if (!pbr) {
		CHECK(!json_object_get(j, "Oem"), "%s: Oem %s on a switch that "
		      "is not a PBR switch", what, text ?: "without Cxl");
	} else {
		snprintf(want, sizeof(want), "{\"@odata.type\":"
			 "\"#Cxl.v1_0_0.Switch\",\"PBR\":%s}", pbr);
		CHECK(text && !strcmp(text, want) &&
		      json_object_size(json_object_get(j, "Oem")) == 1,
		      "%s: Oem.Cxl\n  is   %s\n  want %s", what,
		      text ?: "not there", want);
	}
	free(text);
	json_decref(j);

	/*
	 * ReturnCode is the Return Code the command was answered with,
	 * Success (0) included, and null only if no response was read
	 * (libcxlmi's -1)
	 */
	if (kind == 6) {
		struct fmd_switch *sw = fmd_topology_find_switch(&ctx->topology,
								 id);
		static const int rcs[] = { -1, 0, CXLMI_RET_BUSY };

		for (size_t i = 0; sw && i < sizeof(rcs) / sizeof(rcs[0]); i++) {
			json_t *code;

			sw->pbr.last_error.rc = rcs[i];
			j = fmd_redfish_switch(ctx, "CXL", id);
			code = json_object_get(json_object_get(json_object_get(
				json_object_get(json_object_get(j, "Oem"), "Cxl"),
				"PBR"), "LastError"), "ReturnCode");
			text = code ? json_dumps(code, JSON_ENCODE_ANY) : NULL;
			if (rcs[i] < 0)
				CHECK(json_is_null(code), "%s: ReturnCode %s "
				      "when no response was read, not null",
				      what, text ?: "not there");
			else
				CHECK(json_is_integer(code) &&
				      json_integer_value(code) == rcs[i],
				      "%s: ReturnCode %s of the Return Code %d",
				      what, text ?: "not there", rcs[i]);
			free(text);
			json_decref(j);
		}
	}

	/* a switch that is only observed has no ports and no VCSs */
	if (kind == 1 || kind == 2 || kind == 3 || kind == 5) {
		coll = fmd_redfish_ports_collection(ctx, "CXL", id);
		CHECK(coll && json_array_size(json_object_get(coll, "Members")) == 0,
		      "%s: %d port(s)", what, coll ?
		      (int)json_array_size(json_object_get(coll, "Members")) : -1);
		json_decref(coll);
		coll = fmd_redfish_vcs_collection(ctx, "CXL", id);
		CHECK(coll && json_array_size(json_object_get(coll, "Members")) == 0,
		      "%s: %d VCS(s)", what, coll ?
		      (int)json_array_size(json_object_get(coll, "Members")) : -1);
		json_decref(coll);
	}
	fmd_ctx_free(ctx);
}

/*
 * What Identify PBR Component (0700h, Table 8-303) and Identify PBR Switch
 * (5700h, Table 7-114) say of a PBR switch is served as its Oem.Cxl.PBR,
 * and whose the switch is as its Status: no primary FM StandbyOffline,
 * another FM's UnavailableOffline, its own Enabled, with Health Warning
 * when a command it failed keeps cxl-fmd from managing it. A PID of FFFh
 * is null, as is the UUID of an FM that is not registered. A switch that
 * is not a PBR switch has no Oem. Switch, Port and Zone are of the schema
 * versions with the PBR properties, and $metadata includes the versions
 * served.
 */
static void test_pbr_redfish(void)
{
#define OUR_UUID "4f1d0b52-8c1e-4a7b-9d35-6e0211c85a90"
#define OTHER_UUID "4f1d0b52-8c1e-4a7b-9d35-6e0211c85a91"
#define NO_FM "{\"PID\":null,\"UUID\":null}"
	int before = failures;
	struct fmd_ctx *ctx = new_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct fmd_component *child;
	struct fmd_switch *sw;
	char id[FMD_MAX_ID_LEN], zone[FMD_MAX_ID_LEN + 16], incl[96], pbr[768];
	const char *type;
	char *meta;
	json_t *j;
	int rc;

	pbr_redfish_case("not a PBR switch", 0, "Enabled", "OK", NULL);
	pbr_redfish_case("no primary FM", 1, "StandbyOffline", "OK",
		"{\"FMPIDMismatch\":false,\"Incomplete\":false,"
		"\"Ownership\":\"Unowned\",\"PID\":null,"
		"\"PrimaryFM\":" NO_FM ",\"SecondaryFM\":" NO_FM ","
		"\"State\":\"Identified\"}");
	pbr_redfish_case("another FM's", 2, "UnavailableOffline", "OK",
		"{\"FMPIDMismatch\":false,\"Incomplete\":false,"
		"\"Ownership\":\"OtherFM\",\"PID\":32,"
		"\"PrimaryFM\":{\"PID\":3,\"UUID\":\"" OTHER_UUID "\"},"
		"\"SecondaryFM\":{\"PID\":1,\"UUID\":\"" OUR_UUID "\"},"
		"\"State\":\"Identified\"}");
	pbr_redfish_case("an FM with a UUID of zeros", 3, "UnavailableOffline",
		"OK",
		"{\"FMPIDMismatch\":false,\"Incomplete\":false,"
		"\"Ownership\":\"OtherFM\",\"PID\":32,"
		"\"PrimaryFM\":{\"PID\":3,\"UUID\":"
		"\"00000000-0000-0000-0000-000000000000\"},"
		"\"SecondaryFM\":" NO_FM ",\"State\":\"Identified\"}");
	pbr_redfish_case("its own", 4, "Enabled", "OK",
		"{\"DynamicRoutingModes\":[\"Random\",\"CongestionAvoidance\","
		"\"VendorSpecific1\",\"VendorSpecific2\"],"
		"\"FMPIDMismatch\":true,\"GAESupportVCSs\":[0,2,63],"
		"\"Incomplete\":false,\"NumberOfDRTs\":2,\"NumberOfRGTs\":1,"
		"\"Ownership\":\"Self\",\"PID\":32,"
		"\"PrimaryFM\":{\"PID\":5,\"UUID\":\"" OUR_UUID "\"},"
		"\"SecondaryFM\":" NO_FM ",\"State\":\"Read\"}");
	snprintf(pbr, sizeof(pbr),
		"{\"FMPIDMismatch\":false,\"Incomplete\":true,"
		"\"LastError\":{\"Message\":\"lists this FM as primary but "
		"refuses it\",\"Opcode\":%d,\"ReturnCode\":%d},"
		"\"Ownership\":\"Self\",\"PID\":32,"
		"\"PrimaryFM\":{\"PID\":1,\"UUID\":\"" OUR_UUID "\"},"
		"\"SecondaryFM\":" NO_FM ",\"State\":\"Owned\"}",
		0x5700, CXLMI_RET_UNSUPPORTED);
	pbr_redfish_case("its own, refusing this FM", 5, "Enabled", "Warning",
			 pbr);
	snprintf(pbr, sizeof(pbr),
		"{\"FMPIDMismatch\":false,\"Incomplete\":true,"
		"\"LastError\":{\"Message\":\"PBR switch commands (57xxh, "
		"MPSW) not implemented\",\"Opcode\":%d,\"ReturnCode\":%d},"
		"\"Ownership\":\"Self\",\"PID\":32,"
		"\"PrimaryFM\":{\"PID\":1,\"UUID\":\"" OUR_UUID "\"},"
		"\"SecondaryFM\":" NO_FM ",\"State\":\"Owned\"}",
		0x5700, CXLMI_RET_UNSUPPORTED);
	pbr_redfish_case("its own, without 57xxh", 6, "Enabled", "Warning", pbr);
#undef NO_FM
#undef OTHER_UUID
#undef OUR_UUID

	/* the versions of Port and Zone, and what $metadata includes */
	answer_identify(ep, 0x7610, 0x00);
	answer_rc(ep, 0x0700, CXLMI_RET_UNSUPPORTED);
	answer_remote_switch(ep, true);
	answer_vcs(ep, 0, 0, unbound, unbound);
	rc = fmd_discover(ctx);
	CHECK(rc == 1, "fmd_discover: %d", rc);
	device_id(id, sizeof(id), 0x7610);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(sw, "no switch");
	meta = fmd_redfish_metadata(ctx);
	CHECK(meta, "no $metadata");
	if (sw && meta) {
		child = NULL;
		fmd_for_each_child_type(&sw->base, child, FMD_COMPONENT_PORT)
			break;
		j = child ? fmd_redfish_port(ctx, "CXL", id, child->id) : NULL;
		type = json_string_value(json_object_get(j, "@odata.type"));
		CHECK(type && !strcmp(type, "#Port.v1_20_0.Port"),
		      "Port @odata.type %s", type ?: "none");
		json_decref(j);

		snprintf(zone, sizeof(zone), "%s_vcs0", id);
		j = fmd_redfish_zone(ctx, "CXL", zone);
		type = json_string_value(json_object_get(j, "@odata.type"));
		CHECK(type && !strcmp(type, "#Zone.v1_6_3.Zone"),
		      "Zone @odata.type %s", type ?: "none");
		json_decref(j);

		static const char *const served[] = {
			"Switch.v1_11_0", "Port.v1_20_0",
		};
		static const char *const stale[] = {
			"Switch.v1_10_0", "Port.v1_11_0", "Port.v1_17_0",
		};
		for (size_t i = 0; i < sizeof(served) / sizeof(served[0]); i++) {
			snprintf(incl, sizeof(incl),
				 "<edmx:Include Namespace=\"%s\"/>", served[i]);
			CHECK(strstr(meta, incl), "$metadata does not include "
			      "%s", served[i]);
		}
		for (size_t i = 0; i < sizeof(stale) / sizeof(stale[0]); i++)
			CHECK(!strstr(meta, stale[i]), "$metadata names %s, "
			      "which is not served", stale[i]);
	}
	free(meta);
	fmd_ctx_free(ctx);

	report("PBR switch in Redfish: Oem.Cxl.PBR, Status, schema versions",
	       before);
}

/* fmd_journal_recover(), with what it logs at info level and above in @buf */
static void recover_logged(struct fmd_ctx *ctx, char *buf, size_t len)
{
	enum fmd_log_level level = ctx->log_level;
	FILE *tmp = tmpfile();
	int saved;
	size_t n;

	if (!tmp) {
		printf("FAIL  cannot make a temporary file\n");
		exit(1);
	}
	fflush(stderr);
	saved = dup(STDERR_FILENO);
	dup2(fileno(tmp), STDERR_FILENO);
	ctx->log_level = FMD_LOG_INFO;
	fmd_journal_recover(ctx);
	ctx->log_level = level;
	fflush(stderr);
	dup2(saved, STDERR_FILENO);
	close(saved);
	rewind(tmp);
	n = fread(buf, 1, len - 1, tmp);
	buf[n] = '\0';
	fclose(tmp);
}

/* a context with the journal of @dir whose FM has the PID 001h and pbr_our_uuid */
static struct fmd_ctx *pbr_journal_ctx(const char *dir)
{
	struct fmd_ctx *ctx = journal_ctx(dir);

	memcpy(ctx->pbr.fm_uuid, pbr_our_uuid, sizeof(ctx->pbr.fm_uuid));
	ctx->pbr.fm_uuid_valid = true;
	ctx->config.fm_pid = 0x001;
	return ctx;
}

/*
 * A PBR switch with the PID 020h and no primary FM, on an endpoint of its
 * own, discovered: only observed
 */
static struct fmd_switch *pbr_unowned_switch(struct fmd_ctx *ctx,
					     struct cxlmi_endpoint **ep,
					     uint64_t serial)
{
	char id[FMD_MAX_ID_LEN];

	*ep = new_device(ctx);
	answer_identify(*ep, serial, 0x00);
	answer_pbr_identify(*ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	fmd_discover(ctx);
	cxlmi_mock_clear_responses(*ep);
	device_id(id, sizeof(id), serial);
	return fmd_topology_find_switch(&ctx->topology, id);
}

/* what the switch of a claim under way shows a restart */
enum claim_shows {
	CLAIM_OURS,		/* its primary FM has the UUID of the record */
	CLAIM_OURS_THEN,	/* the same, and the FM has another UUID now */
	CLAIM_ANOTHER,		/* its primary FM is another */
	CLAIM_NONE,		/* it has no primary FM */
	CLAIM_UNREAD,		/* Identify PBR Component fails */
	CLAIM_NO_PBR,		/* --no-pbr: it is not asked */
	CLAIM_NO_SWITCH,	/* the switch is not found */
};

/*
 * A Claim Ownership (0701h) whose record is written and whose operation is
 * not over when cxl-fmd stops, and a restart. The record alone says a
 * claim may have been sent; the switch says whether it took: "Primary FM
 * PID ... A value of FFFh indicates no primary FM is registered" and
 * "Primary FM UUID" (Identify PBR Component, 0700h, CXL r4.0 Table 8-303).
 * So the switch is asked once more, with 0700h alone, and the record ends
 * on what it answers. The claim is never sent again from the record:
 * Operation 00h "shall fail with Invalid Input if a device already has a
 * primary FM registered" (Section 8.2.10.8.2), and Table 8-304 has no
 * operation that gives a registration up.
 */
static void journal_pbr_claim(uint64_t serial, enum claim_shows shows)
{
	char dir[64], id[FMD_TASK_ID_LEN], text[8192], log[4096];
	struct cxlmi_endpoint *ep = NULL;
	struct fmd_switch *sw;
	struct fmd_ctx *ctx;
	const char *want = NULL;
	unsigned int s0;
	int rc, open;

	journal_tmpdir(dir, sizeof(dir));
	ctx = pbr_journal_ctx(dir);
	sw = pbr_unowned_switch(ctx, &ep, serial);
	if (!sw) {
		CHECK(0, "shows %d: no switch", shows);
		goto out;
	}
	fmd_op_id(ctx, id, sizeof(id));
	rc = fmd_journal_pbr_claim(ctx, id, sw, 0x020);
	CHECK(rc == 0 && fmd_journal_open_ops(ctx) == 1,
	      "shows %d: the claim's record: %d, %d open", shows, rc,
	      fmd_journal_open_ops(ctx));
	/* cxl-fmd stops: the claim was sent, or it was not */
	fmd_ctx_free(ctx);

	ctx = pbr_journal_ctx(dir);
	ep = NULL;
	sw = NULL;
	if (shows != CLAIM_NO_SWITCH) {
		sw = pbr_unowned_switch(ctx, &ep, serial);
		if (!sw) {
			CHECK(0, "shows %d: no switch after the restart", shows);
			goto out;
		}
	}
	CHECK(fmd_journal_open_ops(ctx) == 1, "shows %d: %d open after the restart",
	      shows, fmd_journal_open_ops(ctx));
	switch (shows) {
	case CLAIM_OURS_THEN:
		/*
		 * the claim is judged against the UUID it was sent with,
		 * which is the record's, not the one the FM has now
		 */
		memcpy(ctx->pbr.fm_uuid, pbr_other_uuid,
		       sizeof(ctx->pbr.fm_uuid));
		answer_pbr_identify(ep, 0x020, 0x001, pbr_our_uuid, 0xfff, NULL);
		want = ": done";
		break;
	case CLAIM_OURS:
		answer_pbr_identify(ep, 0x020, 0x001, pbr_our_uuid, 0xfff, NULL);
		want = ": done";
		break;
	case CLAIM_ANOTHER:
		answer_pbr_identify(ep, 0x020, 0x003, pbr_other_uuid, 0xfff, NULL);
		want = ": lost";
		break;
	case CLAIM_NONE:
		answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
		want = ": failed";
		break;
	case CLAIM_UNREAD:
		answer_rc(ep, 0x0700, CXLMI_RET_INTERNAL);
		break;
	case CLAIM_NO_PBR:
		ctx->config.pbr_probe = false;
		answer_pbr_identify(ep, 0x020, 0x001, pbr_our_uuid, 0xfff, NULL);
		break;
	case CLAIM_NO_SWITCH:
		break;
	}
	/* a Claim Ownership sent again would be answered Success */
	if (ep)
		answer_rc(ep, 0x0701, CXLMI_RET_SUCCESS);
	s0 = ep ? commands_sent(ep) : 0;
	recover_logged(ctx, log, sizeof(log));
	open = fmd_journal_open_ops(ctx);
	journal_size(dir, text, sizeof(text));

	if (want) {
		CHECK(commands_sent(ep) - s0 == 1 && last_opcode(ep) == 0x0700 &&
		      last_tunnel_is(ep, CXLMI_NO_TUNNEL),
		      "shows %d: %u command(s), the last %04xh: not one 0700h",
		      shows, commands_sent(ep) - s0, last_opcode(ep));
		CHECK(open == 0 && !strstr(text, "pbr_claim"),
		      "shows %d: %d open, and the journal is %s", shows, open, text);
		CHECK(strstr(log, want), "shows %d: no \"%s\" in what is logged: %s",
		      shows, want, log);
		/* the switch is as discovery left it: recovery only reads */
		CHECK(sw->pbr.owner == FMD_PBR_UNOWNED, "shows %d: owner %d",
		      shows, sw->pbr.owner);
	} else {
		unsigned int sent = shows == CLAIM_UNREAD ? 1 : 0;

		CHECK(!ep || (commands_sent(ep) - s0 == sent &&
			      (!sent || last_opcode(ep) == 0x0700)),
		      "shows %d: %u command(s), the last %04xh", shows,
		      ep ? commands_sent(ep) - s0 : 0, ep ? last_opcode(ep) : 0);
		/* kept, and still there after the compaction */
		CHECK(open == 1 && strstr(text, "\"kind\":\"pbr_claim\"") &&
		      strstr(text, id),
		      "shows %d: %d open, and the journal is %s", shows, open, text);
		CHECK(strstr(log, "kept for the next start") &&
		      !strstr(log, "is not known"),
		      "shows %d: not said to be kept: %s", shows, log);
	}
out:
	fmd_ctx_free(ctx);
	journal_rmdir(dir);
}

/*
 * The record of a claim: who claims (the FM's PID and UUID), which switch
 * (its Id, serial number and path) and with which PID, on the disk before
 * anything is sent; and its end. Then a switch behind another: the record
 * names its path, and the restart asks it along that path. And a mock
 * topology, whose switch is what its file says.
 */
static void test_journal_pbr_claim(void)
{
	DEFINE_CXLMI_TUNNEL(want, { CXLMI_TUNNEL_HOP_PBR_PID, 0x20 });
	char dir[64], id[FMD_TASK_ID_LEN], text[8192], log[4096];
	char sw_id[FMD_MAX_ID_LEN];
	struct cxlmi_endpoint *ep;
	struct fmd_switch *sw;
	struct fmd_ctx *ctx;
	int before = failures, rc;
	unsigned int s0;

	journal_tmpdir(dir, sizeof(dir));
	ctx = pbr_journal_ctx(dir);
	sw = pbr_unowned_switch(ctx, &ep, 0x7a00);
	if (!sw) {
		CHECK(0, "no switch");
		fmd_ctx_free(ctx);
		journal_rmdir(dir);
		goto restarts;
	}
	device_id(sw_id, sizeof(sw_id), 0x7a00);
	s0 = commands_sent(ep);
	fmd_journal_sync = j_sync_counts;
	j_sync_calls = 0;
	fmd_op_id(ctx, id, sizeof(id));
	rc = fmd_journal_pbr_claim(ctx, id, sw, 0x020);
	fmd_journal_sync = fdatasync;
	journal_size(dir, text, sizeof(text));
	CHECK(rc == 0 && j_sync_calls >= 1 && fmd_journal_open_ops(ctx) == 1 &&
	      commands_sent(ep) == s0,
	      "the record: %d, %d sync(s), %d open, %u command(s)", rc,
	      j_sync_calls, fmd_journal_open_ops(ctx), commands_sent(ep) - s0);
	CHECK(strstr(text, "\"t\":\"op\"") && strstr(text, id) &&
	      strstr(text, "\"kind\":\"pbr_claim\"") &&
	      strstr(text, "\"type\":\"switch\"") && strstr(text, sw_id) &&
	      strstr(text, "\"serial\":\"0x7a00\"") &&
	      strstr(text, "\"path\":\"\"") &&
	      strstr(text, "\"fm_pid\":1,") &&
	      strstr(text, "\"fm_uuid\":\"4f1d0b52-8c1e-4a7b-9d35-6e0211c85a90\"") &&
	      strstr(text, "\"assigned_pid\":32}") &&
	      strstr(text, "\"baseline\":{\"pid\":32}"),
	      "the record of a claim: %s", text);
	fmd_journal_end(ctx, id, "done");
	journal_size(dir, text, sizeof(text));
	CHECK(!fmd_journal_open_ops(ctx) && strstr(text, "\"t\":\"end\"") &&
	      strstr(text, "\"result\":\"done\""), "its end: %d open, %s",
	      fmd_journal_open_ops(ctx), text);

	/* a record that is not synced: -EIO, and the claim is not to be sent */
	fmd_journal_sync = j_sync_fails;
	fmd_op_id(ctx, id, sizeof(id));
	rc = fmd_journal_pbr_claim(ctx, id, sw, 0x020);
	fmd_journal_sync = fdatasync;
	CHECK(rc == -EIO && !fmd_journal_open_ops(ctx),
	      "a record not synced: %d, %d open", rc, fmd_journal_open_ops(ctx));
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/* with no journal there is nothing to write, as for every record */
	ctx = new_pbr_ctx();
	sw = pbr_unowned_switch(ctx, &ep, 0x7a01);
	rc = sw ? fmd_journal_pbr_claim(ctx, "x-1", sw, 0x020) : -1;
	CHECK(rc == 0, "no journal: %d", rc);
	fmd_ctx_free(ctx);

restarts:
	journal_pbr_claim(0x7a10, CLAIM_OURS);
	journal_pbr_claim(0x7a11, CLAIM_ANOTHER);
	journal_pbr_claim(0x7a12, CLAIM_NONE);
	journal_pbr_claim(0x7a13, CLAIM_UNREAD);
	journal_pbr_claim(0x7a14, CLAIM_NO_PBR);
	journal_pbr_claim(0x7a15, CLAIM_NO_SWITCH);
	journal_pbr_claim(0x7a16, CLAIM_OURS_THEN);

	/*
	 * A switch behind another, reached by its PID, which has no PID of
	 * its own yet: the claim assigns it 021h
	 */
	journal_tmpdir(dir, sizeof(dir));
	device_id(sw_id, sizeof(sw_id), 0x7a20);
	for (int run = 0; run < 2; run++) {
		ctx = pbr_journal_ctx(dir);
		ep = new_device(ctx);
		sw = fmd_switch_create(sw_id);
		if (!sw) {
			printf("FAIL  cannot create a switch\n");
			exit(1);
		}
		sw->base.ep = ep;
		sw->identify.serial_num = 0x7a20;
		sw->path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 });
		sw->pbr.owner = FMD_PBR_UNOWNED;
		sw->pbr.state = FMD_PBR_STATE_IDENTIFIED;
		sw->pbr.id.pid = sw->pbr.id.primary_fm_pid = 0xfff;
		sw->pbr.id.secondary_fm_pid = 0xfff;
		fmd_topology_add(&ctx->topology, &sw->base, NULL);
		if (run == 0) {
			fmd_op_id(ctx, id, sizeof(id));
			rc = fmd_journal_pbr_claim(ctx, id, sw, 0x021);
			journal_size(dir, text, sizeof(text));
			CHECK(rc == 0 && strstr(text, "\"path\":\"PBR_PID 020h\"") &&
			      strstr(text, "\"assigned_pid\":33}") &&
			      strstr(text, "\"baseline\":{\"pid\":4095}"),
			      "the record of a claim along a path: %d, %s", rc, text);
		} else {
			answer_pbr_identify(ep, 0x021, 0x001, pbr_our_uuid, 0xfff,
					    NULL);
			s0 = commands_sent(ep);
			recover_logged(ctx, log, sizeof(log));
			CHECK(commands_sent(ep) - s0 == 1 &&
			      last_opcode(ep) == 0x0700 && last_tunnel_is(ep, &want),
			      "0700h not sent once along the path: %u command(s), "
			      "the last %04xh", commands_sent(ep) - s0,
			      last_opcode(ep));
			CHECK(!fmd_journal_open_ops(ctx) && strstr(log, ": done"),
			      "a claim along a path: %d open, %s",
			      fmd_journal_open_ops(ctx), log);
		}
		fmd_ctx_free(ctx);
	}
	journal_rmdir(dir);

	/* a mock's switch (no endpoint) is what its file says: this FM's */
	journal_tmpdir(dir, sizeof(dir));
	device_id(sw_id, sizeof(sw_id), 0x7a21);
	for (int run = 0; run < 2; run++) {
		ctx = pbr_journal_ctx(dir);
		sw = fmd_switch_create(sw_id);
		if (!sw) {
			printf("FAIL  cannot create a switch\n");
			exit(1);
		}
		sw->identify.serial_num = 0x7a21;
		sw->pbr.owner = run ? FMD_PBR_SELF : FMD_PBR_UNOWNED;
		sw->pbr.id.pid = 0x020;
		sw->pbr.id.primary_fm_pid = run ? 0x001 : 0xfff;
		sw->pbr.id.secondary_fm_pid = 0xfff;
		if (run)
			memcpy(sw->pbr.id.primary_fm_uuid, pbr_our_uuid, 16);
		fmd_topology_add(&ctx->topology, &sw->base, NULL);
		if (run == 0) {
			fmd_op_id(ctx, id, sizeof(id));
			rc = fmd_journal_pbr_claim(ctx, id, sw, 0x020);
			CHECK(rc == 0, "the record of a mock's claim: %d", rc);
		} else {
			recover_logged(ctx, log, sizeof(log));
			CHECK(!fmd_journal_open_ops(ctx) && strstr(log, ": done"),
			      "a mock's claim: %d open, %s",
			      fmd_journal_open_ops(ctx), log);
		}
		fmd_ctx_free(ctx);
	}
	journal_rmdir(dir);

	/*
	 * And a mock's switch that the file of the restart does not make a
	 * PBR switch: Identify PBR Component of it is all zeros, which names
	 * no primary FM, PID 000h or other
	 */
	journal_tmpdir(dir, sizeof(dir));
	device_id(sw_id, sizeof(sw_id), 0x7a22);
	for (int run = 0; run < 2; run++) {
		ctx = pbr_journal_ctx(dir);
		sw = fmd_switch_create(sw_id);
		if (!sw) {
			printf("FAIL  cannot create a switch\n");
			exit(1);
		}
		sw->identify.serial_num = 0x7a22;
		if (run == 0) {
			sw->pbr.owner = FMD_PBR_UNOWNED;
			sw->pbr.id.pid = 0x020;
			sw->pbr.id.primary_fm_pid = 0xfff;
			sw->pbr.id.secondary_fm_pid = 0xfff;
		}
		fmd_topology_add(&ctx->topology, &sw->base, NULL);
		if (run == 0) {
			fmd_op_id(ctx, id, sizeof(id));
			rc = fmd_journal_pbr_claim(ctx, id, sw, 0x020);
			CHECK(rc == 0, "the record of a mock's claim: %d", rc);
		} else {
			recover_logged(ctx, log, sizeof(log));
			CHECK(!fmd_journal_open_ops(ctx) &&
			      strstr(log, ": failed") && !strstr(log, ": lost"),
			      "a mock's claim of a switch that is no PBR "
			      "switch: %d open, %s", fmd_journal_open_ops(ctx),
			      log);
		}
		fmd_ctx_free(ctx);
	}
	journal_rmdir(dir);

	report("a claim under way ends, after a restart, on what the switch shows",
	       before);
}

/* fmd_rescan(), with what it logs at warning level and above in @buf */
static void rescan_logged(struct fmd_ctx *ctx, char *buf, size_t len)
{
	enum fmd_log_level level = ctx->log_level;
	FILE *tmp = tmpfile();
	int saved;
	size_t n;

	if (!tmp) {
		printf("FAIL  cannot make a temporary file\n");
		exit(1);
	}
	fflush(stderr);
	saved = dup(STDERR_FILENO);
	dup2(fileno(tmp), STDERR_FILENO);
	ctx->log_level = FMD_LOG_WARN;
	fmd_rescan(ctx);
	ctx->log_level = level;
	fflush(stderr);
	dup2(saved, STDERR_FILENO);
	close(saved);
	rewind(tmp);
	n = fread(buf, 1, len - 1, tmp);
	buf[n] = '\0';
	fclose(tmp);
}

/*
 * Claim Ownership (0701h), Table 8-305: the FM registered as primary, and
 * none as secondary
 */
static void answer_claim(struct cxlmi_endpoint *ep, uint16_t primary_pid,
			 const uint8_t *primary_uuid)
{
	uint8_t pl[0x24] = { 0 };

	put16(pl + 0x00, primary_pid);		/* Primary FM PID */
	if (primary_uuid)
		memcpy(pl + 0x02, primary_uuid, 0x10);	/* Primary FM UUID */
	put16(pl + 0x12, 0xfff);		/* Secondary FM PID */
	answer(ep, 0x0701, pl, sizeof(pl));
}

/*
 * What registers this FM as the primary FM of a switch: Claim Ownership
 * (0701h) with "00h = Register Primary FM and assign PID" at 0h, the FM
 * PID in Bits[11:0] of 1h, the UUID at 3h and the Assigned PID in
 * Bits[11:0] of 13h (CXL r4.0 Table 8-304), 15h bytes, sent along the
 * switch's path after its record is written. The PID assigned is the one
 * the switch has: one that was initialized statically keeps it, and what
 * routes to it (a switch that has none: test_pbr_claim_pid()). And each
 * thing without which nothing is sent: the option,
 * an FM UUID, an FM PID, a PID to assign that is not the FM's ("Attempting
 * to register or assign a PID of FFFh shall result in an Invalid Input
 * failure", Section 8.2.10.8.2), no primary FM registered ("shall fail
 * with Invalid Input if a device already has a primary FM registered"), a
 * journal, and a record that is synced.
 */
static void test_pbr_claim_request(void)
{
	DEFINE_CXLMI_TUNNEL(along, { CXLMI_TUNNEL_HOP_PBR_PID, 0x20 });
	char dir[64], id[FMD_TASK_ID_LEN], text[8192];
	uint8_t pl[64];
	struct cxlmi_endpoint *ep;
	struct fmd_switch *sw;
	struct fmd_ctx *ctx;
	int before = failures, rc, cmd_rc;
	unsigned int s0;
	uint16_t opcode;
	size_t n;

	journal_tmpdir(dir, sizeof(dir));
	ctx = pbr_journal_ctx(dir);
	sw = pbr_unowned_switch(ctx, &ep, 0x7b00);
	if (!sw) {
		CHECK(0, "no switch");
		goto out;
	}
	ctx->config.pbr_manage = true;

	s0 = commands_sent(ep);
	answer_claim(ep, 0x001, pbr_our_uuid);
	id[0] = '\0';
	cmd_rc = -1;
	rc = fmd_pbr_claim(ctx, sw, id, sizeof(id), &cmd_rc);
	memset(pl, 0xa5, sizeof(pl));
	n = last_payload(ep, &opcode, pl, sizeof(pl));
	CHECK(rc == 0 && cmd_rc == 0 && commands_sent(ep) == s0 + 1 &&
	      opcode == 0x0701 && last_tunnel_is(ep, CXLMI_NO_TUNNEL),
	      "a claim: %d, the command %d, %u command(s), the last %04xh", rc,
	      cmd_rc, commands_sent(ep) - s0, opcode);
	CHECK(n == 0x15 && pl[0x00] == 0x00 && pl[0x01] == 0x01 &&
	      pl[0x02] == 0x00 && !memcmp(pl + 0x03, pbr_our_uuid, 0x10) &&
	      pl[0x13] == 0x20 && pl[0x14] == 0x00,
	      "the request is not Table 8-304's: %zu bytes, Operation %02xh, "
	      "FM PID %02x%02xh, Assigned PID %02x%02xh", n, pl[0], pl[2],
	      pl[1], pl[0x14], pl[0x13]);
	journal_size(dir, text, sizeof(text));
	CHECK(id[0] && fmd_journal_open_ops(ctx) == 1 && strstr(text, id) &&
	      strstr(text, "\"kind\":\"pbr_claim\"") &&
	      strstr(text, "\"assigned_pid\":32}") &&
	      strstr(text, "\"baseline\":{\"pid\":32}"),
	      "the record of the claim \"%s\": %d open, %s", id,
	      fmd_journal_open_ops(ctx), text);
	fmd_journal_end(ctx, id, FMD_CLAIM_FAILED);

	/* PIDs of 12 bits, and along the path of a switch that has one */
	ctx->config.fm_pid = 0xabc;
	sw->pbr.id.pid = 0x123;
	sw->path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 });
	answer_rc(ep, 0x0701, CXLMI_RET_INPUT);
	rc = fmd_pbr_claim(ctx, sw, id, sizeof(id), &cmd_rc);
	memset(pl, 0xa5, sizeof(pl));
	n = last_payload(ep, &opcode, pl, sizeof(pl));
	CHECK(rc == 0 && cmd_rc == CXLMI_RET_INPUT && opcode == 0x0701 &&
	      last_tunnel_is(ep, &along),
	      "a claim along a path: %d, the command %d, the last %04xh", rc,
	      cmd_rc, opcode);
	CHECK(n == 0x15 && pl[0x00] == 0x00 && pl[0x01] == 0xbc &&
	      pl[0x02] == 0x0a && !memcmp(pl + 0x03, pbr_our_uuid, 0x10) &&
	      pl[0x13] == 0x23 && pl[0x14] == 0x01,
	      "the request with PIDs ABCh and 123h: %zu bytes, FM PID "
	      "%02x%02xh, Assigned PID %02x%02xh", n, pl[2], pl[1], pl[0x14],
	      pl[0x13]);
	fmd_journal_end(ctx, id, FMD_CLAIM_FAILED);
	ctx->config.fm_pid = 0x001;
	sw->pbr.id.pid = 0x020;
	sw->path = FMD_PATH();

	/* nothing is sent, and nothing recorded, without each of these */
	for (int what = 0; what < 7; what++) {
		static const char *const name[] = {
			"without --pbr-manage", "with no FM UUID",
			"with no FM PID",
			"to a switch with no PID, and none to assign",
			"to a switch with the FM's PID",
			"to a switch with a primary FM",
			"with a record not synced",
		};

		switch (what) {
		case 0: ctx->config.pbr_manage = false; break;
		case 1: ctx->pbr.fm_uuid_valid = false; break;
		case 2: ctx->config.fm_pid = FMD_PID_NONE; break;
		case 3:
			/* 001h, the FM's, is all of --pbr-pids */
			sw->pbr.id.pid = FMD_PID_NONE;
			ctx->config.pid_last = 0x001;
			break;
		case 4: sw->pbr.id.pid = 0x001; break;
		case 5: sw->pbr.id.primary_fm_pid = 0x003; break;
		case 6: fmd_journal_sync = j_sync_fails; break;
		}
		s0 = commands_sent(ep);
		answer_claim(ep, 0x001, pbr_our_uuid);
		rc = fmd_pbr_claim(ctx, sw, id, sizeof(id), &cmd_rc);
		CHECK(rc != 0 && commands_sent(ep) == s0 &&
		      !fmd_journal_open_ops(ctx),
		      "a claim %s: %d, %u command(s), %d record(s)", name[what],
		      rc, commands_sent(ep) - s0, fmd_journal_open_ops(ctx));
		if (what == 6)
			CHECK(rc == -EIO, "a record not synced: %d", rc);
		cxlmi_mock_clear_responses(ep);
		fmd_journal_sync = fdatasync;
		ctx->config.pbr_manage = true;
		ctx->pbr.fm_uuid_valid = true;
		ctx->config.fm_pid = 0x001;
		ctx->config.pid_last = FMD_PBR_PID_LAST;
		sw->pbr.id.pid = 0x020;
		sw->pbr.id.primary_fm_pid = FMD_PID_NONE;
	}
out:
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/* and with no journal: a claim is not sent without its record */
	ctx = new_pbr_ctx();
	sw = pbr_unowned_switch(ctx, &ep, 0x7b01);
	if (sw) {
		ctx->config.pbr_manage = true;
		s0 = commands_sent(ep);
		answer_claim(ep, 0x001, pbr_our_uuid);
		rc = fmd_pbr_claim(ctx, sw, id, sizeof(id), &cmd_rc);
		CHECK(rc != 0 && commands_sent(ep) == s0,
		      "a claim with no journal: %d, %u command(s)", rc,
		      commands_sent(ep) - s0);
	} else {
		CHECK(0, "no switch");
	}
	fmd_ctx_free(ctx);

	report("PBR claim: the request of Table 8-304, and when none is sent",
	       before);
}

/* the endpoint of a claim, and how many commands it had when a record was synced */
static struct cxlmi_endpoint *claim_sync_ep;
static unsigned int claim_sync_sent;

static int j_sync_claim(int fd)
{
	(void)fd;
	j_sync_calls++;
	claim_sync_sent = commands_sent(claim_sync_ep);
	return 0;
}

/* what a switch with no primary FM is found to be once it is claimed */
enum claim_flow {
	FLOW_TAKEN,		/* Success, and its primary FM is this one */
	FLOW_OTHER,		/* Invalid Input, and its primary FM is another */
	FLOW_REPLY_LOST,	/* no Success, and its primary FM is this one */
	FLOW_OFF,		/* without --pbr-manage */
	FLOW_NO_JOURNAL,
	FLOW_NO_PID,		/* the switch has no PID to adopt: it is assigned one */
	FLOW_COUNT,
};

/*
 * A PBR switch with no primary FM, found with --pbr-manage: it is claimed
 * with the PID it has, asked again who its primary FM is whatever Claim
 * Ownership returned, and is what that answer says. This FM: it is read as
 * its own (the CEL, 5700h, the switch), whether the claim returned Success
 * or its response was not one (the registration can have been made all the
 * same). Another FM ("Operation 0 ... shall fail with Invalid Input if a
 * device already has a primary FM registered", Section 8.2.10.8.2): only
 * observed. The record of the claim is on the disk before 0701h is sent,
 * and ends on that answer. Without the option or without a journal, no
 * 0701h is sent. A switch with no PID is claimed with the lowest PID of
 * --pbr-pids that is free, 002h beside an FM with 001h. @hbr is how many
 * commands a switch that is not a PBR switch is sent.
 */
static void test_pbr_claim(unsigned int hbr)
{
	int before = failures;

	for (int flow = 0; flow < FLOW_COUNT; flow++) {
		char dir[64], id[FMD_MAX_ID_LEN], text[8192];
		bool journal = flow != FLOW_NO_JOURNAL;
		bool sent = flow <= FLOW_REPLY_LOST || flow == FLOW_NO_PID;
		/* the PID of the claim, and how many commands before it */
		uint16_t pid = flow == FLOW_NO_PID ? 0x002 : 0x020;
		unsigned int first = flow == FLOW_NO_PID ? 3 : 2;
		struct cxlmi_endpoint *ep;
		const char *op, *end;
		struct fmd_switch *sw;
		struct fmd_ctx *ctx;
		int rc;

		if (journal) {
			journal_tmpdir(dir, sizeof(dir));
			ctx = pbr_journal_ctx(dir);
		} else {
			ctx = new_pbr_ctx();
		}
		ctx->config.pbr_manage = flow != FLOW_OFF;
		ep = new_device(ctx);
		answer_identify(ep, 0x7c00 + flow, 0x00);
		if (flow == FLOW_NO_PID) {
			answer_pbr_identify(ep, 0xfff, 0xfff, NULL, 0xfff, NULL);
			answer_rc(ep, 0x5100, CXLMI_RET_UNSUPPORTED);
		} else {
			answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
		}
		/* a claim that is not to be sent would be answered Success */
		if (flow == FLOW_OTHER)
			answer_rc(ep, 0x0701, CXLMI_RET_INPUT);
		else if (flow == FLOW_REPLY_LOST)
			answer_rc(ep, 0x0701, CXLMI_RET_INTERNAL);
		else
			answer_claim(ep, 0x001, pbr_our_uuid);
		if (flow == FLOW_OTHER) {
			answer_pbr_identify(ep, 0x020, 0x003, pbr_other_uuid,
					    0xfff, NULL);
		} else if (sent) {
			answer_pbr_identify(ep, pid, 0x001, pbr_our_uuid,
					    0xfff, NULL);
			answer_cel(ep, pbr_cel, sizeof(pbr_cel) / sizeof(pbr_cel[0]));
			answer_pbr_switch(ep, 0, 2, 1, 0x01);
			answer_pbr_lists(ep, 2, 3);
			answer_remote_switch(ep, true);
			answer_vcs(ep, 0, 0, unbound, unbound);
		}

		claim_sync_ep = ep;
		claim_sync_sent = 0;
		j_sync_calls = 0;
		fmd_journal_sync = j_sync_claim;
		rc = fmd_discover(ctx);
		fmd_journal_sync = fdatasync;
		CHECK(rc == 1, "flow %d: fmd_discover: %d", flow, rc);
		device_id(id, sizeof(id), 0x7c00 + flow);
		sw = fmd_topology_find_switch(&ctx->topology, id);
		CHECK(sw, "flow %d: no switch", flow);
		if (!sw)
			goto next;

		text[0] = '\0';
		if (journal)
			journal_size(dir, text, sizeof(text));
		op = strstr(text, "\"kind\":\"pbr_claim\"");
		end = strstr(text, "\"t\":\"end\"");
		if (sent) {
			/*
			 * 0001h and 0700h (and 5100h, which tells a switch
			 * with no PID to be a PBR switch), the record, then
			 * 0701h
			 */
			CHECK(j_sync_calls == 1 && claim_sync_sent == first,
			      "flow %d: %d record(s) synced, after %u command(s)",
			      flow, j_sync_calls, claim_sync_sent);
			CHECK(op && end && op < end &&
			      strstr(text, flow == FLOW_NO_PID ?
				     "\"assigned_pid\":2},\"baseline\":{\"pid\":4095}" :
				     "\"assigned_pid\":32},\"baseline\":{\"pid\":32}") &&
			      strstr(end, flow == FLOW_OTHER ?
				     "\"result\":\"lost\"" : "\"result\":\"done\"") &&
			      !fmd_journal_open_ops(ctx),
			      "flow %d: %d open, and the journal is %s", flow,
			      fmd_journal_open_ops(ctx), text);
		} else {
			CHECK(!j_sync_calls && !op && !fmd_journal_open_ops(ctx),
			      "flow %d: %d record(s) synced, and the journal is %s",
			      flow, j_sync_calls, text);
		}

		switch (flow) {
		case FLOW_TAKEN:
		case FLOW_REPLY_LOST:
		case FLOW_NO_PID:
			CHECK(sw->pbr.owner == FMD_PBR_SELF &&
			      sw->pbr.state == FMD_PBR_STATE_READ &&
			      !fmd_pbr_observe_only(sw) &&
			      sw->pbr.id.pid == pid &&
			      sw->pbr.id.primary_fm_pid == 0x001 &&
			      !sw->pbr.fm_pid_mismatch && !sw->pbr.last_error.opcode,
			      "flow %d: owner %d, state %d, PID %03xh, primary "
			      "%03xh", flow, sw->pbr.owner, sw->pbr.state,
			      sw->pbr.id.pid, sw->pbr.id.primary_fm_pid);
			CHECK(sw->pbr.ident_valid && sw->pbr.cel_valid &&
			      fmd_pbr_cel_has(sw, 0x5709) && sw->num_usps == 1 &&
			      sw->num_dsps == 1 && sw->num_vcs == 1,
			      "flow %d: not read as its own: 5700h %d, CEL %d, "
			      "%d USP(s), %d DSP(s), %d VCS(s)", flow,
			      sw->pbr.ident_valid, sw->pbr.cel_valid,
			      sw->num_usps, sw->num_dsps, sw->num_vcs);
			/*
			 * 0701h and the second 0700h more than a switch
			 * that was found its own (which is sent 0400h,
			 * 0401h, 5700h, 5703h and 5707h more than one that
			 * is not PBR), and the 5100h it refused while it
			 * had no PID
			 */
			CHECK(commands_sent(ep) == hbr + 5 + first,
			      "flow %d: %u commands, not %u", flow,
			      commands_sent(ep), hbr + 5 + first);
			break;
		case FLOW_OTHER:
			CHECK(sw->pbr.owner == FMD_PBR_OTHER &&
			      sw->pbr.state == FMD_PBR_STATE_IDENTIFIED &&
			      fmd_pbr_observe_only(sw) &&
			      sw->pbr.id.primary_fm_pid == 0x003 &&
			      !memcmp(sw->pbr.id.primary_fm_uuid,
				      pbr_other_uuid, 16),
			      "owner %d, state %d, primary %03xh",
			      sw->pbr.owner, sw->pbr.state,
			      sw->pbr.id.primary_fm_pid);
			CHECK(commands_sent(ep) == 4 && last_opcode(ep) == 0x0700 &&
			      ctx->topology.root->port_count == 0,
			      "%u commands, the last %04xh, %d port(s): not "
			      "0001h, 0700h, 0701h and 0700h alone",
			      commands_sent(ep), last_opcode(ep),
			      ctx->topology.root->port_count);
			break;
		default:
			CHECK(sw->pbr.owner == FMD_PBR_UNOWNED &&
			      sw->pbr.state == FMD_PBR_STATE_IDENTIFIED &&
			      fmd_pbr_observe_only(sw),
			      "flow %d: owner %d, state %d", flow, sw->pbr.owner,
			      sw->pbr.state);
			/* said once why: not at every re-scan */
			CHECK(sw->pbr.no_claim == (flow != FLOW_OFF),
			      "flow %d: no claim %d", flow, sw->pbr.no_claim);
			CHECK(commands_sent(ep) == 2 && last_opcode(ep) == 0x0700,
			      "flow %d: %u commands, the last %04xh: a claim "
			      "was sent", flow, commands_sent(ep),
			      last_opcode(ep));
			break;
		}
next:
		fmd_ctx_free(ctx);
		if (journal)
			journal_rmdir(dir);
	}

	report("PBR claim: a switch with no primary FM is claimed, and is what "
	       "it then says", before);
}

/*
 * A claim that leaves the switch with no primary FM has failed: the
 * switch stays only observed, with the claim as its last error, and is
 * claimed again at a later re-scan, with backoff (struct fmd_retry): the
 * next one, then one let pass. Each claim has a record of its own, ended
 * "failed". A claim after which the switch cannot say who its primary FM
 * is leaves its record open, for the next start to end on what the switch
 * shows then, and the switch for discovery to find again: this FM's, it is
 * not claimed a second time. A switch that is in the topology is asked at
 * the next re-scan, and is sent no other claim before it has said: the
 * record ends on that answer, and one that still has no primary FM is a
 * claim that failed, whatever it returned. What keeps a switch from being
 * claimed is said once, and again when its PID is another; and the backoff
 * is of one spell with no primary FM, over once the switch has had one.
 */
static void test_pbr_claim_failed(void)
{
	char dir[64], id[FMD_MAX_ID_LEN], text[8192], log[4096];
	struct cxlmi_endpoint *ep;
	struct fmd_switch *sw;
	struct fmd_ctx *ctx;
	int before = failures, rc;
	unsigned int s0;
	const char *p;
	int ended = 0;

	journal_tmpdir(dir, sizeof(dir));
	ctx = pbr_journal_ctx(dir);
	ctx->config.pbr_manage = true;
	ep = new_device(ctx);
	answer_identify(ep, 0x7d00, 0x00);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_rc(ep, 0x0701, CXLMI_RET_RETRY);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	rc = fmd_discover(ctx);
	device_id(id, sizeof(id), 0x7d00);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(rc == 1 && sw, "fmd_discover: %d, the switch %s", rc,
	      sw ? "added" : "not added");
	if (!sw)
		goto reread;
	CHECK(sw->pbr.owner == FMD_PBR_UNOWNED && fmd_pbr_observe_only(sw) &&
	      commands_sent(ep) == 4 && last_opcode(ep) == 0x0700,
	      "a claim that failed: owner %d, %u commands, the last %04xh",
	      sw->pbr.owner, commands_sent(ep), last_opcode(ep));
	CHECK(sw->pbr.last_error.opcode == 0x0701 &&
	      sw->pbr.last_error.rc == CXLMI_RET_RETRY &&
	      sw->pbr.last_error.msg[0],
	      "its last error: %04xh, return code %d, \"%s\"",
	      sw->pbr.last_error.opcode, sw->pbr.last_error.rc,
	      sw->pbr.last_error.msg);

	/* the next re-scan claims again: Busy, and still no primary FM */
	s0 = commands_sent(ep);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_rc(ep, 0x0701, CXLMI_RET_BUSY);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	fmd_rescan(ctx);
	CHECK(commands_sent(ep) == s0 + 3 && last_opcode(ep) == 0x0700 &&
	      sw->pbr.owner == FMD_PBR_UNOWNED &&
	      sw->pbr.last_error.rc == CXLMI_RET_BUSY,
	      "the re-scan after: %u command(s), owner %d, return code %d",
	      commands_sent(ep) - s0, sw->pbr.owner, sw->pbr.last_error.rc);

	/* the one after lets it pass: 0700h alone, and the error stands */
	s0 = commands_sent(ep);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_claim(ep, 0x001, pbr_our_uuid);
	fmd_rescan(ctx);
	CHECK(commands_sent(ep) == s0 + 1 && last_opcode(ep) == 0x0700 &&
	      sw->pbr.owner == FMD_PBR_UNOWNED &&
	      sw->pbr.last_error.opcode == 0x0701 &&
	      sw->pbr.last_error.rc == CXLMI_RET_BUSY,
	      "a re-scan while backing off: %u command(s), the last %04xh, "
	      "owner %d, last error %04xh", commands_sent(ep) - s0,
	      last_opcode(ep), sw->pbr.owner, sw->pbr.last_error.opcode);

	/* and the third claims again (the Success queued above): its own */
	s0 = commands_sent(ep);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_pbr_identify(ep, 0x020, 0x001, pbr_our_uuid, 0xfff, NULL);
	answer_cel(ep, pbr_cel, sizeof(pbr_cel) / sizeof(pbr_cel[0]));
	answer_pbr_switch(ep, 0, 2, 1, 0x01);
	answer_pbr_lists(ep, 2, 3);
	answer_remote_switch(ep, true);
	answer_vcs(ep, 0, 0, unbound, unbound);
	fmd_rescan(ctx);
	CHECK(sw->pbr.owner == FMD_PBR_SELF &&
	      sw->pbr.state == FMD_PBR_STATE_READ && !fmd_pbr_observe_only(sw) &&
	      !sw->pbr.last_error.opcode && sw->num_dsps == 1 && sw->num_vcs == 1,
	      "the third re-scan: owner %d, state %d, last error %04xh, %d "
	      "DSP(s), %d VCS(s), %u command(s)", sw->pbr.owner, sw->pbr.state,
	      sw->pbr.last_error.opcode, sw->num_dsps, sw->num_vcs,
	      commands_sent(ep) - s0);

	journal_size(dir, text, sizeof(text));
	for (p = text; (p = strstr(p, "\"result\":\"failed\"")); p++)
		ended++;
	CHECK(ended == 2 && strstr(text, "\"result\":\"done\"") &&
	      !fmd_journal_open_ops(ctx),
	      "%d claim(s) ended \"failed\", %d open: %s", ended,
	      fmd_journal_open_ops(ctx), text);
reread:
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/* the switch does not say what came of the claim */
	journal_tmpdir(dir, sizeof(dir));
	ctx = pbr_journal_ctx(dir);
	ctx->config.pbr_manage = true;
	ep = new_device(ctx);
	answer_identify(ep, 0x7d01, 0x00);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_claim(ep, 0x001, pbr_our_uuid);
	answer_rc(ep, 0x0700, CXLMI_RET_RETRY);
	rc = fmd_discover(ctx);
	device_id(id, sizeof(id), 0x7d01);
	CHECK(rc == 0 && !fmd_topology_find_switch(&ctx->topology, id) &&
	      commands_sent(ep) == 4 && last_opcode(ep) == 0x0700 &&
	      fmd_journal_open_ops(ctx) == 1,
	      "a claim not read back: fmd_discover %d, the switch %s, %u "
	      "commands, %d open", rc,
	      fmd_topology_find_switch(&ctx->topology, id) ? "added" :
	      "not added", commands_sent(ep), fmd_journal_open_ops(ctx));

	s0 = commands_sent(ep);
	answer_identify(ep, 0x7d01, 0x00);
	answer_pbr_identify(ep, 0x020, 0x001, pbr_our_uuid, 0xfff, NULL);
	answer_cel(ep, pbr_cel, sizeof(pbr_cel) / sizeof(pbr_cel[0]));
	answer_pbr_switch(ep, 0, 2, 1, 0x01);
	answer_pbr_lists(ep, 2, 3);
	answer_remote_switch(ep, true);
	answer_vcs(ep, 0, 0, unbound, unbound);
	/* a second claim would be answered Invalid Input, and counted */
	answer_rc(ep, 0x0701, CXLMI_RET_INPUT);
	fmd_rescan(ctx);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	journal_size(dir, text, sizeof(text));
	CHECK(sw && sw->pbr.owner == FMD_PBR_SELF && sw->num_dsps == 1 &&
	      !strstr(text, "\"result\":\"lost\"") &&
	      !strstr(text, "\"result\":\"failed\"") &&
	      strstr(text, "\"result\":\"done\"") &&
	      !fmd_journal_open_ops(ctx),
	      "found again: %s, owner %d, %d open, %s", sw ? "added" :
	      "not added", sw ? (int)sw->pbr.owner : -1,
	      fmd_journal_open_ops(ctx), text);
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/*
	 * A switch of the topology that does not say what came of its
	 * claim: no other claim until it has
	 */
	journal_tmpdir(dir, sizeof(dir));
	ctx = pbr_journal_ctx(dir);
	sw = pbr_unowned_switch(ctx, &ep, 0x7d02);
	if (!sw) {
		CHECK(0, "no switch");
		goto unread_out;
	}
	ctx->config.pbr_manage = true;
	s0 = commands_sent(ep);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_claim(ep, 0x001, pbr_our_uuid);
	answer_rc(ep, 0x0700, CXLMI_RET_RETRY);
	fmd_rescan(ctx);
	CHECK(commands_sent(ep) == s0 + 3 && last_opcode(ep) == 0x0700 &&
	      sw->pbr.owner == FMD_PBR_UNOWNED && fmd_journal_open_ops(ctx) == 1,
	      "a claim not read back: %u command(s), the last %04xh, owner "
	      "%d, %d open", commands_sent(ep) - s0, last_opcode(ep),
	      sw->pbr.owner, fmd_journal_open_ops(ctx));

	/* it cannot say at the next re-scan either: asked, and not claimed */
	cxlmi_mock_clear_responses(ep);
	s0 = commands_sent(ep);
	answer_rc(ep, 0x0700, CXLMI_RET_RETRY);
	answer_claim(ep, 0x001, pbr_our_uuid);
	fmd_rescan(ctx);
	CHECK(commands_sent(ep) == s0 + 1 && last_opcode(ep) == 0x0700 &&
	      fmd_journal_open_ops(ctx) == 1,
	      "still not read back: %u command(s), the last %04xh, %d open",
	      commands_sent(ep) - s0, last_opcode(ep),
	      fmd_journal_open_ops(ctx));

	/*
	 * It says it has no primary FM: the claim, which returned Success,
	 * failed; its record ends, and no claim is sent on that answer
	 */
	cxlmi_mock_clear_responses(ep);
	s0 = commands_sent(ep);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_claim(ep, 0x001, pbr_our_uuid);
	fmd_rescan(ctx);
	journal_size(dir, text, sizeof(text));
	CHECK(commands_sent(ep) == s0 + 1 && last_opcode(ep) == 0x0700 &&
	      sw->pbr.owner == FMD_PBR_UNOWNED && !fmd_journal_open_ops(ctx) &&
	      strstr(text, "\"result\":\"failed\""),
	      "read back with no primary FM: %u command(s), the last %04xh, "
	      "owner %d, %d open, %s", commands_sent(ep) - s0, last_opcode(ep),
	      sw->pbr.owner, fmd_journal_open_ops(ctx), text);
	CHECK(sw->pbr.last_error.opcode == 0x0701 &&
	      sw->pbr.last_error.rc == CXLMI_RET_SUCCESS &&
	      sw->pbr.claim_retry.failures == 1,
	      "its last error: %04xh, return code %d, %d failure(s)",
	      sw->pbr.last_error.opcode, sw->pbr.last_error.rc,
	      sw->pbr.claim_retry.failures);

	/* claimed again, and again it does not say */
	cxlmi_mock_clear_responses(ep);
	s0 = commands_sent(ep);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_rc(ep, 0x0701, CXLMI_RET_INTERNAL);
	answer_rc(ep, 0x0700, CXLMI_RET_RETRY);
	fmd_rescan(ctx);
	CHECK(commands_sent(ep) == s0 + 3 && fmd_journal_open_ops(ctx) == 1,
	      "the second claim: %u command(s), %d open",
	      commands_sent(ep) - s0, fmd_journal_open_ops(ctx));

	/* this FM is its primary: that record ends "done", with no claim */
	cxlmi_mock_clear_responses(ep);
	answer_pbr_identify(ep, 0x020, 0x001, pbr_our_uuid, 0xfff, NULL);
	answer_cel(ep, pbr_cel, sizeof(pbr_cel) / sizeof(pbr_cel[0]));
	answer_pbr_switch(ep, 0, 2, 1, 0x01);
	answer_pbr_lists(ep, 2, 3);
	answer_remote_switch(ep, true);
	answer_vcs(ep, 0, 0, unbound, unbound);
	answer_rc(ep, 0x0701, CXLMI_RET_INPUT);
	fmd_rescan(ctx);
	journal_size(dir, text, sizeof(text));
	ended = 0;
	for (p = text; (p = strstr(p, "\"kind\":\"pbr_claim\"")); p++)
		ended++;
	CHECK(sw->pbr.owner == FMD_PBR_SELF && sw->num_dsps == 1 &&
	      !sw->pbr.last_error.opcode && !fmd_journal_open_ops(ctx) &&
	      ended == 2 && strstr(text, "\"result\":\"done\"") &&
	      !strstr(text, "\"result\":\"lost\""),
	      "read back as its own: owner %d, %d DSP(s), last error %04xh, "
	      "%d open, %d claim(s): %s", sw->pbr.owner, sw->num_dsps,
	      sw->pbr.last_error.opcode, fmd_journal_open_ops(ctx), ended,
	      text);
unread_out:
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/*
	 * What keeps a switch from being claimed (here, no journal) is said
	 * when it is found, not at a re-scan that finds it as it was, and
	 * again when it has another PID
	 */
	ctx = new_pbr_ctx();
	ctx->config.pbr_manage = true;
	ep = new_device(ctx);
	answer_identify(ep, 0x7d03, 0x00);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	fmd_discover(ctx);
	device_id(id, sizeof(id), 0x7d03);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(sw && sw->pbr.no_claim, "not claimed: %s", sw ? "not marked" :
	      "no switch");
	for (int scan = 0; sw && scan < 3; scan++) {
		bool said;

		s0 = commands_sent(ep);
		answer_pbr_identify(ep, scan == 2 ? 0x021 : 0x020, 0xfff, NULL,
				    0xfff, NULL);
		rescan_logged(ctx, log, sizeof(log));
		said = !!strstr(log, "not claimed: there is no operation "
				"journal");
		CHECK(commands_sent(ep) == s0 + 1 && said == (scan == 2) &&
		      sw->pbr.no_claim,
		      "re-scan %d, PID %03xh: %u command(s), why it is not "
		      "claimed %s: %s", scan, sw->pbr.id.pid,
		      commands_sent(ep) - s0, said ? "said" : "not said", log);
	}
	fmd_ctx_free(ctx);

	/*
	 * The backoff is over once the switch has a primary FM: one that
	 * then has none again is claimed at the re-scan that finds it so
	 */
	journal_tmpdir(dir, sizeof(dir));
	ctx = pbr_journal_ctx(dir);
	ctx->config.pbr_manage = true;
	ep = new_device(ctx);
	answer_identify(ep, 0x7d04, 0x00);
	for (int claim = 0; claim < 2; claim++) {
		answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
		answer_rc(ep, 0x0701, CXLMI_RET_BUSY);
		answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
		if (claim == 0)
			fmd_discover(ctx);
		else
			fmd_rescan(ctx);
	}
	device_id(id, sizeof(id), 0x7d04);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(sw && sw->pbr.claim_retry.failures == 2 &&
	      sw->pbr.claim_retry.skip == 1,
	      "two claims that failed: %d failure(s), %d to let pass",
	      sw ? sw->pbr.claim_retry.failures : -1,
	      sw ? sw->pbr.claim_retry.skip : -1);
	if (sw) {
		answer_pbr_identify(ep, 0x020, 0x003, pbr_other_uuid, 0xfff,
				    NULL);
		fmd_rescan(ctx);
		CHECK(sw->pbr.owner == FMD_PBR_OTHER &&
		      !sw->pbr.claim_retry.failures && !sw->pbr.claim_retry.skip,
		      "another FM's: owner %d, %d failure(s), %d to let pass",
		      sw->pbr.owner, sw->pbr.claim_retry.failures,
		      sw->pbr.claim_retry.skip);
		s0 = commands_sent(ep);
		answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
		answer_rc(ep, 0x0701, CXLMI_RET_BUSY);
		answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
		fmd_rescan(ctx);
		CHECK(commands_sent(ep) == s0 + 3 &&
		      sw->pbr.owner == FMD_PBR_UNOWNED &&
		      sw->pbr.claim_retry.failures == 1,
		      "no primary FM again: %u command(s), not 0700h, 0701h "
		      "and 0700h; owner %d, %d failure(s)",
		      commands_sent(ep) - s0, sw->pbr.owner,
		      sw->pbr.claim_retry.failures);
	}
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	report("PBR claim: one that failed is made again, with backoff", before);
}

/* how many times @what is in the journal of @dir */
static int journal_count(const char *dir, const char *what)
{
	static char text[65536];
	int n = 0;

	journal_size(dir, text, sizeof(text));
	for (const char *p = text; (p = strstr(p, what)); p++)
		n++;
	return n;
}

/*
 * A claim whose outcome could not be read, of a switch that is being
 * discovered: the switch is not added, and is discovered again later.
 * The claim is kept all the same, by the endpoint and the serial number:
 * the discovery that follows sends no Claim Ownership (0701h) before
 * Identify PBR Component (0700h) has said whose the switch is, and that
 * answer ends the record, as for a switch of the topology. Without it
 * each discovery of the endpoint that read the switch with no primary FM
 * claimed it again, and left one more open record, up to the 8 tries an
 * endpoint is given (FMD_RETRY_MAX).
 */
static void test_pbr_claim_unfound(void)
{
	char dir[64], id[FMD_MAX_ID_LEN];
	struct cxlmi_endpoint *ep;
	struct fmd_switch *sw;
	struct fmd_ctx *ctx;
	int before = failures, rc, open, max_open = 0, claims, failed;
	unsigned int s0;

	journal_tmpdir(dir, sizeof(dir));
	ctx = pbr_journal_ctx(dir);
	ctx->config.pbr_manage = true;
	ep = new_device(ctx);
	device_id(id, sizeof(id), 0x7d10);
	answer_identify(ep, 0x7d10, 0x00);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_claim(ep, 0x001, pbr_our_uuid);
	answer_rc(ep, 0x0700, CXLMI_RET_RETRY);
	rc = fmd_discover(ctx);
	CHECK(rc == 0 && !fmd_topology_find_switch(&ctx->topology, id) &&
	      commands_sent(ep) == 4 && last_opcode(ep) == 0x0700 &&
	      fmd_journal_open_ops(ctx) == 1,
	      "a claim not read back: fmd_discover %d, %u commands, %d open",
	      rc, commands_sent(ep), fmd_journal_open_ops(ctx));
	CHECK(ctx->pbr.npending == 1, "%d claim(s) kept", ctx->pbr.npending);

	/* it cannot say at the next discovery either: asked, and not claimed */
	cxlmi_mock_clear_responses(ep);
	s0 = commands_sent(ep);
	answer_identify(ep, 0x7d10, 0x00);
	answer_rc(ep, 0x0700, CXLMI_RET_RETRY);
	answer_claim(ep, 0x001, pbr_our_uuid);
	fmd_rescan(ctx);
	CHECK(commands_sent(ep) == s0 + 2 && last_opcode(ep) == 0x0700 &&
	      !fmd_topology_find_switch(&ctx->topology, id) &&
	      fmd_journal_open_ops(ctx) == 1 && ctx->pbr.npending == 1 &&
	      journal_count(dir, "\"kind\":\"pbr_claim\"") == 1,
	      "still not read back: %u command(s), the last %04xh, %d open, "
	      "%d claim(s)", commands_sent(ep) - s0, last_opcode(ep),
	      fmd_journal_open_ops(ctx),
	      journal_count(dir, "\"kind\":\"pbr_claim\""));

	/* the endpoint backs off for one re-scan (struct fmd_retry) */
	s0 = commands_sent(ep);
	fmd_rescan(ctx);
	CHECK(commands_sent(ep) == s0, "a re-scan while the endpoint backs "
	      "off: %u command(s)", commands_sent(ep) - s0);

	/*
	 * It says it has no primary FM: the claim, which returned Success,
	 * failed; its record ends, no claim is sent on that answer, and
	 * the switch is added as one that is only observed
	 */
	cxlmi_mock_clear_responses(ep);
	s0 = commands_sent(ep);
	answer_identify(ep, 0x7d10, 0x00);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_claim(ep, 0x001, pbr_our_uuid);
	answer_rc(ep, 0x0700, CXLMI_RET_RETRY);
	fmd_rescan(ctx);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(commands_sent(ep) == s0 + 2 && last_opcode(ep) == 0x0700 &&
	      !fmd_journal_open_ops(ctx) && !ctx->pbr.npending &&
	      journal_count(dir, "\"kind\":\"pbr_claim\"") == 1 &&
	      journal_count(dir, "\"result\":\"failed\"") == 1,
	      "read back with no primary FM: %u command(s), the last %04xh, "
	      "%d open, %d claim(s), %d failed", commands_sent(ep) - s0,
	      last_opcode(ep), fmd_journal_open_ops(ctx),
	      journal_count(dir, "\"kind\":\"pbr_claim\""),
	      journal_count(dir, "\"result\":\"failed\""));
	CHECK(sw && sw->pbr.owner == FMD_PBR_UNOWNED &&
	      fmd_pbr_observe_only(sw) && !sw->pbr.claim_id[0] &&
	      sw->pbr.last_error.opcode == 0x0701 &&
	      sw->pbr.last_error.rc == CXLMI_RET_SUCCESS &&
	      sw->pbr.claim_retry.failures == 1,
	      "the switch: %s, owner %d, last error %04xh, return code %d, "
	      "%d failure(s)", sw ? "added" : "not added",
	      sw ? (int)sw->pbr.owner : -1, sw ? sw->pbr.last_error.opcode : 0,
	      sw ? sw->pbr.last_error.rc : 0,
	      sw ? sw->pbr.claim_retry.failures : 0);
	if (!sw)
		goto bound;

	/* claimed again, as a switch of the topology is: its own */
	cxlmi_mock_clear_responses(ep);
	s0 = commands_sent(ep);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_claim(ep, 0x001, pbr_our_uuid);
	answer_pbr_identify(ep, 0x020, 0x001, pbr_our_uuid, 0xfff, NULL);
	answer_cel(ep, pbr_cel, sizeof(pbr_cel) / sizeof(pbr_cel[0]));
	answer_pbr_switch(ep, 0, 2, 1, 0x01);
	answer_pbr_lists(ep, 2, 3);
	answer_remote_switch(ep, true);
	answer_vcs(ep, 0, 0, unbound, unbound);
	fmd_rescan(ctx);
	CHECK(sw->pbr.owner == FMD_PBR_SELF && sw->num_dsps == 1 &&
	      !sw->pbr.last_error.opcode && !fmd_journal_open_ops(ctx) &&
	      journal_count(dir, "\"kind\":\"pbr_claim\"") == 2 &&
	      journal_count(dir, "\"result\":\"done\"") == 1 &&
	      journal_count(dir, "\"result\":\"failed\"") == 1,
	      "the second claim: owner %d, %d DSP(s), %d open, %d claim(s), "
	      "%d done", sw->pbr.owner, sw->num_dsps,
	      fmd_journal_open_ops(ctx),
	      journal_count(dir, "\"kind\":\"pbr_claim\""),
	      journal_count(dir, "\"result\":\"done\""));
bound:
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/*
	 * A switch that says it has no primary FM, takes the claim, and
	 * then does not say whose it is, at every discovery and re-scan:
	 * never a claim while the record of another of it is open
	 */
	journal_tmpdir(dir, sizeof(dir));
	ctx = pbr_journal_ctx(dir);
	ctx->config.pbr_manage = true;
	ep = new_device(ctx);
	for (int scan = 0; scan < 80; scan++) {
		cxlmi_mock_clear_responses(ep);
		answer_identify(ep, 0x7d11, 0x00);
		answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
		answer_claim(ep, 0x001, pbr_our_uuid);
		answer_rc(ep, 0x0700, CXLMI_RET_RETRY);
		if (scan == 0)
			fmd_discover(ctx);
		else
			fmd_rescan(ctx);
		open = fmd_journal_open_ops(ctx);
		if (open > max_open)
			max_open = open;
	}
	open = fmd_journal_open_ops(ctx);
	claims = journal_count(dir, "\"kind\":\"pbr_claim\"");
	failed = journal_count(dir, "\"result\":\"failed\"");
	CHECK(max_open == 1 && claims > 1 && claims == failed + open &&
	      !journal_count(dir, "\"result\":\"done\"") &&
	      !journal_count(dir, "\"result\":\"lost\""),
	      "80 scans of a switch that never says what came of a claim: "
	      "%d claim(s), %d failed, %d open at the end, %d at the most",
	      claims, failed, open, max_open);
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/* a claim that is kept when cxl-fmd stops is freed, and its record stays */
	journal_tmpdir(dir, sizeof(dir));
	ctx = pbr_journal_ctx(dir);
	ctx->config.pbr_manage = true;
	ep = new_device(ctx);
	answer_identify(ep, 0x7d12, 0x00);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_claim(ep, 0x001, pbr_our_uuid);
	answer_rc(ep, 0x0700, CXLMI_RET_RETRY);
	fmd_discover(ctx);
	CHECK(fmd_journal_open_ops(ctx) == 1 && ctx->pbr.npending == 1 &&
	      journal_count(dir, "\"kind\":\"pbr_claim\"") == 1 &&
	      !journal_count(dir, "\"result\""),
	      "a claim kept when cxl-fmd stops: %d open, %d kept",
	      fmd_journal_open_ops(ctx), ctx->pbr.npending);
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	report("PBR claim: one not read back, of a switch being discovered",
	       before);
}

/*
 * The set of PIDs in use and what assigns one from it: a PID is 12 bits,
 * the lowest PID of the range that is free is given, and then is not
 * free; nothing outside the range is; and FFFh never is, whatever the
 * range ("Attempting to register or assign a PID of FFFh shall result in
 * an Invalid Input failure return code", CXL r4.0 Section 8.2.10.8.2).
 */
static void test_pid_map(void)
{
	struct fmd_pid_map map;
	int before = failures, wrong = 0;
	uint16_t a, b, c;

	memset(&map, 0, sizeof(map));
	CHECK(sizeof(map.used) * 8 == 4096, "a map of %zu PIDs",
	      sizeof(map.used) * 8);
	CHECK(!fmd_pid_used(&map, 0x000) && !fmd_pid_used(&map, 0xffe) &&
	      !fmd_pid_used(&map, 0xfff), "a map of nothing has a PID");
	fmd_pid_use(&map, 0x000);
	fmd_pid_use(&map, 0x040);
	fmd_pid_use(&map, 0xfff);
	CHECK(fmd_pid_used(&map, 0x000) && fmd_pid_used(&map, 0x040) &&
	      fmd_pid_used(&map, 0xfff) && !fmd_pid_used(&map, 0x001) &&
	      !fmd_pid_used(&map, 0x03f) && !fmd_pid_used(&map, 0x041) &&
	      !fmd_pid_used(&map, 0xffe),
	      "000h, 040h and FFFh in use, and no other");
	/* Bits[15:12] of a PID field are reserved */
	fmd_pid_use(&map, 0xf123);
	CHECK(fmd_pid_used(&map, 0x123) && fmd_pid_used(&map, 0xa123),
	      "a PID is not its 12 bits");

	/* the lowest that is free, which is then in use; and then none */
	memset(&map, 0, sizeof(map));
	fmd_pid_use(&map, 0x010);
	fmd_pid_use(&map, 0x011);
	fmd_pid_use(&map, 0x013);
	a = fmd_pid_alloc(&map, 0x010, 0x014);
	b = fmd_pid_alloc(&map, 0x010, 0x014);
	c = fmd_pid_alloc(&map, 0x010, 0x014);
	CHECK(a == 0x012 && b == 0x014 && c == FMD_PID_NONE &&
	      fmd_pid_used(&map, 0x012) && fmd_pid_used(&map, 0x014) &&
	      !fmd_pid_used(&map, 0x00f) && !fmd_pid_used(&map, 0x015),
	      "of 010h-014h with 010h, 011h and 013h in use: %03xh, %03xh, "
	      "%03xh", a, b, c);

	/* of the range alone, though lower and higher PIDs are free */
	memset(&map, 0, sizeof(map));
	a = fmd_pid_alloc(&map, 0x005, 0x006);
	b = fmd_pid_alloc(&map, 0x005, 0x006);
	c = fmd_pid_alloc(&map, 0x005, 0x006);
	CHECK(a == 0x005 && b == 0x006 && c == FMD_PID_NONE &&
	      !fmd_pid_used(&map, 0x004) && !fmd_pid_used(&map, 0x007),
	      "of 005h-006h: %03xh, %03xh, %03xh", a, b, c);
	a = fmd_pid_alloc(&map, 0x020, 0x020);
	b = fmd_pid_alloc(&map, 0x020, 0x020);
	c = fmd_pid_alloc(&map, 0x009, 0x008);
	CHECK(a == 0x020 && b == FMD_PID_NONE && c == FMD_PID_NONE,
	      "of 020h alone: %03xh, %03xh; of 009h-008h: %03xh", a, b, c);

	/* never FFFh, in a map that does not have it either */
	memset(&map, 0, sizeof(map));
	a = fmd_pid_alloc(&map, 0xffe, 0xfff);
	b = fmd_pid_alloc(&map, 0xffe, 0xfff);
	c = fmd_pid_alloc(&map, 0xfff, 0xfff);
	CHECK(a == 0xffe && b == FMD_PID_NONE && c == FMD_PID_NONE &&
	      !fmd_pid_used(&map, 0xfff),
	      "of FFEh-FFFh: %03xh, %03xh; of FFFh alone: %03xh", a, b, c);
	a = fmd_pid_alloc(&map, 0xffd, 0xffff);
	CHECK(a == 0xffd, "of FFDh-FFFFh: %03xh", a);

	/* every PID of the range cxl-fmd assigns from, in order, and no more */
	memset(&map, 0, sizeof(map));
	for (unsigned int pid = FMD_PBR_PID_FIRST; pid <= FMD_PBR_PID_LAST; pid++) {
		if (fmd_pid_alloc(&map, FMD_PBR_PID_FIRST, FMD_PBR_PID_LAST) != pid)
			wrong++;
	}
	a = fmd_pid_alloc(&map, FMD_PBR_PID_FIRST, FMD_PBR_PID_LAST);
	CHECK(!wrong && a == FMD_PID_NONE && !fmd_pid_used(&map, 0x000) &&
	      !fmd_pid_used(&map, 0xfff),
	      "the 4094 PIDs of 001h-FFEh: %d out of order, then %03xh", wrong,
	      a);

	report("PID map: the lowest free PID of a range, and never FFFh",
	       before);
}

/* a switch of @ctx's topology that says of itself what 0700h would */
static struct fmd_switch *pid_switch(struct fmd_ctx *ctx, const char *id,
				     enum fmd_pbr_owner owner, uint16_t pid,
				     uint16_t primary, uint16_t secondary)
{
	struct fmd_switch *sw = fmd_switch_create(id);

	if (!sw) {
		printf("FAIL  cannot create a switch\n");
		exit(1);
	}
	sw->pbr.owner = owner;
	if (owner != FMD_PBR_NOT) {
		sw->pbr.state = FMD_PBR_STATE_IDENTIFIED;
		sw->pbr.id.pid = pid;
		sw->pbr.id.primary_fm_pid = primary;
		sw->pbr.id.secondary_fm_pid = secondary;
	}
	if (ctx)
		fmd_topology_add(&ctx->topology, &sw->base, NULL);
	return sw;
}

static int pid_map_count(const struct fmd_pid_map *map)
{
	int n = 0;

	for (unsigned int pid = 0; pid <= FMD_PID_MASK; pid++)
		n += fmd_pid_used(map, (uint16_t)pid);
	return n;
}

/*
 * Where the PIDs in use are taken from, each of them: FFFh; this FM's
 * ("FMs connected to a PBR switch via an MCTP-based CCI also consume a
 * PID", CXL r4.0 Section 7.7.6.5); of every PBR switch its PID and the
 * PIDs of its primary and secondary FM (Table 8-303); the PID a claim
 * assigned while it is not known what came of it, of a switch of the
 * topology and of one that is not in it yet; and the Bound PID of a vPPB
 * that is bound to one. A switch that is not a PBR switch has no PID: not
 * 000h. And the PIDs in use elsewhere than as the PID of one switch.
 */
static void test_pbr_pid_map(void)
{
	struct fmd_ctx *ctx = new_pbr_ctx();
	struct fmd_switch *own, *other, *claimed, *hbr, *away, *found;
	struct fmd_pid_map map;
	int before = failures;
	uint16_t a, b, c;

	own = pid_switch(ctx, "sw_own", FMD_PBR_SELF, 0x020, 0x001, 0x005);
	other = pid_switch(ctx, "sw_other", FMD_PBR_OTHER, 0x021, 0x003, 0xfff);
	claimed = pid_switch(ctx, "sw_claimed", FMD_PBR_UNOWNED, 0xfff, 0xfff,
			     0xfff);
	snprintf(claimed->pbr.claim_id, sizeof(claimed->pbr.claim_id), "op-1");
	claimed->pbr.claim_pid = 0x030;
	/* a claim that ended: the PID it assigned is the switch's, or none */
	other->pbr.claim_pid = 0x031;
	hbr = pid_switch(ctx, "sw_hbr", FMD_PBR_NOT, 0, 0, 0);
	hbr->num_vcs = 1;
	hbr->vcs[0].num_vppbs = 2;
	hbr->vcs[0].vppbs[0].binding_status = FMD_VPPB_BOUND_PBR;
	hbr->vcs[0].vppbs[0].bound_pbr_id = 0x040;
	hbr->vcs[0].vppbs[1].binding_status = FMD_VPPB_UNBOUND;
	hbr->vcs[0].vppbs[1].bound_pbr_id = 0x041;
	/* one that was being discovered when its claim was not read back */
	away = pid_switch(NULL, "sw_away", FMD_PBR_UNOWNED, 0xfff, 0xfff, 0xfff);
	away->identify.serial_num = 0x7e00;
	snprintf(away->pbr.claim_id, sizeof(away->pbr.claim_id), "op-2");
	away->pbr.claim_pid = 0x050;
	CHECK(!fmd_pbr_claim_keep(ctx, away) && ctx->pbr.npending == 1,
	      "a claim kept: %d", ctx->pbr.npending);
	fmd_component_free(&away->base);

	memset(&map, 0xff, sizeof(map));
	fmd_pbr_pid_map(ctx, &map, NULL);
	CHECK(fmd_pid_used(&map, 0xfff), "FFFh is free");
	CHECK(fmd_pid_used(&map, 0x001), "the PID of this FM is free");
	CHECK(fmd_pid_used(&map, 0x020) && fmd_pid_used(&map, 0x021),
	      "the PID of a switch is free");
	CHECK(fmd_pid_used(&map, 0x003), "the PID of a primary FM is free");
	CHECK(fmd_pid_used(&map, 0x005), "the PID of a secondary FM is free");
	CHECK(fmd_pid_used(&map, 0x030),
	      "the PID of a claim that was not read back is free");
	CHECK(fmd_pid_used(&map, 0x050),
	      "the PID of a claim of a switch not found again yet is free");
	CHECK(fmd_pid_used(&map, 0x040), "the Bound PID of a vPPB is free");
	CHECK(!fmd_pid_used(&map, 0x041),
	      "the PID a vPPB is no longer bound to is in use");
	CHECK(!fmd_pid_used(&map, 0x031),
	      "the PID of a claim that ended is in use");
	CHECK(!fmd_pid_used(&map, 0x000),
	      "000h is in use, of a switch that is not a PBR switch");
	CHECK(pid_map_count(&map) == 9, "%d PIDs in use, not 9",
	      pid_map_count(&map));

	/* the three lowest that are left of --pbr-pids, 001h-FFEh */
	a = fmd_pid_alloc(&map, ctx->config.pid_first, ctx->config.pid_last);
	b = fmd_pid_alloc(&map, ctx->config.pid_first, ctx->config.pid_last);
	c = fmd_pid_alloc(&map, ctx->config.pid_first, ctx->config.pid_last);
	CHECK(a == 0x002 && b == 0x004 && c == 0x006,
	      "assigned %03xh, %03xh and %03xh, not 002h, 004h and 006h", a, b,
	      c);

	/* elsewhere than as the PID of one switch */
	fmd_pbr_pid_map(ctx, &map, own);
	CHECK(!fmd_pid_used(&map, 0x020) && fmd_pid_used(&map, 0x001) &&
	      fmd_pid_used(&map, 0x005) && pid_map_count(&map) == 8,
	      "but a switch: its PID %d, its FMs' %d and %d, %d in use",
	      fmd_pid_used(&map, 0x020), fmd_pid_used(&map, 0x001),
	      fmd_pid_used(&map, 0x005), pid_map_count(&map));
	fmd_pbr_pid_map(ctx, &map, claimed);
	CHECK(!fmd_pid_used(&map, 0x030) && pid_map_count(&map) == 8,
	      "but a switch with a claim: its PID %d, %d in use",
	      fmd_pid_used(&map, 0x030), pid_map_count(&map));
	/* the same PID, of another switch too */
	other->pbr.id.pid = 0x020;
	fmd_pbr_pid_map(ctx, &map, own);
	CHECK(fmd_pid_used(&map, 0x020), "the PID of two switches, but one");
	other->pbr.id.pid = 0x021;
	/* a switch that is not in the topology yet, and the FMs it names */
	away = pid_switch(NULL, "sw_new", FMD_PBR_UNOWNED, 0x061, 0xfff, 0x060);
	fmd_pbr_pid_map(ctx, &map, away);
	CHECK(fmd_pid_used(&map, 0x060) && !fmd_pid_used(&map, 0x061) &&
	      pid_map_count(&map) == 10,
	      "but a switch being discovered: its PID %d, its FM's %d, %d in "
	      "use", fmd_pid_used(&map, 0x061), fmd_pid_used(&map, 0x060),
	      pid_map_count(&map));
	fmd_component_free(&away->base);

	/* --fm-pid, which no switch need name; and none given */
	ctx->config.fm_pid = 0x007;
	fmd_pbr_pid_map(ctx, &map, NULL);
	CHECK(fmd_pid_used(&map, 0x007) && pid_map_count(&map) == 10,
	      "--fm-pid 007h: %d, %d in use", fmd_pid_used(&map, 0x007),
	      pid_map_count(&map));
	ctx->config.fm_pid = FMD_PID_NONE;
	fmd_pbr_pid_map(ctx, &map, NULL);
	CHECK(!fmd_pid_used(&map, 0x007) && pid_map_count(&map) == 9,
	      "no --fm-pid: %d in use", pid_map_count(&map));

	/* the claim goes back to the switch found again, with its PID */
	found = pid_switch(NULL, "sw_found", FMD_PBR_UNOWNED, 0xfff, 0xfff,
			   0xfff);
	found->identify.serial_num = 0x7e00;
	fmd_pbr_claim_take(ctx, found);
	CHECK(!ctx->pbr.npending && !strcmp(found->pbr.claim_id, "op-2") &&
	      found->pbr.claim_pid == 0x050,
	      "the claim taken back: \"%s\", PID %03xh, %d kept",
	      found->pbr.claim_id, found->pbr.claim_pid, ctx->pbr.npending);
	fmd_pbr_pid_map(ctx, &map, NULL);
	CHECK(!fmd_pid_used(&map, 0x050), "a claim nobody keeps: its PID in use");
	fmd_component_free(&found->base);

	fmd_ctx_free(ctx);
	report("PID map: every PID cxl-fmd has seen in use is in it", before);
}

/*
 * A switch with no PID is claimed with one: the lowest PID of --pbr-pids
 * that is not in use, as the Assigned PID of Claim Ownership (Bits[11:0]
 * at 13h, CXL r4.0 Table 8-304), never this FM's and never FFFh. A PID the
 * switch has is adopted, unless it is in use elsewhere: then nothing is
 * sent, as nothing is when no PID of the range is free. Two switches
 * found together get two PIDs, and a claim that was not read back holds
 * the PID it assigned.
 */
static void test_pbr_claim_pid(void)
{
	char dir[64], id[FMD_TASK_ID_LEN], text[8192], sw_id[FMD_MAX_ID_LEN];
	struct cxlmi_endpoint *ep, *ep2;
	struct fmd_switch *sw, *peer, *sw2;
	uint8_t pl[64];
	struct fmd_ctx *ctx;
	int before = failures, rc, cmd_rc;
	unsigned int s0;
	uint16_t opcode;
	size_t n;

	journal_tmpdir(dir, sizeof(dir));
	ctx = pbr_journal_ctx(dir);
	sw = pbr_unowned_switch(ctx, &ep, 0x7e10);
	if (!sw) {
		CHECK(0, "no switch");
		goto out;
	}
	ctx->config.pbr_manage = true;
	peer = pid_switch(ctx, "sw_peer", FMD_PBR_OTHER, 0x002, 0x003, 0xfff);

	for (int what = 0; what < 6; what++) {
		static const struct {
			const char *name;
			uint16_t pid;		/* of the switch */
			uint16_t first, last;	/* --pbr-pids */
			uint16_t peer;		/* the PID of another switch */
			uint16_t assigned;	/* FMD_PID_NONE: nothing sent */
		} c[] = {
			/* 001h is the FM's, 002h a switch's, 003h an FM's */
			{ "no PID", 0xfff, 0x001, 0xffe, 0x002, 0x004 },
			{ "no PID, of 100h-101h", 0xfff, 0x100, 0x101, 0x100,
			  0x101 },
			{ "no PID, and none free", 0xfff, 0x001, 0x003, 0x002,
			  FMD_PID_NONE },
			{ "a PID of its own", 0x020, 0x100, 0x101, 0x002, 0x020 },
			{ "the PID of another switch", 0x020, 0x001, 0xffe,
			  0x020, FMD_PID_NONE },
			{ "the PID of another switch's FM", 0x003, 0x001, 0xffe,
			  0x002, FMD_PID_NONE },
		};

		sw->pbr.id.pid = c[what].pid;
		sw->pbr.claim_pid = 0;
		peer->pbr.id.pid = c[what].peer;
		ctx->config.pid_first = c[what].first;
		ctx->config.pid_last = c[what].last;
		s0 = commands_sent(ep);
		answer_claim(ep, 0x001, pbr_our_uuid);
		id[0] = '\0';
		rc = fmd_pbr_claim(ctx, sw, id, sizeof(id), &cmd_rc);
		memset(pl, 0xa5, sizeof(pl));
		n = last_payload(ep, &opcode, pl, sizeof(pl));
		cxlmi_mock_clear_responses(ep);
		if (c[what].assigned == FMD_PID_NONE) {
			CHECK(rc == 1 && commands_sent(ep) == s0 &&
			      !fmd_journal_open_ops(ctx),
			      "a claim of a switch with %s: %d, %u command(s), "
			      "%d record(s)", c[what].name, rc,
			      commands_sent(ep) - s0, fmd_journal_open_ops(ctx));
			continue;
		}
		CHECK(rc == 0 && commands_sent(ep) == s0 + 1 &&
		      opcode == 0x0701 && n == 0x15 && pl[0x00] == 0x00 &&
		      (pl[0x13] | pl[0x14] << 8) == c[what].assigned,
		      "a claim of a switch with %s: %d, %u command(s), the "
		      "last %04xh, Assigned PID %02x%02xh, not %03xh",
		      c[what].name, rc, commands_sent(ep) - s0, opcode,
		      pl[0x14], pl[0x13], c[what].assigned);
		CHECK(sw->pbr.claim_pid == c[what].assigned,
		      "%s: the PID of the claim %03xh", c[what].name,
		      sw->pbr.claim_pid);
		journal_size(dir, text, sizeof(text));
		snprintf(sw_id, sizeof(sw_id),
			 "\"assigned_pid\":%u},\"baseline\":{\"pid\":%u}",
			 c[what].assigned, c[what].pid);
		CHECK(strstr(text, id) && strstr(text, sw_id),
		      "%s: the record has no %s: %s", c[what].name, sw_id, text);
		fmd_journal_end(ctx, id, FMD_CLAIM_FAILED);
	}
out:
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/*
	 * Two switches with no PID, found together: 002h and 003h, once
	 * both are found. The second 0700h of each says what it was
	 * assigned; the endpoint opened last is discovered first.
	 */
	for (int unread = 0; unread < 2; unread++) {
		journal_tmpdir(dir, sizeof(dir));
		ctx = pbr_journal_ctx(dir);
		ctx->config.pbr_manage = true;
		ep = new_device(ctx);
		ep2 = new_device(ctx);
		for (int i = 0; i < 2; i++) {
			struct cxlmi_endpoint *e = i ? ep2 : ep;

			answer_identify(e, 0x7e20 + i, 0x00);
			answer_pbr_identify(e, 0xfff, 0xfff, NULL, 0xfff, NULL);
			answer_rc(e, 0x5100, CXLMI_RET_UNSUPPORTED);
			answer_claim(e, 0x001, pbr_our_uuid);
			if (unread && i) {
				/* it does not say what came of the claim */
				answer_rc(e, 0x0700, CXLMI_RET_RETRY);
				continue;
			}
			answer_pbr_identify(e, 0x003 - i, 0x001, pbr_our_uuid,
					    0xfff, NULL);
			answer_cel(e, pbr_cel, sizeof(pbr_cel) / sizeof(pbr_cel[0]));
			answer_pbr_switch(e, 0, 2, 1, 0x01);
			answer_pbr_lists(e, 2, 3);
			answer_remote_switch(e, true);
			answer_vcs(e, 0, 0, unbound, unbound);
		}
		rc = fmd_discover(ctx);
		device_id(sw_id, sizeof(sw_id), 0x7e20);
		sw = fmd_topology_find_switch(&ctx->topology, sw_id);
		device_id(sw_id, sizeof(sw_id), 0x7e21);
		sw2 = fmd_topology_find_switch(&ctx->topology, sw_id);
		journal_size(dir, text, sizeof(text));
		if (!unread) {
			CHECK(rc == 2 && sw && sw2 &&
			      sw->pbr.owner == FMD_PBR_SELF &&
			      sw2->pbr.owner == FMD_PBR_SELF &&
			      sw->pbr.id.pid == 0x003 && sw2->pbr.id.pid == 0x002,
			      "two switches with no PID: fmd_discover %d, PIDs "
			      "%03xh and %03xh", rc,
			      sw ? sw->pbr.id.pid : 0xfff,
			      sw2 ? sw2->pbr.id.pid : 0xfff);
			CHECK(journal_count(dir, "\"kind\":\"pbr_claim\"") == 2 &&
			      journal_count(dir, "\"assigned_pid\":2}") == 1 &&
			      journal_count(dir, "\"assigned_pid\":3}") == 1 &&
			      journal_count(dir, "\"result\":\"done\"") == 2,
			      "the records of two claims: %s", text);
		} else {
			/*
			 * the switch was added before it was claimed, once
			 * both had said that they have no PID: the claim is
			 * kept on it
			 */
			CHECK(rc == 2 && sw && sw2 && !ctx->pbr.npending &&
			      sw2->pbr.owner == FMD_PBR_UNOWNED &&
			      sw2->pbr.claim_id[0] &&
			      sw2->pbr.claim_pid == 0x002 &&
			      sw->pbr.owner == FMD_PBR_SELF &&
			      sw->pbr.id.pid == 0x003,
			      "a claim not read back, and a second switch: "
			      "fmd_discover %d, %d kept, the PID of the claim "
			      "%03xh, the second %03xh", rc, ctx->pbr.npending,
			      sw2 ? sw2->pbr.claim_pid : 0xfff,
			      sw ? sw->pbr.id.pid : 0xfff);
			CHECK(journal_count(dir, "\"assigned_pid\":2}") == 1 &&
			      journal_count(dir, "\"assigned_pid\":3}") == 1,
			      "the records of a claim not read back and of "
			      "another: %s", text);
		}
		fmd_ctx_free(ctx);
		journal_rmdir(dir);
	}

	/*
	 * Two switches with no PID, and the one claimed first cannot be
	 * read for the moment after its claim was read back: the PID it
	 * was assigned is its own, and is not assigned to the other
	 */
	journal_tmpdir(dir, sizeof(dir));
	ctx = pbr_journal_ctx(dir);
	ctx->config.pbr_manage = true;
	ep = new_device(ctx);
	ep2 = new_device(ctx);
	for (int i = 0; i < 2; i++) {
		struct cxlmi_endpoint *e = i ? ep2 : ep;

		answer_identify(e, 0x7e50 + i, 0x00);
		answer_pbr_identify(e, 0xfff, 0xfff, NULL, 0xfff, NULL);
		answer_rc(e, 0x5100, CXLMI_RET_UNSUPPORTED);
		answer_claim(e, 0x001, pbr_our_uuid);
		answer_pbr_identify(e, 0x003 - i, 0x001, pbr_our_uuid, 0xfff,
				    NULL);
		answer_cel(e, pbr_cel, sizeof(pbr_cel) / sizeof(pbr_cel[0]));
		if (i) {
			answer_rc(e, 0x5700, CXLMI_RET_RETRY);
			continue;
		}
		answer_pbr_switch(e, 0, 2, 1, 0x01);
		answer_pbr_lists(e, 2, 3);
		answer_remote_switch(e, true);
		answer_vcs(e, 0, 0, unbound, unbound);
	}
	fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x7e50);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	journal_size(dir, text, sizeof(text));
	CHECK(sw && sw->pbr.owner == FMD_PBR_SELF && sw->pbr.id.pid == 0x003 &&
	      last_opcode(ep2) == 0x5700 &&
	      journal_count(dir, "\"kind\":\"pbr_claim\"") == 2 &&
	      journal_count(dir, "\"assigned_pid\":2}") == 1 &&
	      journal_count(dir, "\"assigned_pid\":3}") == 1 &&
	      journal_count(dir, "\"result\":\"done\"") == 2,
	      "a switch that is not read after its claim, and a second: the "
	      "second %03xh, the last of the first %04xh: %s",
	      sw ? sw->pbr.id.pid : 0xfff, last_opcode(ep2), text);
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/*
	 * A switch that has the PID 020h, which it keeps, and cannot be
	 * read for the moment after its claim was read back: it is not
	 * added, and its PID is not assigned to one that has none. Found
	 * again, it is this FM's, and is sent no claim.
	 */
	journal_tmpdir(dir, sizeof(dir));
	ctx = pbr_journal_ctx(dir);
	ctx->config.pbr_manage = true;
	ctx->config.pid_first = 0x020;
	ctx->config.pid_last = 0x021;
	ep = new_device(ctx);
	ep2 = new_device(ctx);
	answer_identify(ep, 0x7e70, 0x00);
	answer_pbr_identify(ep, 0xfff, 0xfff, NULL, 0xfff, NULL);
	answer_rc(ep, 0x5100, CXLMI_RET_UNSUPPORTED);
	answer_claim(ep, 0x001, pbr_our_uuid);
	answer_pbr_identify(ep, 0x021, 0x001, pbr_our_uuid, 0xfff, NULL);
	answer_cel(ep, pbr_cel, sizeof(pbr_cel) / sizeof(pbr_cel[0]));
	answer_pbr_switch(ep, 0, 2, 1, 0x01);
	answer_pbr_lists(ep, 2, 3);
	answer_remote_switch(ep, true);
	answer_vcs(ep, 0, 0, unbound, unbound);
	answer_identify(ep2, 0x7e71, 0x00);
	answer_pbr_identify(ep2, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_claim(ep2, 0x001, pbr_our_uuid);
	answer_pbr_identify(ep2, 0x020, 0x001, pbr_our_uuid, 0xfff, NULL);
	answer_cel(ep2, pbr_cel, sizeof(pbr_cel) / sizeof(pbr_cel[0]));
	answer_rc(ep2, 0x5700, CXLMI_RET_RETRY);
	rc = fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x7e70);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	device_id(sw_id, sizeof(sw_id), 0x7e71);
	sw2 = fmd_topology_find_switch(&ctx->topology, sw_id);
	journal_size(dir, text, sizeof(text));
	CHECK(rc == 1 && sw && !sw2 && ctx->pbr.npending == 1 &&
	      ctx->pbr.pending[0].pid == 0x020 && !ctx->pbr.pending[0].id[0] &&
	      !fmd_journal_open_ops(ctx) && sw->pbr.owner == FMD_PBR_SELF,
	      "a switch that keeps its PID and is not read after its claim: "
	      "fmd_discover %d, %d kept, %d open", rc, ctx->pbr.npending,
	      fmd_journal_open_ops(ctx));
	CHECK(journal_count(dir, "\"assigned_pid\":32}") == 1 &&
	      journal_count(dir, "\"assigned_pid\":33}") == 1 &&
	      journal_count(dir, "\"result\":\"done\"") == 2,
	      "its PID is not assigned to a switch that has none: %s", text);
	cxlmi_mock_clear_responses(ep2);
	s0 = commands_sent(ep2);
	answer_identify(ep2, 0x7e71, 0x00);
	answer_pbr_identify(ep2, 0x020, 0x001, pbr_our_uuid, 0xfff, NULL);
	answer_claim(ep2, 0x001, pbr_our_uuid);
	answer_cel(ep2, pbr_cel, sizeof(pbr_cel) / sizeof(pbr_cel[0]));
	answer_pbr_switch(ep2, 0, 2, 1, 0x01);
	answer_pbr_lists(ep2, 2, 3);
	answer_remote_switch(ep2, true);
	answer_vcs(ep2, 0, 0, unbound, unbound);
	fmd_rescan(ctx);
	sw2 = fmd_topology_find_switch(&ctx->topology, sw_id);
	CHECK(sw2 && sw2->pbr.owner == FMD_PBR_SELF && !ctx->pbr.npending &&
	      !sw2->pbr.claim_made && commands_sent(ep2) > s0 + 2 &&
	      journal_count(dir, "\"kind\":\"pbr_claim\"") == 2,
	      "found again: %s, %d kept, %u command(s), %d claim(s)",
	      sw2 ? "added" : "not added", ctx->pbr.npending,
	      commands_sent(ep2) - s0,
	      journal_count(dir, "\"kind\":\"pbr_claim\""));
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/*
	 * A switch with no PID, and one found after it that has the PID
	 * 002h and another FM, of the PID 003h: no PID is assigned before
	 * every switch that is found has said the PID it has
	 */
	journal_tmpdir(dir, sizeof(dir));
	ctx = pbr_journal_ctx(dir);
	ctx->config.pbr_manage = true;
	ep = new_device(ctx);
	ep2 = new_device(ctx);
	answer_identify(ep, 0x7e60, 0x00);
	answer_pbr_identify(ep, 0x002, 0x003, pbr_other_uuid, 0xfff, NULL);
	answer_identify(ep2, 0x7e61, 0x00);
	answer_pbr_identify(ep2, 0xfff, 0xfff, NULL, 0xfff, NULL);
	answer_rc(ep2, 0x5100, CXLMI_RET_UNSUPPORTED);
	answer_claim(ep2, 0x001, pbr_our_uuid);
	answer_pbr_identify(ep2, 0x004, 0x001, pbr_our_uuid, 0xfff, NULL);
	answer_cel(ep2, pbr_cel, sizeof(pbr_cel) / sizeof(pbr_cel[0]));
	answer_pbr_switch(ep2, 0, 2, 1, 0x01);
	answer_pbr_lists(ep2, 2, 3);
	answer_remote_switch(ep2, true);
	answer_vcs(ep2, 0, 0, unbound, unbound);
	rc = fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x7e60);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	device_id(sw_id, sizeof(sw_id), 0x7e61);
	sw2 = fmd_topology_find_switch(&ctx->topology, sw_id);
	journal_size(dir, text, sizeof(text));
	CHECK(rc == 2 && sw && sw2 && sw->pbr.owner == FMD_PBR_OTHER &&
	      sw2->pbr.owner == FMD_PBR_SELF && sw2->pbr.id.pid == 0x004 &&
	      !sw->pbr.pid_conflict && !sw2->pbr.pid_conflict &&
	      !fmd_pbr_observe_only(sw2) && commands_sent(ep) == 2,
	      "a switch with no PID found before one of another FM: "
	      "fmd_discover %d, owners %d and %d, conflict %d and %d",
	      rc, sw ? (int)sw->pbr.owner : -1, sw2 ? (int)sw2->pbr.owner : -1,
	      sw ? sw->pbr.pid_conflict : -1, sw2 ? sw2->pbr.pid_conflict : -1);
	CHECK(journal_count(dir, "\"kind\":\"pbr_claim\"") == 1 &&
	      journal_count(dir, "\"assigned_pid\":4}") == 1 &&
	      journal_count(dir, "\"result\":\"done\"") == 1,
	      "the PID it is assigned is not one of a switch found after "
	      "it: %s", text);
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	/*
	 * A switch with no PID whose claim left it with no primary FM is
	 * claimed again at a re-scan, after what the re-scan finds: 0700h
	 * once, and no Identify Switch Device, before the claim
	 */
	journal_tmpdir(dir, sizeof(dir));
	ctx = pbr_journal_ctx(dir);
	ctx->config.pbr_manage = true;
	ep = new_device(ctx);
	answer_identify(ep, 0x7e80, 0x00);
	answer_pbr_identify(ep, 0xfff, 0xfff, NULL, 0xfff, NULL);
	answer_rc(ep, 0x5100, CXLMI_RET_UNSUPPORTED);
	answer_rc(ep, 0x0701, CXLMI_RET_BUSY);
	answer_pbr_identify(ep, 0xfff, 0xfff, NULL, 0xfff, NULL);
	rc = fmd_discover(ctx);
	device_id(sw_id, sizeof(sw_id), 0x7e80);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	CHECK(sw && sw->pbr.owner == FMD_PBR_UNOWNED &&
	      commands_sent(ep) == 5 && last_opcode(ep) == 0x0700 &&
	      sw->pbr.claim_retry.failures == 1 && !sw->pbr.claim_made &&
	      journal_count(dir, "\"result\":\"failed\"") == 1,
	      "a claim of a switch with no PID that failed: %u command(s), "
	      "%d failure(s)", commands_sent(ep),
	      sw ? sw->pbr.claim_retry.failures : -1);
	if (sw) {
		cxlmi_mock_clear_responses(ep);
		s0 = commands_sent(ep);
		answer_pbr_identify(ep, 0xfff, 0xfff, NULL, 0xfff, NULL);
		answer_claim(ep, 0x001, pbr_our_uuid);
		fmd_rescan(ctx);
		n = last_payload(ep, &opcode, pl, sizeof(pl));
		CHECK(commands_sent(ep) == s0 + 3 && opcode == 0x0700 &&
		      journal_count(dir, "\"kind\":\"pbr_claim\"") == 2 &&
		      journal_count(dir, "\"assigned_pid\":2}") == 2,
		      "claimed again at a re-scan: %u command(s), the last "
		      "%04xh (%zu bytes), %d claim(s)", commands_sent(ep) - s0,
		      opcode, n, journal_count(dir, "\"kind\":\"pbr_claim\""));
	}
	fmd_ctx_free(ctx);
	journal_rmdir(dir);

	report("PBR claim: a switch with no PID is assigned one that is free, "
	       "and a PID in use elsewhere is not adopted", before);
}

/*
 * Two components with one PID, as a fabric that was initialized statically
 * (CXL r4.0 Section 7.7.12.1.1), or by FMs that do not know of each other,
 * can have: each switch whose PID is in use elsewhere is marked, and said
 * once; nothing is sent. FFFh is no PID, and two switches without one
 * share nothing; a switch that is not a PBR switch has none either.
 */
static void test_pbr_pid_conflict(void)
{
	struct fmd_switch *a, *b, *c, *d, *e, *f, *hbr, *zero;
	char id[FMD_MAX_ID_LEN], log[4096];
	struct cxlmi_endpoint *ep, *ep2;
	struct fmd_ctx *ctx = new_pbr_ctx();
	int before = failures, n;
	unsigned int s0, s1;

	a = pid_switch(ctx, "sw_a", FMD_PBR_SELF, 0x020, 0x001, 0xfff);
	b = pid_switch(ctx, "sw_b", FMD_PBR_OTHER, 0x020, 0x003, 0x004);
	c = pid_switch(ctx, "sw_c", FMD_PBR_UNOWNED, 0x003, 0xfff, 0xfff);
	d = pid_switch(ctx, "sw_d", FMD_PBR_SELF, 0x022, 0x001, 0xfff);
	e = pid_switch(ctx, "sw_e", FMD_PBR_UNOWNED, 0xfff, 0xfff, 0xfff);
	f = pid_switch(ctx, "sw_f", FMD_PBR_UNOWNED, 0xfff, 0xfff, 0xfff);
	hbr = pid_switch(ctx, "sw_hbr", FMD_PBR_NOT, 0, 0, 0);
	zero = pid_switch(ctx, "sw_zero", FMD_PBR_SELF, 0x000, 0x001, 0xfff);

	n = fmd_pbr_pid_conflicts(ctx);
	CHECK(n == 3 && a->pbr.pid_conflict && b->pbr.pid_conflict,
	      "two switches with the PID 020h: %d marked, %d and %d", n,
	      a->pbr.pid_conflict, b->pbr.pid_conflict);
	CHECK(c->pbr.pid_conflict, "a switch with the PID of another's FM");
	CHECK(!d->pbr.pid_conflict && !e->pbr.pid_conflict &&
	      !f->pbr.pid_conflict && !hbr->pbr.pid_conflict &&
	      !zero->pbr.pid_conflict,
	      "marked for no shared PID: %d, no PID: %d %d, no PBR switch: %d, "
	      "the PID 000h: %d", d->pbr.pid_conflict, e->pbr.pid_conflict,
	      f->pbr.pid_conflict, hbr->pbr.pid_conflict,
	      zero->pbr.pid_conflict);

	/* over, once one of the two has another PID */
	b->pbr.id.pid = 0x023;
	n = fmd_pbr_pid_conflicts(ctx);
	CHECK(n == 1 && !a->pbr.pid_conflict && !b->pbr.pid_conflict &&
	      c->pbr.pid_conflict,
	      "a conflict that is over: %d marked, %d and %d", n,
	      a->pbr.pid_conflict, b->pbr.pid_conflict);

	/* the PID of a secondary FM, of this FM, and one a vPPB is bound to */
	c->pbr.id.pid = 0x004;
	n = fmd_pbr_pid_conflicts(ctx);
	CHECK(n == 1 && c->pbr.pid_conflict,
	      "a switch with the PID of a secondary FM: %d marked", n);
	c->pbr.id.pid = 0x024;
	ctx->config.fm_pid = 0x022;
	n = fmd_pbr_pid_conflicts(ctx);
	CHECK(n == 1 && d->pbr.pid_conflict && !c->pbr.pid_conflict,
	      "a switch with the PID of --fm-pid: %d marked", n);
	ctx->config.fm_pid = 0x001;
	hbr->num_vcs = 1;
	hbr->vcs[0].num_vppbs = 1;
	hbr->vcs[0].vppbs[0].binding_status = FMD_VPPB_BOUND_PBR;
	hbr->vcs[0].vppbs[0].bound_pbr_id = 0x023;
	n = fmd_pbr_pid_conflicts(ctx);
	CHECK(n == 1 && b->pbr.pid_conflict && !d->pbr.pid_conflict,
	      "a switch with the PID a vPPB is bound to: %d marked", n);
	/* its own primary FM's */
	hbr->num_vcs = 0;
	zero->pbr.id.pid = 0x001;
	n = fmd_pbr_pid_conflicts(ctx);
	CHECK(n == 1 && zero->pbr.pid_conflict && !b->pbr.pid_conflict,
	      "a switch with the PID of its own primary FM: %d marked", n);
	fmd_ctx_free(ctx);

	/*
	 * As switches are found: two that have nothing in common, then one
	 * that says it has the PID of the other, and then no more. Said
	 * when it is found so, not at every re-scan.
	 */
	ctx = new_pbr_ctx();
	ep = new_device(ctx);
	ep2 = new_device(ctx);
	answer_identify(ep, 0x7e30, 0x00);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_identify(ep2, 0x7e31, 0x00);
	answer_pbr_identify(ep2, 0x020, 0x003, pbr_other_uuid, 0xfff, NULL);
	fmd_discover(ctx);
	device_id(id, sizeof(id), 0x7e30);
	a = fmd_topology_find_switch(&ctx->topology, id);
	device_id(id, sizeof(id), 0x7e31);
	b = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(a && b && a->pbr.pid_conflict && b->pbr.pid_conflict,
	      "two switches discovered with one PID: %d and %d",
	      a ? a->pbr.pid_conflict : -1, b ? b->pbr.pid_conflict : -1);
	if (!a || !b)
		goto out;

	s0 = commands_sent(ep);
	s1 = commands_sent(ep2);
	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_pbr_identify(ep2, 0x020, 0x003, pbr_other_uuid, 0xfff, NULL);
	rescan_logged(ctx, log, sizeof(log));
	CHECK(a->pbr.pid_conflict && b->pbr.pid_conflict &&
	      !strstr(log, "020h") && commands_sent(ep) == s0 + 1 &&
	      commands_sent(ep2) == s1 + 1,
	      "a re-scan that finds the same: %d and %d, %u and %u "
	      "command(s), and it logs %s", a->pbr.pid_conflict,
	      b->pbr.pid_conflict, commands_sent(ep) - s0,
	      commands_sent(ep2) - s1, log);

	answer_pbr_identify(ep, 0x020, 0xfff, NULL, 0xfff, NULL);
	answer_pbr_identify(ep2, 0x021, 0x003, pbr_other_uuid, 0xfff, NULL);
	rescan_logged(ctx, log, sizeof(log));
	CHECK(!a->pbr.pid_conflict && !b->pbr.pid_conflict,
	      "a re-scan that finds two PIDs: %d and %d", a->pbr.pid_conflict,
	      b->pbr.pid_conflict);

	answer_pbr_identify(ep, 0x021, 0xfff, NULL, 0xfff, NULL);
	answer_pbr_identify(ep2, 0x021, 0x003, pbr_other_uuid, 0xfff, NULL);
	rescan_logged(ctx, log, sizeof(log));
	CHECK(a->pbr.pid_conflict && b->pbr.pid_conflict &&
	      strstr(log, a->base.id) && strstr(log, b->base.id) &&
	      strstr(log, "021h"),
	      "a re-scan that finds one PID again: %d and %d, and it logs %s",
	      a->pbr.pid_conflict, b->pbr.pid_conflict, log);
out:
	fmd_ctx_free(ctx);
	report("PID conflict: each switch whose PID is in use elsewhere is "
	       "marked", before);
}

/*
 * The Link Partner ID of the tests' component of Device Serial Number
 * @serial: the first 16 bytes of what answer_identify() answers (Table
 * 8-216), as Section 7.7.11.5.1 defines it
 */
static void link_partner_id(uint8_t id[16], uint64_t serial)
{
	memset(id, 0, 16);
	put16(id + 0x00, 0x8086);		/* PCIe Vendor ID */
	put16(id + 0x02, 0x0d93);		/* PCIe Device ID */
	put64(id + 0x08, serial);		/* Device Serial Number */
}

/* what one port received, for answer_link_partners() */
struct link_partner {
	uint8_t port;		/* Port ID */
	uint8_t far_port;	/* Far End Port ID */
	uint16_t pid;		/* Bits[11:0] */
	uint8_t dev_type;	/* Bits[15:12] */
	uint64_t serial;	/* of the Link Partner ID */
	uint8_t std_vc, uio_vc;
	const uint8_t *primary, *secondary;	/* FM UUIDs, NULL for zeros */
};

/*
 * Get PBR Link Partner Info (5702h): the response of Table 7-118, with a
 * Link Partner Info block of Table 7-119, 36h bytes, for each of @lp
 */
static void answer_link_partners(struct cxlmi_endpoint *ep,
				 const struct link_partner *lp, int n)
{
	uint8_t pl[4 + 8 * 0x36] = { 0 };

	pl[0x0] = n;				/* Number of Ports */
	for (int i = 0; i < n; i++) {
		uint8_t *b = pl + 4 + i * 0x36;

		b[0x00] = lp[i].port;		/* Port ID */
		b[0x01] = lp[i].far_port;	/* Far End Port ID */
		/* Bits[11:0] PID, Bits[15:12] Device Type */
		put16(b + 0x02, (lp[i].pid & 0xfff) | lp[i].dev_type << 12);
		link_partner_id(b + 0x04, lp[i].serial); /* Link Partner ID */
		b[0x14] = lp[i].std_vc;		/* Standard FC VC List */
		b[0x15] = lp[i].uio_vc;		/* UIO FC VC List */
		if (lp[i].primary)		/* Primary FM UUID */
			memcpy(b + 0x16, lp[i].primary, 0x10);
		if (lp[i].secondary)		/* Secondary FM UUID */
			memcpy(b + 0x26, lp[i].secondary, 0x10);
	}
	answer(ep, 0x5702, pl, 4 + n * 0x36);
}

/*
 * Identify Switch Device (5100h, Table 7-18) and Get Physical Port State
 * (5101h, Tables 7-20 and 7-21) of a switch with no VCS and the @n ports
 * of @ports, each { Port ID, Current Port Configuration State, Connected
 * Device Type }: 5h is a Fabric Port, and 06h a PBR component.
 */
static void answer_pbr_ports(struct cxlmi_endpoint *ep,
			     const uint8_t (*ports)[3], int n)
{
	uint8_t id[0x49] = { 0 }, pl[4 + 16 * 16] = { 0 };

	id[0x02] = n;				/* Number of Physical Ports */
	pl[0] = n;				/* Number of Ports */
	for (int i = 0; i < n; i++) {
		/* Active Port Bitmask */
		id[0x04 + ports[i][0] / 8] |= 1 << (ports[i][0] % 8);
		port_block(pl + 4 + i * 16, ports[i][0], ports[i][1], 0,
			   ports[i][2], 0x04, 0x0004);
	}
	answer(ep, 0x5100, id, sizeof(id));
	answer(ep, 0x5101, pl, 4 + n * 16);
}

/*
 * A PBR switch whose primary FM is the tests', with the PID @pid: what it
 * answers until it is read as a switch. Its Message Payload limit is the
 * 256 bytes of a component that does not say (0003h is not answered).
 */
static struct cxlmi_endpoint *new_pbr_self(struct fmd_ctx *ctx, uint64_t serial,
					   uint16_t pid, uint8_t drts,
					   uint8_t rgts)
{
	struct cxlmi_endpoint *ep = new_device(ctx);

	answer_identify(ep, serial, 0x00);
	answer_pbr_identify(ep, pid, 0x001, pbr_our_uuid, 0xfff, NULL);
	answer_cel(ep, pbr_cel, sizeof(pbr_cel) / sizeof(pbr_cel[0]));
	answer_pbr_switch(ep, 0, drts, rgts, 0);
	return ep;
}

/* the ports of the switch of test_pbr_switch_read(): six ends of PBR links */
static const uint8_t read_ports[][3] = {
	{ 0, 0x04, 0x00 },	/* USP */
	{ 1, 0x03, 0x01 },	/* DSP, PCIe device */
	{ 2, 0x03, 0x06 },	/* DSP, PBR component */
	{ 3, 0x00, 0x00 },	/* disabled */
	{ 4, 0x05, 0x06 },	/* Fabric Ports */
	{ 5, 0x05, 0x06 },
	{ 6, 0x05, 0x06 },
	{ 7, 0x05, 0x06 },
	{ 8, 0x05, 0x00 },	/* with nothing said to be on it */
};

static const struct link_partner read_lp[] = {
	{ 2, 0x11, 0x345, 1, 0x9001, 0x81, 0x42, pbr_other_uuid, pbr_our_uuid },
	{ 4, 6, 0xfff, 0, 0x9002, 0x01, 0x00, pbr_our_uuid, NULL },
	{ 5, 7, 0x031, 0, 0x9002, 0x01, 0x00, NULL, NULL },
	{ 6, 0xff, 0x000, 0, 0x9003, 0xff, 0xff, NULL, NULL },
	{ 7, 0, 0x032, 0xf, 0x9004, 0, 0, NULL, NULL },
	{ 8, 1, 0x033, 0, 0x9005, 0, 0, NULL, NULL },
};

/* what the switch of test_pbr_switch_read() answers when it is read */
static void answer_pbr_read(struct cxlmi_endpoint *ep)
{
	answer_pbr_ports(ep, read_ports, 9);
	/* 4 blocks of 36h bytes fit the 256 bytes, after the 4 of Table 7-118 */
	answer_link_partners(ep, read_lp, 4);
	answer_link_partners(ep, read_lp + 4, 2);
	/* 31 targets of 8 bytes do */
	answer_pid_targets(ep, 40, 0, 31);
	answer_pid_targets(ep, 40, 31, 9);
	/* and 6 descriptors of 27h bytes: 5 DRTs and 3 RGTs */
	answer_table_desc(ep, 5, 0, 6);
	answer_table_desc(ep, 5, 6, 2);
}

static void check_pbr_read(struct fmd_switch *sw, const char *when)
{
	static const uint8_t zeros[16];
	bool ok;

	for (int i = 0; i < 9; i++) {
		struct fmd_port *port = fmd_switch_find_port(sw, i);
		const struct link_partner *want = NULL;
		const struct fmd_link_partner *lp;
		uint8_t id[16];

		CHECK(port, "%s: no port %d", when, i);
		if (!port)
			continue;
		for (int k = 0; k < 6; k++) {
			if (read_lp[k].port == i)
				want = &read_lp[k];
		}
		lp = &port->lp;
		CHECK(fmd_port_pbr_link(port) == (want != NULL),
		      "%s: port %d is%s one end of a PBR link", when, i,
		      want ? " not" : "");
		CHECK(lp->valid == (want != NULL),
		      "%s: port %d: link partner valid %d", when, i, lp->valid);
		if (!want || !lp->valid)
			continue;
		link_partner_id(id, want->serial);
		CHECK(lp->far_port == want->far_port && lp->pid == want->pid &&
		      lp->dev_type == want->dev_type,
		      "%s: port %d: far port %d, PID %03xh, Device Type %d",
		      when, i, lp->far_port, lp->pid, lp->dev_type);
		CHECK(!memcmp(lp->id, id, 16), "%s: port %d: another Link "
		      "Partner ID, of the serial %" PRIx64, when, i,
		      get64(lp->id + 8));
		CHECK(lp->std_vc == want->std_vc && lp->uio_vc == want->uio_vc,
		      "%s: port %d: FC VC lists %02xh and %02xh", when, i,
		      lp->std_vc, lp->uio_vc);
		CHECK(!memcmp(lp->primary_fm_uuid,
			      want->primary ? want->primary : zeros, 16) &&
		      !memcmp(lp->secondary_fm_uuid,
			      want->secondary ? want->secondary : zeros, 16),
		      "%s: port %d: another FM UUID", when, i);
	}

	CHECK(sw->pbr.targets_valid && sw->pbr.ntargets == 40 &&
	      sw->pbr.total_targets == 40 && sw->pbr.targets,
	      "%s: targets valid %d, %d of %d", when, sw->pbr.targets_valid,
	      sw->pbr.ntargets, sw->pbr.total_targets);
	ok = sw->pbr.targets && sw->pbr.ntargets == 40;
	for (int i = 0; ok && i < 40; i++) {
		const struct fmd_pid_target *t = &sw->pbr.targets[i];

		CHECK(t->target_id == 0x0a00 + i && t->type == target_type(i) &&
		      t->instance == i % 4 && t->vcs_id == i % 5 &&
		      t->port == 0x80 + i && t->pid == target_pid(i),
		      "%s: target %d: ID %04xh, type %d, instance %d, VCS %d, "
		      "port %d, PID %03xh", when, i, t->target_id, t->type,
		      t->instance, t->vcs_id, t->port, t->pid);
	}

	CHECK(sw->pbr.tables_valid && sw->pbr.ntables == 8 && sw->pbr.tables,
	      "%s: tables valid %d, %d", when, sw->pbr.tables_valid,
	      sw->pbr.ntables);
	ok = sw->pbr.tables && sw->pbr.ntables == 8;
	for (int i = 0; ok && i < 8; i++) {
		const struct fmd_table_desc *t = &sw->pbr.tables[i];
		int active = 0;

		for (int p = 0; p < 256; p++)
			active += fmd_table_port_active(t, (uint8_t)p);
		CHECK(t->type == (i < 5 ? FMD_TABLE_DRT : FMD_TABLE_RGT) &&
		      t->index == 0x1200 + i,
		      "%s: table %d: type %d, index %04xh", when, i, t->type,
		      t->index);
		CHECK(active == 2 && fmd_table_port_active(t, (uint8_t)i) &&
		      fmd_table_port_active(t, (uint8_t)(255 - i)),
		      "%s: table %d: %d active port(s), port %d %d, port %d %d",
		      when, i, active, i, fmd_table_port_active(t, (uint8_t)i),
		      255 - i, fmd_table_port_active(t, (uint8_t)(255 - i)));
	}
}

/*
 * A PBR switch whose primary FM is cxl-fmd is read with three commands
 * more than a switch: Get PBR Link Partner Info (5702h) for the ports that
 * are ends of PBR links (Fabric Ports, and DSPs with a PBR component on
 * them), Get PID Target List (5703h) and Get Table Descriptors (5707h).
 * Each list is asked for in as many requests as its entries need to fit
 * the Message Payload the switch takes, every field of Tables 7-119, 7-122
 * and 7-130 is decoded, and reserved bits are not. They go along the
 * switch's path, and are read again whenever the switch is.
 */
static void test_pbr_switch_read(void)
{
	DEFINE_CXLMI_TUNNEL(want, { CXLMI_TUNNEL_HOP_PBR_PID, 0x20 });
	static const uint8_t two[] = { 7, 8 };
	struct fmd_ctx *ctx = new_pbr_ctx();
	struct cxlmi_endpoint *ep = new_pbr_self(ctx, 0x7f00, 0x020, 5, 3);
	char id[FMD_MAX_ID_LEN];
	int before = failures, rc;
	struct fmd_pid_map map;
	struct fmd_switch *sw;
	struct fmd_port *port;
	uint16_t opcode = 0;
	unsigned int sent;
	uint8_t pl[64];
	size_t len;

	answer_pbr_read(ep);
	rc = fmd_discover(ctx);
	CHECK(rc == 1, "fmd_discover: %d", rc);
	device_id(id, sizeof(id), 0x7f00);
	sw = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(sw, "no switch");
	if (!sw)
		goto out;
	CHECK(sw->pbr.owner == FMD_PBR_SELF && !sw->pbr.incomplete &&
	      !sw->pbr.last_error.opcode,
	      "owner %d, incomplete %d, last error of %04xh", sw->pbr.owner,
	      sw->pbr.incomplete, sw->pbr.last_error.opcode);
	check_pbr_read(sw, "discovered");

	/* every PID of the two lists is in use */
	fmd_pbr_pid_map(ctx, &map, NULL);
	CHECK(fmd_pid_used(&map, 0x345) && fmd_pid_used(&map, 0x031) &&
	      fmd_pid_used(&map, 0x032) && fmd_pid_used(&map, 0x033) &&
	      fmd_pid_used(&map, 0x000),
	      "a PID a port received is free");
	for (int i = 0; i < 40; i++)
		CHECK(fmd_pid_used(&map, target_pid(i)),
		      "the PID %03xh of target %d is free", target_pid(i), i);
	/* FFFh, 001h of the FM, 020h, 5 of link partners, 39 of targets */
	CHECK(pid_map_count(&map) == 3 + 5 + 39, "%d PIDs in use",
	      pid_map_count(&map));

	/*
	 * Read again: 5100h, 5101h, two 5702h, two 5703h and two 5707h, and
	 * what was read is replaced, not added to
	 */
	answer_pbr_read(ep);
	sent = commands_sent(ep);
	rc = fmd_switch_rediscover(ctx, sw);
	CHECK(rc == 0 && commands_sent(ep) - sent == 8,
	      "read again: %d, %u command(s), not 8", rc,
	      commands_sent(ep) - sent);
	check_pbr_read(sw, "read again");

	/*
	 * The last request: Start Index 6, Number of Descriptors 2. Looked
	 * at here and not after fmd_discover(), which goes on to look for
	 * the switches behind this one (fmd_pbr_sync()).
	 */
	len = last_payload(ep, &opcode, pl, sizeof(pl));
	CHECK(opcode == 0x5707 && len == 4 && pl[0] == 6 && pl[1] == 0 &&
	      pl[2] == 2 && pl[3] == 0,
	      "the last command %04xh, %zu bytes: %02x %02x %02x %02x", opcode,
	      len, pl[0], pl[1], pl[2], pl[3]);
	CHECK(last_tunnel_is(ep, CXLMI_NO_TUNNEL),
	      "5707h sent through a tunnel to a switch on its own endpoint");

	/*
	 * With no table to ask for the second Get PID Target List is the
	 * last command: Start Index 31, Number of Targets 9, the ones that
	 * are left. Along the switch's path, when it has one.
	 */
	sw->pbr.ident.num_drts = sw->pbr.ident.num_rgts = 0;
	sw->path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, 0x20 });
	answer_pbr_read(ep);
	sent = commands_sent(ep);
	rc = fmd_switch_rediscover(ctx, sw);
	len = last_payload(ep, &opcode, pl, sizeof(pl));
	CHECK(rc == 0 && commands_sent(ep) - sent == 6,
	      "read with no table: %d, %u command(s), not 6", rc,
	      commands_sent(ep) - sent);
	CHECK(opcode == 0x5703 && len == 4 && pl[0] == 31 && pl[1] == 0 &&
	      pl[2] == 9 && pl[3] == 0,
	      "the last command %04xh, %zu bytes: %02x %02x %02x %02x", opcode,
	      len, pl[0], pl[1], pl[2], pl[3]);
	CHECK(last_tunnel_is(ep, &want), "5703h not sent along the path");
	CHECK(sw->pbr.tables_valid && sw->pbr.ntables == 0,
	      "no table to read: valid %d, %d", sw->pbr.tables_valid,
	      sw->pbr.ntables);
	cxlmi_mock_clear_responses(ep);

	/*
	 * Ports an event names are read again with their link partners:
	 * Number of Ports 2, then the Port ID List (Table 7-117)
	 */
	{
		uint8_t ports[4 + 2 * 16] = { 0 };
		struct link_partner lp[2] = { read_lp[4], read_lp[5] };

		ports[0] = 2;
		port_block(ports + 4, 7, 0x05, 0, 0x06, 0x04, 0x0004);
		port_block(ports + 4 + 16, 8, 0x05, 0, 0x06, 0x04, 0x0004);
		answer(ep, 0x5101, ports, sizeof(ports));
		lp[0].pid = 0x0aa;
		lp[1].far_port = 9;
		answer_link_partners(ep, lp, 2);
	}
	sent = commands_sent(ep);
	rc = fmd_switch_refresh_ports(ctx, sw, two, 2);
	len = last_payload(ep, &opcode, pl, sizeof(pl));
	CHECK(rc == 0 && commands_sent(ep) - sent == 2,
	      "two ports read again: %d, %u command(s), not 2", rc,
	      commands_sent(ep) - sent);
	CHECK(opcode == 0x5702 && len == 3 && pl[0] == 2 && pl[1] == 7 &&
	      pl[2] == 8,
	      "the last command %04xh, %zu bytes: %02x %02x %02x", opcode, len,
	      pl[0], pl[1], pl[2]);
	CHECK(last_tunnel_is(ep, &want), "5702h not sent along the path");
	port = fmd_switch_find_port(sw, 7);
	CHECK(port && port->lp.valid && port->lp.pid == 0x0aa,
	      "port 7 read again: PID %03xh", port ? port->lp.pid : 0);
	port = fmd_switch_find_port(sw, 8);
	CHECK(port && port->lp.valid && port->lp.far_port == 9,
	      "port 8 read again: far port %d", port ? port->lp.far_port : 0);
	port = fmd_switch_find_port(sw, 4);
	CHECK(port && port->lp.valid && port->lp.far_port == 6,
	      "port 4, which was not read again, lost its link partner");

	/*
	 * A port that is no longer one end of a PBR link has no link
	 * partner, and is not asked for one
	 */
	{
		uint8_t ports[4 + 2 * 16] = { 0 };

		ports[0] = 2;
		port_block(ports + 4, 7, 0x03, 0, 0x01, 0x04, 0x0004);
		port_block(ports + 4 + 16, 8, 0x00, 0, 0x00, 0x00, 0x0000);
		answer(ep, 0x5101, ports, sizeof(ports));
	}
	sent = commands_sent(ep);
	rc = fmd_switch_refresh_ports(ctx, sw, two, 2);
	CHECK(rc == 0 && commands_sent(ep) - sent == 1 &&
	      last_opcode(ep) == 0x5101,
	      "two ports that are no PBR links: %d, %u command(s), the last "
	      "%04xh", rc, commands_sent(ep) - sent, last_opcode(ep));
	port = fmd_switch_find_port(sw, 7);
	CHECK(port && !port->lp.valid && !port->lp.pid,
	      "a DSP with a PCIe device on it has a link partner");
	port = fmd_switch_find_port(sw, 8);
	CHECK(port && !port->lp.valid, "a disabled port has a link partner");

	/* what was read is of a switch whose primary FM this is, alone */
	answer_pbr_identify(ep, 0x020, 0x003, pbr_other_uuid, 0xfff, NULL);
	rc = fmd_pbr_probe(ctx, sw);
	CHECK(rc == 1 && sw->pbr.owner == FMD_PBR_OTHER && !sw->pbr.targets &&
	      !sw->pbr.ntargets && !sw->pbr.targets_valid && !sw->pbr.tables &&
	      !sw->pbr.tables_valid,
	      "another FM's now: %d, owner %d, %d target(s) valid %d, tables "
	      "valid %d", rc, sw->pbr.owner, sw->pbr.ntargets,
	      sw->pbr.targets_valid, sw->pbr.tables_valid);
out:
	fmd_ctx_free(ctx);
	report("PBR switch read: link partners, PID targets and table "
	       "descriptors, decoded and paged", before);
}

/* the ports of the switch of test_pbr_switch_read_fails() */
static const uint8_t fail_ports[][3] = {
	{ 0, 0x04, 0x00 },
	{ 4, 0x05, 0x06 },
	{ 5, 0x05, 0x06 },
	{ 6, 0x05, 0x06 },
};

static const struct link_partner fail_lp[] = {
	{ 4, 6, 0x031, 0, 0x9002, 0, 0, NULL, NULL },
	{ 5, 7, 0x032, 0, 0x9002, 0, 0, NULL, NULL },
	{ 6, 8, 0x033, 0, 0x9002, 0, 0, NULL, NULL },
};

/* how many of ports 4, 5 and 6 of @sw have a link partner, as a bitmap */
static int fail_lp_valid(struct fmd_switch *sw)
{
	int map = 0;

	for (int i = 4; i <= 6; i++) {
		struct fmd_port *port = fmd_switch_find_port(sw, i);

		if (port && port->lp.valid &&
		    port->lp.far_port == fail_lp[i - 4].far_port)
			map |= 1 << (i - 4);
	}
	return map;
}

/*
 * What the three commands leave when one fails. For the moment (Busy):
 * what was read before stands, and is read at the next re-scan.
 * Unsupported: the command is mandatory for a PBR switch (MPSW, Table
 * 8-397), the switch is incomplete with that as its last error, and no
 * 57xxh command is sent to it again. A list the switch stops short of is
 * kept as far as it went. And a Get PBR Link Partner Info the switch
 * refuses for several ports is sent for each of them.
 */
static void test_pbr_switch_read_fails(void)
{
	int before = failures;

	for (int mode = 0; mode < 9; mode++) {
		struct fmd_ctx *ctx = new_pbr_ctx();
		struct cxlmi_endpoint *ep = new_pbr_self(ctx, 0x7f20 + mode,
							 0x020, 2, 0);
		struct link_partner lp[3];
		char id[FMD_MAX_ID_LEN];
		struct fmd_switch *sw;
		unsigned int sent;
		int rc, valid;

		memcpy(lp, fail_lp, sizeof(lp));
		answer_pbr_ports(ep, fail_ports, 4);
		answer_link_partners(ep, fail_lp, 3);
		answer_pid_targets(ep, 40, 0, 31);
		answer_pid_targets(ep, 40, 31, 9);
		answer_table_desc(ep, 2, 0, 2);
		rc = fmd_discover(ctx);
		device_id(id, sizeof(id), 0x7f20 + mode);
		sw = fmd_topology_find_switch(&ctx->topology, id);
		CHECK(rc == 1 && sw, "mode %d: fmd_discover: %d", mode, rc);
		if (!sw) {
			fmd_ctx_free(ctx);
			continue;
		}
		CHECK(!sw->pbr.incomplete && sw->pbr.ntargets == 40 &&
		      sw->pbr.ntables == 2 && fail_lp_valid(sw) == 7,
		      "mode %d: incomplete %d, %d target(s), %d table(s), link "
		      "partners %x", mode, sw->pbr.incomplete, sw->pbr.ntargets,
		      sw->pbr.ntables, fail_lp_valid(sw));

		answer_pbr_ports(ep, fail_ports, 4);
		sent = commands_sent(ep);
		switch (mode) {
		case 0:	/* 5703h fails for the moment, on its second page */
			sw->pbr.targets[0].pid = 0x777;
			answer_link_partners(ep, fail_lp, 3);
			answer_pid_targets(ep, 40, 0, 31);
			answer_rc(ep, 0x5703, CXLMI_RET_BUSY);
			answer_table_desc(ep, 2, 0, 2);
			rc = fmd_switch_rediscover(ctx, sw);
			CHECK(rc == 0 && !sw->pbr.incomplete &&
			      !sw->pbr.last_error.opcode,
			      "5703h Busy: %d, incomplete %d, last error %04xh",
			      rc, sw->pbr.incomplete, sw->pbr.last_error.opcode);
			CHECK(sw->pbr.targets_valid && sw->pbr.ntargets == 40 &&
			      sw->pbr.targets[0].pid == 0x777,
			      "5703h Busy: valid %d, %d target(s), the first "
			      "with the PID %03xh: not what was read before",
			      sw->pbr.targets_valid, sw->pbr.ntargets,
			      sw->pbr.targets[0].pid);
			/* 5707h is read all the same */
			CHECK(commands_sent(ep) - sent == 6 &&
			      last_opcode(ep) == 0x5707,
			      "5703h Busy: %u command(s), the last %04xh",
			      commands_sent(ep) - sent, last_opcode(ep));
			/* and 5703h at the next reading */
			answer_pbr_ports(ep, fail_ports, 4);
			answer_link_partners(ep, fail_lp, 3);
			answer_pid_targets(ep, 3, 0, 3);
			answer_table_desc(ep, 2, 0, 2);
			rc = fmd_switch_rediscover(ctx, sw);
			CHECK(rc == 0 && sw->pbr.ntargets == 3 &&
			      sw->pbr.total_targets == 3 &&
			      sw->pbr.targets[0].pid == target_pid(0),
			      "5703h read again: %d, %d target(s)", rc,
			      sw->pbr.ntargets);
			break;
		case 1:	/* 5703h Unsupported */
			answer_link_partners(ep, fail_lp, 3);
			answer_rc(ep, 0x5703, CXLMI_RET_UNSUPPORTED);
			answer_table_desc(ep, 2, 0, 2);
			rc = fmd_switch_rediscover(ctx, sw);
			CHECK(rc == 0 && sw->pbr.incomplete &&
			      sw->pbr.last_error.opcode == 0x5703 &&
			      sw->pbr.last_error.rc == CXLMI_RET_UNSUPPORTED &&
			      !strcmp(sw->pbr.last_error.msg, "Get PID Target "
				      "List (5703h, MPSW) not implemented"),
			      "5703h Unsupported: %d, incomplete %d, last error "
			      "of %04xh, %d, \"%s\"", rc, sw->pbr.incomplete,
			      sw->pbr.last_error.opcode, sw->pbr.last_error.rc,
			      sw->pbr.last_error.msg);
			CHECK(!sw->pbr.targets_valid && !sw->pbr.ntargets &&
			      !sw->pbr.tables_valid && !sw->pbr.ntables,
			      "5703h Unsupported: %d target(s), %d table(s)",
			      sw->pbr.ntargets, sw->pbr.ntables);
			/* 5100h, 5101h, 5702h, 5703h, and no 5707h */
			CHECK(commands_sent(ep) - sent == 4 &&
			      last_opcode(ep) == 0x5703,
			      "5703h Unsupported: %u command(s), the last %04xh",
			      commands_sent(ep) - sent, last_opcode(ep));
			CHECK(!fmd_pbr_observe_only(sw), "5703h Unsupported: "
			      "the switch is only observed");
			/* then as a switch that is not PBR: 5100h and 5101h */
			cxlmi_mock_clear_responses(ep);
			answer_pbr_ports(ep, fail_ports, 4);
			answer_link_partners(ep, fail_lp, 3);
			answer_pid_targets(ep, 3, 0, 3);
			sent = commands_sent(ep);
			rc = fmd_switch_rediscover(ctx, sw);
			CHECK(rc == 0 && commands_sent(ep) - sent == 2 &&
			      last_opcode(ep) == 0x5101 && !fail_lp_valid(sw),
			      "incomplete, read again: %d, %u command(s), the "
			      "last %04xh, link partners %x", rc,
			      commands_sent(ep) - sent, last_opcode(ep),
			      fail_lp_valid(sw));
			break;
		case 2:	/* 5703h stops short: no target in its second page */
			answer_link_partners(ep, fail_lp, 3);
			answer_pid_targets(ep, 40, 0, 31);
			answer_pid_targets(ep, 40, 31, 0);
			answer_table_desc(ep, 2, 0, 2);
			rc = fmd_switch_rediscover(ctx, sw);
			CHECK(rc == 0 && !sw->pbr.incomplete &&
			      sw->pbr.targets_valid && sw->pbr.ntargets == 31 &&
			      sw->pbr.total_targets == 40,
			      "5703h short: %d, incomplete %d, valid %d, %d of "
			      "%d target(s)", rc, sw->pbr.incomplete,
			      sw->pbr.targets_valid, sw->pbr.ntargets,
			      sw->pbr.total_targets);
			CHECK(commands_sent(ep) - sent == 6,
			      "5703h short: %u command(s), not 6",
			      commands_sent(ep) - sent);
			break;
		case 3:	/* 5707h Unsupported */
			answer_link_partners(ep, fail_lp, 3);
			answer_pid_targets(ep, 3, 0, 3);
			answer_rc(ep, 0x5707, CXLMI_RET_UNSUPPORTED);
			rc = fmd_switch_rediscover(ctx, sw);
			CHECK(rc == 0 && sw->pbr.incomplete &&
			      sw->pbr.last_error.opcode == 0x5707 &&
			      sw->pbr.last_error.rc == CXLMI_RET_UNSUPPORTED &&
			      !strcmp(sw->pbr.last_error.msg, "Get Table "
				      "Descriptors (5707h, MPSW) not implemented"),
			      "5707h Unsupported: %d, incomplete %d, last error "
			      "of %04xh, \"%s\"", rc, sw->pbr.incomplete,
			      sw->pbr.last_error.opcode, sw->pbr.last_error.msg);
			CHECK(!sw->pbr.targets_valid && !sw->pbr.tables_valid,
			      "5707h Unsupported: targets valid %d, tables "
			      "valid %d", sw->pbr.targets_valid,
			      sw->pbr.tables_valid);
			break;
		case 4:	/* 5707h Busy, and then one descriptor of two */
			answer_link_partners(ep, fail_lp, 3);
			answer_pid_targets(ep, 3, 0, 3);
			answer_rc(ep, 0x5707, CXLMI_RET_BUSY);
			sw->pbr.tables[1].index = 0x4444;
			rc = fmd_switch_rediscover(ctx, sw);
			CHECK(rc == 0 && !sw->pbr.incomplete &&
			      sw->pbr.tables_valid && sw->pbr.ntables == 2 &&
			      sw->pbr.tables[1].index == 0x4444 &&
			      sw->pbr.ntargets == 3,
			      "5707h Busy: %d, incomplete %d, valid %d, %d "
			      "table(s), %d target(s)", rc, sw->pbr.incomplete,
			      sw->pbr.tables_valid, sw->pbr.ntables,
			      sw->pbr.ntargets);
			answer_pbr_ports(ep, fail_ports, 4);
			answer_link_partners(ep, fail_lp, 3);
			answer_pid_targets(ep, 3, 0, 3);
			answer_table_desc(ep, 2, 0, 1);
			answer_table_desc(ep, 2, 1, 0);
			sent = commands_sent(ep);
			rc = fmd_switch_rediscover(ctx, sw);
			CHECK(rc == 0 && sw->pbr.tables_valid &&
			      sw->pbr.ntables == 1 &&
			      commands_sent(ep) - sent == 6,
			      "5707h short: %d, valid %d, %d table(s), %u "
			      "command(s)", rc, sw->pbr.tables_valid,
			      sw->pbr.ntables, commands_sent(ep) - sent);
			break;
		case 5:	/* 5702h Unsupported */
			answer_rc(ep, 0x5702, CXLMI_RET_UNSUPPORTED);
			answer_pid_targets(ep, 3, 0, 3);
			rc = fmd_switch_rediscover(ctx, sw);
			CHECK(rc == 0 && sw->pbr.incomplete &&
			      sw->pbr.last_error.opcode == 0x5702 &&
			      !strcmp(sw->pbr.last_error.msg, "Get PBR Link "
				      "Partner Info (5702h, MPSW) not "
				      "implemented"),
			      "5702h Unsupported: %d, incomplete %d, last error "
			      "of %04xh, \"%s\"", rc, sw->pbr.incomplete,
			      sw->pbr.last_error.opcode, sw->pbr.last_error.msg);
			CHECK(!fail_lp_valid(sw) && !sw->pbr.targets_valid,
			      "5702h Unsupported: link partners %x, targets "
			      "valid %d", fail_lp_valid(sw),
			      sw->pbr.targets_valid);
			/* 5100h, 5101h, 5702h: no 5703h */
			CHECK(commands_sent(ep) - sent == 3 &&
			      last_opcode(ep) == 0x5702,
			      "5702h Unsupported: %u command(s), the last %04xh",
			      commands_sent(ep) - sent, last_opcode(ep));
			break;
		case 6:	/* 5702h Busy: the ports keep what they received */
			answer_rc(ep, 0x5702, CXLMI_RET_BUSY);
			answer_pid_targets(ep, 3, 0, 3);
			answer_table_desc(ep, 2, 0, 2);
			rc = fmd_switch_rediscover(ctx, sw);
			CHECK(rc == 0 && !sw->pbr.incomplete &&
			      fail_lp_valid(sw) == 7 && sw->pbr.ntargets == 3,
			      "5702h Busy: %d, incomplete %d, link partners %x, "
			      "%d target(s)", rc, sw->pbr.incomplete,
			      fail_lp_valid(sw), sw->pbr.ntargets);
			CHECK(commands_sent(ep) - sent == 5,
			      "5702h Busy: %u command(s), not 5",
			      commands_sent(ep) - sent);
			break;
		case 7:	/* 5702h refused for three ports: asked for each */
			answer_rc(ep, 0x5702, CXLMI_RET_INPUT);
			answer_link_partners(ep, fail_lp, 1);
			answer_rc(ep, 0x5702, CXLMI_RET_INPUT);
			answer_link_partners(ep, fail_lp + 2, 1);
			answer_pid_targets(ep, 3, 0, 3);
			answer_table_desc(ep, 2, 0, 2);
			rc = fmd_switch_rediscover(ctx, sw);
			valid = fail_lp_valid(sw);
			CHECK(rc == 0 && !sw->pbr.incomplete && valid == 5,
			      "5702h Invalid Input: %d, incomplete %d, link "
			      "partners %x, not those of ports 4 and 6", rc,
			      sw->pbr.incomplete, valid);
			/* 5100h, 5101h, four 5702h, 5703h, 5707h */
			CHECK(commands_sent(ep) - sent == 8,
			      "5702h Invalid Input: %u command(s), not 8",
			      commands_sent(ep) - sent);
			break;
		case 8:	/* blocks of other ports than asked for, and too few */
			lp[0].port = 5;
			lp[0].far_port = fail_lp[1].far_port;
			lp[1].port = 9;
			answer_link_partners(ep, lp, 2);
			answer_pid_targets(ep, 3, 0, 3);
			answer_table_desc(ep, 2, 0, 2);
			rc = fmd_switch_rediscover(ctx, sw);
			valid = fail_lp_valid(sw);
			CHECK(rc == 0 && !sw->pbr.incomplete && valid == 2,
			      "5702h with other blocks: %d, incomplete %d, "
			      "link partners %x, not that of port 5 alone", rc,
			      sw->pbr.incomplete, valid);
			break;
		}
		fmd_ctx_free(ctx);
	}

	report("PBR switch read: a command that fails for now, is not there, "
	       "or stops short", before);
}

/* the ports of the two switches of test_pbr_port_peer() */
static const uint8_t peer_ports_a[][3] = {
	{ 0, 0x04, 0x00 },
	{ 4, 0x05, 0x06 },
	{ 5, 0x05, 0x06 },
	{ 6, 0x05, 0x06 },
	{ 7, 0x05, 0x06 },
	{ 8, 0x05, 0x06 },
};

static const uint8_t peer_ports_b[][3] = {
	{ 0, 0x04, 0x00 },
	{ 6, 0x05, 0x06 },
	{ 7, 0x05, 0x06 },
	{ 8, 0x05, 0x06 },
};

static struct fmd_port *peer_of(struct fmd_ctx *ctx, struct fmd_switch *sw,
				int port)
{
	struct fmd_port *p = fmd_switch_find_port(sw, port);

	return p ? fmd_port_peer(&ctx->topology, p) : NULL;
}

static bool isl_of(struct fmd_ctx *ctx, struct fmd_switch *sw, int port)
{
	struct fmd_port *p = fmd_switch_find_port(sw, port);

	return p && fmd_port_isl(&ctx->topology, p);
}

/*
 * The far end of a PBR link is found from what the port received: the
 * switch of the topology with that Link Partner ID, and its port of that
 * number. It is an Inter-Switch Link when the far end received this
 * switch's ID and this port's number in turn. A partner that says
 * otherwise makes the link asymmetric: the port has a peer, and no ISL.
 *
 *   A (7f10h, PID 020h)              B (7f11h, PID 021h)
 *   port 4  <->  B port 6            port 6  <->  A port 4
 *   port 5   ->  B port 7            port 7   ->  A port 9, which A has not
 *   port 6   ->  B port 8            port 8   ->  port 6 of a switch unseen
 *   port 7   ->  a GFD, with B's ID
 *   port 8   ->  B port 0, a USP
 */
static void test_pbr_port_peer(void)
{
	static const struct link_partner lp_a[] = {
		{ 4, 6, 0x021, 0, 0x7f11, 0, 0, NULL, NULL },
		{ 5, 7, 0x021, 0, 0x7f11, 0, 0, NULL, NULL },
		{ 6, 8, 0x021, 0, 0x7f11, 0, 0, NULL, NULL },
		{ 7, 6, 0x040, 1, 0x7f11, 0, 0, NULL, NULL },
		{ 8, 0, 0x021, 0, 0x7f11, 0, 0, NULL, NULL },
	};
	static const struct link_partner lp_b[] = {
		{ 6, 4, 0x020, 0, 0x7f10, 0, 0, NULL, NULL },
		{ 7, 9, 0x020, 0, 0x7f10, 0, 0, NULL, NULL },
		{ 8, 6, 0x050, 0, 0x9999, 0, 0, NULL, NULL },
	};
	struct fmd_ctx *ctx = new_pbr_ctx();
	struct cxlmi_endpoint *epa = new_pbr_self(ctx, 0x7f10, 0x020, 0, 0);
	struct cxlmi_endpoint *epb = new_pbr_self(ctx, 0x7f11, 0x021, 0, 0);
	struct fmd_port *a4, *a5, *b6, *b7, *b8, *b0;
	uint8_t id[16], want[16];
	char sw_id[FMD_MAX_ID_LEN];
	struct fmd_switch *a, *b;
	int before = failures, rc;

	answer_pbr_ports(epa, peer_ports_a, 6);
	answer_link_partners(epa, lp_a, 4);
	answer_link_partners(epa, lp_a + 4, 1);
	answer_pid_targets(epa, 0, 0, 0);
	answer_pbr_ports(epb, peer_ports_b, 4);
	answer_link_partners(epb, lp_b, 3);
	answer_pid_targets(epb, 0, 0, 0);

	rc = fmd_discover(ctx);
	CHECK(rc == 2, "fmd_discover: %d", rc);
	device_id(sw_id, sizeof(sw_id), 0x7f10);
	a = fmd_topology_find_switch(&ctx->topology, sw_id);
	device_id(sw_id, sizeof(sw_id), 0x7f11);
	b = fmd_topology_find_switch(&ctx->topology, sw_id);
	CHECK(a && b, "a switch is missing");
	if (!a || !b)
		goto out;
	CHECK(!a->pbr.incomplete && !b->pbr.incomplete &&
	      a->pbr.targets_valid && !a->pbr.ntargets,
	      "incomplete %d and %d, targets valid %d, %d", a->pbr.incomplete,
	      b->pbr.incomplete, a->pbr.targets_valid, a->pbr.ntargets);

	/* what each sends as its Link Partner ID */
	fmd_switch_link_id(a, id);
	link_partner_id(want, 0x7f10);
	CHECK(!memcmp(id, want, 16), "the Link Partner ID of a switch is not "
	      "the first 16 bytes of its Identify");

	a4 = fmd_switch_find_port(a, 4);
	a5 = fmd_switch_find_port(a, 5);
	b0 = fmd_switch_find_port(b, 0);
	b6 = fmd_switch_find_port(b, 6);
	b7 = fmd_switch_find_port(b, 7);
	b8 = fmd_switch_find_port(b, 8);
	CHECK(a4 && a5 && b0 && b6 && b7 && b8, "a port is missing");
	if (!a4 || !a5 || !b0 || !b6 || !b7 || !b8)
		goto out;

	/* both ends agree */
	CHECK(peer_of(ctx, a, 4) == b6 && peer_of(ctx, b, 6) == a4,
	      "the peers of A port 4 and B port 6 are not each other");
	CHECK(isl_of(ctx, a, 4) && isl_of(ctx, b, 6),
	      "A port 4 - B port 6 is no ISL: %d, %d", isl_of(ctx, a, 4),
	      isl_of(ctx, b, 6));

	/* the far end names this switch, and another port of it */
	CHECK(peer_of(ctx, a, 5) == b7 && !isl_of(ctx, a, 5),
	      "A port 5: peer B port 7 %d, ISL %d", peer_of(ctx, a, 5) == b7,
	      isl_of(ctx, a, 5));
	CHECK(!peer_of(ctx, b, 7) && !isl_of(ctx, b, 7),
	      "B port 7 has a peer, a port A has not: ISL %d",
	      isl_of(ctx, b, 7));

	/* the far end names another switch, one that is not known */
	CHECK(peer_of(ctx, a, 6) == b8 && !isl_of(ctx, a, 6),
	      "A port 6: peer B port 8 %d, ISL %d", peer_of(ctx, a, 6) == b8,
	      isl_of(ctx, a, 6));
	CHECK(!peer_of(ctx, b, 8) && !isl_of(ctx, b, 8),
	      "B port 8 has a peer on a switch that is not known");

	/* a GFD is no switch, whatever ID it sends */
	CHECK(!peer_of(ctx, a, 7) && !isl_of(ctx, a, 7),
	      "a GFD on A port 7 is the peer of it");

	/* the far end has received nothing */
	CHECK(peer_of(ctx, a, 8) == b0 && !isl_of(ctx, a, 8),
	      "A port 8: peer B port 0 %d, ISL %d", peer_of(ctx, a, 8) == b0,
	      isl_of(ctx, a, 8));
	/* nor has a port that is no end of a PBR link a peer */
	CHECK(!peer_of(ctx, b, 0) && !isl_of(ctx, b, 0),
	      "a USP has a peer");

	/* the same port number at the far end is not enough */
	b6->lp.far_port = 5;
	CHECK(peer_of(ctx, a, 4) == b6 && !isl_of(ctx, a, 4) &&
	      peer_of(ctx, b, 6) == a5,
	      "B port 6 names A port 5: A port 4 an ISL %d",
	      isl_of(ctx, a, 4));
	b6->lp.far_port = 4;

	/*
	 * What a port received from the far end is not the PID of the far
	 * switch in use elsewhere: neither switch is in conflict, though
	 * ports of each received the PID of the other
	 */
	CHECK(!a->pbr.pid_conflict && !b->pbr.pid_conflict,
	      "PID conflict: %d and %d", a->pbr.pid_conflict,
	      b->pbr.pid_conflict);

	/* a Device Serial Number of 0 names no switch */
	b->identify.serial_num = 0;
	memset(a4->lp.id + 8, 0, 8);
	CHECK(!peer_of(ctx, a, 4) && !isl_of(ctx, a, 4) && !isl_of(ctx, b, 6),
	      "a Link Partner ID with the serial number 0 names a switch");
	b->identify.serial_num = 0x7f11;
	link_partner_id(a4->lp.id, 0x7f11);

	/* a switch that goes leaves no peer behind */
	fmd_topology_remove(&ctx->topology, &b->base);
	CHECK(!peer_of(ctx, a, 4) && !peer_of(ctx, a, 5) && !isl_of(ctx, a, 4),
	      "a port has a peer on a switch that is gone");
out:
	fmd_ctx_free(ctx);
	report("PBR links: the peer of a port, and the ISL both ends agree on",
	       before);
}

/* @key of @obj as compact JSON with sorted keys; NULL if it has none */
static char *member_text(const json_t *obj, const char *key)
{
	json_t *v = json_object_get(obj, key);

	return v ? json_dumps(v, JSON_COMPACT | JSON_SORT_KEYS | JSON_ENCODE_ANY) :
		   NULL;
}

/* that @key of @obj is @want, or is not there if @want is NULL */
static void check_member(const char *what, const json_t *obj, const char *key,
			 const char *want)
{
	char *text = member_text(obj, key);

	CHECK(want ? text && !strcmp(text, want) : !text,
	      "%s: %s\n  is   %s\n  want %s", what, key, text ?: "not there",
	      want ?: "not there");
	free(text);
}

/* the Port of port @num of @sw, as it is served */
static json_t *served_port(struct fmd_ctx *ctx, struct fmd_switch *sw, int num)
{
	struct fmd_port *p = fmd_switch_find_port(sw, num);

	return p ? fmd_redfish_port(ctx, "CXL", sw->base.id, p->base.id) : NULL;
}

/*
 * What a PBR switch of this FM was read is served: what a port received
 * from the far end of its PBR link (5702h, Table 7-119) as the Port's
 * LinkPartnerReceived, the switch and the port at the far end as its
 * Links, what the far end received from this port as LinkPartnerTransmit
 * when both ends agree, and the PID targets (5703h, Table 7-122) as
 * CXL.PIDTargetList of the Switch and, those of a port that have a PID, as
 * Oem.Cxl.PBR.PIDs of the Port. A PID of FFFh a port received is null,
 * as is an FM UUID of zeros, "not been initialized" (Section 7.7.11.5.1);
 * a target with no PID has 4095, PID being no nullable property.
 *
 *   A (7f20h, PID 020h)              B (7f21h, PID 021h)
 *   port 4  <->  B port 6            port 6  <->  A port 4
 *   port 5   ->  B port 7            port 7   ->  A port 9, which A has not
 *   port 6   ->  a GFD
 *   port 7   ->  a Device Type that is reserved
 *   port 8       has received nothing
 */
static void test_pbr_redfish_links(void)
{
#define OUR_UUID "\"4f1d0b52-8c1e-4a7b-9d35-6e0211c85a90\""
#define OTHER_UUID "\"4f1d0b52-8c1e-4a7b-9d35-6e0211c85a91\""
/* Vendor ID 8086h, Device ID 0d93h, zeros, then the serial number */
#define ID_A "\"8680930d00000000207f000000000000\""
#define ID_B "\"8680930d00000000217f000000000000\""
#define OEM(pbr) "{\"Cxl\":{\"@odata.type\":\"#Cxl.v1_0_0.Port\",\"PBR\":" pbr "}}"
	static const uint8_t ports_a[][3] = {
		{ 0, 0x04, 0x00 },
		{ 4, 0x05, 0x06 },
		{ 5, 0x05, 0x06 },
		{ 6, 0x05, 0x06 },
		{ 7, 0x05, 0x06 },
		{ 8, 0x05, 0x06 },
	};
	static const uint8_t ports_b[][3] = {
		{ 0, 0x04, 0x00 },
		{ 6, 0x05, 0x06 },
		{ 7, 0x05, 0x06 },
	};
	static const struct link_partner lp_a[] = {
		{ 4, 6, 0x021, 0, 0x7f21, 0, 0, pbr_our_uuid, pbr_other_uuid },
		{ 5, 7, 0xfff, 0, 0x7f21, 0, 0, NULL, NULL },
		{ 6, 3, 0x040, 1, 0x9990, 0, 0, pbr_other_uuid, NULL },
		{ 7, 1, 0x041, 0xf, 0x9991, 0, 0, NULL, NULL },
	};
	static const struct link_partner lp_b[] = {
		{ 6, 4, 0x020, 0, 0x7f20, 0, 0, pbr_our_uuid, NULL },
		{ 7, 9, 0x020, 0, 0x7f20, 0, 0, NULL, NULL },
	};
	static const char a4_rx[] = "{\"DeviceType\":\"Switch\","
		"\"LinkPartnerId\":" ID_B ",\"PBRId\":33,\"PortId\":\"6\","
		"\"PrimaryFMId\":" OUR_UUID ",\"SecondaryFMId\":" OTHER_UUID "}";
	static const char b6_rx[] = "{\"DeviceType\":\"Switch\","
		"\"LinkPartnerId\":" ID_A ",\"PBRId\":32,\"PortId\":\"4\","
		"\"PrimaryFMId\":" OUR_UUID ",\"SecondaryFMId\":null}";
	struct fmd_ctx *ctx = new_pbr_ctx();
	struct cxlmi_endpoint *epa = new_pbr_self(ctx, 0x7f20, 0x020, 0, 0);
	struct cxlmi_endpoint *epb = new_pbr_self(ctx, 0x7f21, 0x021, 0, 0);
	char ida[FMD_MAX_ID_LEN], idb[FMD_MAX_ID_LEN], want[512];
	struct fmd_port *a4, *b6, *b7;
	struct fmd_switch *a, *b;
	int before = failures, rc;
	json_t *j;

	answer_pbr_ports(epa, ports_a, 6);
	answer_link_partners(epa, lp_a, 4);
	/* port 8, asked for alone: it has no link partner */
	answer_rc(epa, 0x5702, CXLMI_RET_INPUT);
	answer_pid_targets(epa, 6, 0, 6);
	answer_pbr_ports(epb, ports_b, 3);
	answer_link_partners(epb, lp_b, 2);
	answer_pid_targets(epb, 0, 0, 0);

	rc = fmd_discover(ctx);
	CHECK(rc == 2, "fmd_discover: %d", rc);
	device_id(ida, sizeof(ida), 0x7f20);
	device_id(idb, sizeof(idb), 0x7f21);
	a = fmd_topology_find_switch(&ctx->topology, ida);
	b = fmd_topology_find_switch(&ctx->topology, idb);
	CHECK(a && b, "a switch is missing");
	if (!a || !b)
		goto out;
	a4 = fmd_switch_find_port(a, 4);
	b6 = fmd_switch_find_port(b, 6);
	b7 = fmd_switch_find_port(b, 7);
	CHECK(a4 && b6 && b7 && !a->pbr.incomplete && !b->pbr.incomplete &&
	      a->pbr.ntargets == 6, "a port is missing, or a switch not read: "
	      "incomplete %d and %d, %d target(s)", a->pbr.incomplete,
	      b->pbr.incomplete, a->pbr.ntargets);
	if (!a4 || !b6 || !b7 || a->pbr.ntargets != 6)
		goto out;

	/*
	 * The targets, field for field: a VCS ID only of a Host Edge Port
	 * ("Valid only when Target Type is 1"), and 4095 for the target
	 * with no PID, "FFFh if unassigned"
	 */
	j = fmd_redfish_switch(ctx, "CXL", ida);
	check_member("switch A", json_object_get(j, "CXL"), "PIDTargetList",
		"[{\"InstanceID\":0,\"PID\":256,\"PortID\":128,"
		"\"TargetID\":2560,\"TargetType\":\"FabricPort\"},"
		"{\"InstanceID\":1,\"PID\":257,\"PortID\":129,"
		"\"TargetID\":2561,\"TargetType\":\"HostEdgePort\",\"VcsID\":1},"
		"{\"InstanceID\":2,\"PID\":258,\"PortID\":130,"
		"\"TargetID\":2562,\"TargetType\":\"DownstreamEdgePort\"},"
		"{\"InstanceID\":3,\"PID\":259,\"PortID\":131,"
		"\"TargetID\":2563,\"TargetType\":\"FabricPort\"},"
		"{\"InstanceID\":0,\"PID\":260,\"PortID\":132,"
		"\"TargetID\":2564,\"TargetType\":\"HostEdgePort\",\"VcsID\":4},"
		"{\"InstanceID\":1,\"PID\":4095,\"PortID\":133,"
		"\"TargetID\":2565,\"TargetType\":\"DownstreamEdgePort\"}]");
	json_decref(j);
	/* a switch with no target has an empty list */
	j = fmd_redfish_switch(ctx, "CXL", idb);
	check_member("switch B", json_object_get(j, "CXL"), "PIDTargetList",
		     "[]");
	json_decref(j);

	/* both ends agree: each has the other, and sends what it received */
	j = served_port(ctx, a, 4);
	check_member("A port 4", j, "LinkPartnerReceived", a4_rx);
	check_member("A port 4", j, "LinkPartnerTransmit", b6_rx);
	snprintf(want, sizeof(want), "{\"ConnectedSwitchPorts\":[{\"@odata.id\":"
		 "\"/redfish/v1/Fabrics/CXL/Switches/%s/Ports/%s\"}],"
		 "\"ConnectedSwitches\":[{\"@odata.id\":"
		 "\"/redfish/v1/Fabrics/CXL/Switches/%s\"}]}", idb,
		 b6->base.id, idb);
	check_member("A port 4", j, "Links", want);
	/* none of its targets is a target of this port yet */
	check_member("A port 4", j, "Oem",
		     OEM("{\"Asymmetric\":false,\"PIDs\":[]}"));
	json_decref(j);
	j = served_port(ctx, b, 6);
	check_member("B port 6", j, "LinkPartnerReceived", b6_rx);
	check_member("B port 6", j, "LinkPartnerTransmit", a4_rx);
	snprintf(want, sizeof(want), "{\"ConnectedSwitchPorts\":[{\"@odata.id\":"
		 "\"/redfish/v1/Fabrics/CXL/Switches/%s/Ports/%s\"}],"
		 "\"ConnectedSwitches\":[{\"@odata.id\":"
		 "\"/redfish/v1/Fabrics/CXL/Switches/%s\"}]}", ida,
		 a4->base.id, ida);
	check_member("B port 6", j, "Links", want);
	check_member("B port 6", j, "Oem",
		     OEM("{\"Asymmetric\":false,\"PIDs\":[]}"));
	json_decref(j);

	/*
	 * The far end names another port: it is linked to, as what this
	 * port received says, and nothing says what this port sends. The
	 * PID it received is FFFh, "un-initialized", and the UUIDs zeros.
	 */
	j = served_port(ctx, a, 5);
	check_member("A port 5", j, "LinkPartnerReceived",
		"{\"DeviceType\":\"Switch\",\"LinkPartnerId\":" ID_B ","
		"\"PBRId\":null,\"PortId\":\"7\",\"PrimaryFMId\":null,"
		"\"SecondaryFMId\":null}");
	check_member("A port 5", j, "LinkPartnerTransmit", NULL);
	snprintf(want, sizeof(want), "{\"ConnectedSwitchPorts\":[{\"@odata.id\":"
		 "\"/redfish/v1/Fabrics/CXL/Switches/%s/Ports/%s\"}],"
		 "\"ConnectedSwitches\":[{\"@odata.id\":"
		 "\"/redfish/v1/Fabrics/CXL/Switches/%s\"}]}", idb,
		 b7->base.id, idb);
	check_member("A port 5", j, "Links", want);
	check_member("A port 5", j, "Oem",
		     OEM("{\"Asymmetric\":true,\"PIDs\":[]}"));
	json_decref(j);
	/* and B port 7 names a port A has not: it is linked to nothing */
	j = served_port(ctx, b, 7);
	check_member("B port 7", j, "LinkPartnerReceived",
		"{\"DeviceType\":\"Switch\",\"LinkPartnerId\":" ID_A ","
		"\"PBRId\":32,\"PortId\":\"9\",\"PrimaryFMId\":null,"
		"\"SecondaryFMId\":null}");
	check_member("B port 7", j, "LinkPartnerTransmit", NULL);
	check_member("B port 7", j, "Links", NULL);
	check_member("B port 7", j, "Oem",
		     OEM("{\"Asymmetric\":false,\"PIDs\":[]}"));
	json_decref(j);

	/* a GFD is an Endpoint, and no switch to link to */
	j = served_port(ctx, a, 6);
	check_member("A port 6", j, "LinkPartnerReceived",
		"{\"DeviceType\":\"Endpoint\","
		"\"LinkPartnerId\":\"8680930d000000009099000000000000\","
		"\"PBRId\":64,\"PortId\":\"3\",\"PrimaryFMId\":" OTHER_UUID ","
		"\"SecondaryFMId\":null}");
	check_member("A port 6", j, "LinkPartnerTransmit", NULL);
	check_member("A port 6", j, "Links", NULL);
	json_decref(j);

	/* a Device Type that is reserved is not one of DeviceType */
	j = served_port(ctx, a, 7);
	check_member("A port 7", j, "LinkPartnerReceived",
		"{\"LinkPartnerId\":\"8680930d000000009199000000000000\","
		"\"PBRId\":65,\"PortId\":\"1\",\"PrimaryFMId\":null,"
		"\"SecondaryFMId\":null}");
	json_decref(j);

	/* a port that received nothing, and one that is no end of a PBR link */
	j = served_port(ctx, a, 8);
	check_member("A port 8", j, "LinkPartnerReceived", NULL);
	check_member("A port 8", j, "LinkPartnerTransmit", NULL);
	check_member("A port 8", j, "Links", NULL);
	check_member("A port 8", j, "Oem", OEM("{\"PIDs\":[]}"));
	json_decref(j);
	j = served_port(ctx, a, 0);
	check_member("A port 0", j, "LinkPartnerReceived", NULL);
	check_member("A port 0", j, "Links", NULL);
	check_member("A port 0", j, "Oem", OEM("{\"PIDs\":[]}"));
	json_decref(j);

	/*
	 * The PIDs of a port are those of its targets that have one: two of
	 * a Host Edge Port, one of a Fabric Port, and for a Target Type
	 * that is reserved the PID without a type
	 */
	a->pbr.targets[0].port = 4;
	a->pbr.targets[1].port = 0;
	a->pbr.targets[2].port = 4;
	a->pbr.targets[2].type = 5;
	a->pbr.targets[4].port = 0;
	a->pbr.targets[5].port = 4;	/* the one with no PID */
	j = served_port(ctx, a, 4);
	check_member("A port 4, with targets", j, "Oem",
		OEM("{\"Asymmetric\":false,\"PIDs\":["
		    "{\"InstanceID\":0,\"PID\":256,\"TargetType\":\"FabricPort\"},"
		    "{\"InstanceID\":2,\"PID\":258}]}"));
	json_decref(j);
	j = served_port(ctx, a, 0);
	check_member("A port 0, with targets", j, "Oem",
		OEM("{\"PIDs\":["
		    "{\"InstanceID\":1,\"PID\":257,\"TargetType\":\"HostEdgePort\"},"
		    "{\"InstanceID\":0,\"PID\":260,\"TargetType\":\"HostEdgePort\"}]}"));
	json_decref(j);
	j = fmd_redfish_switch(ctx, "CXL", ida);
	snprintf(want, sizeof(want), "%s",
		 "{\"InstanceID\":2,\"PID\":258,\"PortID\":4,\"TargetID\":2562}");
	{
		json_t *list = json_object_get(json_object_get(j, "CXL"),
					       "PIDTargetList");
		char *text = json_array_get(list, 2) ?
			json_dumps(json_array_get(list, 2),
				   JSON_COMPACT | JSON_SORT_KEYS) : NULL;

		CHECK(text && !strcmp(text, want), "a target of a reserved "
		      "type: %s, want %s", text ?: "not there", want);
		free(text);
	}
	json_decref(j);

	/* targets that were not read are not an empty list */
	b->pbr.targets_valid = false;
	j = fmd_redfish_switch(ctx, "CXL", idb);
	check_member("switch B, targets not read", json_object_get(j, "CXL"),
		     "PIDTargetList", NULL);
	json_decref(j);
	j = served_port(ctx, b, 6);
	check_member("B port 6, targets not read", j, "Oem",
		     OEM("{\"Asymmetric\":false}"));
	json_decref(j);
	j = served_port(ctx, b, 0);
	check_member("B port 0, targets not read", j, "Oem", NULL);
	json_decref(j);

	/*
	 * What a port received stays what it "received from the latest"
	 * VDM when its link is down: it is connected to nothing then
	 */
	a4->link_status = FMD_LINK_DOWN;
	j = served_port(ctx, a, 4);
	check_member("A port 4, link down", j, "LinkPartnerReceived", a4_rx);
	check_member("A port 4, link down", j, "LinkPartnerTransmit", NULL);
	check_member("A port 4, link down", j, "Links", NULL);
	json_decref(j);
	a4->link_status = FMD_LINK_UP;

	/* a switch that goes leaves no link behind */
	fmd_topology_remove(&ctx->topology, &b->base);
	j = served_port(ctx, a, 4);
	check_member("A port 4, B gone", j, "LinkPartnerReceived", a4_rx);
	check_member("A port 4, B gone", j, "LinkPartnerTransmit", NULL);
	check_member("A port 4, B gone", j, "Links", NULL);
	json_decref(j);
out:
	fmd_ctx_free(ctx);
	report("PBR Redfish: link partners, connected switch ports and PID "
	       "targets", before);
#undef OEM
#undef ID_B
#undef ID_A
#undef OTHER_UUID
#undef OUR_UUID
}

/*
 * The PIDs of what is read are in use: of every PID target, and what every
 * port received from its link partner. What a port received from a switch
 * is not in use elsewhere than at that switch.
 */
static void test_pbr_pid_map_read(void)
{
	struct fmd_ctx *ctx = new_pbr_ctx();
	struct fmd_switch *a, *b;
	struct fmd_port *pa, *pg;
	struct fmd_pid_map map;
	int before = failures, n;

	a = pid_switch(ctx, "sw_a", FMD_PBR_SELF, 0x020, 0x001, 0xfff);
	b = pid_switch(ctx, "sw_b", FMD_PBR_UNOWNED, 0x021, 0xfff, 0xfff);
	a->identify.serial_num = 0x7f30;
	b->identify.serial_num = 0x7f31;
	pa = fmd_port_create("sw_a_dsp4", 4);
	pg = fmd_port_create("sw_a_dsp5", 5);
	if (!pa || !pg) {
		printf("FAIL  cannot create a port\n");
		exit(1);
	}
	pa->state = pg->state = FMD_PORT_FABRIC;
	fmd_topology_add(&ctx->topology, &pa->base, &a->base);
	fmd_topology_add(&ctx->topology, &pg->base, &a->base);
	/* from B: the PID 021h, which is B's own */
	pa->lp.valid = true;
	pa->lp.pid = 0x021;
	fmd_switch_link_id(b, pa->lp.id);
	/* from a GFD */
	pg->lp.valid = true;
	pg->lp.pid = 0x060;
	pg->lp.dev_type = FMD_LINK_PARTNER_GFD;
	pg->lp.id[0] = 1;

	a->pbr.targets = calloc(3, sizeof(*a->pbr.targets));
	if (!a->pbr.targets) {
		printf("FAIL  out of memory\n");
		exit(1);
	}
	a->pbr.ntargets = 3;
	a->pbr.targets_valid = true;
	a->pbr.targets[0].pid = 0x070;
	a->pbr.targets[1].pid = FMD_PID_NONE;
	a->pbr.targets[2].pid = 0x071;

	fmd_pbr_pid_map(ctx, &map, NULL);
	CHECK(fmd_pid_used(&map, 0x070) && fmd_pid_used(&map, 0x071),
	      "the PID of a PID target is free");
	CHECK(fmd_pid_used(&map, 0x060), "the PID a port received is free");
	/* FFFh, 001h, 020h, 021h, 060h, 070h, 071h */
	CHECK(pid_map_count(&map) == 7, "%d PIDs in use, not 7",
	      pid_map_count(&map));

	/* elsewhere than at B: not what A's port received from B */
	fmd_pbr_pid_map(ctx, &map, b);
	CHECK(!fmd_pid_used(&map, 0x021) && fmd_pid_used(&map, 0x060) &&
	      fmd_pid_used(&map, 0x070),
	      "but B: its PID, which a port of A received from it, %d",
	      fmd_pid_used(&map, 0x021));
	n = fmd_pbr_pid_conflicts(ctx);
	CHECK(n == 0 && !b->pbr.pid_conflict, "%d switch(es) in conflict", n);

	/* a GFD that says it has the PID of B does make it in use twice */
	pg->lp.pid = 0x021;
	n = fmd_pbr_pid_conflicts(ctx);
	CHECK(n == 1 && b->pbr.pid_conflict && !a->pbr.pid_conflict,
	      "a GFD with the PID of a switch: %d in conflict, B %d", n,
	      b->pbr.pid_conflict);
	pg->lp.pid = 0x060;
	/* and so does a PID target with the PID of its own switch */
	a->pbr.targets[2].pid = 0x020;
	n = fmd_pbr_pid_conflicts(ctx);
	CHECK(n == 1 && a->pbr.pid_conflict && !b->pbr.pid_conflict,
	      "a PID target with the PID of its switch: %d in conflict, A %d",
	      n, a->pbr.pid_conflict);
	/* what is not valid is not looked at */
	pg->lp.valid = false;
	a->pbr.targets_valid = false;
	fmd_pbr_pid_map(ctx, &map, NULL);
	CHECK(!fmd_pid_used(&map, 0x060) && !fmd_pid_used(&map, 0x070),
	      "a PID of what is not valid is in use");

	fmd_ctx_free(ctx);
	report("PID map: the PIDs of PID targets and of link partners", before);
}

struct ds_es_count {
	const struct fmd_switch *sw;
	int on_vcs[3];
	const struct fmd_host *host[3];
};

static int count_ds_es_conn(const struct fmd_conn_view *v, void *arg)
{
	struct ds_es_count *c = arg;

	if (v->sw == c->sw && v->key.vcs_id < 3) {
		c->on_vcs[v->key.vcs_id]++;
		c->host[v->key.vcs_id] = v->host;
	}
	return 0;
}

/* the hosts on a VCS of switch @id, and the last of them in @last */
static int hosts_on_switch(struct fmd_ctx *ctx, const char *id,
			   const struct fmd_host **last)
{
	struct fmd_component *comp;
	int n = 0;

	fmd_for_each_type(&ctx->topology, comp, FMD_COMPONENT_HOST) {
		const struct fmd_host *host = fmd_to_host(comp);

		if (host->direct_attached || strcmp(host->switch_id, id))
			continue;
		n++;
		if (last)
			*last = host;
	}
	return n;
}

/*
 * A Downstream ES VCS makes no host. The USP ID of a VCS is the "Physical
 * Port ID of the current VCS's Upstream Port, or the current VCS's fabric
 * physical Port ID of a Downstream ES VCS. Valid only when the VCS is
 * enabled" (Table 7-34): a VCS that is enabled and whose USP ID names a
 * Fabric Port (Current Port Configuration State 5h, Table 7-20) is one.
 * No root port is above it on this switch: "the remote switch presents a
 * VCS that is connected to one of the Host ES vPPBs" (Section 7.7.6.1).
 *
 *   port 0  USP of VCS 0             port 4  Fabric Port, the USP ID of
 *   port 1  DSP, bound to VCS 0              VCS 1 and of VCS 2, which is
 *   port 2  DSP, bound to VCS 1              not enabled
 */
static void test_pbr_ds_es_host(void)
{
	static const uint8_t ports[][3] = {
		{ 0, 0x04, 0x00 },	/* USP */
		{ 1, 0x03, 0x00 },	/* DSPs, nothing attached */
		{ 2, 0x03, 0x00 },
		{ 4, 0x05, 0x06 },	/* Fabric Port */
	};
	static const struct link_partner lp[] = {
		{ 4, 6, 0x031, 0, 0x9002, 0x01, 0x00, pbr_our_uuid, NULL },
	};
	static const uint8_t port1[3] = { 0x02, 1, 0xff };
	uint8_t id[0x49] = { 0 }, pl[4 + 4 * 16] = { 0 };
	struct fmd_ctx *ctx = new_pbr_ctx();
	struct cxlmi_endpoint *ep = new_pbr_self(ctx, 0x7f60, 0x020, 0, 0);
	const struct fmd_host *host = NULL;
	struct ds_es_count conns = { 0 };
	char sw_id[FMD_MAX_ID_LEN], host_id[FMD_MAX_ID_LEN + 16];
	int before = failures, rc, n;
	struct fmd_switch *sw;
	struct fmd_port *port;

	/* Identify Switch Device (5100h), Table 7-18 */
	id[0x02] = 4;				/* Number of Physical Ports */
	id[0x03] = 3;				/* Number of VCSs */
	id[0x04] = 0x17;			/* Active Port Bitmask */
	id[0x24] = 0x07;			/* Active VCS Bitmask */
	put16(id + 0x44, 9);			/* Total Number of vPPBs */
	put16(id + 0x46, 5);			/* Number of Bound vPPBs */
	answer(ep, 0x5100, id, sizeof(id));
	/* Get Physical Port State (5101h), Table 7-20 */
	pl[0] = 4;				/* Number of Ports */
	for (int i = 0; i < 4; i++)
		port_block(pl + 4 + i * 16, ports[i][0], ports[i][1], 0,
			   ports[i][2], 0x04, 0x0004);
	answer(ep, 0x5101, pl, sizeof(pl));
	answer_link_partners(ep, lp, 1);
	answer_pid_targets(ep, 0, 0, 0);
	answer_vcs(ep, 0, 0, port1, unbound);
	answer_vcs(ep, 1, 4, port2, unbound);
	answer_vcs_state(ep, 2, 0x00, 4, unbound, unbound);

	rc = fmd_discover(ctx);
	CHECK(rc == 1, "fmd_discover: %d", rc);
	device_id(sw_id, sizeof(sw_id), 0x7f60);
	sw = fmd_topology_find_switch(&ctx->topology, sw_id);
	CHECK(sw && sw->pbr.owner == FMD_PBR_SELF && !sw->pbr.incomplete &&
	      sw->num_vcs == 3, "no switch, or not read: %d VCS(s)",
	      sw ? sw->num_vcs : -1);
	if (!sw || sw->num_vcs != 3)
		goto out;
	port = fmd_switch_find_port(sw, 4);
	CHECK(port && port->state == FMD_PORT_FABRIC &&
	      sw->vcs[1].upstream_port_id == 4 && sw->vcs[1].state == 0x01 &&
	      sw->vcs[2].upstream_port_id == 4 && sw->vcs[2].state == 0x00,
	      "port 4 is no Fabric Port, or it is not the USP ID of VCS 1 "
	      "and of VCS 2");

	/* which of them is a Downstream ES VCS */
	CHECK(!fmd_vcs_ds_es(sw, &sw->vcs[0]),
	      "VCS 0, whose USP ID is a USP, is a Downstream ES VCS");
	CHECK(fmd_vcs_ds_es(sw, &sw->vcs[1]),
	      "VCS 1, whose USP ID is a Fabric Port, is no Downstream ES VCS");
	CHECK(!fmd_vcs_ds_es(sw, &sw->vcs[2]),
	      "VCS 2, not enabled, is a Downstream ES VCS: its USP ID is "
	      "not valid");

	/* one host, that of VCS 0 */
	n = hosts_on_switch(ctx, sw_id, &host);
	CHECK(n == 1, "%d host(s) on the switch, not 1", n);
	snprintf(host_id, sizeof(host_id), "%s_host0", sw_id);
	CHECK(host && host->vcs_id == 0 && !strcmp(host->base.id, host_id),
	      "the host is %s on VCS %d, not %s", host ? host->base.id : "none",
	      host ? host->vcs_id : -1, host_id);
	snprintf(host_id, sizeof(host_id), "%s_host1", sw_id);
	CHECK(!fmd_topology_find_host(&ctx->topology, host_id),
	      "the Downstream ES VCS has the host %s", host_id);
	CHECK(!fmd_topology_find_host(&ctx->topology, "local"),
	      "a local host, with a host on a VCS");
	CHECK(fmd_vcs_host(ctx, sw, &sw->vcs[0]) == host && host,
	      "fmd_vcs_host() of VCS 0 is not its host");
	CHECK(!fmd_vcs_host(ctx, sw, &sw->vcs[1]),
	      "fmd_vcs_host() gives the Downstream ES VCS a host");
	CHECK(!fmd_vcs_host(ctx, sw, &sw->vcs[2]),
	      "fmd_vcs_host() gives a VCS that is not enabled a host");

	/* and so the vPPB bound in VCS 1 is no Connection: it has no initiator */
	conns.sw = sw;
	fmd_conn_for_each(ctx, count_ds_es_conn, &conns);
	CHECK(conns.on_vcs[0] == 1 && conns.host[0] == host,
	      "%d Connection(s) on VCS 0, not 1 of its host", conns.on_vcs[0]);
	CHECK(conns.on_vcs[1] == 0, "%d Connection(s) on the Downstream ES VCS",
	      conns.on_vcs[1]);
out:
	fmd_ctx_free(ctx);
	report("PBR: a Downstream ES VCS makes no host", before);
}

/*
 * The same of a mock topology: a VCS whose upstream_port_id is a Fabric
 * Port makes no host, a host of "hosts" that is put on it is refused, and
 * fmd_vcs_host() gives it none either way.
 */
static void test_mock_ds_es_host(void)
{
	static const char head[] =
		"{\"fm\": {\"uuid\": \"6c1f0a4e-93d2-4b7a-8e15-2f6d0c9b7a31\","
		" \"pid\": \"0x001\", \"switch\": \"sw_a\"},"
		" \"switches\": ["
		"{\"id\": \"sw_a\", \"vendor_id\": \"0x8086\","
		" \"device_id\": \"0x0d93\", \"serial_number\": \"0x7f20\","
		" \"pbr\": {\"owner\": \"self\", \"pid\": \"0x010\"}, \"ports\": ["
		"{\"port_number\": 0, \"type\": \"upstream\", \"link_status\": \"up\"},"
		"{\"port_number\": 2, \"type\": \"downstream\"},"
		"{\"port_number\": 4, \"type\": \"fabric\", \"link_status\": \"up\"}],"
		" \"vcs\": ["
		"{\"vcs_id\": 0, \"upstream_port_id\": 0, \"vppbs\": ["
		"{\"vppb_id\": 0, \"binding_status\": \"bound_physical_port\","
		" \"bound_port_id\": 0}]},"
		"{\"vcs_id\": 1, \"upstream_port_id\": 4, \"vppbs\": ["
		"{\"vppb_id\": 0, \"binding_status\": \"unbound\"},"
		"{\"vppb_id\": 1, \"binding_status\": \"bound_physical_port\","
		" \"bound_port_id\": 2}]},"
		"{\"vcs_id\": 2, \"state\": 0, \"upstream_port_id\": 4,"
		" \"vppbs\": [{\"vppb_id\": 0, \"binding_status\": \"unbound\"}]}"
		"]}]";
	static const char listed[] =
		", \"hosts\": [{\"id\": \"far_host\", \"switch\": \"sw_a\","
		" \"vcs_id\": 1, \"usp_port_id\": 4}]";
	int before = failures;

	for (int mode = 0; mode < 2; mode++) {
		char path[] = "/tmp/cxl-fmd-mock-XXXXXX", log[4096], text[2048];
		struct fmd_ctx *ctx = new_ctx();
		const struct fmd_host *host = NULL;
		int invalid, fd = mkstemp(path), rc, n;
		struct fmd_switch *sw;

		n = snprintf(text, sizeof(text), "%s%s}", head, mode ? listed : "");
		if (fd < 0 || write(fd, text, n) != n) {
			printf("FAIL  cannot write a mock topology\n");
			exit(1);
		}
		close(fd);
		ctx->config.mock_topology_path = strdup(path);
		rc = ctx->config.mock_topology_path ? fmd_mock_load(ctx, path) : -1;
		unlink(path);
		CHECK(rc == 0, "mode %d: the topology is not loaded: %d", mode, rc);
		sw = fmd_topology_find_switch(&ctx->topology, "sw_a");
		if (rc || !sw || sw->num_vcs != 3) {
			CHECK(false, "mode %d: no switch with 3 VCSs", mode);
			fmd_ctx_free(ctx);
			continue;
		}
		CHECK(!fmd_vcs_ds_es(sw, &sw->vcs[0]) &&
		      fmd_vcs_ds_es(sw, &sw->vcs[1]) &&
		      !fmd_vcs_ds_es(sw, &sw->vcs[2]),
		      "mode %d: Downstream ES VCS: %d, %d and %d, not 0, 1, 0",
		      mode, fmd_vcs_ds_es(sw, &sw->vcs[0]),
		      fmd_vcs_ds_es(sw, &sw->vcs[1]),
		      fmd_vcs_ds_es(sw, &sw->vcs[2]));
		CHECK(!fmd_topology_find_host(&ctx->topology, "sw_a_host1") &&
		      !fmd_topology_find_host(&ctx->topology, "sw_a_host2"),
		      "mode %d: a host is made for a VCS that has none", mode);
		n = hosts_on_switch(ctx, "sw_a", &host);
		CHECK(n == 1 + mode, "mode %d: %d host(s) on the switch", mode, n);
		host = fmd_topology_find_host(&ctx->topology, "sw_a_host0");
		CHECK(host && fmd_vcs_host(ctx, sw, &sw->vcs[0]) == host,
		      "mode %d: fmd_vcs_host() of VCS 0 is not sw_a_host0", mode);
		CHECK(!fmd_vcs_host(ctx, sw, &sw->vcs[1]),
		      "mode %d: fmd_vcs_host() gives the Downstream ES VCS "
		      "a host", mode);

		invalid = validate_logged(ctx, log, sizeof(log));
		if (mode)
			CHECK(invalid == 1 && strstr(log, "far_host") &&
			      strstr(log, "Downstream ES VCS"),
			      "a host on a Downstream ES VCS: %d violation(s): %s",
			      invalid, log);
		else
			CHECK(invalid == 0, "%d violation(s): %s", invalid, log);

		/*
		 * Served, whether the checker is asked or not: the host
		 * the file lists there is no Endpoint of the Downstream ES
		 * VCS, nor of its Zone; the host of VCS 0 is one of its
		 */
		for (int v = 0; v < 2; v++) {
			static const char *const ep[] = {
				"/redfish/v1/Fabrics/CXL/Endpoints/sw_a_host0\"",
				"/redfish/v1/Fabrics/CXL/Endpoints/far_host\"",
			};
			char id[32];
			json_t *j[2];

			snprintf(id, sizeof(id), "sw_a_vcs%d", v);
			j[0] = fmd_redfish_vcs(ctx, "CXL", "sw_a", id);
			j[1] = fmd_redfish_zone(ctx, "CXL", id);
			for (int k = 0; k < 2; k++) {
				json_t *l = json_object_get(json_object_get(j[k],
							"Links"), "Endpoints");
				/* a VCS with none has no Endpoints */
				char *out = l ? json_dumps(l, 0) : strdup("[]");

				CHECK(j[k] && out && !strstr(out, ep[1]) &&
				      (v ? !strstr(out, ep[0]) :
					   strstr(out, ep[0]) != NULL),
				      "mode %d: Links.Endpoints of the %s of "
				      "VCS %d: %s", mode, k ? "Zone" : "VCS", v,
				      j[k] && out ? out : "not served");
				free(out);
				json_decref(j[k]);
			}
		}
		fmd_ctx_free(ctx);
	}

	report("mock: a Downstream ES VCS makes no host, and is given none",
	       before);
}

#ifdef FMD_HAVE_MOCK_HANDLER
/*
 * The PBR fabric simulator (tests/pbr-sim.c), tested on its own: commands
 * are sent with libcxlmi, as cxl-fmd sends them, to a mock endpoint the
 * simulator answers for. These tests, and those of cxl-fmd on a simulated
 * fabric, need a libcxlmi whose mock has a request handler.
 */

#define SIM_SERIAL 0x7f00ULL	/* of switch 0; switch n has SIM_SERIAL + n */
#define SIM_PID    0x010	/* of switch 0 where it has one; so on */
#define SIM_FM_PID 0x001

/*
 * @n switches in a line: Fabric Port 5 of each is linked to Fabric Port 4
 * of the next. Each has a Host Edge Port 0 and a Downstream Edge Port 8
 * too, and the Fabric Port 4 of the first has no link. None has a PID or
 * an FM.
 */
static struct sim_fabric *sim_line(struct cxlmi_endpoint *ep, int n)
{
	struct sim_fabric *sim = sim_new(ep, pbr_our_uuid);

	if (!sim) {
		printf("FAIL  cannot make a simulated fabric\n");
		exit(1);
	}
	for (int i = 0; i < n; i++) {
		int sw = sim_add_switch(sim, SIM_SERIAL + i);

		if (sw != i ||
		    !sim_add_port(sim, sw, 0, SIM_PORT_HOST_EDGE) ||
		    !sim_add_port(sim, sw, 4, SIM_PORT_FABRIC) ||
		    !sim_add_port(sim, sw, 5, SIM_PORT_FABRIC) ||
		    !sim_add_port(sim, sw, 8, SIM_PORT_DS_EDGE) ||
		    (i && sim_link(sim, i - 1, 5, i, 4))) {
			printf("FAIL  cannot make a simulated switch\n");
			exit(1);
		}
	}
	return sim;
}

/* every switch of @sim is the test FM's, with the PID SIM_PID + its index */
static void sim_own_all(struct sim_fabric *sim)
{
	for (int i = 0; i < sim->nsw; i++)
		sim_own(sim, i, SIM_PID + i, SIM_FM_PID, pbr_our_uuid);
}

/* Identify (0001h) along @ti: what it returns, and the serial number */
static int sim_serial(struct cxlmi_endpoint *ep, struct cxlmi_tunnel_info *ti,
		      uint64_t *serial)
{
	struct cxlmi_cmd_identify_rsp id;
	int rc = cxlmi_cmd_identify(ep, ti, &id);

	*serial = rc ? 0 : id.serial_num;
	return rc;
}

/* whether Identify along @ti is answered by switch @sw of the fabric */
static bool sim_reaches(struct cxlmi_endpoint *ep, struct cxlmi_tunnel_info *ti,
			int sw)
{
	uint64_t serial;

	return !sim_serial(ep, ti, &serial) && serial == SIM_SERIAL + sw;
}

/* a command with no reply: what a timeout is to libcxlmi */
static bool sim_no_reply(int rc)
{
	return rc == -1 && errno == ETIMEDOUT;
}

/* the opcodes of the CEL of the component along @ti; returns how many, -1 */
static int sim_cel(struct cxlmi_endpoint *ep, struct cxlmi_tunnel_info *ti,
		   uint16_t *opcodes, int max)
{
	static const uint8_t cel_uuid[16] = {
		0x0d, 0xa9, 0xc0, 0xb5, 0xbf, 0x41, 0x4b, 0x78,
		0x8f, 0x79, 0x96, 0xb1, 0x62, 0x3b, 0x3f, 0x17
	};
	uint8_t buf[8 + CXLMI_MAX_SUPPORTED_LOGS * 0x14];
	struct cxlmi_cmd_get_supported_logs_rsp *logs = (void *)buf;
	struct cxlmi_cmd_get_log_cel_rsp cel[64];
	struct cxlmi_cmd_get_log_req req = { 0 };
	int n;

	if (cxlmi_cmd_get_supported_logs(ep, ti, logs) ||
	    logs->num_supported_log_entries != 1 ||
	    memcmp(logs->entries[0].uuid, cel_uuid, 16) ||
	    logs->entries[0].log_size % 4 ||
	    logs->entries[0].log_size > sizeof(cel))
		return -1;
	n = logs->entries[0].log_size / 4;
	if (n > max)
		return -1;
	memcpy(req.uuid, cel_uuid, 16);
	req.length = logs->entries[0].log_size;
	if (cxlmi_cmd_get_log_cel(ep, ti, &req, cel))
		return -1;
	for (int i = 0; i < n; i++)
		opcodes[i] = cel[i].opcode;
	return n;
}

static bool sim_cel_has(const uint16_t *opcodes, int n, uint16_t opcode)
{
	for (int i = 0; i < n; i++)
		if (opcodes[i] == opcode)
			return true;
	return false;
}

/* Claim Ownership (0701h) along @ti */
static int sim_claim(struct cxlmi_endpoint *ep, struct cxlmi_tunnel_info *ti,
		     uint8_t op, uint16_t fm_pid, const uint8_t *uuid,
		     uint16_t pid, struct cxlmi_cmd_claim_ownership_rsp *rsp)
{
	struct cxlmi_cmd_claim_ownership_req req = {
		.operation = op,
		.fm_pid = fm_pid,
		.assigned_pid = pid,
	};
	struct cxlmi_cmd_claim_ownership_rsp ignored;

	if (uuid)
		memcpy(req.uuid, uuid, sizeof(req.uuid));
	return cxlmi_cmd_claim_ownership(ep, ti, &req, rsp ? rsp : &ignored);
}

/*
 * What a component answers an FM that is not its primary FM (CXL r4.0
 * Section 7.7.12.2 step 1), and what it answers once it is.
 */
static void test_sim_gate(void)
{
	static const uint16_t five[] = {
		0x0001, 0x0400, 0x0401, 0x0700, 0x0701
	};
	uint8_t tbuf[4 + 4 * 0x27], lbuf[4 + 0x36], lreq[2] = { 1, 5 };
	struct cxlmi_cmd_fmapi_get_pid_target_list_req treq = { 0, 4 };
	struct cxlmi_cmd_fmapi_get_table_descriptors_req dreq = { 0, 4 };
	struct cxlmi_cmd_identify_pbr_component_rsp pc;
	struct cxlmi_cmd_fmapi_identify_pbr_switch_rsp ps;
	struct cxlmi_cmd_identify_rsp id;
	int before = failures, n, rc[4];
	struct cxlmi_endpoint *ep;
	struct sim_fabric *sim;
	struct fmd_ctx *ctx;
	uint16_t cel[64];

	for (int mode = 0; mode < 2; mode++) {
		/* mode 0: no primary FM; mode 1: another FM's */
		ctx = new_ctx();
		ep = new_device(ctx);
		sim = sim_line(ep, 2);
		if (mode)
			sim_own(sim, 0, 0x020, 0x003, pbr_other_uuid);

		/* Identify, Table 8-216 */
		memset(&id, 0xa5, sizeof(id));
		n = cxlmi_cmd_identify(ep, CXLMI_NO_TUNNEL, &id);
		CHECK(!n && id.vendor_id == sim->sw[0].vendor &&
		      id.device_id == sim->sw[0].device &&
		      id.serial_num == SIM_SERIAL && id.component_type == 0 &&
		      id.max_msg_size >= 8 && id.max_msg_size <= 10,
		      "mode %d: Identify %d: serial %llx, type %u, size 2^%u",
		      mode, n, (unsigned long long)id.serial_num,
		      id.component_type, id.max_msg_size);

		/* Identify PBR Component, Table 8-303 */
		memset(&pc, 0xa5, sizeof(pc));
		n = cxlmi_cmd_identify_pbr_component(ep, CXLMI_NO_TUNNEL, &pc);
		if (mode)
			CHECK(!n && pc.pid == 0x020 &&
			      pc.primary_fm_pid == 0x003 &&
			      !memcmp(pc.primary_fm_uuid, pbr_other_uuid, 16) &&
			      pc.secondary_fm_pid == 0xfff,
			      "mode 1: 0700h %d: PID %03xh, primary %03xh, secondary %03xh",
			      n, pc.pid, pc.primary_fm_pid,
			      pc.secondary_fm_pid);
		else
			CHECK(!n && pc.pid == 0xfff &&
			      pc.primary_fm_pid == 0xfff &&
			      pc.secondary_fm_pid == 0xfff,
			      "mode 0: 0700h %d: PID %03xh, primary %03xh, secondary %03xh",
			      n, pc.pid, pc.primary_fm_pid,
			      pc.secondary_fm_pid);

		/* "the CEL shall only advertise the commands in the above list" */
		n = sim_cel(ep, CXLMI_NO_TUNNEL, cel, 64);
		CHECK(n == 5, "mode %d: a CEL of %d commands, not 5", mode, n);
		for (int i = 0; i < 5 && n == 5; i++)
			CHECK(sim_cel_has(cel, n, five[i]),
			      "mode %d: the CEL has no %04xh", mode, five[i]);

		/* "All other commands shall fail with Unsupported" */
		rc[0] = cxlmi_cmd_fmapi_identify_pbr_switch(ep, CXLMI_NO_TUNNEL,
							    &ps);
		rc[1] = cxlmi_cmd_fmapi_get_pbr_link_partner_info(ep,
				CXLMI_NO_TUNNEL, (void *)lreq, (void *)lbuf);
		rc[2] = cxlmi_cmd_fmapi_get_pid_target_list(ep, CXLMI_NO_TUNNEL,
							    &treq, (void *)tbuf);
		rc[3] = cxlmi_cmd_fmapi_get_table_descriptors(ep,
				CXLMI_NO_TUNNEL, &dreq, (void *)tbuf);
		for (int i = 0; i < 4; i++)
			CHECK(rc[i] == CXLMI_RET_UNSUPPORTED,
			      "mode %d: command %d of the PBR Switch set: %d, not Unsupported",
			      mode, i, rc[i]);
		CHECK(sim->sw[0].refused == 4 && sim->sw[0].requests == 4 &&
		      !sim->unmatched && !sim->unmodelled,
		      "mode %d: %u refused, %u carried out, %u unmatched, %u unmodelled",
		      mode, sim->sw[0].refused, sim->sw[0].requests,
		      sim->unmatched, sim->unmodelled);

		/* nor is a command carried through it: Fabric Crawl Out is one */
		{
			DEFINE_CXLMI_TUNNEL(out, { CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
			uint64_t serial;

			n = sim_serial(ep, &out, &serial);
			CHECK(n == CXLMI_RET_UNSUPPORTED && sim->gated == 1 &&
			      !sim->sw[1].requests && !sim->sw[1].refused,
			      "mode %d: Identify out port 5: %d, %u gated, %u at the far switch",
			      mode, n, sim->gated, sim->sw[1].requests);
		}

		if (mode) {
			/* a claim of what is another's: Invalid Input, and no more */
			n = sim_claim(ep, CXLMI_NO_TUNNEL, 0, SIM_FM_PID,
				      pbr_our_uuid, SIM_PID, NULL);
			rc[0] = cxlmi_cmd_fmapi_identify_pbr_switch(ep,
					CXLMI_NO_TUNNEL, &ps);
			CHECK(n == CXLMI_RET_INPUT &&
			      rc[0] == CXLMI_RET_UNSUPPORTED &&
			      sim->sw[0].pid == 0x020,
			      "mode 1: a claim %d, then 5700h %d, PID %03xh",
			      n, rc[0], sim->sw[0].pid);
		} else {
			DEFINE_CXLMI_TUNNEL(out, { CXLMI_TUNNEL_HOP_PBR_PORT, 5 });

			/* its primary FM is answered the rest */
			n = sim_claim(ep, CXLMI_NO_TUNNEL, 0, SIM_FM_PID,
				      pbr_our_uuid, SIM_PID, NULL);
			memset(&ps, 0xa5, sizeof(ps));
			rc[0] = cxlmi_cmd_fmapi_identify_pbr_switch(ep,
					CXLMI_NO_TUNNEL, &ps);
			CHECK(!n && !rc[0] && ps.num_drts == 1 && !ps.num_rgts,
			      "mode 0: a claim %d, then 5700h %d: %u DRT(s), %u RGT(s)",
			      n, rc[0], ps.num_drts, ps.num_rgts);
			n = sim_cel(ep, CXLMI_NO_TUNNEL, cel, 64);
			CHECK(n > 5 && sim_cel_has(cel, n, 0x5700) &&
			      sim_cel_has(cel, n, 0x5701) &&
			      sim_cel_has(cel, n, 0x5702) &&
			      sim_cel_has(cel, n, 0x5703) &&
			      sim_cel_has(cel, n, 0x5707) &&
			      sim_cel_has(cel, n, 0x0701),
			      "mode 0: the CEL its primary FM reads: %d commands",
			      n);
			/* and the next switch, which is nobody's, the five */
			CHECK(sim_reaches(ep, &out, 1),
			      "mode 0: Identify out port 5 does not reach the next switch");
			rc[0] = cxlmi_cmd_fmapi_identify_pbr_switch(ep, &out, &ps);
			n = sim_cel(ep, &out, cel, 64);
			CHECK(rc[0] == CXLMI_RET_UNSUPPORTED && n == 5 &&
			      sim->sw[1].refused == 1,
			      "mode 0: the next switch: 5700h %d, a CEL of %d, %u refused",
			      rc[0], n, sim->sw[1].refused);
		}
		CHECK(!sim->unmatched && !sim->unmodelled && !sim->lost,
		      "mode %d: %u unmatched, %u unmodelled, %u lost", mode,
		      sim->unmatched, sim->unmodelled, sim->lost);

		sim_free(sim);
		/* the endpoint answers from its queue again: nothing is queued */
		n = cxlmi_cmd_identify(ep, CXLMI_NO_TUNNEL, &id);
		CHECK(n == CXLMI_RET_UNSUPPORTED,
		      "mode %d: Identify with the fabric gone: %d", mode, n);
		fmd_ctx_free(ctx);
	}
	report("the simulator: what a switch answers an FM that is not its primary FM", before);
}

/* Claim Ownership (0701h): Tables 8-304 and 8-305, and the Invalid Input rules */
static void test_sim_claim(void)
{
	struct cxlmi_cmd_identify_pbr_component_rsp pc;
	struct cxlmi_cmd_claim_ownership_rsp rsp;
	struct sim_switch *sw;
	int before = failures, n;
	struct cxlmi_endpoint *ep;
	struct sim_fabric *sim;
	struct fmd_ctx *ctx;
	uint8_t pl[0x15];
	uint16_t op;
	size_t size;

	ctx = new_ctx();
	ep = new_device(ctx);
	sim = sim_line(ep, 1);
	sw = &sim->sw[0];

	/* "Attempting to register or assign a PID of FFFh" */
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 0, 0xfff, pbr_our_uuid, SIM_PID, NULL);
	CHECK(n == CXLMI_RET_INPUT && sw->primary_pid == 0xfff,
	      "Operation 0 with the FM PID FFFh: %d", n);
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 0, SIM_FM_PID, pbr_our_uuid, 0xfff,
		      NULL);
	CHECK(n == CXLMI_RET_INPUT && sw->primary_pid == 0xfff &&
	      sw->pid == 0xfff, "Operation 0 with the Assigned PID FFFh: %d", n);
	/* only its primary FM updates the PID, or registers a secondary FM */
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 2, 0, NULL, SIM_PID, NULL);
	CHECK(n == CXLMI_RET_INPUT && sw->pid == 0xfff,
	      "Operation 2 with no primary FM: %d", n);
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 1, 0x002, pbr_other_uuid, 0, NULL);
	CHECK(n == CXLMI_RET_INPUT && sw->secondary_pid == 0xfff,
	      "Operation 1 with no primary FM: %d", n);
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 3, 0, NULL, 0, NULL);
	CHECK(n == CXLMI_RET_INPUT, "Operation 3 with no secondary FM: %d", n);
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 4, SIM_FM_PID, pbr_our_uuid, SIM_PID,
		      NULL);
	CHECK(n == CXLMI_RET_INPUT && sw->primary_pid == 0xfff,
	      "the reserved Operation 4: %d", n);

	/* Operation 0: the primary FM, and the PID */
	memset(&rsp, 0xa5, sizeof(rsp));
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 0, SIM_FM_PID, pbr_our_uuid, SIM_PID,
		      &rsp);
	CHECK(!n && rsp.primary_fm_pid == SIM_FM_PID &&
	      !memcmp(rsp.primary_fm_uuid, pbr_our_uuid, 16) &&
	      rsp.secondary_fm_pid == 0xfff,
	      "Operation 0: %d, primary %03xh, secondary %03xh", n,
	      rsp.primary_fm_pid, rsp.secondary_fm_pid);
	/* the request as the simulator had it: Table 8-304 */
	size = last_payload(ep, &op, pl, sizeof(pl));
	CHECK(op == 0x0701 && size == 0x15 && pl[0x0] == 0 &&
	      pl[0x1] == SIM_FM_PID && pl[0x2] == 0 &&
	      !memcmp(pl + 0x3, pbr_our_uuid, 16) &&
	      pl[0x13] == SIM_PID && pl[0x14] == 0,
	      "the request: %04xh, %zu bytes", op, size);
	memset(&pc, 0xa5, sizeof(pc));
	n = cxlmi_cmd_identify_pbr_component(ep, CXLMI_NO_TUNNEL, &pc);
	CHECK(!n && pc.pid == SIM_PID && pc.primary_fm_pid == SIM_FM_PID &&
	      !memcmp(pc.primary_fm_uuid, pbr_our_uuid, 16) &&
	      pc.secondary_fm_pid == 0xfff,
	      "0700h after it: %d, PID %03xh, primary %03xh, secondary %03xh",
	      n, pc.pid, pc.primary_fm_pid, pc.secondary_fm_pid);

	/* "shall fail with Invalid Input if a device already has a primary FM" */
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 0, 0x002, pbr_other_uuid, 0x030,
		      NULL);
	CHECK(n == CXLMI_RET_INPUT && sw->pid == SIM_PID &&
	      sw->primary_pid == SIM_FM_PID,
	      "Operation 0 again: %d, PID %03xh, primary %03xh", n, sw->pid,
	      sw->primary_pid);

	/* Operation 2: the PID alone */
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 2, 0x00f, pbr_other_uuid, 0xfff,
		      NULL);
	CHECK(n == CXLMI_RET_INPUT && sw->pid == SIM_PID,
	      "Operation 2 to the PID FFFh: %d", n);
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 2, 0x00f, pbr_other_uuid, 0x031,
		      NULL);
	CHECK(!n && sw->pid == 0x031 && sw->primary_pid == SIM_FM_PID &&
	      !memcmp(sw->primary_uuid, pbr_our_uuid, 16),
	      "Operation 2: %d, PID %03xh, primary %03xh", n, sw->pid,
	      sw->primary_pid);

	/* Operation 3 is the secondary FM's: there is none yet */
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 3, 0, NULL, 0, NULL);
	CHECK(n == CXLMI_RET_INPUT && sw->primary_pid == SIM_FM_PID,
	      "Operation 3 from the primary FM: %d", n);

	/* Operation 1: the secondary FM, and no PID */
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 1, 0xfff, pbr_other_uuid, 0x040,
		      NULL);
	CHECK(n == CXLMI_RET_INPUT && sw->secondary_pid == 0xfff,
	      "Operation 1 with the FM PID FFFh: %d", n);
	memset(&rsp, 0xa5, sizeof(rsp));
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 1, 0x002, pbr_other_uuid, 0x040,
		      &rsp);
	CHECK(!n && rsp.primary_fm_pid == SIM_FM_PID &&
	      rsp.secondary_fm_pid == 0x002 &&
	      !memcmp(rsp.secondary_fm_uuid, pbr_other_uuid, 16) &&
	      sw->pid == 0x031,
	      "Operation 1: %d, primary %03xh, secondary %03xh, PID %03xh", n,
	      rsp.primary_fm_pid, rsp.secondary_fm_pid, sw->pid);
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 1, 0x003, pbr_other_uuid, 0, NULL);
	CHECK(n == CXLMI_RET_INPUT && sw->secondary_pid == 0x002,
	      "Operation 1 again: %d", n);
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 3, 0, NULL, 0, NULL);
	CHECK(n == CXLMI_RET_INPUT && sw->primary_pid == SIM_FM_PID,
	      "Operation 3 from the primary FM, with a secondary FM: %d", n);

	/* the secondary FM sends from here on */
	sim_set_fm(sim, pbr_other_uuid);
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 2, 0, NULL, 0x050, NULL);
	CHECK(n == CXLMI_RET_INPUT && sw->pid == 0x031,
	      "Operation 2 from the secondary FM: %d", n);
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 1, 0x004, pbr_other_uuid, 0, NULL);
	CHECK(n == CXLMI_RET_INPUT && sw->secondary_pid == 0x002,
	      "Operation 1 from the secondary FM: %d", n);
	/* "leaves the secondary FM position unregistered" */
	memset(&rsp, 0xa5, sizeof(rsp));
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 3, 0, NULL, 0, &rsp);
	CHECK(!n && rsp.primary_fm_pid == 0x002 &&
	      !memcmp(rsp.primary_fm_uuid, pbr_other_uuid, 16) &&
	      rsp.secondary_fm_pid == 0xfff && sw->pid == 0x031,
	      "Operation 3: %d, primary %03xh, secondary %03xh, PID %03xh", n,
	      rsp.primary_fm_pid, rsp.secondary_fm_pid, sw->pid);
	n = sim_claim(ep, CXLMI_NO_TUNNEL, 2, 0, NULL, 0x050, NULL);
	CHECK(!n && sw->pid == 0x050, "Operation 2 from the new primary FM: %d",
	      n);

	/* and the first FM is no longer answered the rest */
	sim_set_fm(sim, pbr_our_uuid);
	{
		struct cxlmi_cmd_fmapi_identify_pbr_switch_rsp ps;

		n = cxlmi_cmd_fmapi_identify_pbr_switch(ep, CXLMI_NO_TUNNEL,
							&ps);
		CHECK(n == CXLMI_RET_UNSUPPORTED,
		      "5700h from the FM that was the primary: %d", n);
	}
	CHECK(!sim->unmatched && !sim->unmodelled && !sim->lost,
	      "%u unmatched, %u unmodelled, %u lost", sim->unmatched,
	      sim->unmodelled, sim->lost);

	sim_free(sim);
	fmd_ctx_free(ctx);
	report("the simulator: Claim Ownership and its rules", before);
}

/*
 * A request is carried along the hops of its tunnel: out a port to the
 * switch on its far end (Fabric Crawl Out, Target Type 0), and what is no
 * path of the fabric.
 */
static void test_sim_paths(void)
{
	DEFINE_CXLMI_TUNNEL(to1, { CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	DEFINE_CXLMI_TUNNEL(to2, { CXLMI_TUNNEL_HOP_PBR_PORT, 5 },
			    { CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	DEFINE_CXLMI_TUNNEL(none, { CXLMI_TUNNEL_HOP_NONE, 0 });
	DEFINE_CXLMI_TUNNEL(no_port, { CXLMI_TUNNEL_HOP_PBR_PORT, 9 });
	DEFINE_CXLMI_TUNNEL(no_port2, { CXLMI_TUNNEL_HOP_PBR_PORT, 5 },
			    { CXLMI_TUNNEL_HOP_PBR_PORT, 200 });
	DEFINE_CXLMI_TUNNEL(edge, { CXLMI_TUNNEL_HOP_PBR_PORT, 8 });
	DEFINE_CXLMI_TUNNEL(unlinked, { CXLMI_TUNNEL_HOP_PBR_PORT, 4 });
	DEFINE_CXLMI_TUNNEL(hbr, { CXLMI_TUNNEL_HOP_PORT, 8 });
	DEFINE_CXLMI_TUNNEL(hbr2, { CXLMI_TUNNEL_HOP_PBR_PORT, 5 },
			    { CXLMI_TUNNEL_HOP_PORT, 8 });
	struct fmd_path path;
	const struct sim_log_entry *e;
	int before = failures, n, sw;
	struct cxlmi_endpoint *ep;
	struct sim_fabric *sim;
	struct fmd_ctx *ctx;
	uint64_t serial;

	ctx = new_ctx();
	ep = new_device(ctx);
	sim = sim_line(ep, 3);
	sim_own_all(sim);

	CHECK(sim_reaches(ep, CXLMI_NO_TUNNEL, 0) && sim_reaches(ep, &none, 0),
	      "no tunnel, and a tunnel of no hops, do not reach the first switch");
	CHECK(sim_reaches(ep, &to1, 1), "out port 5: not the second switch");
	e = sim_last(sim);
	path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	CHECK(e && e->opcode == 0x0001 && e->matched && e->sw == 1 &&
	      e->reach == SIM_REACHED && e->replied && !e->rc &&
	      fmd_path_equal(&e->path, &path) && e->seq == commands_sent(ep),
	      "the log of it: %s", e ? "wrong" : "none");
	CHECK(sim_reaches(ep, &to2, 2),
	      "out port 5 and out port 5: not the third switch");
	CHECK(sim->sw[0].requests == 2 && sim->sw[1].requests == 1 &&
	      sim->sw[2].requests == 1,
	      "%u, %u and %u requests at the switches", sim->sw[0].requests,
	      sim->sw[1].requests, sim->sw[2].requests);

	/* "Invalid Input if the target specifies a nonexistent switch port" */
	n = sim_serial(ep, &no_port, &serial);
	CHECK(n == CXLMI_RET_INPUT, "out a port there is not: %d", n);
	n = sim_serial(ep, &no_port2, &serial);
	CHECK(n == CXLMI_RET_INPUT, "out a port the second switch has not: %d",
	      n);
	/* the simulator's own: a port that is no PBR link is as none */
	n = sim_serial(ep, &edge, &serial);
	CHECK(n == CXLMI_RET_INPUT, "out a Downstream Edge Port: %d", n);
	n = sim_serial(ep, &unlinked, &serial);
	CHECK(n == CXLMI_RET_INPUT, "out a Fabric Port with no link: %d", n);
	CHECK(sim->invalid == 4 && !sim->unmatched && !sim->lost,
	      "%u Invalid Input, %u unmatched, %u lost", sim->invalid,
	      sim->unmatched, sim->lost);
	e = sim_last(sim);
	CHECK(e && e->reach == SIM_NO_PORT && e->sw == -1 && e->replied &&
	      e->rc == CXLMI_RET_INPUT, "the log of the last: %s",
	      e ? "wrong" : "none");

	/* a link that is down, and up again */
	sim_link_set(sim, 2, 4, false);
	n = sim_serial(ep, &to2, &serial);
	CHECK(n == CXLMI_RET_INPUT && sim_reaches(ep, &to1, 1),
	      "out a port whose link is down: %d", n);
	sim_link_set(sim, 1, 5, true);
	CHECK(sim_reaches(ep, &to2, 2), "the link up again: not the third switch");

	/* sim_route() says the same, and sends nothing */
	n = commands_sent(ep);
	path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 5 },
			{ CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	CHECK(sim_route(sim, &path, &sw) == SIM_REACHED && sw == 2,
	      "sim_route() out port 5 twice: switch %d", sw);
	path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 5 },
			{ CXLMI_TUNNEL_HOP_PBR_PORT, 7 });
	CHECK(sim_route(sim, &path, &sw) == SIM_NO_PORT && sw == -1,
	      "sim_route() out a port there is not: switch %d", sw);
	path = FMD_PATH({ 0 });
	CHECK(sim_route(sim, &path, &sw) == SIM_REACHED && sw == 0 &&
	      (int)commands_sent(ep) == n, "sim_route() along no hops: switch %d",
	      sw);

	/* a switch that is not the FM's passes nothing on */
	sim_own(sim, 1, SIM_PID + 1, 0x003, pbr_other_uuid);
	n = sim_serial(ep, &to2, &serial);
	CHECK(n == CXLMI_RET_UNSUPPORTED && sim->gated == 1 &&
	      sim->sw[2].requests == 2 && sim_reaches(ep, &to1, 1),
	      "through a switch of another FM: %d, %u gated", n, sim->gated);
	e = sim_last(sim);
	sim_own(sim, 1, SIM_PID + 1, SIM_FM_PID, pbr_our_uuid);

	/* hops that are not modelled are no path of the fabric */
	CHECK(!sim->unmatched, "%u unmatched before any", sim->unmatched);
	n = sim_serial(ep, &hbr, &serial);
	CHECK(n == CXLMI_RET_UNSUPPORTED && sim->unmatched == 1,
	      "a Tunnel Management Command hop: %d, %u unmatched", n,
	      sim->unmatched);
	e = sim_last(sim);
	CHECK(e && !e->matched && e->sw == -1 && e->replied &&
	      e->rc == CXLMI_RET_UNSUPPORTED, "the log of it: %s",
	      e ? "wrong" : "none");
	n = sim_serial(ep, &hbr2, &serial);
	CHECK(n == CXLMI_RET_UNSUPPORTED && sim->unmatched == 2,
	      "one after a Fabric Crawl Out hop: %d, %u unmatched", n,
	      sim->unmatched);
	CHECK(sim->handled == commands_sent(ep) && sim->nlog == sim->handled,
	      "%u handled and %u logged of %u commands", sim->handled,
	      sim->nlog, commands_sent(ep));

	sim_free(sim);
	fmd_ctx_free(ctx);
	report("the simulator: a request goes where its tunnel leads", before);
}

/* "more than two layers of tunneling", CXL r4.0 Section 7.7.13.2 */
static void test_sim_layer_limit(void)
{
	DEFINE_CXLMI_TUNNEL(two, { CXLMI_TUNNEL_HOP_PBR_PORT, 5 },
			    { CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	DEFINE_CXLMI_TUNNEL(three, { CXLMI_TUNNEL_HOP_PBR_PORT, 5 },
			    { CXLMI_TUNNEL_HOP_PBR_PORT, 5 },
			    { CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	DEFINE_CXLMI_TUNNEL(by_pid, { CXLMI_TUNNEL_HOP_PBR_PID, SIM_PID + 1 },
			    { CXLMI_TUNNEL_HOP_PBR_PORT, 5 },
			    { CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	DEFINE_CXLMI_TUNNEL(pid_port, { CXLMI_TUNNEL_HOP_PBR_PID, SIM_PID + 2 },
			    { CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	struct fmd_path path;
	const struct sim_log_entry *e;
	int before = failures, n, sw;
	struct cxlmi_endpoint *ep;
	struct sim_fabric *sim;
	struct fmd_ctx *ctx;
	uint64_t serial;

	ctx = new_ctx();
	ep = new_device(ctx);
	sim = sim_line(ep, 4);
	sim_own_all(sim);
	/* the second and third switches by PID, and their replies back */
	sim_drt_set(sim, 0, 0, SIM_PID + 1, SIM_DRT_PORT, 5);
	sim_drt_set(sim, 0, 0, SIM_PID + 2, SIM_DRT_PORT, 5);
	sim_drt_set(sim, 1, 0, SIM_PID + 2, SIM_DRT_PORT, 5);
	sim_drt_set(sim, 1, 0, SIM_PID, SIM_DRT_PORT, 4);
	sim_drt_set(sim, 2, 0, SIM_PID, SIM_DRT_PORT, 4);

	CHECK(sim_reaches(ep, &two, 2), "two hops: not the third switch");
	CHECK(sim_reaches(ep, &pid_port, 3),
	      "a hop by PID and one out a port: not the fourth switch");
	CHECK(sim->sw[3].requests == 1, "%u requests at the fourth switch",
	      sim->sw[3].requests);

	n = sim_serial(ep, &three, &serial);
	CHECK(n == CXLMI_RET_UNSUPPORTED && sim->over_limit == 1 &&
	      sim->sw[3].requests == 1 && !sim->unmatched,
	      "three hops: %d, %u over the limit, %u at the fourth switch, %u unmatched",
	      n, sim->over_limit, sim->sw[3].requests, sim->unmatched);
	e = sim_last(sim);
	CHECK(e && e->matched && e->reach == SIM_OVER_LIMIT && e->sw == -1 &&
	      fmd_path_len(&e->path) == 3, "the log of it: %s",
	      e ? "wrong" : "none");
	n = sim_serial(ep, &by_pid, &serial);
	CHECK(n == CXLMI_RET_UNSUPPORTED && sim->over_limit == 2 &&
	      sim->sw[3].requests == 1 && !sim->unmatched,
	      "three hops, the first by PID: %d, %u over the limit", n,
	      sim->over_limit);

	path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 5 },
			{ CXLMI_TUNNEL_HOP_PBR_PORT, 5 },
			{ CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	CHECK(sim_route(sim, &path, &sw) == SIM_OVER_LIMIT && sw == -1,
	      "sim_route() along three hops: switch %d", sw);
	/* the limit of cxl-fmd's own paths is the same */
	CHECK(SIM_MAX_LAYERS == FMD_PBR_MAX_LAYERS && !fmd_path_ok(&path),
	      "cxl-fmd takes a path of three hops through a PBR fabric");

	sim_free(sim);
	fmd_ctx_free(ctx);
	report("the simulator: no more than two layers of tunnelling", before);
}

/*
 * A hop by PID (Fabric Crawl Out, Target Type 1) goes where the DRTs of
 * the switches lead it, and its reply comes back the same way.
 */
static void test_sim_drt_walk(void)
{
	DEFINE_CXLMI_TUNNEL(pid1, { CXLMI_TUNNEL_HOP_PBR_PID, SIM_PID + 1 });
	DEFINE_CXLMI_TUNNEL(pid2, { CXLMI_TUNNEL_HOP_PBR_PID, SIM_PID + 2 });
	DEFINE_CXLMI_TUNNEL(pid0, { CXLMI_TUNNEL_HOP_PBR_PID, SIM_PID });
	DEFINE_CXLMI_TUNNEL(pid1_port, { CXLMI_TUNNEL_HOP_PBR_PID, SIM_PID + 1 },
			    { CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	DEFINE_CXLMI_TUNNEL(pid1_pid2, { CXLMI_TUNNEL_HOP_PBR_PID, SIM_PID + 1 },
			    { CXLMI_TUNNEL_HOP_PBR_PID, SIM_PID + 2 });
	DEFINE_CXLMI_TUNNEL(port_pid2, { CXLMI_TUNNEL_HOP_PBR_PORT, 5 },
			    { CXLMI_TUNNEL_HOP_PBR_PID, SIM_PID + 2 });
	DEFINE_CXLMI_TUNNEL(nobody, { CXLMI_TUNNEL_HOP_PBR_PID, 0x123 });
	DEFINE_CXLMI_TUNNEL(port_pid, { CXLMI_TUNNEL_HOP_PBR_PID, 0x100 });
	struct fmd_path path;
	const struct sim_log_entry *e;
	int before = failures, n, sw;
	struct cxlmi_endpoint *ep;
	struct sim_fabric *sim;
	struct fmd_ctx *ctx;
	uint64_t serial;

	ctx = new_ctx();
	ep = new_device(ctx);
	sim = sim_line(ep, 3);
	sim_own_all(sim);

	/* "Invalid Input if the target specifies ... a PID with no valid entry" */
	n = sim_serial(ep, &pid1, &serial);
	CHECK(n == CXLMI_RET_INPUT && sim->invalid == 1 && !sim->sw[1].requests,
	      "a PID with no entry in the DRT: %d", n);
	e = sim_last(sim);
	CHECK(e && e->reach == SIM_NO_ENTRY && e->sw == -1,
	      "the log of it: %s", e ? "wrong" : "none");
	n = sim_serial(ep, &nobody, &serial);
	CHECK(n == CXLMI_RET_INPUT && !sim->unmatched,
	      "a PID nothing in the fabric has: %d, %u unmatched", n,
	      sim->unmatched);
	/* its own PID is no entry of its DRT either */
	n = sim_serial(ep, &pid0, &serial);
	CHECK(n == CXLMI_RET_INPUT, "the PID of the first switch itself: %d", n);
	CHECK(sim_walk(sim, 0, SIM_PID + 1) == -1,
	      "sim_walk() with no entry: %d", sim_walk(sim, 0, SIM_PID + 1));

	/* there, but the reply has no way back: the command is carried out */
	sim_drt_set(sim, 0, 0, SIM_PID + 1, SIM_DRT_PORT, 5);
	CHECK(sim_walk(sim, 0, SIM_PID + 1) == 1 &&
	      sim_walk(sim, 1, SIM_PID) == -1, "sim_walk() there %d, back %d",
	      sim_walk(sim, 0, SIM_PID + 1), sim_walk(sim, 1, SIM_PID));
	n = sim_claim(ep, &pid1, 2, 0, NULL, 0x021, NULL);
	CHECK(sim_no_reply(n) && sim->lost == 1 && sim->sw[1].pid == 0x021 &&
	      sim->sw[1].requests == 1,
	      "no way back: %d (errno %d), %u lost, PID %03xh", n, errno,
	      sim->lost, sim->sw[1].pid);
	e = sim_last(sim);
	CHECK(e && e->reach == SIM_NO_RETURN && e->sw == 1 && !e->replied,
	      "the log of it: %s", e ? "wrong" : "none");
	sim_own(sim, 1, SIM_PID + 1, SIM_FM_PID, pbr_our_uuid);
	path = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID, SIM_PID + 1 });
	CHECK(sim_route(sim, &path, &sw) == SIM_NO_RETURN && sw == 1,
	      "sim_route() with no way back: switch %d", sw);

	sim_drt_set(sim, 1, 0, SIM_PID, SIM_DRT_PORT, 4);
	CHECK(sim_reaches(ep, &pid1, 1),
	      "a PID routed there and back: not the second switch");
	CHECK(sim_route(sim, &path, &sw) == SIM_REACHED && sw == 1,
	      "sim_route() there and back: switch %d", sw);

	/* two switches away: the second one has no entry, and drops it */
	sim_drt_set(sim, 0, 0, SIM_PID + 2, SIM_DRT_PORT, 5);
	n = sim_serial(ep, &pid2, &serial);
	CHECK(sim_no_reply(n) && sim->lost == 2 && !sim->sw[2].requests,
	      "dropped by the second switch: %d (errno %d), %u lost", n, errno,
	      sim->lost);
	e = sim_last(sim);
	CHECK(e && e->reach == SIM_DROPPED && e->sw == -1 && !e->replied,
	      "the log of it: %s", e ? "wrong" : "none");
	CHECK(sim_walk(sim, 0, SIM_PID + 2) == -2,
	      "sim_walk() dropped: %d", sim_walk(sim, 0, SIM_PID + 2));

	/*
	 * "routed ... as determined by the ingress port's DPID Routing Table"
	 * (Section 7.7.6.3): port 4 of the second switch uses its DRT 1
	 */
	CHECK(!sim_set_drts(sim, 1, 2) && !sim_port_drt(sim, 1, 4, 1) &&
	      sim_port_drt(sim, 1, 4, 2) && sim_set_drts(sim, 1, 1),
	      "the second switch does not take two DRTs");
	sim_drt_set(sim, 1, 0, SIM_PID + 2, SIM_DRT_PORT, 5);
	n = sim_serial(ep, &pid2, &serial);
	CHECK(sim_no_reply(n) && !sim->sw[2].requests,
	      "an entry in another DRT than the ingress port's: %d", n);
	sim_drt_set(sim, 1, 1, SIM_PID + 2, SIM_DRT_PORT, 5);
	n = sim_serial(ep, &pid2, &serial);
	CHECK(sim_no_reply(n) && sim->sw[2].requests == 1,
	      "there, with no way back from the third switch: %d, %u requests",
	      n, sim->sw[2].requests);
	/* back: DRT 0 at the third switch, the DRT of port 5 at the second */
	sim_drt_set(sim, 2, 0, SIM_PID, SIM_DRT_PORT, 4);
	CHECK(sim_reaches(ep, &pid2, 2) && sim_walk(sim, 2, SIM_PID) == 0,
	      "a PID two switches away: not the third switch");
	/*
	 * What the second switch's own CCI sends uses its DRT 0, and the
	 * reply to it is one to the PID of the second switch
	 */
	n = sim_serial(ep, &pid1_pid2, &serial);
	CHECK(sim_no_reply(n) && sim->sw[2].requests == 3,
	      "a second hop by PID with no way back to the second switch: %d, %u requests",
	      n, sim->sw[2].requests);
	sim_drt_set(sim, 2, 0, SIM_PID + 1, SIM_DRT_PORT, 4);
	CHECK(sim_reaches(ep, &pid1_pid2, 2) && sim_reaches(ep, &port_pid2, 2) &&
	      sim_reaches(ep, &pid1_port, 2),
	      "two hops, one or both by PID: not the third switch");
	sim_drt_set(sim, 1, 0, SIM_PID + 2, SIM_DRT_INVALID, 0);
	n = sim_serial(ep, &pid1_pid2, &serial);
	CHECK(n == CXLMI_RET_INPUT && sim_reaches(ep, &pid2, 2),
	      "a second hop by a PID with no entry in DRT 0 there: %d", n);
	sim_drt_set(sim, 1, 0, SIM_PID + 2, SIM_DRT_PORT, 5);

	/* an entry that is an RGT index routes nothing: there is no RGT */
	sim_drt_set(sim, 1, 1, SIM_PID + 2, SIM_DRT_RGT, 0);
	n = sim_serial(ep, &pid2, &serial);
	CHECK(sim_no_reply(n), "through an RGT entry: %d", n);
	sim_drt_set(sim, 1, 1, SIM_PID + 2, SIM_DRT_PORT, 5);

	/* a loop is left */
	sim_drt_set(sim, 0, 0, 0x123, SIM_DRT_PORT, 5);
	sim_drt_set(sim, 1, 1, 0x123, SIM_DRT_PORT, 4);
	n = sim_serial(ep, &nobody, &serial);
	CHECK(sim_no_reply(n) && sim_walk(sim, 0, 0x123) == -2,
	      "a PID routed in a loop: %d", n);

	/* the PID of a port is not a component's: nothing answers there */
	sim_port_pid(sim, 1, 8, 0x100);
	sim_drt_set(sim, 0, 0, 0x100, SIM_DRT_PORT, 5);
	sim_drt_set(sim, 1, 1, 0x100, SIM_DRT_PORT, 8);
	n = sim_serial(ep, &port_pid, &serial);
	CHECK(sim_no_reply(n), "the PID of a Downstream Edge Port: %d", n);

	/* a link on the way goes down */
	sim_link_set(sim, 1, 5, false);
	n = sim_serial(ep, &pid2, &serial);
	CHECK(sim_no_reply(n) && sim_reaches(ep, &pid1, 1),
	      "over a link that is down: %d", n);
	sim_link_set(sim, 1, 5, true);
	CHECK(sim_reaches(ep, &pid2, 2), "the link up again: not the third switch");

	/* a refusal on the way comes back as far as it is routed */
	sim_own(sim, 2, SIM_PID + 2, 0x003, pbr_other_uuid);
	{
		DEFINE_CXLMI_TUNNEL(past, { CXLMI_TUNNEL_HOP_PBR_PID, SIM_PID + 2 },
				    { CXLMI_TUNNEL_HOP_PBR_PORT, 4 });

		n = sim_serial(ep, &past, &serial);
		CHECK(n == CXLMI_RET_UNSUPPORTED,
		      "through a switch of another FM, reached by PID: %d", n);
		sim_drt_set(sim, 2, 0, SIM_PID, SIM_DRT_INVALID, 0);
		n = sim_serial(ep, &past, &serial);
		CHECK(sim_no_reply(n), "its refusal with no way back: %d", n);
	}
	CHECK(!sim->unmatched && !sim->unmodelled,
	      "%u unmatched, %u unmodelled", sim->unmatched, sim->unmodelled);

	sim_free(sim);
	fmd_ctx_free(ctx);
	report("the simulator: a PID is routed by the DRTs, there and back", before);
}

/* 5700h, 5702h, 5703h and 5707h: what the FM reads of a switch of its own */
static void test_sim_reads(void)
{
	DEFINE_CXLMI_TUNNEL(to1, { CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	uint8_t lbuf[4 + 2 * 0x36], tbuf[4 + 8 * 8], dbuf[4 + 4 * 0x27];
	struct cxlmi_cmd_fmapi_get_pbr_link_partner_info_rsp *lp = (void *)lbuf;
	struct cxlmi_cmd_fmapi_get_pid_target_list_rsp *tl = (void *)tbuf;
	struct cxlmi_cmd_fmapi_get_table_descriptors_rsp *td = (void *)dbuf;
	struct cxlmi_cmd_fmapi_get_pid_target_list_req treq;
	struct cxlmi_cmd_fmapi_get_table_descriptors_req dreq;
	struct cxlmi_cmd_fmapi_identify_pbr_switch_rsp ps;
	struct cxlmi_cmd_fmapi_link_partner_info_block *b;
	uint8_t lreq[3], id[16] = { 0 }, zero[16] = { 0 };
	int before = failures, n;
	struct cxlmi_endpoint *ep;
	struct sim_fabric *sim;
	struct fmd_ctx *ctx;

	ctx = new_ctx();
	ep = new_device(ctx);
	sim = sim_line(ep, 2);
	sim_own(sim, 0, SIM_PID, SIM_FM_PID, pbr_our_uuid);
	sim->sw[0].gae_map = 0x5;
	sim->sw[0].modes = 0x83;
	sim_set_drts(sim, 0, 3);
	sim_port_drt(sim, 0, 5, 2);
	sim_port_drt(sim, 0, 8, 1);
	sim_port_pid(sim, 0, 0, 0x100);
	sim_port_pid(sim, 0, 5, 0x020);
	sim_port(sim, 0, 0)->vcs = 3;
	sim_port_pid(sim, 1, 4, 0x040);

	/* Identify PBR Switch, Table 7-114 */
	memset(&ps, 0xa5, sizeof(ps));
	n = cxlmi_cmd_fmapi_identify_pbr_switch(ep, CXLMI_NO_TUNNEL, &ps);
	CHECK(!n && ps.gae_support_map == 0x5 && ps.num_drts == 3 &&
	      !ps.num_rgts && ps.routing_modes_supported == 0x83,
	      "5700h %d: map %llx, %u DRTs, %u RGTs, modes %02xh", n,
	      (unsigned long long)ps.gae_support_map, ps.num_drts, ps.num_rgts,
	      ps.routing_modes_supported);

	/* Get PBR Link Partner Info, Tables 7-118 and 7-119 */
	put16(id + 0, sim->sw[1].vendor);
	put16(id + 2, sim->sw[1].device);
	put64(id + 8, SIM_SERIAL + 1);
	lreq[0] = 1;
	lreq[1] = 5;
	memset(lbuf, 0xa5, sizeof(lbuf));
	n = cxlmi_cmd_fmapi_get_pbr_link_partner_info(ep, CXLMI_NO_TUNNEL,
						      (void *)lreq, lp);
	b = &lp->link_partner_info_list[0];
	CHECK(!n && lp->num_ports == 1 && b->port_id == 5 &&
	      b->far_end_port_id == 4 && b->pid_device_type == 0x040 &&
	      !memcmp(b->link_partner_id, id, 16) &&
	      !memcmp(b->primary_fm_uuid, zero, 16) &&
	      !memcmp(b->secondary_fm_uuid, zero, 16),
	      "5702h %d: %u block(s), port %u, far port %u, PID and type %04xh",
	      n, lp->num_ports, b->port_id, b->far_end_port_id,
	      b->pid_device_type);
	/* the far switch is claimed, and its port sends what has changed */
	n = sim_claim(ep, &to1, 0, SIM_FM_PID, pbr_our_uuid, SIM_PID + 1, NULL);
	memset(lbuf, 0xa5, sizeof(lbuf));
	n |= cxlmi_cmd_fmapi_get_pbr_link_partner_info(ep, CXLMI_NO_TUNNEL,
						       (void *)lreq, lp);
	CHECK(!n && b->pid_device_type == 0x040 &&
	      !memcmp(b->primary_fm_uuid, pbr_our_uuid, 16) &&
	      !memcmp(b->secondary_fm_uuid, zero, 16),
	      "5702h %d after a claim of the far switch: PID and type %04xh, "
	      "the primary FM UUID %s", n, b->pid_device_type,
	      memcmp(b->primary_fm_uuid, pbr_our_uuid, 16) ? "not the FM's" :
	      "the FM's");
	/* so does a PID of the port that changes */
	sim_port_pid(sim, 1, 4, 0x041);
	memset(lbuf, 0xa5, sizeof(lbuf));
	n = cxlmi_cmd_fmapi_get_pbr_link_partner_info(ep, CXLMI_NO_TUNNEL,
						      (void *)lreq, lp);
	CHECK(!n && b->pid_device_type == 0x041 &&
	      !memcmp(b->primary_fm_uuid, pbr_our_uuid, 16) &&
	      !memcmp(b->secondary_fm_uuid, zero, 16),
	      "5702h %d after the PID of the far port changed: PID and type "
	      "%04xh", n, b->pid_device_type);
	/* and the far switch read the same of this one */
	put16(id + 0, sim->sw[0].vendor);
	put16(id + 2, sim->sw[0].device);
	put64(id + 8, SIM_SERIAL);
	lreq[1] = 4;
	memset(lbuf, 0xa5, sizeof(lbuf));
	n = cxlmi_cmd_fmapi_get_pbr_link_partner_info(ep, &to1, (void *)lreq,
						      lp);
	CHECK(!n && lp->num_ports == 1 && b->port_id == 4 &&
	      b->far_end_port_id == 5 && b->pid_device_type == 0x020 &&
	      !memcmp(b->link_partner_id, id, 16) &&
	      !memcmp(b->primary_fm_uuid, pbr_our_uuid, 16),
	      "5702h of the far switch %d: port %u, far port %u, PID and type %04xh",
	      n, b->port_id, b->far_end_port_id, b->pid_device_type);
	/* "the latest" VDM: none comes over a link that is down */
	sim_link_set(sim, 0, 5, false);
	sim_port_pid(sim, 1, 4, 0x042);
	lreq[1] = 5;
	n = cxlmi_cmd_fmapi_get_pbr_link_partner_info(ep, CXLMI_NO_TUNNEL,
						      (void *)lreq, lp);
	CHECK(!n && b->pid_device_type == 0x041,
	      "5702h %d with the link down: PID and type %04xh", n,
	      b->pid_device_type);
	sim_link_set(sim, 0, 5, true);
	n = cxlmi_cmd_fmapi_get_pbr_link_partner_info(ep, CXLMI_NO_TUNNEL,
						      (void *)lreq, lp);
	CHECK(!n && b->pid_device_type == 0x042,
	      "5702h %d with the link up again: PID and type %04xh", n,
	      b->pid_device_type);
	/* ports with nothing to read: not there, no PBR link, no VDM yet */
	for (int i = 0; i < 3; i++) {
		static const uint8_t port[] = { 9, 8, 4 };

		lreq[0] = 2;
		lreq[1] = 5;
		lreq[2] = port[i];
		n = cxlmi_cmd_fmapi_get_pbr_link_partner_info(ep,
				CXLMI_NO_TUNNEL, (void *)lreq, lp);
		CHECK(n == CXLMI_RET_INPUT, "5702h of ports 5 and %u: %d",
		      port[i], n);
	}

	/* Get PID Target List, Tables 7-121 and 7-122 */
	treq.start_index = 0;
	treq.num_targets = 8;
	memset(tbuf, 0xa5, sizeof(tbuf));
	n = cxlmi_cmd_fmapi_get_pid_target_list(ep, CXLMI_NO_TUNNEL, &treq, tl);
	CHECK(!n && tl->total_num_targets == 4 && tl->num_targets == 4,
	      "5703h %d: %u of %u targets", n, tl->num_targets,
	      tl->total_num_targets);
	if (!n && tl->num_targets == 4) {
		static const struct {
			uint8_t type, vcs, port;
			uint16_t pid;
		} want[4] = {
			{ 1, 3, 0, 0x100 }, { 0, 0, 4, 0xfff },
			{ 0, 0, 5, 0x020 }, { 2, 0, 8, 0xfff },
		};

		for (int i = 0; i < 4; i++) {
			struct cxlmi_cmd_fmapi_pid_target *t = &tl->target_list[i];

			CHECK(t->target_id == i && t->target_type == want[i].type &&
			      !t->instance_id &&
			      (want[i].type != 1 || t->vcs_id == want[i].vcs) &&
			      t->phys_port_id == want[i].port &&
			      t->pid == want[i].pid,
			      "target %d: ID %u, type %u, port %u, PID %03xh", i,
			      t->target_id, t->target_type, t->phys_port_id,
			      t->pid);
		}
	}
	treq.start_index = 2;
	treq.num_targets = 1;
	memset(tbuf, 0xa5, sizeof(tbuf));
	n = cxlmi_cmd_fmapi_get_pid_target_list(ep, CXLMI_NO_TUNNEL, &treq, tl);
	CHECK(!n && tl->total_num_targets == 4 && tl->num_targets == 1 &&
	      tl->target_list[0].target_id == 2 &&
	      tl->target_list[0].phys_port_id == 5,
	      "5703h %d from target 2, one: %u of %u, ID %u", n,
	      tl->num_targets, tl->total_num_targets,
	      tl->target_list[0].target_id);
	treq.start_index = 4;
	treq.num_targets = 8;
	n = cxlmi_cmd_fmapi_get_pid_target_list(ep, CXLMI_NO_TUNNEL, &treq, tl);
	CHECK(!n && tl->total_num_targets == 4 && !tl->num_targets,
	      "5703h %d from past the last target: %u of %u", n,
	      tl->num_targets, tl->total_num_targets);

	/* Get Table Descriptors, Tables 7-129 and 7-130 */
	dreq.start_index = 0;
	dreq.num_descriptors = 4;
	memset(dbuf, 0xa5, sizeof(dbuf));
	n = cxlmi_cmd_fmapi_get_table_descriptors(ep, CXLMI_NO_TUNNEL, &dreq,
						  td);
	CHECK(!n && !td->start_index && td->num_descriptors == 3,
	      "5707h %d: %u descriptors from %u", n, td->num_descriptors,
	      td->start_index);
	if (!n && td->num_descriptors == 3) {
		/* ports 0 and 4 on DRT 0, port 8 on DRT 1, port 5 on DRT 2 */
		static const uint8_t mask[3][2] = {
			{ 0x11, 0x00 }, { 0x00, 0x01 }, { 0x20, 0x00 }
		};

		for (int i = 0; i < 3; i++) {
			struct cxlmi_cmd_fmapi_table_descriptor *d =
				&td->table_descriptors_list[i];

			CHECK(!d->table_type && d->table_index == i &&
			      d->active_port_mask[0] == mask[i][0] &&
			      d->active_port_mask[1] == mask[i][1] &&
			      !memcmp(d->active_port_mask + 2, zero, 16) &&
			      !memcmp(d->active_port_mask + 18, zero, 14),
			      "descriptor %d: type %u, index %u, ports %02x %02x",
			      i, d->table_type, d->table_index,
			      d->active_port_mask[0], d->active_port_mask[1]);
		}
	}
	dreq.start_index = 2;
	dreq.num_descriptors = 4;
	n = cxlmi_cmd_fmapi_get_table_descriptors(ep, CXLMI_NO_TUNNEL, &dreq,
						  td);
	CHECK(!n && td->start_index == 2 && td->num_descriptors == 1 &&
	      td->table_descriptors_list[0].table_index == 2,
	      "5707h %d from descriptor 2: %u from %u", n, td->num_descriptors,
	      td->start_index);
	dreq.start_index = 3;
	n = cxlmi_cmd_fmapi_get_table_descriptors(ep, CXLMI_NO_TUNNEL, &dreq,
						  td);
	CHECK(!n && !td->num_descriptors,
	      "5707h %d from past the last descriptor: %u", n,
	      td->num_descriptors);

	/* a command the simulator has not is Unsupported, and counted */
	{
		struct cxlmi_cmd_get_response_msg_limit_rsp limit;

		n = cxlmi_cmd_get_response_msg_limit(ep, CXLMI_NO_TUNNEL,
						     &limit);
		CHECK(n == CXLMI_RET_UNSUPPORTED && sim->unmodelled == 1,
		      "a command that is not modelled: %d, %u counted", n,
		      sim->unmodelled);
	}
	CHECK(!sim->unmatched && !sim->lost, "%u unmatched, %u lost",
	      sim->unmatched, sim->lost);

	sim_free(sim);
	fmd_ctx_free(ctx);
	report("the simulator: what is read of a switch", before);
}

/* the Nth request of an opcode to a switch is lost, or fails */
static void test_sim_faults(void)
{
	DEFINE_CXLMI_TUNNEL(to1, { CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	struct cxlmi_cmd_identify_pbr_component_rsp pc;
	const struct sim_log_entry *e;
	int before = failures, n[4];
	struct cxlmi_endpoint *ep;
	struct sim_fabric *sim;
	struct fmd_ctx *ctx;

	ctx = new_ctx();
	ep = new_device(ctx);
	sim = sim_line(ep, 2);
	sim_own(sim, 0, SIM_PID, SIM_FM_PID, pbr_our_uuid);

	/* the second 0700h to whichever switch is dropped */
	CHECK(!sim_fault(sim, SIM_ANY, 0x0700, 2, SIM_FAULT_DROP, 0),
	      "a fault is not taken");
	for (int i = 0; i < 3; i++)
		n[i] = cxlmi_cmd_identify_pbr_component(ep,
				i == 1 ? &to1 : CXLMI_NO_TUNNEL, &pc);
	CHECK(!n[0] && sim_no_reply(n[1]) && !n[2] && sim->faults == 1 &&
	      sim->lost == 1 && !sim->sw[1].requests,
	      "the second 0700h dropped: %d, %d and %d, %u fault(s)", n[0],
	      n[1], n[2], sim->faults);

	/* the first 0701h to the second switch fails, and is not carried out */
	sim_fault(sim, 1, 0x0701, 1, SIM_FAULT_RC, CXLMI_RET_BUSY);
	n[0] = sim_claim(ep, CXLMI_NO_TUNNEL, 2, 0, NULL, 0x011, NULL);
	n[1] = sim_claim(ep, &to1, 0, SIM_FM_PID, pbr_our_uuid, SIM_PID + 1,
			 NULL);
	e = sim_last(sim);
	CHECK(!n[0] && n[1] == CXLMI_RET_BUSY && sim->faults == 2 &&
	      sim->sw[0].pid == 0x011 && sim->sw[1].primary_pid == 0xfff &&
	      sim->sw[1].pid == 0xfff && e && e->sw == 1 && e->replied &&
	      e->rc == CXLMI_RET_BUSY,
	      "a 0701h answered Busy: %d and %d, %u fault(s), primary %03xh",
	      n[0], n[1], sim->faults, sim->sw[1].primary_pid);
	/* it fired once */
	n[1] = sim_claim(ep, &to1, 0, SIM_FM_PID, pbr_our_uuid, SIM_PID + 1,
			 NULL);
	CHECK(!n[1] && sim->sw[1].pid == SIM_PID + 1 && sim->faults == 2,
	      "the next 0701h: %d, PID %03xh", n[1], sim->sw[1].pid);

	/* a reply that is lost: the command was carried out */
	sim_fault(sim, 1, 0x0701, 1, SIM_FAULT_DROP_REPLY, 0);
	n[0] = sim_claim(ep, &to1, 2, 0, NULL, 0x022, NULL);
	e = sim_last(sim);
	n[1] = cxlmi_cmd_identify_pbr_component(ep, &to1, &pc);
	CHECK(sim_no_reply(n[0]) && !n[1] && pc.pid == 0x022 &&
	      sim->faults == 3 && sim->lost == 2 && e && e->sw == 1 &&
	      !e->replied,
	      "a 0701h whose reply is lost: %d, then 0700h %d with PID %03xh",
	      n[0], n[1], pc.pid);

	/* a request the gate refuses is not one of the N */
	sim_own(sim, 1, 0x022, 0x003, pbr_other_uuid);
	sim_fault(sim, 1, 0x5700, 1, SIM_FAULT_RC, CXLMI_RET_INTERNAL);
	{
		struct cxlmi_cmd_fmapi_identify_pbr_switch_rsp ps;

		n[0] = cxlmi_cmd_fmapi_identify_pbr_switch(ep, &to1, &ps);
		sim_own(sim, 1, 0x022, SIM_FM_PID, pbr_our_uuid);
		n[1] = cxlmi_cmd_fmapi_identify_pbr_switch(ep, &to1, &ps);
		n[2] = cxlmi_cmd_fmapi_identify_pbr_switch(ep, &to1, &ps);
		CHECK(n[0] == CXLMI_RET_UNSUPPORTED &&
		      n[1] == CXLMI_RET_INTERNAL && !n[2] && sim->faults == 4,
		      "a fault behind the gate: %d, %d and %d, %u fault(s)",
		      n[0], n[1], n[2], sim->faults);
	}

	/* no more of them than there is room for */
	for (int i = 0; i < SIM_MAX_FAULTS; i++)
		n[0] = sim_fault(sim, 0, 0x5703, 1, SIM_FAULT_DROP, 0);
	CHECK(!n[0] && sim_fault(sim, 0, 0x5703, 1, SIM_FAULT_DROP, 0) == -1,
	      "more faults taken than there is room for");
	CHECK(!sim->unmatched && !sim->unmodelled,
	      "%u unmatched, %u unmodelled", sim->unmatched, sim->unmodelled);

	sim_free(sim);
	fmd_ctx_free(ctx);
	report("the simulator: faults", before);
}

/* a switch as any fabric manager reads one: its ports, and no VCS */
static void test_sim_switch(void)
{
	DEFINE_CXLMI_TUNNEL(to1, { CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	uint8_t preq[1 + 5] = { 5, 0, 4, 5, 8, 9 }, pbuf[4 + 5 * 0x10];
	struct cxlmi_cmd_fmapi_get_phys_port_state_rsp *ps = (void *)pbuf;
	uint8_t vreq[3 + 2] = { 0, 4, 2, 0, 7 }, vbuf[4 + 2 * (4 + 4 * 4)];
	struct cxlmi_cmd_fmapi_get_vcs_info_rsp *vi = (void *)vbuf;
	struct cxlmi_cmd_fmapi_identify_sw_device_rsp id;
	struct cxlmi_cmd_fmapi_vcs_info_block *vb;
	int before = failures, n, bits = 0;
	struct cxlmi_endpoint *ep;
	struct sim_fabric *sim;
	struct fmd_ctx *ctx;
	uint16_t cel[64];

	ctx = new_ctx();
	ep = new_device(ctx);
	sim = sim_line(ep, 2);
	sim_own(sim, 0, SIM_PID, SIM_FM_PID, pbr_our_uuid);

	/* Identify Switch Device, Table 7-18 */
	memset(&id, 0xa5, sizeof(id));
	n = cxlmi_cmd_fmapi_identify_sw_device(ep, CXLMI_NO_TUNNEL, &id);
	for (int i = 0; i < 256; i++)
		bits += !!(id.active_port_bitmask[i / 8] & (1 << (i % 8)));
	CHECK(!n && id.num_physical_ports == 4 && !id.num_vcs && bits == 4 &&
	      id.active_port_bitmask[0] == 0x31 &&
	      id.active_port_bitmask[1] == 0x01 && !id.num_total_vppb &&
	      !id.num_active_vppb && !id.ingress_port_id,
	      "5100h %d: %u port(s), %d active, %u VCS(s)", n,
	      id.num_physical_ports, bits, id.num_vcs);
	for (int i = 0; i < 32; i++)
		bits += id.active_vcs_bitmask[i];
	CHECK(bits == 4, "5100h: a VCS is active");

	/*
	 * Get Physical Port State, Table 7-21: a Host Edge Port, a Fabric
	 * Port with no link, one with a link, a Downstream Edge Port, and a
	 * port there is not
	 */
	memset(pbuf, 0xa5, sizeof(pbuf));
	n = cxlmi_cmd_fmapi_get_phys_port_state(ep, CXLMI_NO_TUNNEL,
						(void *)preq, ps);
	CHECK(!n && ps->num_ports == 5, "5101h %d: %u port(s)", n,
	      ps->num_ports);
	if (!n && ps->num_ports == 5) {
		CHECK(ps->ports[0].port_id == 0 &&
		      (ps->ports[0].config_state & 0xf) == 0x4 &&
		      !ps->ports[0].conn_dev_type,
		      "5101h: the Host Edge Port: state %xh",
		      ps->ports[0].config_state);
		CHECK(ps->ports[1].port_id == 4 &&
		      (ps->ports[1].config_state & 0xf) == 0x5 &&
		      !ps->ports[1].conn_dev_type &&
		      ps->ports[1].ltssm_state == 0x00 &&
		      (ps->ports[1].port_cxl_ver_bitmask & 0x10),
		      "5101h: a Fabric Port with no link: state %xh, device "
		      "%02xh, LTSSM %02xh", ps->ports[1].config_state,
		      ps->ports[1].conn_dev_type, ps->ports[1].ltssm_state);
		CHECK(ps->ports[2].port_id == 5 &&
		      (ps->ports[2].config_state & 0xf) == 0x5 &&
		      ps->ports[2].conn_dev_type == 0x06 &&
		      ps->ports[2].ltssm_state == 0x04 &&
		      ps->ports[2].negotiated_link_width == 0x10 &&
		      (ps->ports[2].link_state & 0x4),
		      "5101h: a Fabric Port with a link: state %xh, device "
		      "%02xh, LTSSM %02xh", ps->ports[2].config_state,
		      ps->ports[2].conn_dev_type, ps->ports[2].ltssm_state);
		CHECK(ps->ports[3].port_id == 8 &&
		      (ps->ports[3].config_state & 0xf) == 0x3 &&
		      !ps->ports[3].conn_dev_type &&
		      !(ps->ports[3].conn_dev_cxl_ver & 0xf),
		      "5101h: the Downstream Edge Port: state %xh, device %02xh",
		      ps->ports[3].config_state, ps->ports[3].conn_dev_type);
		CHECK(ps->ports[4].port_id == 9 &&
		      (ps->ports[4].config_state & 0xf) == 0xf,
		      "5101h: a port there is not: state %xh",
		      ps->ports[4].config_state);
	}
	/* a link that is down: nothing is detected on the port */
	sim_link_set(sim, 0, 5, false);
	preq[0] = 1;
	preq[1] = 5;
	n = cxlmi_cmd_fmapi_get_phys_port_state(ep, CXLMI_NO_TUNNEL,
						(void *)preq, ps);
	CHECK(!n && ps->num_ports == 1 && !ps->ports[0].conn_dev_type &&
	      ps->ports[0].ltssm_state == 0x00,
	      "5101h %d of a link that is down: device %02xh, LTSSM %02xh", n,
	      ps->ports[0].conn_dev_type, ps->ports[0].ltssm_state);
	sim_link_set(sim, 0, 5, true);

	/* Get Virtual CXL Switch Info, Table 7-34: it has no VCS */
	memset(vbuf, 0xa5, sizeof(vbuf));
	n = cxlmi_cmd_fmapi_get_vcs_info(ep, CXLMI_NO_TUNNEL, (void *)vreq, vi);
	vb = n ? NULL : cxlmi_fmapi_vcs_info_block(vi, 4, 1);
	CHECK(!n && vi->num_vcs == 2 && vb && vb->vcs_id == 7 &&
	      vb->vcs_state == 0xff && !vb->num_vppbs,
	      "5200h %d: %u block(s), the second of VCS %d in state %02xh", n,
	      vi->num_vcs, vb ? vb->vcs_id : -1, vb ? vb->vcs_state : 0);

	/* they are of the commands its primary FM is told it has */
	n = sim_cel(ep, CXLMI_NO_TUNNEL, cel, 64);
	CHECK(sim_cel_has(cel, n, 0x5100) && sim_cel_has(cel, n, 0x5101) &&
	      sim_cel_has(cel, n, 0x5200), "the CEL of %d commands lacks one",
	      n);
	/* and no command another FM is answered */
	n = cxlmi_cmd_fmapi_identify_sw_device(ep, &to1, &id);
	CHECK(n == CXLMI_RET_UNSUPPORTED && sim->sw[1].refused == 1,
	      "5100h to a switch that is nobody's: %d", n);
	n = cxlmi_cmd_fmapi_get_phys_port_state(ep, &to1, (void *)preq, ps);
	CHECK(n == CXLMI_RET_UNSUPPORTED && sim->sw[1].refused == 2,
	      "5101h to a switch that is nobody's: %d", n);
	CHECK(!sim->unmatched && !sim->unmodelled && !sim->lost,
	      "%u unmatched, %u unmodelled, %u lost", sim->unmatched,
	      sim->unmodelled, sim->lost);

	sim_free(sim);
	fmd_ctx_free(ctx);
	report("the simulator: the ports of a switch, and no VCS", before);
}

/*
 * cxl-fmd on a simulated fabric: fmd_discover() and fmd_rescan() find the
 * switches behind the one on the endpoint (fmd_pbr_sync()).
 */

/* switch @i of a simulated fabric in the topology, NULL if it is not there */
static struct fmd_switch *crawl_switch(struct fmd_ctx *ctx, int i)
{
	char id[FMD_MAX_ID_LEN];

	device_id(id, sizeof(id), SIM_SERIAL + i);
	return fmd_topology_find_switch(&ctx->topology, id);
}

/*
 * How many of the requests from the @from-th on reached switch @sw
 * (SIM_ANY: whichever, or none) with @opcode (0: any) along @path (NULL:
 * any)
 */
static unsigned int crawl_count(const struct sim_fabric *sim, unsigned int from,
				int sw, uint16_t opcode,
				const struct fmd_path *path)
{
	unsigned int n = 0;

	for (unsigned int i = from; i < sim->nlog && i < SIM_LOG_MAX; i++) {
		const struct sim_log_entry *e = &sim->log[i];

		if ((sw == SIM_ANY || e->sw == sw) &&
		    (!opcode || e->opcode == opcode) &&
		    (!path || fmd_path_equal(&e->path, path)))
			n++;
	}
	return n;
}

/*
 * The opcode of the first of the requests from the @from-th on that
 * reached switch @sw, 0 if none did
 */
static uint16_t crawl_first(const struct sim_fabric *sim, unsigned int from,
			    int sw)
{
	for (unsigned int i = from; i < sim->nlog && i < SIM_LOG_MAX; i++) {
		if (sim->log[i].sw == sw)
			return sim->log[i].opcode;
	}
	return 0;
}

/* whether @sw is behind port @port of @via, on its endpoint, along @path */
static bool crawl_behind(const struct fmd_switch *sw,
			 const struct fmd_switch *via, uint8_t port,
			 const struct fmd_path *path)
{
	return sw && via && sw->base.ep == via->base.ep &&
	       fmd_path_equal(&sw->path, path) &&
	       !strcmp(sw->pbr.parent, via->base.id) &&
	       sw->pbr.parent_port == port;
}

/* how many ports @sw has in the topology */
static int crawl_ports(const struct fmd_switch *sw)
{
	const struct fmd_component *child;
	int n = 0;

	fmd_for_each_child_type(&sw->base, child, FMD_COMPONENT_PORT)
		n++;
	return n;
}

/*
 * S0, this FM's, and S1 behind its port 5, which is not: nobody's with no
 * PID (mode 0), nobody's with a PID (1), another FM's (2), and nobody's
 * with a PID under --pbr-manage and with a journal (3). S1 is found by
 * the Link Partner ID port 5 received, asked who it is and whose, and
 * only observed: nothing is written to it.
 */
static void test_crawl_observe(void)
{
	const struct fmd_path out5 = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	int before = failures;

	for (int mode = 0; mode < 4; mode++) {
		struct fmd_switch *s0, *s1;
		struct cxlmi_endpoint *ep;
		struct sim_fabric *sim;
		struct fmd_ctx *ctx;
		char dir[64] = "";
		unsigned int n0;
		int rc;

		if (mode == 3) {
			journal_tmpdir(dir, sizeof(dir));
			ctx = pbr_journal_ctx(dir);
			ctx->config.pbr_manage = true;
		} else {
			ctx = new_pbr_ctx();
		}
		ep = new_device(ctx);
		sim = sim_line(ep, 2);
		sim_own(sim, 0, SIM_PID, SIM_FM_PID, pbr_our_uuid);
		if (mode == 1 || mode == 3)
			sim_own(sim, 1, SIM_PID + 1, SIM_PID_NONE, NULL);
		else if (mode == 2)
			sim_own(sim, 1, SIM_PID + 1, 0x003, pbr_other_uuid);

		rc = fmd_discover(ctx);
		s0 = crawl_switch(ctx, 0);
		s1 = crawl_switch(ctx, 1);
		CHECK(rc == 1 && s0 && s1 &&
		      ctx->topology.root->switch_count == 2,
		      "mode %d: fmd_discover %d: %d switch(es), the second %s",
		      mode, rc, ctx->topology.root->switch_count,
		      s1 ? "found" : "not found");
		if (!s0 || !s1)
			goto next;
		CHECK(s0->pbr.owner == FMD_PBR_SELF &&
		      s0->pbr.state == FMD_PBR_STATE_READ &&
		      !fmd_path_len(&s0->path) && !s0->pbr.parent[0] &&
		      crawl_ports(s0) == 4,
		      "mode %d: the first switch: owner %d, state %d, %d port(s)",
		      mode, s0->pbr.owner, s0->pbr.state, crawl_ports(s0));
		CHECK(s1->pbr.owner == (mode == 2 ? FMD_PBR_OTHER :
						   FMD_PBR_UNOWNED) &&
		      s1->pbr.state == FMD_PBR_STATE_IDENTIFIED &&
		      fmd_pbr_observe_only(s1) && !crawl_ports(s1) &&
		      s1->pbr.id.pid == (mode ? SIM_PID + 1 : 0xfff),
		      "mode %d: the second: owner %d, state %d, PID %03xh, %d "
		      "port(s)", mode, s1->pbr.owner, s1->pbr.state,
		      s1->pbr.id.pid, crawl_ports(s1));
		CHECK(crawl_behind(s1, s0, 5, &out5) &&
		      s1->identify.serial_num == SIM_SERIAL + 1,
		      "mode %d: the second is not behind port 5 of the first, "
		      "along [PBR_PORT 5]: behind %s port %u, %d hop(s)", mode,
		      s1->pbr.parent, s1->pbr.parent_port,
		      fmd_path_len(&s1->path));
		/* Identify and Identify PBR Component, out port 5, and no more */
		CHECK(sim->sw[1].requests == 2 && !sim->sw[1].refused &&
		      crawl_count(sim, 0, 1, 0x0001, &out5) == 1 &&
		      crawl_count(sim, 0, 1, 0x0700, &out5) == 1,
		      "mode %d: the second was sent %u command(s) and refused "
		      "%u: not 0001h and 0700h along [PBR_PORT 5] alone", mode,
		      sim->sw[1].requests, sim->sw[1].refused);
		CHECK(!crawl_count(sim, 0, SIM_ANY, 0x0701, NULL) &&
		      !fmd_journal_open_ops(ctx),
		      "mode %d: a Claim Ownership was sent", mode);
		CHECK(!sim->unmatched && !sim->over_limit && !sim->gated &&
		      !sim->lost && !sim->invalid,
		      "mode %d: %u unmatched, %u over the limit, %u gated, %u "
		      "lost, %u invalid", mode, sim->unmatched, sim->over_limit,
		      sim->gated, sim->lost, sim->invalid);

		/* a re-scan asks it whose it is, along its path, and no more */
		n0 = sim->nlog;
		rc = fmd_rescan(ctx);
		CHECK(rc == 0 && ctx->topology.root->switch_count == 2 &&
		      crawl_switch(ctx, 1) == s1 &&
		      crawl_count(sim, n0, 1, 0, NULL) == 1 &&
		      crawl_count(sim, n0, 1, 0x0700, &out5) == 1 &&
		      crawl_behind(s1, s0, 5, &out5) &&
		      s1->pbr.state == FMD_PBR_STATE_IDENTIFIED &&
		      !crawl_count(sim, 0, SIM_ANY, 0x0701, NULL),
		      "mode %d: a re-scan: %d, %u command(s) to the second, "
		      "behind %s port %u", mode, rc,
		      crawl_count(sim, n0, 1, 0, NULL), s1->pbr.parent,
		      s1->pbr.parent_port);
next:
		sim_free(sim);
		fmd_ctx_free(ctx);
		if (dir[0])
			journal_rmdir(dir);
	}
	report("PBR crawl: a switch behind its own that is not this FM's is "
	       "identified, and only observed", before);
}

/*
 * S0 and S1 behind its port 5, both this FM's, with no --pbr-manage: S1 is
 * read. Along the path out port 5 when the DRTs do not route its PID
 * (mode 0), or route it there and not back (2); along the path of its PID
 * alone when they route it both ways (1), as a fabric that was configured
 * before has it.
 */
static void test_crawl_read(void)
{
	const struct fmd_path out5 = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	const struct fmd_path pid1 = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID,
						SIM_PID + 1 });
	static const uint16_t reads[] = { 0x5100, 0x5101, 0x5702, 0x5703,
					  0x5707 };
	int before = failures;

	for (int mode = 0; mode < 3; mode++) {
		const struct fmd_path *want = mode == 1 ? &pid1 : &out5;
		struct fmd_ctx *ctx = new_pbr_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct sim_fabric *sim = sim_line(ep, 2);
		const struct fmd_component *child;
		struct fmd_switch *s0, *s1;
		struct fmd_port *p4, *p5;
		unsigned int n0;
		bool ok = true;
		int rc;

		sim_own_all(sim);
		/* there, out port 5 of the first; back, out port 4 of the second */
		if (mode)
			sim_drt_set(sim, 0, 0, SIM_PID + 1, SIM_DRT_PORT, 5);
		if (mode == 1)
			sim_drt_set(sim, 1, 0, SIM_PID, SIM_DRT_PORT, 4);

		rc = fmd_discover(ctx);
		s0 = crawl_switch(ctx, 0);
		s1 = crawl_switch(ctx, 1);
		CHECK(rc == 1 && s0 && s1 &&
		      ctx->topology.root->switch_count == 2,
		      "mode %d: fmd_discover %d: %d switch(es)", mode, rc,
		      ctx->topology.root->switch_count);
		if (!s0 || !s1)
			goto next;
		CHECK(s1->pbr.owner == FMD_PBR_SELF &&
		      s1->pbr.state == FMD_PBR_STATE_READ &&
		      !s1->pbr.incomplete && s1->pbr.ident_valid &&
		      s1->pbr.targets_valid && s1->pbr.ntargets == 4 &&
		      s1->pbr.tables_valid && s1->pbr.ntables == 1 &&
		      crawl_ports(s1) == 4,
		      "mode %d: the second: owner %d, state %d, %d target(s), "
		      "%d table(s), %d port(s)", mode, s1->pbr.owner,
		      s1->pbr.state, s1->pbr.ntargets, s1->pbr.ntables,
		      crawl_ports(s1));
		CHECK(crawl_behind(s1, s0, 5, want),
		      "mode %d: the second: behind %s port %u, %d hop(s), the "
		      "first of type %u to %03xh", mode, s1->pbr.parent,
		      s1->pbr.parent_port, fmd_path_len(&s1->path),
		      s1->path.hop[0].type, s1->path.hop[0].id);
		/* found out port 5, asked along its PID alone, then read */
		CHECK(crawl_count(sim, 0, 1, 0x0001, &out5) == 1 &&
		      crawl_count(sim, 0, 1, 0x0700, &out5) == 1 &&
		      crawl_count(sim, 0, SIM_ANY, 0x0001, &pid1) == 1 &&
		      crawl_count(sim, 0, 1, 0x0001, &pid1) == (mode != 0),
		      "mode %d: %u 0001h and %u 0700h out port 5, %u 0001h to "
		      "its PID", mode, crawl_count(sim, 0, 1, 0x0001, &out5),
		      crawl_count(sim, 0, 1, 0x0700, &out5),
		      crawl_count(sim, 0, SIM_ANY, 0x0001, &pid1));
		for (size_t i = 0; i < sizeof(reads) / sizeof(reads[0]); i++)
			ok &= crawl_count(sim, 0, 1, reads[i], want) >= 1 &&
			      crawl_count(sim, 0, 1, reads[i], want) ==
			      crawl_count(sim, 0, 1, reads[i], NULL);
		CHECK(ok, "mode %d: the second was not read along its path alone",
		      mode);
		/* no route: Invalid Input; no way back: no reply */
		CHECK(sim->invalid == (mode == 0) && sim->lost == (mode == 2) &&
		      !sim->unmatched && !sim->over_limit && !sim->gated,
		      "mode %d: %u invalid, %u lost, %u unmatched, %u over the "
		      "limit, %u gated", mode, sim->invalid, sim->lost,
		      sim->unmatched, sim->over_limit, sim->gated);
		/* nothing is written, and the non-PBR switch commands are read */
		CHECK(!crawl_count(sim, 0, SIM_ANY, 0x0701, NULL) &&
		      sim->unmodelled == 2 &&
		      crawl_count(sim, 0, 0, 0x0003, NULL) == 1 &&
		      crawl_count(sim, 0, 0, 0x0104, NULL) == 1,
		      "mode %d: %u command(s) the simulator has not, %u claim(s)",
		      mode, sim->unmodelled,
		      crawl_count(sim, 0, SIM_ANY, 0x0701, NULL));
		/* what its path can carry: 256 bytes less one Fabric Crawl Out */
		ok = s1->base.msg_limit == 256 - 18;
		fmd_for_each_child_type(&s1->base, child, FMD_COMPONENT_PORT)
			ok &= child->ep == ep && child->msg_limit == 256 - 18;
		CHECK(ok && s0->base.msg_limit == 256,
		      "mode %d: the limits: %u for the first, %u for the second",
		      mode, s0->base.msg_limit, s1->base.msg_limit);
		/* each end of the link is the peer of the other */
		p5 = fmd_switch_find_port(s0, 5);
		p4 = fmd_switch_find_port(s1, 4);
		CHECK(p5 && p4 && fmd_port_peer(&ctx->topology, p5) == p4 &&
		      fmd_port_peer(&ctx->topology, p4) == p5 &&
		      fmd_port_isl(&ctx->topology, p5) &&
		      fmd_port_isl(&ctx->topology, p4),
		      "mode %d: the link is not one between the two switches",
		      mode);

		/* a re-scan reads it again, along its path, and finds no more */
		n0 = sim->nlog;
		rc = fmd_rescan(ctx);
		ok = true;
		for (size_t i = 0; i < sizeof(reads) / sizeof(reads[0]); i++)
			ok &= crawl_count(sim, n0, 1, reads[i], want) >= 1 &&
			      crawl_count(sim, n0, 1, reads[i], want) ==
			      crawl_count(sim, n0, 1, reads[i], NULL);
		CHECK(rc == 0 && ok && crawl_switch(ctx, 1) == s1 &&
		      ctx->topology.root->switch_count == 2 &&
		      !crawl_count(sim, n0, 1, 0x0001, &out5) &&
		      crawl_behind(s1, s0, 5, want) &&
		      s1->pbr.state == FMD_PBR_STATE_READ,
		      "mode %d: a re-scan: %d, %d switch(es), %u 0001h out port 5",
		      mode, rc, ctx->topology.root->switch_count,
		      crawl_count(sim, n0, 1, 0x0001, &out5));
		/*
		 * Asked by its PID again while it is reached out the port;
		 * and when it is reached by its PID, who answers there now,
		 * before anything else is sent there
		 */
		CHECK(crawl_count(sim, n0, SIM_ANY, 0x0001, &pid1) == 1 &&
		      (mode != 1 || crawl_first(sim, n0, 1) == 0x0001),
		      "mode %d: a re-scan: %u 0001h to its PID", mode,
		      crawl_count(sim, n0, SIM_ANY, 0x0001, &pid1));

		if (mode == 1)
			goto next;
		/*
		 * Routed since. It was asked by its PID twice, so one
		 * re-scan is let pass, and the next finds it there.
		 */
		sim_drt_set(sim, 0, 0, SIM_PID + 1, SIM_DRT_PORT, 5);
		sim_drt_set(sim, 1, 0, SIM_PID, SIM_DRT_PORT, 4);
		n0 = sim->nlog;
		fmd_rescan(ctx);
		CHECK(crawl_behind(s1, s0, 5, &out5) &&
		      !crawl_count(sim, n0, SIM_ANY, 0x0001, &pid1) &&
		      s1->pbr.reach_retry.failures == 2,
		      "mode %d: routed since: asked by its PID at the re-scan "
		      "to let pass (%u failure(s))", mode,
		      s1->pbr.reach_retry.failures);
		fmd_rescan(ctx);
		ok = crawl_behind(s1, s0, 5, &pid1) &&
		     !s1->pbr.reach_retry.failures;
		fmd_for_each_child_type(&s1->base, child, FMD_COMPONENT_PORT)
			ok &= child->ep == ep && child->msg_limit == 256 - 18;
		CHECK(ok && s1->pbr.state == FMD_PBR_STATE_READ &&
		      crawl_ports(s1) == 4,
		      "mode %d: routed since: %d hop(s), the first of type %u",
		      mode, fmd_path_len(&s1->path), s1->path.hop[0].type);
		n0 = sim->nlog;
		fmd_rescan(ctx);
		ok = true;
		for (size_t i = 0; i < sizeof(reads) / sizeof(reads[0]); i++)
			ok &= crawl_count(sim, n0, 1, reads[i], &pid1) >= 1;
		CHECK(ok && crawl_count(sim, n0, 1, 0, NULL) ==
		      crawl_count(sim, n0, 1, 0, &pid1) &&
		      crawl_count(sim, n0, SIM_ANY, 0x0001, &pid1) == 1 &&
		      crawl_first(sim, n0, 1) == 0x0001,
		      "mode %d: routed since: %u of %u command(s) to it by its "
		      "PID", mode, crawl_count(sim, n0, 1, 0, &pid1),
		      crawl_count(sim, n0, 1, 0, NULL));
next:
		sim_free(sim);
		fmd_ctx_free(ctx);
	}
	report("PBR crawl: its own switch behind another is read, by its PID "
	       "when the DRTs route it", before);
}

/*
 * Four switches in a line, all this FM's, none routed: the third is two
 * hops out, and the fourth would be three, which no request may have. It
 * is found once the third is reached by its PID.
 */
static void test_crawl_depth(void)
{
	const struct fmd_path out5 = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	const struct fmd_path out55 = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 5 },
					       { CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	const struct fmd_path pid2 = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID,
						SIM_PID + 2 });
	const struct fmd_path pid2out5 = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID,
						    SIM_PID + 2 },
						  { CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	struct fmd_ctx *ctx = new_pbr_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct sim_fabric *sim = sim_line(ep, 4);
	struct fmd_switch *s[4];
	int before = failures, rc;
	struct fmd_port *far;

	sim_own_all(sim);
	rc = fmd_discover(ctx);
	for (int i = 0; i < 4; i++)
		s[i] = crawl_switch(ctx, i);
	CHECK(rc == 1 && s[0] && s[1] && s[2] && !s[3] &&
	      ctx->topology.root->switch_count == 3,
	      "fmd_discover %d: %d switch(es)", rc,
	      ctx->topology.root->switch_count);
	if (!s[0] || !s[1] || !s[2])
		goto out;
	CHECK(crawl_behind(s[1], s[0], 5, &out5) &&
	      crawl_behind(s[2], s[1], 5, &out55) &&
	      s[2]->pbr.state == FMD_PBR_STATE_READ && crawl_ports(s[2]) == 4,
	      "the third: behind %s port %u, %d hop(s), state %d",
	      s[2]->pbr.parent, s[2]->pbr.parent_port,
	      fmd_path_len(&s[2]->path), s[2]->pbr.state);
	/* two Fabric Crawl Outs of 18 bytes */
	CHECK(s[2]->base.msg_limit == 256 - 36, "the limit of the third: %u",
	      s[2]->base.msg_limit);
	far = fmd_switch_find_port(s[2], 5);
	CHECK(!sim->sw[3].requests && !sim->sw[3].refused && !sim->over_limit &&
	      !sim->unmatched && far && far->lp.valid && far->lp_far,
	      "the fourth: sent %u command(s), %u over the limit, %u unmatched",
	      sim->sw[3].requests, sim->over_limit, sim->unmatched);

	/* the same at a re-scan */
	rc = fmd_rescan(ctx);
	CHECK(rc == 0 && !crawl_switch(ctx, 3) && !sim->sw[3].requests &&
	      !sim->over_limit, "a re-scan: %d, %u over the limit", rc,
	      sim->over_limit);

	/* the third routed, there and back through the second */
	sim_drt_set(sim, 0, 0, SIM_PID + 2, SIM_DRT_PORT, 5);
	sim_drt_set(sim, 1, 0, SIM_PID + 2, SIM_DRT_PORT, 5);
	sim_drt_set(sim, 2, 0, SIM_PID, SIM_DRT_PORT, 4);
	sim_drt_set(sim, 1, 0, SIM_PID, SIM_DRT_PORT, 4);
	/* asked by its PID twice before: one re-scan is let pass */
	rc = fmd_rescan(ctx);
	CHECK(rc == 0 && !crawl_switch(ctx, 3) &&
	      crawl_behind(s[2], s[1], 5, &out55),
	      "the third routed: the re-scan to let pass: %d", rc);
	rc = fmd_rescan(ctx);
	s[3] = crawl_switch(ctx, 3);
	CHECK(rc > 0 && s[3] && crawl_behind(s[2], s[1], 5, &pid2) &&
	      crawl_behind(s[1], s[0], 5, &out5),
	      "the third routed: a re-scan %d, the fourth %s, the third along "
	      "%d hop(s)", rc, s[3] ? "found" : "not found",
	      fmd_path_len(&s[2]->path));
	if (s[3])
		CHECK(crawl_behind(s[3], s[2], 5, &pid2out5) &&
		      s[3]->pbr.state == FMD_PBR_STATE_READ &&
		      crawl_ports(s[3]) == 4 && !far->lp_far &&
		      sim->sw[3].requests ==
		      crawl_count(sim, 0, 3, 0, &pid2out5),
		      "the fourth: behind %s port %u, %d hop(s), state %d",
		      s[3]->pbr.parent, s[3]->pbr.parent_port,
		      fmd_path_len(&s[3]->path), s[3]->pbr.state);
	CHECK(!sim->over_limit && !sim->unmatched && !sim->gated,
	      "%u over the limit, %u unmatched, %u gated", sim->over_limit,
	      sim->unmatched, sim->gated);
out:
	sim_free(sim);
	fmd_ctx_free(ctx);
	report("PBR crawl: paths of two layers at the most", before);
}

/*
 * A star: S1, S2 and S3 behind ports 4, 5 and 6 of S0, all this FM's, none
 * routed. A pass that may spend less than it takes to find them all stops,
 * and the next goes on after the port the last one looked at.
 */
static struct sim_fabric *sim_star(struct cxlmi_endpoint *ep)
{
	struct sim_fabric *sim = sim_new(ep, pbr_our_uuid);
	bool ok = sim && sim_add_switch(sim, SIM_SERIAL) == 0;

	for (int i = 0; ok && i < 3; i++)
		ok = sim_add_port(sim, 0, 4 + i, SIM_PORT_FABRIC);
	for (int i = 1; ok && i < 4; i++)
		ok = sim_add_switch(sim, SIM_SERIAL + i) == i &&
		     sim_add_port(sim, i, 4, SIM_PORT_FABRIC) &&
		     sim_add_port(sim, i, 8, SIM_PORT_DS_EDGE) &&
		     !sim_link(sim, 0, 3 + i, i, 4);
	if (!ok) {
		printf("FAIL  cannot make a simulated fabric\n");
		exit(1);
	}
	sim_own_all(sim);
	return sim;
}

static void test_crawl_budget(void)
{
	const struct fmd_path out[3] = {
		FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 4 }),
		FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 5 }),
		FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 6 }),
	};
	int before = failures;

	/*
	 * mode 0: enough for one switch a pass. mode 1: enough to begin one
	 * step, and the switch behind port 4 does not answer the first time.
	 */
	for (int mode = 0; mode < 2; mode++) {
		/* the switches there are after each pass */
		static const bool want[2][5][3] = {
			{ { 1, 0, 0 }, { 1, 1, 0 }, { 1, 1, 1 }, { 1, 1, 1 },
			  { 1, 1, 1 } },
			{ { 0, 0, 0 }, { 0, 1, 0 }, { 0, 1, 1 }, { 1, 1, 1 },
			  { 1, 1, 1 } },
		};
		struct fmd_ctx *ctx = new_pbr_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct sim_fabric *sim = sim_star(ep);
		struct fmd_switch *s0;
		int pass;

		ctx->pbr.budget = mode ? 1 : 10;
		if (mode)
			sim_fault(sim, 1, 0x0001, 1, SIM_FAULT_DROP, 0);

		for (pass = 0; pass < 5; pass++) {
			bool have[3], ok = true;
			unsigned int n0 = sim->nlog, spent = 0;

			if (pass)
				fmd_rescan(ctx);
			else
				fmd_discover(ctx);
			for (int i = 0; i < 3; i++) {
				have[i] = crawl_switch(ctx, 1 + i) != NULL;
				ok &= have[i] == want[mode][pass][i];
				/* a switch that is not found yet was sent nothing */
				if (!have[i] && !(mode && i == 0))
					ok &= !sim->sw[1 + i].requests;
				spent += crawl_count(sim, n0, SIM_ANY, 0x0001,
						     &out[i]);
			}
			CHECK(ok, "mode %d, pass %d: the switches behind ports "
			      "4, 5 and 6: %d, %d and %d", mode, pass, have[0],
			      have[1], have[2]);
			/* one switch is looked for in a pass at the most */
			CHECK(spent <= 1, "mode %d, pass %d: %u switches looked "
			      "for", mode, pass, spent);
			/* where the next pass goes on */
			s0 = crawl_switch(ctx, 0);
			if (pass < 2)
				CHECK(s0 && !strcmp(ctx->pbr.cursor.sw,
						    s0->base.id) &&
				      ctx->pbr.cursor.port == 4 + pass,
				      "mode %d, pass %d: stopped at %s port %d",
				      mode, pass, ctx->pbr.cursor.sw,
				      ctx->pbr.cursor.port);
		}
		/* each was looked for out its port once, but the one that failed */
		for (int i = 0; i < 3; i++)
			CHECK(crawl_count(sim, 0, SIM_ANY, 0x0001, &out[i]) ==
			      1 + (unsigned int)(mode && i == 0),
			      "mode %d: %u Identify out port %d", mode,
			      crawl_count(sim, 0, SIM_ANY, 0x0001, &out[i]),
			      4 + i);
		CHECK(!sim->unmatched && !sim->over_limit && !sim->gated,
		      "mode %d: %u unmatched, %u over the limit, %u gated", mode,
		      sim->unmatched, sim->over_limit, sim->gated);

		/* with enough, a pass ends, and the next begins at the first port */
		ctx->pbr.budget = 0;
		fmd_rescan(ctx);
		CHECK(!ctx->pbr.cursor.sw[0] &&
		      ctx->topology.root->switch_count == 4,
		      "mode %d: a pass with the whole budget stopped at %s port "
		      "%d", mode, ctx->pbr.cursor.sw, ctx->pbr.cursor.port);

		sim_free(sim);
		fmd_ctx_free(ctx);
	}
	report("PBR crawl: a pass spends its budget, and the next goes on "
	       "where it stopped", before);
}

/*
 * What answers out port 5 is not the switch whose Link Partner ID the port
 * received: no switch is made of it, and it is sent nothing more. Nor is
 * anything sent out a port whose link is down.
 */
static void test_crawl_mismatch(void)
{
	const struct fmd_path out5 = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	struct fmd_ctx *ctx = new_pbr_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct sim_fabric *sim = sim_line(ep, 2);
	int before = failures, rc;
	struct fmd_switch *s0;
	struct fmd_port *p5;
	char log[2048], id[FMD_MAX_ID_LEN];

	sim_own_all(sim);
	sim_link_set(sim, 0, 5, false);
	rc = fmd_discover(ctx);
	s0 = crawl_switch(ctx, 0);
	p5 = s0 ? fmd_switch_find_port(s0, 5) : NULL;
	CHECK(rc == 1 && p5 && p5->lp.valid &&
	      p5->link_status != FMD_LINK_UP &&
	      ctx->topology.root->switch_count == 1 && !sim->sw[1].requests &&
	      !sim->invalid,
	      "a link that is down: fmd_discover %d, %d switch(es), %u "
	      "command(s) to the far end, %u invalid", rc,
	      ctx->topology.root->switch_count, sim->sw[1].requests,
	      sim->invalid);
	if (!p5)
		goto out;

	/* the link comes up, and another switch is there than was */
	sim_link_set(sim, 0, 5, true);
	sim->sw[1].serial = SIM_SERIAL + 0x55;
	rescan_logged(ctx, log, sizeof(log));
	device_id(id, sizeof(id), SIM_SERIAL + 0x55);
	CHECK(ctx->topology.root->switch_count == 1 && !crawl_switch(ctx, 1) &&
	      !fmd_topology_find_switch(&ctx->topology, id) &&
	      sim->sw[1].requests == 1 &&
	      crawl_count(sim, 0, 1, 0x0001, &out5) == 1 &&
	      strstr(log, "link partner ID mismatch") &&
	      p5->lp_retry.failures == 1,
	      "another switch answers: %d switch(es), %u command(s) to it, "
	      "%u failure(s): %s", ctx->topology.root->switch_count,
	      sim->sw[1].requests, p5->lp_retry.failures, log);

	/* asked again at the next re-scan, and said once */
	rescan_logged(ctx, log, sizeof(log));
	CHECK(ctx->topology.root->switch_count == 1 &&
	      sim->sw[1].requests == 2 && p5->lp_retry.failures == 2 &&
	      !strstr(log, "link partner ID mismatch"),
	      "the next re-scan: %u command(s) to it, %u failure(s): %s",
	      sim->sw[1].requests, p5->lp_retry.failures, log);
	/* then with one re-scan let pass */
	fmd_rescan(ctx);
	CHECK(sim->sw[1].requests == 2, "a re-scan to let pass: %u command(s)",
	      sim->sw[1].requests);

	/* the switch the port received the ID of answers after all */
	sim->sw[1].serial = SIM_SERIAL + 1;
	rc = fmd_rescan(ctx);
	CHECK(rc > 0 && crawl_behind(crawl_switch(ctx, 1), s0, 5, &out5) &&
	      !p5->lp_retry.failures,
	      "the switch it named answers: a re-scan %d, %d switch(es)", rc,
	      ctx->topology.root->switch_count);
	CHECK(!sim->unmatched && !sim->over_limit && !sim->gated,
	      "%u unmatched, %u over the limit, %u gated", sim->unmatched,
	      sim->over_limit, sim->gated);
out:
	sim_free(sim);
	fmd_ctx_free(ctx);
	report("PBR crawl: who answers is checked against the Link Partner ID",
	       before);
}

/*
 * The star, every switch found and none routed: each is asked for by its
 * PID again, as a route can be there after any time, and that Identify is
 * of the pass as well. A pass that may spend one asks one of them, and
 * stops before the port of the next.
 */
static void test_crawl_budget_known(void)
{
	struct fmd_ctx *ctx = new_pbr_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct sim_fabric *sim = sim_star(ep);
	int before = failures;
	struct fmd_switch *s0;

	fmd_discover(ctx);
	s0 = crawl_switch(ctx, 0);
	CHECK(s0 && ctx->topology.root->switch_count == 4 &&
	      !ctx->pbr.cursor.sw[0], "fmd_discover: %d switch(es)",
	      ctx->topology.root->switch_count);
	if (!s0)
		goto out;

	ctx->pbr.budget = 1;
	for (int pass = 0; pass < 3; pass++) {
		unsigned int n0 = sim->nlog, asked[3];

		fmd_rescan(ctx);
		for (int i = 0; i < 3; i++) {
			const struct fmd_path pid =
				FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID,
					   SIM_PID + 1 + i });

			asked[i] = crawl_count(sim, n0, SIM_ANY, 0x0001, &pid);
		}
		/* the one behind port 4, then 5, then 6, and no other */
		CHECK(asked[0] == (pass == 0) && asked[1] == (pass == 1) &&
		      asked[2] == (pass == 2),
		      "pass %d: %u, %u and %u Identify to the PIDs of the "
		      "switches behind ports 4, 5 and 6", pass, asked[0],
		      asked[1], asked[2]);
		/*
		 * Before the port of the next one. The third pass went on
		 * to the ports of the switches behind S0, which costs
		 * nothing, and stopped back at port 4 of S0.
		 */
		CHECK(!strcmp(ctx->pbr.cursor.sw, pass < 2 ? s0->base.id :
			      crawl_switch(ctx, 3)->base.id) &&
		      ctx->pbr.cursor.port == (pass < 2 ? 4 + pass : 4),
		      "pass %d: stopped at %s port %d", pass,
		      ctx->pbr.cursor.sw, ctx->pbr.cursor.port);
	}
	CHECK(!sim->unmatched && !sim->over_limit && !sim->gated,
	      "%u unmatched, %u over the limit, %u gated", sim->unmatched,
	      sim->over_limit, sim->gated);
out:
	sim_free(sim);
	fmd_ctx_free(ctx);
	report("PBR crawl: asking a switch that is known by its PID is of the "
	       "pass's budget", before);
}

/*
 * The star, where S1 and S2 have the same PID and the DRTs lead that PID
 * to S2, and back. S1, found out port 4, is asked for by its PID: S2
 * answers, which is not the switch port 4 received the Link Partner ID of,
 * so S1 stays reached out the port. S2 is the one that PID leads to.
 */
static void test_crawl_pid_shared(void)
{
	const struct fmd_path out4 = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 4 });
	const struct fmd_path pid = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID,
					       SIM_PID + 1 });
	struct fmd_ctx *ctx = new_pbr_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct sim_fabric *sim = sim_star(ep);
	struct fmd_switch *s0, *s1, *s2;
	int before = failures;

	sim_own(sim, 2, SIM_PID + 1, SIM_FM_PID, pbr_our_uuid);
	/* there, out port 5 of S0; back, out port 4 of S2 */
	sim_drt_set(sim, 0, 0, SIM_PID + 1, SIM_DRT_PORT, 5);
	sim_drt_set(sim, 2, 0, SIM_PID, SIM_DRT_PORT, 4);

	fmd_discover(ctx);
	s0 = crawl_switch(ctx, 0);
	s1 = crawl_switch(ctx, 1);
	s2 = crawl_switch(ctx, 2);
	CHECK(s0 && s1 && s2 && ctx->topology.root->switch_count == 4,
	      "fmd_discover: %d switch(es)", ctx->topology.root->switch_count);
	if (!s0 || !s1 || !s2)
		goto out;
	CHECK(crawl_behind(s1, s0, 4, &out4) &&
	      s1->pbr.reach_retry.failures == 1 &&
	      s1->pbr.state == FMD_PBR_STATE_READ && crawl_ports(s1) == 2,
	      "the switch behind port 4: %d hop(s), the first of type %u, %u "
	      "failure(s), state %d", fmd_path_len(&s1->path),
	      s1->path.hop[0].type, s1->pbr.reach_retry.failures,
	      s1->pbr.state);
	/* asked for once by that PID, where S2 answered; and nothing more */
	CHECK(crawl_count(sim, 0, 2, 0x0001, &pid) == 2 &&
	      !crawl_count(sim, 0, 1, 0, &pid) &&
	      crawl_count(sim, 0, 1, 0, NULL) ==
	      crawl_count(sim, 0, 1, 0, &out4) &&
	      crawl_count(sim, 0, 1, 0x5703, &out4) == 1,
	      "%u Identify to the PID reached S2, %u command(s) to it reached "
	      "S1, and %u of the %u to S1 went out port 4",
	      crawl_count(sim, 0, 2, 0x0001, &pid),
	      crawl_count(sim, 0, 1, 0, &pid),
	      crawl_count(sim, 0, 1, 0, &out4),
	      crawl_count(sim, 0, 1, 0, NULL));
	CHECK(crawl_behind(s2, s0, 5, &pid) &&
	      !s2->pbr.reach_retry.failures,
	      "the switch behind port 5: %d hop(s), the first of type %u",
	      fmd_path_len(&s2->path), s2->path.hop[0].type);
	CHECK(!sim->unmatched && !sim->over_limit && !sim->gated && !sim->lost,
	      "%u unmatched, %u over the limit, %u gated, %u lost",
	      sim->unmatched, sim->over_limit, sim->gated, sim->lost);
out:
	sim_free(sim);
	fmd_ctx_free(ctx);
	report("PBR crawl: a switch is reached by its PID only if it is the "
	       "one that answers there", before);
}

/*
 * What port 5 of S0 received is not the Link Partner Info of a PBR switch
 * that can be found: the Device Type of a GFD (mode 0: "0 = PBR switch, 1
 * = GFD", Section 7.7.11.5.1), or the Device Serial Number 0, which names
 * no component (1). Nothing is sent out the port.
 */
static void test_crawl_partner(void)
{
	const struct fmd_path out5 = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	int before = failures;

	for (int mode = 0; mode < 2; mode++) {
		struct fmd_ctx *ctx = new_pbr_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct sim_fabric *sim = sim_line(ep, 2);
		struct fmd_switch *s0;
		struct fmd_port *p5;
		int rc;

		sim_own_all(sim);
		if (mode == 0)
			sim->sw[1].dev_type = 1;
		else
			sim->sw[1].serial = 0;
		/* its ports send what has changed */
		sim_link_set(sim, 0, 5, true);

		rc = fmd_discover(ctx);
		fmd_rescan(ctx);
		s0 = crawl_switch(ctx, 0);
		p5 = s0 ? fmd_switch_find_port(s0, 5) : NULL;
		CHECK(rc == 1 && p5 && p5->lp.valid &&
		      p5->link_status == FMD_LINK_UP &&
		      p5->lp.dev_type == (mode ? FMD_LINK_PARTNER_SWITCH :
						 FMD_LINK_PARTNER_GFD) &&
		      p5->lp.far_port == 4,
		      "mode %d: fmd_discover %d: port 5 %s, Device Type %u",
		      mode, rc, p5 && p5->lp.valid ? "received a Link Partner "
		      "Info" : "received none", p5 ? p5->lp.dev_type : 0);
		CHECK(ctx->topology.root->switch_count == 1 &&
		      !sim->sw[1].requests && !sim->sw[1].refused &&
		      !crawl_count(sim, 0, SIM_ANY, 0, &out5) &&
		      !sim->invalid && !sim->unmatched,
		      "mode %d: %d switch(es), %u command(s) to the far end, %u "
		      "out port 5", mode, ctx->topology.root->switch_count,
		      sim->sw[1].requests + sim->sw[1].refused,
		      crawl_count(sim, 0, SIM_ANY, 0, &out5));

		sim_free(sim);
		fmd_ctx_free(ctx);
	}
	report("PBR crawl: nothing is asked out a port whose link partner is "
	       "a GFD, or has no serial number", before);
}

/*
 * Another switch than the one port 5 received the Link Partner ID of
 * answers, every time. It is asked less and less often, and never given
 * up: after FMD_RETRY_MAX failures every 16th pass still asks. When the
 * port receives another Link Partner ID, that is a link partner nothing
 * was tried for: it is asked at the next pass.
 */
static void test_crawl_retry(void)
{
	const struct fmd_path out5 = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	struct fmd_ctx *ctx = new_pbr_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx);
	struct sim_fabric *sim = sim_line(ep, 2);
	int before = failures, rc, passes = 0, last = 0, gap = 0;
	char id[FMD_MAX_ID_LEN];
	struct fmd_switch *s0, *x;
	struct fmd_port *p5;

	sim_own_all(sim);
	/* not the switch whose ID port 5 of S0 has received */
	sim->sw[1].serial = SIM_SERIAL + 0x55;
	fmd_discover(ctx);
	s0 = crawl_switch(ctx, 0);
	p5 = s0 ? fmd_switch_find_port(s0, 5) : NULL;
	CHECK(p5 && sim->sw[1].requests == 1 && p5->lp_retry.failures == 1,
	      "fmd_discover: %u command(s) to the far end",
	      sim->sw[1].requests);
	if (!p5)
		goto out;

	/* until it has been asked once more than FMD_RETRY_MAX times */
	while (sim->sw[1].requests < FMD_RETRY_MAX + 1 && passes < 200) {
		unsigned int n = sim->sw[1].requests;

		fmd_rescan(ctx);
		passes++;
		if (sim->sw[1].requests != n) {
			gap = passes - last;
			last = passes;
		}
	}
	CHECK(sim->sw[1].requests == FMD_RETRY_MAX + 1 && gap == 16 &&
	      p5->lp_retry.failures == FMD_RETRY_MAX - 1 &&
	      ctx->topology.root->switch_count == 1,
	      "after %d re-scan(s): asked %u time(s), the last %d re-scan(s) "
	      "after the one before, %u failure(s)", passes,
	      sim->sw[1].requests, gap, p5->lp_retry.failures);
	/* an Identify out the port each time, and nothing else */
	CHECK(!sim->sw[1].refused && !sim->unmatched && !sim->over_limit && !sim->gated,
	      "%u refused, %u unmatched, %u over the limit, %u gated",
	      sim->sw[1].refused, sim->unmatched, sim->over_limit, sim->gated);

	/* the port receives the ID of the switch that is there */
	sim_link_set(sim, 0, 5, true);
	rc = fmd_rescan(ctx);
	device_id(id, sizeof(id), SIM_SERIAL + 0x55);
	x = fmd_topology_find_switch(&ctx->topology, id);
	CHECK(rc > 0 && crawl_behind(x, s0, 5, &out5) &&
	      !p5->lp_retry.failures && !p5->lp_retry.skip &&
	      sim->sw[1].requests > FMD_RETRY_MAX + 2,
	      "another Link Partner ID: a re-scan %d, the switch %s, %u "
	      "failure(s), %u command(s) to it", rc, x ? "found" : "not found",
	      p5->lp_retry.failures, sim->sw[1].requests);
out:
	sim_free(sim);
	fmd_ctx_free(ctx);
	report("PBR crawl: a link partner is never given up, and another one "
	       "is asked at once", before);
}

/*
 * S0 and S1 behind its port 5, both this FM's and read. S0 then says it
 * has a command of the PBR Switch command set not (5703h, Unsupported):
 * it is incomplete, and no longer in state Read. No switch is reached
 * through it: S1 is sent nothing while S0 is so.
 */
static void test_crawl_incomplete(void)
{
	struct fmd_ctx *ctx = new_pbr_ctx();
	struct cxlmi_endpoint *ep = new_device(ctx), *own;
	struct sim_fabric *sim = sim_line(ep, 2);
	int before = failures, ports;
	struct fmd_switch *s0, *s1;
	json_t *j, *pbr;
	unsigned int n0;
	char log[4096];

	sim_own_all(sim);
	fmd_discover(ctx);
	s0 = crawl_switch(ctx, 0);
	s1 = crawl_switch(ctx, 1);
	CHECK(s0 && s1 && s0->pbr.state == FMD_PBR_STATE_READ &&
	      s1->pbr.state == FMD_PBR_STATE_READ && !s0->pbr.incomplete,
	      "fmd_discover: %d switch(es)", ctx->topology.root->switch_count);
	if (!s0 || !s1)
		goto out;
	ports = crawl_ports(s1);

	sim_fault(sim, 0, 0x5703, 1, SIM_FAULT_RC, CXLMI_RET_UNSUPPORTED);
	n0 = sim->nlog;
	rescan_logged(ctx, log, sizeof(log));
	CHECK(s0->pbr.incomplete && s0->pbr.owner == FMD_PBR_SELF &&
	      s0->pbr.state == FMD_PBR_STATE_OWNED &&
	      !s0->pbr.targets_valid && !s0->pbr.tables_valid &&
	      s0->pbr.last_error.opcode == 0x5703 &&
	      strstr(log, "no switch is reached through it"),
	      "5703h Unsupported: incomplete %d, state %d, last error %04xh: "
	      "%s", s0->pbr.incomplete, s0->pbr.state,
	      s0->pbr.last_error.opcode, log);
	j = fmd_redfish_switch(ctx, "CXL", s0->base.id);
	pbr = json_object_get(json_object_get(json_object_get(j, "Oem"),
					      "Cxl"), "PBR");
	CHECK(!strcmp(json_string_value(json_object_get(pbr, "State")) ?: "",
		      "Owned") &&
	      json_is_true(json_object_get(pbr, "Incomplete")),
	      "its Oem.Cxl.PBR: State %s",
	      json_string_value(json_object_get(pbr, "State")) ?: "none");
	json_decref(j);

	/* S1 stays as it was read, and is sent nothing: then, and after */
	CHECK(!crawl_count(sim, n0, 1, 0, NULL) && crawl_switch(ctx, 1) == s1 &&
	      crawl_ports(s1) == ports && s1->pbr.unreachable,
	      "that re-scan: %u command(s) to the switch behind it",
	      crawl_count(sim, n0, 1, 0, NULL));
	n0 = sim->nlog;
	rescan_logged(ctx, log, sizeof(log));
	CHECK(!crawl_count(sim, n0, 1, 0, NULL) && !sim->sw[1].refused &&
	      s0->pbr.incomplete && s0->pbr.state == FMD_PBR_STATE_OWNED &&
	      crawl_ports(s1) == ports && !strstr(log, s1->base.id),
	      "the next re-scan: %u command(s) to the switch behind it: %s",
	      crawl_count(sim, n0, 1, 0, NULL), log);
	CHECK(!sim->unmatched && !sim->over_limit && !sim->gated,
	      "%u unmatched, %u over the limit, %u gated", sim->unmatched,
	      sim->over_limit, sim->gated);

	/* on an endpoint of its own S1 is reached, whatever S0 is */
	own = new_device(ctx);
	answer_identify(own, SIM_SERIAL + 1, 0x00);
	fmd_rescan(ctx);
	CHECK(crawl_switch(ctx, 1) == s1 && s1->base.ep == own &&
	      !fmd_path_len(&s1->path) && !s1->pbr.unreachable,
	      "on an endpoint of its own: %d hop(s), %s", fmd_path_len(&s1->path),
	      s1->pbr.unreachable ? "not reached" : "reached");
out:
	sim_free(sim);
	fmd_ctx_free(ctx);
	report("PBR crawl: a switch that turns incomplete is no longer Read, "
	       "and nothing is sent through it", before);
}

/*
 * S1 behind port 4 of S0, all this FM's. The link of port 4 is then one to
 * S2 (mode 0): what is sent along [PBR_PORT 4] would reach S2, so S1 is
 * sent nothing, and S2 is found as itself. S1 is found again behind
 * another port, and is read there. In mode 1 S1 is reached by its PID,
 * which the DRTs then no longer route: it is reached out the port again.
 */
static void test_crawl_moved(void)
{
	const struct fmd_path out4 = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 4 });
	const struct fmd_path out5 = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	const struct fmd_path pid1 = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PID,
						SIM_PID + 1 });
	int before = failures;

	for (int mode = 0; mode < 2; mode++) {
		struct fmd_ctx *ctx = new_pbr_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx);
		struct sim_fabric *sim = sim_new(ep, pbr_our_uuid);
		struct fmd_switch *s0, *s1, *s2;
		bool ok = sim != NULL;
		unsigned int n0, sent;
		char log[4096];
		int rc;

		/* S1 has the ports 4, 5 and 8, and S2 a port 9 as well */
		for (int i = 0; ok && i < 3; i++)
			ok = sim_add_switch(sim, SIM_SERIAL + i) == i &&
			     sim_add_port(sim, i, 4, SIM_PORT_FABRIC) &&
			     sim_add_port(sim, i, 5, SIM_PORT_FABRIC) &&
			     sim_add_port(sim, i, 8, SIM_PORT_DS_EDGE) &&
			     (i < 2 || sim_add_port(sim, i, 9, SIM_PORT_DS_EDGE));
		if (!ok || sim_link(sim, 0, 4, 1, 5)) {
			printf("FAIL  cannot make a simulated fabric\n");
			exit(1);
		}
		sim_own_all(sim);
		if (mode) {
			sim_drt_set(sim, 0, 0, SIM_PID + 1, SIM_DRT_PORT, 4);
			sim_drt_set(sim, 1, 0, SIM_PID, SIM_DRT_PORT, 5);
		}

		fmd_discover(ctx);
		s0 = crawl_switch(ctx, 0);
		s1 = crawl_switch(ctx, 1);
		CHECK(crawl_behind(s1, s0, 4, mode ? &pid1 : &out4) &&
		      crawl_ports(s1) == 3 && !s1->pbr.unreachable,
		      "mode %d: fmd_discover: %d switch(es)", mode,
		      ctx->topology.root->switch_count);
		if (!s0 || !s1)
			goto next;

		if (mode) {
			/* who answers its PID is asked at each re-scan */
			n0 = sim->nlog;
			fmd_rescan(ctx);
			CHECK(crawl_count(sim, n0, 1, 0x0001, &pid1) == 1 &&
			      crawl_count(sim, n0, 1, 0x5703, &pid1) == 1 &&
			      crawl_behind(s1, s0, 4, &pid1),
			      "mode 1: a re-scan: %u Identify to its PID",
			      crawl_count(sim, n0, 1, 0x0001, &pid1));
			/* no route to its PID any more */
			sim_drt_set(sim, 0, 0, SIM_PID + 1, SIM_DRT_INVALID, 0);
			n0 = sim->nlog;
			fmd_rescan(ctx);
			CHECK(crawl_behind(s1, s0, 4, &out4) &&
			      !s1->pbr.unreachable &&
			      s1->pbr.state == FMD_PBR_STATE_READ &&
			      crawl_count(sim, n0, SIM_ANY, 0, &pid1) == 2 &&
			      crawl_count(sim, n0, SIM_ANY, 0x0001, &pid1) == 2 &&
			      crawl_count(sim, n0, 1, 0x5703, &out4) == 1 &&
			      crawl_ports(s1) == 3,
			      "mode 1: not routed any more: %d hop(s), the "
			      "first of type %u, %u command(s) to its PID",
			      fmd_path_len(&s1->path), s1->path.hop[0].type,
			      crawl_count(sim, n0, SIM_ANY, 0, &pid1));
			goto next;
		}

		/* port 4 of S0 is linked to S2 now, and S1 to nothing */
		sim_unlink(sim, 0, 4);
		if (sim_link(sim, 0, 4, 2, 5)) {
			printf("FAIL  cannot link a simulated switch\n");
			exit(1);
		}
		sent = sim->sw[1].requests;
		n0 = sim->nlog;
		rescan_logged(ctx, log, sizeof(log));
		s2 = crawl_switch(ctx, 2);
		CHECK(crawl_switch(ctx, 1) == s1 && s1->pbr.unreachable &&
		      crawl_ports(s1) == 3 && !fmd_switch_find_port(s1, 9) &&
		      sim->sw[1].requests == sent &&
		      strstr(log, s1->base.id),
		      "mode 0: another switch behind port 4: the one that was "
		      "there has %d port(s), was sent %u command(s): %s",
		      crawl_ports(s1), sim->sw[1].requests - sent, log);
		/* S2: Identify first, then the rest, as a switch that is found */
		CHECK(crawl_behind(s2, s0, 4, &out4) && crawl_ports(s2) == 4 &&
		      s2->pbr.id.pid == SIM_PID + 2 &&
		      crawl_first(sim, n0, 2) == 0x0001,
		      "mode 0: the switch that is there now: %s, %d port(s), "
		      "sent %04xh first", s2 ? "found" : "not found",
		      s2 ? crawl_ports(s2) : 0, crawl_first(sim, n0, 2));
		/* said once */
		sent = sim->sw[1].requests;
		rescan_logged(ctx, log, sizeof(log));
		CHECK(s1->pbr.unreachable && sim->sw[1].requests == sent &&
		      !strstr(log, s1->base.id),
		      "mode 0: the next re-scan: %u command(s) to it: %s",
		      sim->sw[1].requests - sent, log);

		/* S1 is behind port 5 of S0 now: found there, then read */
		if (sim_link(sim, 0, 5, 1, 4)) {
			printf("FAIL  cannot link a simulated switch\n");
			exit(1);
		}
		n0 = sim->nlog;
		rc = fmd_rescan(ctx);
		CHECK(rc == 0 && crawl_switch(ctx, 1) == s1 &&
		      crawl_behind(s1, s0, 5, &out5) && !s1->pbr.unreachable &&
		      crawl_count(sim, n0, 1, 0, NULL) == 1 &&
		      crawl_count(sim, n0, 1, 0x0001, &out5) == 1 &&
		      ctx->topology.root->switch_count == 3,
		      "mode 0: behind port 5: a re-scan %d, behind %s port %u, "
		      "%u command(s) to it", rc, s1->pbr.parent,
		      s1->pbr.parent_port, crawl_count(sim, n0, 1, 0, NULL));
		n0 = sim->nlog;
		fmd_rescan(ctx);
		CHECK(crawl_count(sim, n0, 1, 0x5703, &out5) == 1 &&
		      crawl_count(sim, n0, 1, 0, NULL) ==
		      crawl_count(sim, n0, 1, 0, &out5) &&
		      s1->pbr.state == FMD_PBR_STATE_READ &&
		      crawl_ports(s1) == 3,
		      "mode 0: the next re-scan: %u of %u command(s) to it out "
		      "port 5", crawl_count(sim, n0, 1, 0, &out5),
		      crawl_count(sim, n0, 1, 0, NULL));
		CHECK(!sim->unmatched && !sim->over_limit && !sim->gated,
		      "mode 0: %u unmatched, %u over the limit, %u gated",
		      sim->unmatched, sim->over_limit, sim->gated);
next:
		sim_free(sim);
		fmd_ctx_free(ctx);
	}
	report("PBR crawl: a switch that is no longer where it was found is "
	       "sent nothing there, and found again", before);
}

/*
 * A switch found behind another turns up on an MCTP endpoint of its own:
 * it is reached there from then on. One that is this FM's (mode 0) is asked
 * its limit and for its notifications there; one that is only observed (1)
 * is sent nothing but the Identify that found it.
 */
static void test_crawl_known_endpoint(void)
{
	const struct fmd_path out5 = FMD_PATH({ CXLMI_TUNNEL_HOP_PBR_PORT, 5 });
	int before = failures;

	for (int mode = 0; mode < 2; mode++) {
		struct fmd_ctx *ctx = new_pbr_ctx();
		struct cxlmi_endpoint *ep = new_device(ctx), *own;
		struct sim_fabric *sim = sim_line(ep, 2);
		const struct fmd_component *child;
		struct fmd_switch *s0, *s1;
		unsigned int n0;
		bool ok = true;
		int rc;

		sim_own(sim, 0, SIM_PID, SIM_FM_PID, pbr_our_uuid);
		if (!mode)
			sim_own(sim, 1, SIM_PID + 1, SIM_FM_PID, pbr_our_uuid);
		fmd_discover(ctx);
		s0 = crawl_switch(ctx, 0);
		s1 = crawl_switch(ctx, 1);
		CHECK(crawl_behind(s1, s0, 5, &out5) &&
		      crawl_ports(s1) == (mode ? 0 : 4),
		      "mode %d: the second is not behind port 5 of the first",
		      mode);
		if (!s0 || !s1)
			goto next;

		own = new_device(ctx);
		answer_identify(own, SIM_SERIAL + 1, 0x00);
		rc = fmd_rescan(ctx);
		fmd_for_each_child_type(&s1->base, child, FMD_COMPONENT_PORT)
			ok &= child->ep == own &&
			      child->msg_limit == s1->base.msg_limit;
		CHECK(rc == 0 && crawl_switch(ctx, 1) == s1 &&
		      ctx->topology.root->switch_count == 2 &&
		      s1->base.ep == own && !fmd_path_len(&s1->path) &&
		      !s1->pbr.parent[0] && ok &&
		      s1->base.msg_limit == (mode ? 0 : 256) &&
		      s1->pbr.owner == (mode ? FMD_PBR_UNOWNED : FMD_PBR_SELF),
		      "mode %d: on an endpoint of its own: a re-scan %d, %d "
		      "switch(es), %d hop(s), behind \"%s\", limit %u", mode, rc,
		      ctx->topology.root->switch_count,
		      fmd_path_len(&s1->path), s1->pbr.parent,
		      s1->base.msg_limit);
		/* 0001h; of its own, 0003h and 0104h too, which the mock refuses */
		CHECK(commands_sent(own) == (mode ? 1 : 3),
		      "mode %d: %u command(s) on its endpoint", mode,
		      commands_sent(own));

		/* and nothing is sent to it through the first switch again */
		n0 = sim->nlog;
		cxlmi_mock_clear_responses(own);
		fmd_rescan(ctx);
		CHECK(!crawl_count(sim, n0, 1, 0, NULL) &&
		      commands_sent(own) > (mode ? 1 : 3) &&
		      s1->base.ep == own && !fmd_path_len(&s1->path),
		      "mode %d: the next re-scan: %u command(s) to it through "
		      "the first switch", mode, crawl_count(sim, n0, 1, 0, NULL));
next:
		sim_free(sim);
		fmd_ctx_free(ctx);
	}
	report("PBR crawl: a switch found behind another, then on an endpoint "
	       "of its own", before);
}

static void test_pbr_sim(void)
{
	test_sim_gate();
	test_sim_claim();
	test_sim_paths();
	test_sim_layer_limit();
	test_sim_drt_walk();
	test_sim_reads();
	test_sim_faults();
	test_sim_switch();
	test_crawl_observe();
	test_crawl_read();
	test_crawl_depth();
	test_crawl_budget();
	test_crawl_budget_known();
	test_crawl_pid_shared();
	test_crawl_partner();
	test_crawl_retry();
	test_crawl_incomplete();
	test_crawl_moved();
	test_crawl_mismatch();
	test_crawl_known_endpoint();
}
#endif /* FMD_HAVE_MOCK_HANDLER */

/*
 * With no argument, the tests of discovery against the mock's queued
 * responses. With "pbr-sim", those that need a simulated PBR fabric, and so
 * a libcxlmi whose mock endpoint has a request handler: skipped (exit
 * status 77, which meson reports as SKIP) when cxl-fmd was built with one
 * that has not.
 */
int main(int argc, char **argv)
{
	unsigned int hbr;

	if (argc > 1) {
		if (argc != 2 || strcmp(argv[1], "pbr-sim")) {
			fprintf(stderr, "usage: %s [pbr-sim]\n", argv[0]);
			return 2;
		}
#ifdef FMD_HAVE_MOCK_HANDLER
		test_pbr_sim();
		printf("%d checks, %d failed\n", checks, failures);
		return failures ? 1 : 0;
#else
		printf("SKIP  libcxlmi has no cxlmi_mock_set_handler()\n");
		return 77;
#endif
	}

	test_path_helpers();
	test_fm_identity();
	hbr = test_pbr_detect_hbr();
	test_pbr_detect_unowned();
	test_pbr_detect_other();
	test_pbr_detect_self(hbr);
	test_pbr_self_incomplete(hbr);
	test_pbr_detect_transient();
	test_pbr_redfish();
	test_sld();
	test_two_mlds();
	test_mld_granularity();
	test_ld_allocation_ranges();
	test_switch();
	test_port_resource();
	test_switch_bind();
	test_switch_unbind();
	test_bind_task(true);
	test_bind_task(false);
	test_bind_busy();
	test_rescan();
	test_discovery_transient();
	test_discovery_retry_cap();
	test_dcd_info_transient();
	test_health_refresh();
	test_switch_events();
	test_mailbox_events_are_the_hosts();
	test_device_removal();
	test_device_logs();
	test_overflow_entry();
	test_device_notifications();
	test_switch_mld_logs();
	test_dc_records();
	test_record_read_again();
	test_dc_refresh_after_failed_read();
	test_dc_records_ld200();
	test_dc_records_counts();
	test_dc_retry_cleared_event();
	test_dc_retry_shared_lock();
	test_dc_retry_overflow_and_tags();
	test_dc_retry_on_tick();
	test_dc_region_pages_staged();
	test_dc_last_refreshed();
	test_dc_accepted_stale();
	test_dc_tasks_hw();
	test_dc_pending_unread();
	test_rescan_reads_new_logs();
	test_notification_route();
	test_chunk_delete_partition_refused();
	test_notification_ack();
	test_log_ring();
	test_mock_fabric_port();
	test_mock_fm_identity();
	test_mock_pbr_links();
	test_pbr_ds_es_host();
	test_mock_ds_es_host();
	test_overcount_switch();
	test_overcount_mld();
	test_mld_ld_counts();
	test_health_mapping();
	test_health_rollup();
	test_health_read_failed();
	test_conditions();
	test_scan_media();
	test_life_used();
	test_switch_sld_placeholder();
	test_set_partition();
	test_staged_chunk_resets();
	test_sld_partition_pending();
	test_sld_staged_delete();
	test_sld_partition_lost();
	test_ld_alloc_partial_page();
	test_o4_gate();
	test_ld_security();
	test_security_cel();
	test_dcd_info();
	test_dc_return_codes();
	test_mib_out_of_range_sends_nothing();
	test_duplicate_id_refused();
	test_unsupported_query_oom();
	test_unsupported_query_oom_server();
	test_dc_reserved_fields();
	test_dc_same_dpa_two_hosts();
	test_dc_exact_bytes();
	test_dc_region_per_host();
	test_dc_extent_in_decode_tail();
	test_dc_prescriptive_release_payload();
	test_dc_set_region_busy_any_host();
	test_dc_tags_pending();
	test_dc_tags_accepted_and_pending();
	test_dc_tags_unreadable();
	test_dc_ld_size();
	test_dc_tags_validity0();
	test_dc_tags_ld200();
	test_dc_tags_generation_restart();
	test_dc_tags_orphan();
	test_dc_pending_unlisted();
	test_dc_list_stale_keeps_old();
	test_paging_ports();
	test_paging_lds(false);
	test_paging_lds(true);
	test_same_device_twice();
	test_no_serial();
	test_mld_on_switch_and_alone();
	test_mhd(false);
	test_mhd(true);
	test_mhd_past_limits(true);
	test_mhd_past_limits(false);
	for (int mode = 0; mode < 4; mode++)
		test_m7_head_presentation(mode);
	for (int mode = 0; mode < 3; mode++)
		test_m7_fmld_head(mode);
	test_cover_remote_switch();
	test_not_ready();
	test_validate_usp_id();
	test_vcs_link_fabric_usp();
	test_switch_path();
	test_mld_on_remote_switch();
	test_bound_ld_sentinel();
	test_bound_pid_decode();
	test_disabled_vcs_has_no_host();
	test_untracked_binding_change_refreshes();
	test_lost_task_frees_op();
	test_task_fresh_observation();
	test_lost_task_interrupted();
	test_task_monitor_as_sync();
	test_task_before_command();
	test_task_before_state();
	test_post_delete_on_a_switch();
	test_chunk_guard();
	test_chunk_plan();
	test_mhd_pool_route();
	test_mhd_route_head_mailbox();
	test_mhd_two_routes(false);
	test_mhd_two_routes(true);
	test_mhd_route_not_ready();
	test_mhd_promoted_on_rescan();
	test_mhd_head_on_switch(0);
	test_mhd_head_on_switch(1);
	test_mhd_head_on_switch(2);
	for (int mode = 0; mode < 3; mode++)
		test_mhd_head_on_remote_switch(mode);
	test_mhd_chunk_delete();
	test_mld_chunk_delete_partial();
	test_pool_capacity();
	test_ld_alloc_refresh();
	test_set_ld_read_back();
	test_force_unbind();
	test_validate_bindings();
	test_conn_view_prebound_sld_ld();
	test_conn_view_skips_vppb0_disabled_nonmemory_pid();
	test_conn_id_roundtrip_underscored_switch();
	test_conn_view_absent();
	test_conn_view_unresolved_mh_mld();
	test_w2_vppb_truncation();
	test_w2_vcs_truncation();
	for (int how = 0; how < 3; how++) {
		test_w2_stale(false, how);
		test_w2_stale(true, how);
	}
	test_w2_hostless_vcs();
	for (int mode = 0; mode < 3; mode++)
		test_w2_mhd(mode);
	test_vcs_check_unread_gone();
	test_w1_delete_replaced_target();
	test_vppb_unbind_target();
	test_w1_duplicate_bind_stale();
	test_bind_gate_last_read();
	test_w1_bind_success_refresh_fails();
	test_unbind_success_refresh_fails();
	test_r6_switch_lost_reply();
	test_task_ids_per_boot();
	test_r6_dc_lost_reply();
	test_r6_add_response_attribution();
	test_d8_dc_device_ceiling();
	test_journal_restart();
	test_journal_file();
	test_journal_fail_closed();
	test_journal_boot_id();
	test_journal_pbr_claim();
	test_pbr_claim_request();
	test_pbr_claim(hbr);
	test_pbr_claim_failed();
	test_pbr_claim_unfound();
	test_pid_map();
	test_pbr_pid_map();
	test_pbr_claim_pid();
	test_pbr_pid_conflict();
	test_pbr_pid_map_read();
	test_pbr_switch_read();
	test_pbr_switch_read_fails();
	test_pbr_port_peer();
	test_pbr_redfish_links();
	test_ioctl_memdev_no_identify();
	test_ioctl_memdev_payload_max();
	test_ioctl_memdev_serial_zero();
	test_ioctl_memdev_cxl_test();
	test_ioctl_memdev_not_type3();
	test_ioctl_switch_cci();
	test_ioctl_memdev_retry();
	test_ioctl_no_sysfs();
	test_ioctl_memdev_and_mctp();
	test_ioctl_ld_and_mctp_mld();
	test_sysfs_parse();
	test_sysfs_char_dir();

	printf("%d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}

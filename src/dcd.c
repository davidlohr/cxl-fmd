/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * CXL Fabric Manager Daemon - Dynamic Capacity Device (DCD) management
 *
 * Implements the FM-API DCD Management command set (CXL r4.0 Section
 * 7.6.7.6, opcodes 5600h-5608h) on top of libcxlmi, plus a mock
 * implementation that keeps the same state in memory so the Redfish
 * surface can be exercised without hardware.
 *
 * State model (see docs/DCD-FM-API.md):
 *   - struct fmd_dcd_info  : device-wide capabilities (5600h)
 *   - struct fmd_dc_region : one host's view of a region (5601h), child of
 *                            the SLD (host 0) or of the LD the host sees
 *   - struct fmd_dc_extent : one host's extent (5603h), keyed by Host ID
 *                            and that host's DPA, child of the Type 3
 *                            device; capacity hosts share is one extent per
 *                            host with the same Tag
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <inttypes.h>

#include "cxl-fmd.h"

/* Page sizes for the FM-API list commands */
#define DC_EXT_LIST_PAGE  64
#define DC_TAG_LIST_PAGE  32
#define DC_LIST_RETRIES   3

/* Dynamic Capacity Event Log (CXL r4.0 Section 8.2.10.2.2 and Table 8-229) */
#define DC_EVENT_LOG		4
#define DC_EVENT_MAX_PAGES	16

static const uint8_t dc_event_uuid[0x10] = CXLMI_EVENT_UUID_DYNAMIC_CAPACITY;

static inline bool dev_is_hw(struct fmd_component *dev)
{
	return dev && dev->ep;
}

/*
 * ============================================================================
 * Policies
 * ============================================================================
 *
 * Indexed by the wire value written to 5604h Selection Policy / 5605h
 * Removal Policy; each entry carries the 5600h capability bit and the
 * Redfish name via the generated PCIeDevice.CXLDynamicCapacityPolicies enum.
 */

struct dc_policy {
	enum rf_cxl_dynamic_capacity_policies rf;
	uint16_t cap_bit;
};

static const struct dc_policy add_policies[] = {
	[FMD_DC_POLICY_FREE] = { CXL_DYNAMIC_CAPACITY_POLICIES_FREE, FMD_DC_ADD_FREE },
	[FMD_DC_POLICY_CONTIGUOUS] = { CXL_DYNAMIC_CAPACITY_POLICIES_CONTIGUOUS, FMD_DC_ADD_CONTIGUOUS },
	[FMD_DC_POLICY_PRESCRIPTIVE] = { CXL_DYNAMIC_CAPACITY_POLICIES_PRESCRIPTIVE, FMD_DC_ADD_PRESCRIPTIVE },
	[FMD_DC_POLICY_SHARED_ACCESS] = { CXL_DYNAMIC_CAPACITY_POLICIES_ENABLE_SHARED_ACCESS, FMD_DC_ADD_SHARED_ACCESS },
};

static const struct dc_policy rel_policies[] = {
	[FMD_DC_REL_POLICY_TAG_BASED] = { CXL_DYNAMIC_CAPACITY_POLICIES_TAG_BASED, FMD_DC_REL_TAG_BASED },
	[FMD_DC_REL_POLICY_PRESCRIPTIVE] = { CXL_DYNAMIC_CAPACITY_POLICIES_PRESCRIPTIVE, FMD_DC_REL_PRESCRIPTIVE },
};

static const struct dc_policy *dc_policy(bool release, int value)
{
	const struct dc_policy *tbl = release ? rel_policies : add_policies;
	size_t n = release ? ARRAY_SIZE(rel_policies) : ARRAY_SIZE(add_policies);

	if (value < 0 || (size_t)value >= n)
		return NULL;
	return &tbl[value];
}

const char *fmd_dc_policy_name(bool release, int value)
{
	const struct dc_policy *p = dc_policy(release, value);

	return p ? rf_cxl_dynamic_capacity_policies_to_str(p->rf) : NULL;
}

uint16_t fmd_dc_policy_cap_bit(bool release, int value)
{
	const struct dc_policy *p = dc_policy(release, value);

	return p ? p->cap_bit : 0;
}

int fmd_dc_policy_from_str(bool release, const char *name)
{
	const char *s;

	if (!name)
		return -1;
	for (int v = 0; (s = fmd_dc_policy_name(release, v)); v++) {
		if (strcmp(name, s) == 0)
			return v;
	}
	return -1;
}

/*
 * ============================================================================
 * Accessors
 * ============================================================================
 */

struct fmd_dcd_info *fmd_memdev_dcd(struct fmd_component *dev)
{
	if (!dev)
		return NULL;

	switch (dev->type) {
	case FMD_COMPONENT_SLD:
		return fmd_to_sld(dev)->dcd;
	case FMD_COMPONENT_MLD:
		return fmd_to_mld(dev)->dcd;
	case FMD_COMPONENT_MHD:
		return fmd_to_mhd(dev)->dcd;
	default:
		return NULL;
	}
}

int fmd_dc_host_id(struct fmd_component *dev, int ld_idx)
{
	struct fmd_ld *ld;

	if (!dev)
		return -1;

	switch (dev->type) {
	case FMD_COMPONENT_SLD:
		return ld_idx == 0 ? 0 : -1;
	case FMD_COMPONENT_MLD:
	case FMD_COMPONENT_MHD:
		/* MHD memory is managed per pool LD (Section 2.5), as in an MLD */
		ld = fmd_device_find_ld(dev, ld_idx);
		return ld ? ld->ld_id : -1;
	default:
		return -1;
	}
}

struct fmd_component *fmd_dc_host_component(struct fmd_component *dev, int host_id)
{
	struct fmd_ld *ld;

	if (!dev || host_id < 0)
		return NULL;

	switch (dev->type) {
	case FMD_COMPONENT_SLD:
		return host_id == 0 ? dev : NULL;
	case FMD_COMPONENT_MLD:
	case FMD_COMPONENT_MHD:
		ld = fmd_device_find_ld(dev, host_id);
		return ld ? &ld->base : NULL;
	default:
		return NULL;
	}
}

/*
 * A host's Dynamic Capacity counters (5601h) and the state of its reads
 * (5601h, 5603h)
 */
struct dc_host_state {
	uint32_t *extents_supported;
	uint32_t *extents_available;
	uint32_t *tags_supported;
	uint32_t *tags_available;
	uint32_t *ext_gen;
	uint8_t *sync;
	int *sync_err;
	time_t *regions_read;
	time_t *extents_read;
};

/*
 * Where the state of @owner, the host of @dev that fmd_dc_host_component()
 * found, is kept: on the LD for a host of an MLD or MHD, on the SLD's dcd
 * for host 0. False if @owner is NULL, or an SLD with no dcd.
 */
static bool dc_owner_state(struct fmd_component *dev, struct fmd_component *owner,
			   struct dc_host_state *st)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);

	if (owner && owner->type == FMD_COMPONENT_LD) {
		struct fmd_ld *ld = fmd_to_ld(owner);

		*st = (struct dc_host_state){
			.extents_supported = &ld->dc_extents_supported,
			.extents_available = &ld->dc_extents_available,
			.tags_supported = &ld->dc_tags_supported,
			.tags_available = &ld->dc_tags_available,
			.ext_gen = &ld->dc_ext_gen,
			.sync = &ld->dc_sync,
			.sync_err = &ld->dc_sync_err,
			.regions_read = &ld->dc_regions_read,
			.extents_read = &ld->dc_extents_read,
		};
		return true;
	}
	if (owner && dcd) {
		*st = (struct dc_host_state){
			.extents_supported = &dcd->extents_supported,
			.extents_available = &dcd->extents_available,
			.tags_supported = &dcd->tags_supported,
			.tags_available = &dcd->tags_available,
			.ext_gen = &dcd->dc_ext_gen,
			.sync = &dcd->dc_sync,
			.sync_err = &dcd->dc_sync_err,
			.regions_read = &dcd->dc_regions_read,
			.extents_read = &dcd->dc_extents_read,
		};
		return true;
	}
	return false;
}

/* Where @host_id's state is kept; false if @dev has no such host */
static bool dc_host_state(struct fmd_component *dev, int host_id,
			  struct dc_host_state *st)
{
	return dc_owner_state(dev, fmd_dc_host_component(dev, host_id), st);
}

/*
 * The bytes of the extents the host of LD @ld_idx has, as its 5603h last
 * listed them: every one, as none is pending (dc_tags_check()). Each is a
 * child of @dev with the host's Host ID; extents are rebuilt under
 * dcd_lock, so it is taken, then the topology lock. 0 when @dev is not a
 * DCD or has no such LD; UINT64_MAX if the sum does not fit.
 */
uint64_t fmd_dc_host_bytes(struct fmd_ctx *ctx, struct fmd_component *dev, int ld_idx)
{
	struct fmd_component *child;
	uint64_t sum = 0;
	int host_id;

	if (!dev || !fmd_memdev_dcd(dev))
		return 0;

	pthread_mutex_lock(&ctx->dcd_lock);
	fmd_topology_rdlock(&ctx->topology);
	host_id = fmd_dc_host_id(dev, ld_idx);
	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
		struct fmd_dc_extent *ext = fmd_to_dc_extent(child);

		if (host_id < 0 || ext->host_id != host_id)
			continue;
		if (__builtin_add_overflow(sum, ext->len, &sum)) {
			sum = UINT64_MAX;
			break;
		}
	}
	fmd_topology_rdunlock(&ctx->topology);
	pthread_mutex_unlock(&ctx->dcd_lock);
	return sum;
}

struct fmd_dc_region *fmd_dc_find_region(struct fmd_component *dev, int host_id,
					 uint8_t region_id)
{
	struct fmd_component *owner = fmd_dc_host_component(dev, host_id);
	struct fmd_component *child;

	if (!owner)
		return NULL;

	fmd_for_each_child_type(owner, child, FMD_COMPONENT_DC_REGION) {
		struct fmd_dc_region *r = fmd_to_dc_region(child);
		if (r->region_id == region_id)
			return r;
	}
	return NULL;
}

struct fmd_dc_extent *fmd_dc_find_extent(struct fmd_component *dev, int host_id,
					 uint64_t dpa)
{
	struct fmd_component *child;

	if (!dev)
		return NULL;

	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
		struct fmd_dc_extent *ext = fmd_to_dc_extent(child);
		if (ext->host_id == host_id && ext->start_dpa == dpa)
			return ext;
	}
	return NULL;
}

static void mock_offers_free(struct fmd_dc_mock_offer **list)
{
	while (*list) {
		struct fmd_dc_mock_offer *o = *list;

		*list = o->next;
		free(o->pieces);
		free(o);
	}
}

void fmd_dcd_info_free(struct fmd_dcd_info *dcd)
{
	struct fmd_dc_mock_hold *h, *next;

	if (!dcd)
		return;
	for (h = dcd->mock_orphans; h; h = next) {
		next = h->next;
		free(h);
	}
	mock_offers_free(&dcd->mock_offers);
	mock_offers_free(&dcd->mock_releases);
	free(dcd->mock_refs);
	free(dcd->mock_tags);
	free(dcd->tags.v);
	free(dcd);
}

/*
 * ============================================================================
 * Tag helpers
 * ============================================================================
 */

/*
 * An all-zero tag, which cxl-fmd shows as the empty string and takes for
 * no tag. The specification calls the Tag "Optional" (Table 8-230) and does
 * not say which value means none: this is cxl-fmd's convention.
 */
bool fmd_dc_tag_is_zero(const uint8_t *tag)
{
	static const uint8_t zero[FMD_DC_TAG_LEN];

	return !tag || memcmp(tag, zero, FMD_DC_TAG_LEN) == 0;
}

void fmd_dc_tag_to_str(const uint8_t tag[FMD_DC_TAG_LEN], char *buf, size_t len)
{
	if (fmd_dc_tag_is_zero(tag)) {
		if (len)
			buf[0] = '\0';
		return;
	}

	snprintf(buf, len,
		 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
		 tag[0], tag[1], tag[2], tag[3], tag[4], tag[5], tag[6], tag[7],
		 tag[8], tag[9], tag[10], tag[11], tag[12], tag[13], tag[14], tag[15]);
}

static int hexval(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/*
 * Accepts "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx", 32 bare hex digits, or the
 * empty string (all-zero tag). Returns 0 on success, -1 on parse error.
 */
int fmd_dc_tag_from_str(const char *str, uint8_t tag[FMD_DC_TAG_LEN])
{
	int n = 0;

	memset(tag, 0, FMD_DC_TAG_LEN);
	if (!str)
		return -1;

	for (const char *p = str; *p; p++) {
		int hi, lo;

		if (*p == '-')
			continue;
		if (n >= FMD_DC_TAG_LEN)
			return -1;
		hi = hexval(p[0]);
		lo = p[1] ? hexval(p[1]) : -1;
		if (hi < 0 || lo < 0)
			return -1;
		tag[n++] = (uint8_t)((hi << 4) | lo);
		p++;
	}

	return (n == 0 || n == FMD_DC_TAG_LEN) ? 0 : -1;
}

const struct fmd_dc_tag *fmd_dc_tag_find(struct fmd_component *dev,
					 const uint8_t tag[FMD_DC_TAG_LEN])
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);

	if (!dcd || !dcd->tags.known || fmd_dc_tag_is_zero(tag))
		return NULL;
	for (uint32_t i = 0; i < dcd->tags.n; i++) {
		if (!memcmp(dcd->tags.v[i].tag, tag, FMD_DC_TAG_LEN))
			return &dcd->tags.v[i];
	}
	return NULL;
}

/*
 * ============================================================================
 * Shared state helpers
 * ============================================================================
 */

/* "<dev>_h<host>_e<dpa>": at most 32 + 2 + 5 + 2 + 16 characters */
static void extent_id(struct fmd_component *dev, int host_id, uint64_t dpa,
		      char *buf, size_t len)
{
	snprintf(buf, len, "%.32s_h%u_e%" PRIx64, dev->id, (unsigned int)host_id, dpa);
}

static void region_id_str(struct fmd_component *owner, uint8_t region_id,
			  char *buf, size_t len)
{
	snprintf(buf, len, "%.50s_dcr%u", owner->id, region_id);
}

/*
 * Region containing a DPA, from the host's point of view. "All extents for
 * this region shall describe a memory range >= the Region Base and < the
 * Region Base + Region Decode Length" (Table 8-347): the decode length, not
 * the Region Length, bounds it.
 */
static struct fmd_dc_region *region_for_dpa(struct fmd_component *dev, int host_id,
					    uint64_t dpa)
{
	struct fmd_component *owner = fmd_dc_host_component(dev, host_id);
	struct fmd_component *child;

	if (!owner)
		return NULL;

	fmd_for_each_child_type(owner, child, FMD_COMPONENT_DC_REGION) {
		struct fmd_dc_region *r = fmd_to_dc_region(child);
		if (dpa >= r->base_dpa && dpa - r->base_dpa < r->decode_len)
			return r;
	}
	return NULL;
}

struct fmd_dc_region *fmd_dc_region_add(struct fmd_ctx *ctx, struct fmd_component *owner,
					uint8_t region_id, uint16_t host_id)
{
	struct fmd_dc_region *r;
	char id[FMD_MAX_ID_LEN];

	region_id_str(owner, region_id, id, sizeof(id));
	r = fmd_dc_region_create(id, region_id, host_id);
	if (!r)
		return NULL;

	if (fmd_topology_add(&ctx->topology, &r->base, owner) < 0)
		return NULL;	/* freed */
	return r;
}

struct fmd_dc_extent *fmd_dc_extent_add(struct fmd_ctx *ctx, struct fmd_component *dev,
					int host_id, uint64_t dpa, uint64_t len,
					const uint8_t tag[FMD_DC_TAG_LEN],
					uint16_t shared_seq, uint8_t region_id)
{
	struct fmd_dc_extent *ext;
	char id[FMD_MAX_ID_LEN];

	if (host_id < 0 || host_id > 0xFFFF)
		return NULL;
	extent_id(dev, host_id, dpa, id, sizeof(id));
	ext = fmd_dc_extent_create(id);
	if (!ext)
		return NULL;

	ext->host_id = (uint16_t)host_id;
	ext->start_dpa = dpa;
	ext->len = len;
	ext->seq = ++ctx->dc_extent_seq;
	if (tag)
		memcpy(ext->tag, tag, FMD_DC_TAG_LEN);
	ext->shared_seq = shared_seq;
	ext->region_id = region_id;

	if (fmd_topology_add(&ctx->topology, &ext->base, dev) < 0)
		return NULL;	/* freed */
	return ext;
}

/*
 * ============================================================================
 * Mock implementation
 * ============================================================================
 *
 * The mock keeps one record per host extent, as a device's 5603h lists
 * them. "The DCD controls which DPA range it assigns to each region for
 * each host" (Section 9.13.3), and the mock lets a region's base differ
 * from host to host. Where the capacity is, is the mock's own notion: its
 * offset from the base of the region ("phys"), the same for every host.
 * Capacity two hosts share is one record on each, with the same Tag and
 * the same phys, at whatever DPA each host's base puts it. Capacity an FM
 * reference keeps after every host released it is a struct
 * fmd_dc_mock_hold, not an extent.
 */

/* Flags of a region, through any host that sees it */
static uint8_t region_flags_any(struct fmd_component *dev, uint8_t region_id)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);

	for (int h = 0; dcd && h < dcd->num_hosts; h++) {
		struct fmd_dc_region *r = fmd_dc_find_region(dev, h, region_id);

		if (r)
			return r->flags;
	}
	return 0;
}

/* Flags of the region an extent is in, as its own host sees it */
static uint8_t extent_region_flags(struct fmd_component *dev, struct fmd_dc_extent *ext)
{
	struct fmd_dc_region *r = fmd_dc_find_region(dev, ext->host_id, ext->region_id);

	return r ? r->flags : 0;
}

/* Offset of an extent from the base of its host's region (mock) */
static uint64_t extent_phys(struct fmd_component *dev, struct fmd_dc_extent *ext)
{
	struct fmd_dc_region *r = fmd_dc_find_region(dev, ext->host_id, ext->region_id);

	return r ? ext->start_dpa - r->base_dpa : ext->start_dpa;
}

/* Another host's record of the same tagged capacity (mock) */
static bool extent_shared(struct fmd_component *dev, struct fmd_dc_extent *ext)
{
	struct fmd_component *child;
	uint64_t phys = extent_phys(dev, ext);

	if (fmd_dc_tag_is_zero(ext->tag))
		return false;
	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
		struct fmd_dc_extent *o = fmd_to_dc_extent(child);

		if (o != ext && o->host_id != ext->host_id &&
		    o->region_id == ext->region_id &&
		    !memcmp(o->tag, ext->tag, FMD_DC_TAG_LEN) &&
		    extent_phys(dev, o) == phys)
			return true;
	}
	return false;
}

static bool mock_ref_has(struct fmd_dcd_info *dcd, const uint8_t *tag)
{
	for (uint32_t i = 0; i < dcd->n_mock_refs; i++) {
		if (!memcmp(dcd->mock_refs[i], tag, FMD_DC_TAG_LEN))
			return true;
	}
	return false;
}

void fmd_dc_mock_ref_set(struct fmd_dcd_info *dcd, const uint8_t tag[FMD_DC_TAG_LEN],
			 bool on)
{
	if (fmd_dc_tag_is_zero(tag))
		return;
	for (uint32_t i = 0; i < dcd->n_mock_refs; i++) {
		if (memcmp(dcd->mock_refs[i], tag, FMD_DC_TAG_LEN))
			continue;
		if (!on)
			memmove(dcd->mock_refs[i], dcd->mock_refs[i + 1],
				(dcd->n_mock_refs - i - 1) * sizeof(dcd->mock_refs[0]));
		dcd->n_mock_refs -= !on;
		return;
	}
	if (on) {
		uint8_t (*tmp)[FMD_DC_TAG_LEN] = realloc(dcd->mock_refs,
				(dcd->n_mock_refs + 1) * sizeof(dcd->mock_refs[0]));

		if (!tmp)
			return;
		dcd->mock_refs = tmp;
		memcpy(dcd->mock_refs[dcd->n_mock_refs++], tag, FMD_DC_TAG_LEN);
	}
}

/*
 * The tag list of @dev could not be read: the last list is kept, and is not
 * known to be current; nor is this Unsupported. A mock's list is one of
 * what the mock holds: the mark stays on it until cxl-fmd reads it
 * (dc_mock_read_tags()), whatever the mock does meanwhile.
 */
static void dc_tags_unread(struct fmd_component *dev)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);

	dcd->tags.known = false;
	dcd->tags.unsupported = false;
	if (unlikely(!dev_is_hw(dev)))
		dcd->mock_tags_unread = true;
}

/* @dev answered Dynamic Capacity List Tags with Unsupported: it has no list */
static void dc_tags_none(struct fmd_component *dev)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);

	free(dcd->tags.v);
	dcd->tags.v = NULL;
	dcd->tags.n = 0;
	dcd->tags.known = false;
	dcd->tags.unsupported = true;
	dcd->tags.read_at = 0;
	if (unlikely(!dev_is_hw(dev)))
		dcd->mock_tags_unread = true;
}

/* The mock's tag list entry of @tag, added if it has none */
static struct fmd_dc_tag *mock_tag_row(struct fmd_dcd_info *dcd, const uint8_t *tag)
{
	struct fmd_dc_tag *tmp;

	for (uint32_t i = 0; i < dcd->tags.n; i++) {
		if (!memcmp(dcd->tags.v[i].tag, tag, FMD_DC_TAG_LEN))
			return &dcd->tags.v[i];
	}
	tmp = realloc(dcd->tags.v, (dcd->tags.n + 1) * sizeof(*tmp));
	if (!tmp)
		return NULL;
	dcd->tags.v = tmp;
	tmp = &dcd->tags.v[dcd->tags.n++];
	memset(tmp, 0, sizeof(*tmp));
	memcpy(tmp->tag, tag, FMD_DC_TAG_LEN);
	return tmp;
}

/*
 * The mock answers 5608h as a device would: an entry for each tag an
 * extent or an FM reference has, the host of each extent in the Reference
 * Bitmap or, when it has not responded, in the Pending Reference Bitmap,
 * and both bitmaps valid, as they "shall" be for any device but a GFD
 * (Table 7-77).
 */
static void dc_mock_retag(struct fmd_component *dev)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	struct fmd_component *child;
	struct fmd_dc_mock_hold *hold;
	struct fmd_dc_tags was;

	if (!dcd)
		return;

	was = dcd->tags;
	free(dcd->tags.v);
	dcd->tags.v = NULL;
	dcd->tags.n = 0;

	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
		struct fmd_dc_extent *ext = fmd_to_dc_extent(child);
		struct fmd_dc_tag *t;
		uint8_t *bm;

		if (fmd_dc_tag_is_zero(ext->tag) || !(t = mock_tag_row(dcd, ext->tag)))
			continue;
		if (ext->host_id > FMD_DC_MAX_HOST_ID)
			continue;
		bm = ext->pending ? t->pend : t->ref;
		bm[ext->host_id / 8] |= 1 << (ext->host_id % 8);
	}
	for (hold = dcd->mock_orphans; hold; hold = hold->next)
		mock_tag_row(dcd, hold->tag);
	/* an add the host has not answered: "no host response yet" */
	for (struct fmd_dc_mock_offer *o = dcd->mock_offers; o; o = o->next) {
		struct fmd_dc_tag *t;

		if (fmd_dc_tag_is_zero(o->tag) || o->host_id > FMD_DC_MAX_HOST_ID ||
		    !(t = mock_tag_row(dcd, o->tag)))
			continue;
		t->pend[o->host_id / 8] |= 1 << (o->host_id % 8);
	}
	for (uint32_t i = 0; i < dcd->n_mock_refs; i++) {
		struct fmd_dc_tag *t = mock_tag_row(dcd, dcd->mock_refs[i]);

		if (t)
			t->fm_ref = true;
	}
	/*
	 * The file's own bitmap bits, e.g. an add 5603h does not list yet.
	 * Its FM references are in mock_refs: an entry with no bits is no
	 * tag of its own, and goes when they do.
	 */
	for (uint32_t i = 0; i < dcd->n_mock_tags; i++) {
		struct fmd_dc_tag *t;
		bool any = false;

		for (int b = 0; b < FMD_DC_LD_BITMAP_BYTES && !any; b++)
			any = dcd->mock_tags[i].ref[b] || dcd->mock_tags[i].pend[b];
		if (!any || !(t = mock_tag_row(dcd, dcd->mock_tags[i].tag)))
			continue;
		for (int b = 0; b < FMD_DC_LD_BITMAP_BYTES; b++) {
			t->ref[b] |= dcd->mock_tags[i].ref[b];
			t->pend[b] |= dcd->mock_tags[i].pend[b];
		}
	}

	dcd->tags.validity = 0x03;
	dcd->tags.known = true;
	dcd->tags.unsupported = false;
	dcd->tags.gen++;
	/* the mock's list is current whenever it is made: its time is now */
	dcd->tags.read_at = time(NULL);
	/*
	 * Unless a fault of the file had the last read of it fail: what the
	 * mock holds has changed, and what cxl-fmd has read has not
	 */
	if (unlikely(dcd->mock_tags_unread)) {
		dcd->tags.gen = was.gen;
		dcd->tags.read_at = was.read_at;
		if (was.unsupported)
			dc_tags_none(dev);
		else
			dc_tags_unread(dev);
	}
}

/*
 * Remove a host's extent. Capacity of an FM-referenced tag "will remain
 * allocated ... even if all DCD Extents that reference it are removed"
 * (Section 7.6.7.6.7): when no other host holds it, the mock keeps it.
 */
static void mock_extent_remove(struct fmd_ctx *ctx, struct fmd_component *dev,
			       struct fmd_dc_extent *ext)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);

	if (dcd && mock_ref_has(dcd, ext->tag) && !extent_shared(dev, ext)) {
		struct fmd_dc_mock_hold *hold = calloc(1, sizeof(*hold));

		if (hold) {
			memcpy(hold->tag, ext->tag, FMD_DC_TAG_LEN);
			hold->region_id = ext->region_id;
			hold->shared_seq = ext->shared_seq;
			hold->phys = extent_phys(dev, ext);
			hold->len = ext->len;
			hold->next = dcd->mock_orphans;
			dcd->mock_orphans = hold;
		}
	}
	fmd_topology_remove(&ctx->topology, &ext->base);
}

/* Drop the mock's FM-held capacity of a tag */
static void mock_orphans_drop(struct fmd_dcd_info *dcd, const uint8_t *tag)
{
	struct fmd_dc_mock_hold **pp = &dcd->mock_orphans;

	while (*pp) {
		struct fmd_dc_mock_hold *h = *pp;

		if (!memcmp(h->tag, tag, FMD_DC_TAG_LEN)) {
			*pp = h->next;
			free(h);
		} else {
			pp = &h->next;
		}
	}
}

/* A mock host's regions and extents are as the mock has just set them */
static void mock_host_read_now(struct fmd_component *dev, int host_id)
{
	struct dc_host_state st;
	time_t now = time(NULL);

	if (dc_host_state(dev, host_id, &st)) {
		*st.regions_read = now;
		*st.extents_read = now;
	}
}

/* @tag among the @n distinct non-zero tags of @tags: added if it is not */
static void mock_tag_count(const uint8_t **tags, uint32_t *n, const uint8_t *tag)
{
	uint32_t t;

	if (fmd_dc_tag_is_zero(tag))
		return;
	for (t = 0; t < *n; t++) {
		if (!memcmp(tags[t], tag, FMD_DC_TAG_LEN))
			return;
	}
	tags[(*n)++] = tag;
}

/*
 * The mock's Number of Available Extents and Tags of each host: "its total
 * capacity minus all extents and tags tracked for capacity in the Pending,
 * Added, and FM-referenced states, respectively" (Section 9.13.3.3). The
 * counts are "on this LD" (Table 7-67). An extent a host holds, pending or
 * not, counts against that host, and each distinct non-zero tag among them
 * once. Which LD an FM-referenced extent that no host holds any more counts
 * against the specification does not say: the mock counts it, and its tag,
 * against every host that sees its region.
 */
static void dc_mock_recount(struct fmd_component *dev)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	struct fmd_component *child;
	struct fmd_dc_mock_hold *hold;
	const uint8_t **tags;
	size_t n_ext = 0;

	if (!dcd)
		return;

	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT)
		n_ext++;
	for (hold = dcd->mock_orphans; hold; hold = hold->next)
		n_ext++;
	for (struct fmd_dc_mock_offer *o = dcd->mock_offers; o; o = o->next)
		n_ext++;
	tags = calloc(n_ext ? n_ext : 1, sizeof(*tags));
	if (!tags)
		return;

	for (int h = 0; h < dcd->num_hosts; h++) {
		struct dc_host_state st;
		uint32_t extents = 0, n_tags = 0;

		if (!dc_host_state(dev, h, &st))
			continue;

		/* "in the Pending, Added, and FM-referenced states" */
		for (struct fmd_dc_mock_offer *o = dcd->mock_offers; o; o = o->next) {
			if (o->host_id != h)
				continue;
			extents += o->n;
			mock_tag_count(tags, &n_tags, o->tag);
		}

		child = dev->first_child;
		hold = dcd->mock_orphans;
		for (;;) {
			const uint8_t *tag;

			if (child) {
				struct fmd_dc_extent *ext;

				if (child->type != FMD_COMPONENT_DC_EXTENT) {
					child = child->next_sibling;
					continue;
				}
				ext = fmd_to_dc_extent(child);
				child = child->next_sibling;
				if (ext->host_id != h)
					continue;
				tag = ext->tag;
			} else if (hold) {
				struct fmd_dc_mock_hold *o = hold;

				hold = hold->next;
				if (!fmd_dc_find_region(dev, h, o->region_id))
					continue;
				tag = o->tag;
			} else {
				break;
			}

			extents++;
			mock_tag_count(tags, &n_tags, tag);
		}

		*st.extents_available = extents < *st.extents_supported ?
					*st.extents_supported - extents : 0;
		*st.tags_available = n_tags < *st.tags_supported ?
				     *st.tags_supported - n_tags : 0;
		/* the mock's state is current whenever it is counted: now */
		mock_host_read_now(dev, h);
	}

	free(tags);
}

/* The mock's state changed: its hosts' counters and its tag list follow */
void fmd_dc_mock_changed(struct fmd_component *dev)
{
	dc_mock_recount(dev);
	dc_mock_retag(dev);
}

struct dpa_range {
	uint64_t start;
	uint64_t end;
};

static int cmp_range(const void *a, const void *b)
{
	const struct dpa_range *ra = a, *rb = b;

	if (ra->start < rb->start)
		return -1;
	return ra->start > rb->start;
}

/*
 * Sorted list of the ranges of @region (one host's view of it) that are
 * taken: by any host's extent, or held by an FM reference. Each is placed
 * at its offset from the region base, in the DPA space of @region's host.
 */
static int collect_region_ranges(struct fmd_component *dev, struct fmd_dc_region *region,
				 struct dpa_range **out)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	struct fmd_component *child;
	struct fmd_dc_mock_hold *hold;
	struct dpa_range *ranges;
	int count = 0;

	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
		if (fmd_to_dc_extent(child)->region_id == region->region_id)
			count++;
	}
	for (hold = dcd->mock_orphans; hold; hold = hold->next) {
		if (hold->region_id == region->region_id)
			count++;
	}
	for (struct fmd_dc_mock_offer *o = dcd->mock_offers; o; o = o->next) {
		if (o->region_id == region->region_id)
			count += o->n;
	}

	ranges = calloc(count ? count : 1, sizeof(*ranges));
	if (!ranges)
		return -1;

	count = 0;
	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
		struct fmd_dc_extent *ext = fmd_to_dc_extent(child);

		if (ext->region_id == region->region_id) {
			ranges[count].start = region->base_dpa + extent_phys(dev, ext);
			ranges[count].end = ranges[count].start + ext->len;
			count++;
		}
	}
	for (hold = dcd->mock_orphans; hold; hold = hold->next) {
		if (hold->region_id == region->region_id) {
			ranges[count].start = region->base_dpa + hold->phys;
			ranges[count].end = ranges[count].start + hold->len;
			count++;
		}
	}
	/* capacity offered to a host that has not answered is taken too */
	for (struct fmd_dc_mock_offer *o = dcd->mock_offers; o; o = o->next) {
		if (o->region_id != region->region_id)
			continue;
		for (int i = 0; i < o->n; i++) {
			ranges[count].start = region->base_dpa + o->pieces[i].phys;
			ranges[count].end = ranges[count].start + o->pieces[i].len;
			count++;
		}
	}

	qsort(ranges, count, sizeof(*ranges), cmp_range);
	*out = ranges;
	return count;
}

/*
 * Something @host_id is to answer, of the @n @pieces, which it takes
 * (freed here if out of memory), last in @list: the host answers it after
 * the file's after_ticks turns of the event loop (fmd_dc_mock_tick()).
 * NULL if out of memory.
 */
static struct fmd_dc_mock_offer *mock_offer_queue(struct fmd_dcd_info *dcd,
						  struct fmd_dc_mock_offer **list,
						  int host_id, uint8_t region_id,
						  int n, struct fmd_dc_mock_piece *pieces)
{
	struct fmd_dc_mock_offer *o = calloc(1, sizeof(*o)), **pp;

	if (!o) {
		free(pieces);
		return NULL;
	}
	o->host_id = host_id;
	o->region_id = region_id;
	o->ticks = dcd->mock_host.after_ticks;
	o->n = n;
	o->pieces = pieces;
	for (pp = list; *pp; pp = &(*pp)->next)
		;
	*pp = o;
	return o;
}

/*
 * An add @host_id has not answered, of @n pieces, last in the list: the
 * host answers it after the file's after_ticks turns of the event loop
 * (fmd_dc_mock_tick()). NULL if out of memory.
 */
static struct fmd_dc_mock_offer *mock_offer_new(struct fmd_dcd_info *dcd, int host_id,
						const uint8_t *tag, uint8_t region_id,
						int n)
{
	struct fmd_dc_mock_piece *pieces = calloc(n ? n : 1, sizeof(*pieces));
	struct fmd_dc_mock_offer *o;

	if (!pieces)
		return NULL;
	o = mock_offer_queue(dcd, &dcd->mock_offers, host_id, region_id, n, pieces);
	if (o && tag)
		memcpy(o->tag, tag, FMD_DC_TAG_LEN);
	return o;
}

/*
 * Carve @length bytes out of the free space of @region for @host_id.
 * Contiguous policy needs a single gap; Free policy may span gaps.
 */
static int mock_allocate(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id,
			 struct fmd_dc_region *region, uint64_t length, bool contiguous,
			 const uint8_t tag[FMD_DC_TAG_LEN])
{
	struct dpa_range *used = NULL, *pieces = NULL;
	uint64_t bs = region->block_size ? region->block_size : CXL_CAPACITY_UNIT;
	uint64_t region_end = region->base_dpa + region->region_len;
	uint64_t cursor = region->base_dpa;
	uint64_t remaining = length;
	int n_used, n_pieces = 0;
	unsigned int seq = 0;
	int rc = 0;

	n_used = collect_region_ranges(dev, region, &used);
	if (n_used < 0)
		return -ENOMEM;

	pieces = calloc(n_used + 1, sizeof(*pieces));
	if (!pieces) {
		free(used);
		return -ENOMEM;
	}

	/* Walk gaps between occupied ranges, then the tail gap */
	for (int i = 0; i <= n_used && remaining; i++) {
		uint64_t gap_end = (i < n_used) ? used[i].start : region_end;
		uint64_t gap = (gap_end > cursor) ? gap_end - cursor : 0;

		gap -= gap % bs;

		if (contiguous) {
			if (gap >= length) {
				pieces[n_pieces].start = cursor;
				pieces[n_pieces].end = cursor + length;
				n_pieces++;
				remaining = 0;
			}
		} else if (gap) {
			uint64_t take = gap < remaining ? gap : remaining;
			pieces[n_pieces].start = cursor;
			pieces[n_pieces].end = cursor + take;
			n_pieces++;
			remaining -= take;
		}

		if (i < n_used && used[i].end > cursor)
			cursor = used[i].end;
	}

	if (remaining) {
		rc = -ENOSPC;
		goto out;
	}

	/*
	 * Shared Extent Sequence: "For extents that describe non-shareable
	 * regions, this field shall be 0. For extents describing shareable
	 * regions this field shall be within the range of 0 to n-1 where n
	 * is the number of extents, with each value appearing only once"
	 * (Table 8-230). The table is one host's Extent List: the pieces of
	 * a Sharable add are numbered on from the host's extents with the tag.
	 */
	if (region->flags & FMD_DC_REGION_SHAREABLE) {
		struct fmd_component *child;

		fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
			struct fmd_dc_extent *e = fmd_to_dc_extent(child);

			if (e->host_id == host_id &&
			    memcmp(e->tag, tag, FMD_DC_TAG_LEN) == 0 &&
			    (unsigned int)e->shared_seq + 1 > seq)
				seq = e->shared_seq + 1;
		}
	}

	/* a host that answers later: the capacity is offered, not its yet */
	if (fmd_memdev_dcd(dev)->mock_host.set) {
		bool shared = region->flags & FMD_DC_REGION_SHAREABLE;
		struct fmd_dc_mock_offer *o = mock_offer_new(fmd_memdev_dcd(dev), host_id,
							     tag, region->region_id,
							     n_pieces);

		if (!o) {
			rc = -ENOMEM;
			goto out;
		}
		for (int i = 0; i < n_pieces; i++) {
			o->pieces[i].phys = pieces[i].start - region->base_dpa;
			o->pieces[i].len = pieces[i].end - pieces[i].start;
			o->pieces[i].shared_seq = shared ? seq + i : 0;
		}
		fmd_info(ctx, "%s: mock DC add host %d region %u offered, %d piece(s)",
			 dev->id, host_id, region->region_id, n_pieces);
		goto out;
	}

	for (int i = 0; i < n_pieces; i++) {
		bool shared = region->flags & FMD_DC_REGION_SHAREABLE;
		struct fmd_dc_extent *ext = fmd_dc_extent_add(ctx, dev, host_id, pieces[i].start,
							      pieces[i].end - pieces[i].start,
							      tag, shared ? seq + i : 0,
							      region->region_id);
		if (!ext) {
			rc = -ENOMEM;
			goto out;
		}
		/* The mock host accepts immediately, so nothing is left pending */

		fmd_info(ctx, "%s: mock DC add host %d region %u dpa 0x%" PRIx64
			 " len %" PRIu64 " MB", dev->id, host_id, region->region_id,
			 ext->start_dpa, (uint64_t)(ext->len / FMD_MIB));
	}

out:
	free(used);
	free(pieces);
	return rc;
}

/* Whether @ext is in region @region_id and has @tag */
static bool extent_tagged_in(const struct fmd_dc_extent *ext, uint8_t region_id,
			     const uint8_t *tag)
{
	return ext->region_id == region_id && !memcmp(ext->tag, tag, FMD_DC_TAG_LEN);
}

/* Whether what an FM reference keeps, @hold, is in region @region_id with @tag */
static bool hold_tagged_in(const struct fmd_dc_mock_hold *hold, uint8_t region_id,
			   const uint8_t *tag)
{
	return hold->region_id == region_id && !memcmp(hold->tag, tag, FMD_DC_TAG_LEN);
}

/*
 * Enable Shared Access: give @host_id, in @region, the capacity the tag
 * names. It is copied from the holder with the lowest Host ID, each piece
 * at the same offset into @host_id's view of the region, or from what an
 * FM reference keeps when no host holds it.
 */
static int mock_share(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id,
		      struct fmd_dc_region *region, const uint8_t tag[FMD_DC_TAG_LEN])
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	struct fmd_component *child;
	struct fmd_dc_mock_hold *hold;
	int src = -1;

	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
		struct fmd_dc_extent *ext = fmd_to_dc_extent(child);

		if (extent_tagged_in(ext, region->region_id, tag) &&
		    (src < 0 || ext->host_id < src))
			src = ext->host_id;
	}

	if (dcd->mock_host.set) {
		struct fmd_dc_mock_offer *o;
		int n = 0;

		fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
			struct fmd_dc_extent *ext = fmd_to_dc_extent(child);

			n += src >= 0 && ext->host_id == src &&
			     extent_tagged_in(ext, region->region_id, tag);
		}
		for (hold = dcd->mock_orphans; src < 0 && hold; hold = hold->next)
			n += hold_tagged_in(hold, region->region_id, tag);
		o = mock_offer_new(dcd, host_id, tag, region->region_id, n);
		if (!o)
			return -ENOMEM;
		n = 0;
		fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
			struct fmd_dc_extent *ext = fmd_to_dc_extent(child);

			if (src < 0 || ext->host_id != src ||
			    !extent_tagged_in(ext, region->region_id, tag))
				continue;
			o->pieces[n].phys = extent_phys(dev, ext);
			o->pieces[n].len = ext->len;
			o->pieces[n++].shared_seq = ext->shared_seq;
		}
		for (hold = dcd->mock_orphans; src < 0 && hold; hold = hold->next) {
			if (!hold_tagged_in(hold, region->region_id, tag))
				continue;
			o->pieces[n].phys = hold->phys;
			o->pieces[n].len = hold->len;
			o->pieces[n++].shared_seq = hold->shared_seq;
		}
		return 0;
	}

	if (src >= 0) {
		fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
			struct fmd_dc_extent *ext = fmd_to_dc_extent(child), *copy;

			if (ext->host_id != src ||
			    !extent_tagged_in(ext, region->region_id, tag))
				continue;
			copy = fmd_dc_extent_add(ctx, dev, host_id,
						 region->base_dpa + extent_phys(dev, ext),
						 ext->len, tag, ext->shared_seq,
						 region->region_id);
			if (!copy)
				return -ENOMEM;
		}
		return 0;
	}

	for (hold = dcd->mock_orphans; hold; hold = hold->next) {
		struct fmd_dc_extent *copy;

		if (!hold_tagged_in(hold, region->region_id, tag))
			continue;
		copy = fmd_dc_extent_add(ctx, dev, host_id, region->base_dpa + hold->phys,
					 hold->len, tag, hold->shared_seq, region->region_id);
		if (!copy)
			return -ENOMEM;
	}
	/* a host holds it now */
	mock_orphans_drop(dcd, tag);
	return 0;
}

static int mock_dc_add(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id,
		       uint8_t policy, uint8_t region_id, uint64_t length,
		       const uint8_t tag[FMD_DC_TAG_LEN],
		       struct fmd_dc_extent **extents, int ext_count)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	struct fmd_dc_region *region;
	struct fmd_component *child;
	struct fmd_dc_mock_hold *hold;
	int matched = 0, held = 0;

	switch (policy) {
	case FMD_DC_POLICY_FREE:
	case FMD_DC_POLICY_CONTIGUOUS:
		region = fmd_dc_find_region(dev, host_id, region_id);
		if (!region)
			return -ENOENT;
		if (length == 0 || length > region->region_len ||
		    (region->block_size && length % region->block_size))
			return -EINVAL;
		return mock_allocate(ctx, dev, host_id, region, length,
				     policy == FMD_DC_POLICY_CONTIGUOUS, tag);

	case FMD_DC_POLICY_PRESCRIPTIVE:
		if (ext_count <= 0 || !extents)
			return -EINVAL;
		for (int i = 0; i < ext_count; i++) {
			struct fmd_dc_extent *ext = extents[i];

			if (!ext)
				return -ENOENT;
			/*
			 * Invalid Extent List "When the Selection Policy is
			 * set to Prescriptive and any of the DPAs are already
			 * accessible to the same LD" (Section 7.6.7.6.5).
			 */
			if (ext->host_id == host_id)
				return -EINVAL;
		}
		/*
		 * Every extent is some host's, in that host's DPA space:
		 * capacity another host holds is shared with Enable Shared
		 * Access and its tag, not named again here. The specification
		 * does not say what a device does with such a list: refusing
		 * it is the mock's choice.
		 */
		return -EBUSY;

	case FMD_DC_POLICY_SHARED_ACCESS:
		/*
		 * Section 7.6.7.6.5: Enable Shared Access "shall also fail
		 * with Invalid Input" "When the specified region is not
		 * Sharable", "When the tagged capacity is already mapped to
		 * any Host ID via a non-Sharable region", "When the tagged
		 * capacity cannot be added to the requested region due to
		 * device-imposed restrictions" and "When the same tagged
		 * capacity is currently accessible by the same LD". The
		 * mock's restriction is that the capacity is added in the
		 * region number its holders have it in: phys is an offset
		 * into that region.
		 */
		region = fmd_dc_find_region(dev, host_id, region_id);
		if (!region)
			return -ENOENT;
		if (!(region->flags & FMD_DC_REGION_SHAREABLE))
			return -EINVAL;
		fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
			struct fmd_dc_extent *ext = fmd_to_dc_extent(child);

			if (memcmp(ext->tag, tag, FMD_DC_TAG_LEN) != 0)
				continue;
			if (!(extent_region_flags(dev, ext) & FMD_DC_REGION_SHAREABLE) ||
			    ext->host_id == host_id)
				return -EINVAL;
			held++;
			if (ext->region_id == region_id)
				matched++;
		}
		for (hold = dcd->mock_orphans; hold; hold = hold->next) {
			if (memcmp(hold->tag, tag, FMD_DC_TAG_LEN))
				continue;
			held++;
			if (hold->region_id == region_id)
				matched++;
		}
		/* no capacity has the tag at all */
		if (!held)
			return -ENOENT;
		if (!matched)
			return -EINVAL;
		return mock_share(ctx, dev, host_id, region, tag);

	default:
		return -EINVAL;
	}
}

/*
 * Release the @n ranges of @pieces (@phys the host's DPA) from @host_id:
 * the extent each is in goes, or loses its tail or head. Ranges no extent
 * of the host has any more are left.
 */
static void mock_release_apply(struct fmd_ctx *ctx, struct fmd_component *dev,
			       int host_id, const struct fmd_dc_mock_piece *pieces,
			       int n)
{
	for (int i = 0; i < n; i++) {
		struct fmd_component *child;
		uint64_t dpa = pieces[i].phys, len = pieces[i].len;

		fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
			struct fmd_dc_extent *ext = fmd_to_dc_extent(child);

			if (ext->host_id != host_id || dpa < ext->start_dpa ||
			    dpa - ext->start_dpa >= ext->len)
				continue;
			if (dpa == ext->start_dpa && len >= ext->len) {
				mock_extent_remove(ctx, dev, ext);
			} else if (dpa + len == ext->start_dpa + ext->len) {
				ext->len -= len;
			} else if (dpa == ext->start_dpa) {
				ext->start_dpa += len;
				ext->len -= len;
			}
			break;
		}
	}
}

/*
 * The release of @pieces from @host_id, which takes them (freed here): at
 * once, or, when the file's host answers later and the removal is not
 * forced, when the host carries it out (fmd_dc_mock_tick()). Of Forced
 * Removal, "Device does not wait for a Release Dynamic Capacity command
 * from the host. Host immediately loses access to released capacity"
 * (Table 7-73): the mock removes it at once.
 */
static int mock_release_pieces(struct fmd_ctx *ctx, struct fmd_component *dev,
			       int host_id, bool forced, struct fmd_dc_mock_piece *pieces,
			       int n)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);

	if (!dcd->mock_host.set || forced) {
		mock_release_apply(ctx, dev, host_id, pieces, n);
		free(pieces);
		return 0;
	}
	if (!mock_offer_queue(dcd, &dcd->mock_releases, host_id, FMD_DC_REGION_NONE,
			      n, pieces))
		return -ENOMEM;
	fmd_info(ctx, "%s: mock DC release from host %d of %d piece(s) waits for the host",
		 dev->id, host_id, n);
	return 0;
}

/* Whether @ext is @host_id's and has @tag */
static bool extent_of_host_tagged(const struct fmd_dc_extent *ext, int host_id,
				  const uint8_t *tag)
{
	return ext->host_id == host_id && !memcmp(ext->tag, tag, FMD_DC_TAG_LEN);
}

/* Whether @ext is in a Sharable region of its own host and has a tag */
static bool extent_sharable_tagged(struct fmd_component *dev, struct fmd_dc_extent *ext)
{
	return !fmd_dc_tag_is_zero(ext->tag) &&
	       (extent_region_flags(dev, ext) & FMD_DC_REGION_SHAREABLE);
}

static int mock_dc_release(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id,
			   uint8_t policy, bool forced, uint64_t length,
			   const uint8_t tag[FMD_DC_TAG_LEN],
			   struct fmd_dc_extent **extents, int ext_count)
{
	struct fmd_component *child, *next;
	struct fmd_dc_mock_piece *pieces;
	uint64_t remaining = length, held = 0;
	bool sharable = false;
	int n = 0;

	switch (policy) {
	case FMD_DC_REL_POLICY_TAG_BASED:
		/*
		 * Release Length bytes carrying Tag. Length "Shall be > 0"
		 * (Table 7-73), and more than the host holds with the tag is
		 * Resources Exhausted (Section 7.6.7.6.6). Of sharable
		 * capacity, the host's access is removed with the whole of
		 * it: Invalid Input "When the Tag represents sharable
		 * capacity, and the Extent List covers only a portion of the
		 * capacity associated with the Tag" (Section 7.6.7.6.6). That
		 * a Length short of it is that portion is the mock's reading:
		 * the sentence names the Extent List. Capacity in a region
		 * that is not Sharable is trimmed from the tail.
		 */
		if (length == 0)
			return -EINVAL;
		fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
			struct fmd_dc_extent *ext = fmd_to_dc_extent(child);

			if (!extent_of_host_tagged(ext, host_id, tag))
				continue;
			held += ext->len;
			if (extent_sharable_tagged(dev, ext))
				sharable = true;
		}
		if (!held)
			return -ENOENT;
		if (length > held)
			return -ENOSPC;
		if (sharable && length < held)
			return -EINVAL;

		/* the tail of each extent with the tag, in order, until Length */
		fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
			struct fmd_dc_extent *ext = fmd_to_dc_extent(child);

			n += extent_of_host_tagged(ext, host_id, tag);
		}
		pieces = calloc(n ? n : 1, sizeof(*pieces));
		if (!pieces)
			return -ENOMEM;
		n = 0;
		for (child = dev->first_child; child && remaining; child = next) {
			struct fmd_dc_extent *ext;
			uint64_t take;

			next = child->next_sibling;
			if (child->type != FMD_COMPONENT_DC_EXTENT)
				continue;
			ext = fmd_to_dc_extent(child);
			if (!extent_of_host_tagged(ext, host_id, tag))
				continue;
			take = remaining < ext->len ? remaining : ext->len;
			pieces[n].phys = ext->start_dpa + ext->len - take;
			pieces[n++].len = take;
			remaining -= take;
		}
		return mock_release_pieces(ctx, dev, host_id, forced, pieces, n);

	case FMD_DC_REL_POLICY_PRESCRIPTIVE:
		if (ext_count <= 0 || !extents)
			return -EINVAL;
		for (int i = 0; i < ext_count; i++) {
			struct fmd_dc_extent *ext = extents[i];

			if (!ext || ext->host_id != host_id)
				return -ENOENT;
			/*
			 * Invalid Physical Address "if an extent in the Extent
			 * List covers a nonexistent or pending ... DPA range
			 * and the Forced Removal flag is not set" (Section
			 * 7.6.7.6.6); with it, the device marks the Extent
			 * Group "Dead", and the extent goes.
			 */
			if (ext->pending && !forced)
				return -EINVAL;
			/*
			 * A list that covers only part of the host's capacity
			 * of a sharable tag is Invalid Input (Section
			 * 7.6.7.6.6), as it is a malformed list for the host's
			 * own Release Dynamic Capacity (Section 8.2.10.9.9.4).
			 */
			if (!extent_sharable_tagged(dev, ext))
				continue;
			fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
				struct fmd_dc_extent *o = fmd_to_dc_extent(child);
				bool listed = false;

				if (!extent_of_host_tagged(o, host_id, ext->tag) ||
				    !extent_sharable_tagged(dev, o))
					continue;
				for (int j = 0; j < ext_count && !listed; j++)
					listed = extents[j] == o;
				if (!listed)
					return -EINVAL;
			}
		}
		pieces = calloc(ext_count, sizeof(*pieces));
		if (!pieces)
			return -ENOMEM;
		for (int i = 0; i < ext_count; i++) {
			pieces[i].phys = extents[i]->start_dpa;
			pieces[i].len = extents[i]->len;
		}
		return mock_release_pieces(ctx, dev, host_id, forced, pieces, ext_count);

	default:
		return -EINVAL;
	}
}

/*
 * 5606h and 5607h "shall return Invalid Input if the Tag in the payload
 * does not match an existing sharable tag" (Sections 7.6.7.6.7 and
 * 7.6.7.6.8): the tag must be on an extent in a Sharable region, or be
 * capacity an FM reference keeps.
 */
static int mock_dc_reference(struct fmd_component *dev,
			     const uint8_t tag[FMD_DC_TAG_LEN], bool add)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	struct fmd_component *child;
	struct fmd_dc_mock_hold *hold;
	bool sharable = false;

	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
		struct fmd_dc_extent *ext = fmd_to_dc_extent(child);

		if (memcmp(ext->tag, tag, FMD_DC_TAG_LEN) == 0 &&
		    (extent_region_flags(dev, ext) & FMD_DC_REGION_SHAREABLE))
			sharable = true;
	}
	for (hold = dcd->mock_orphans; hold; hold = hold->next) {
		if (!memcmp(hold->tag, tag, FMD_DC_TAG_LEN) &&
		    (region_flags_any(dev, hold->region_id) & FMD_DC_REGION_SHAREABLE))
			sharable = true;
	}
	if (!sharable)
		return -EINVAL;

	/* adding it again succeeds (Section 7.6.7.6.7) */
	fmd_dc_mock_ref_set(dcd, tag, add);
	/* the reference was what kept it */
	if (!add)
		mock_orphans_drop(dcd, tag);

	return 0;
}

/* Apply a region configuration change to every host's view of the region */
static void apply_region_config(struct fmd_component *dev, uint8_t region_id,
				uint64_t block_size, bool sanitize)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);

	for (int h = 0; h < dcd->num_hosts; h++) {
		struct fmd_dc_region *r = fmd_dc_find_region(dev, h, region_id);
		if (r) {
			r->block_size = block_size;
			r->sanitize_on_release = sanitize;
		}
	}
}

/*
 * ============================================================================
 * Hardware implementation (libcxlmi)
 * ============================================================================
 */

/*
 * The 56xxh commands are sent untunnelled to a device on an MCTP endpoint
 * of its own, and to a switch-attached MLD with the Tunnel Management
 * Command, which "instructs a switch to tunnel the provided command to the
 * FM-owned LD of the MLD on the specified port" (Section 7.6.7.3.1). They are never tunnelled to an
 * LD: the command set is "used by the FM to manage memory assignment within
 * an LD-FAM DCD" (Section 7.6.7.6), and names the host by Host ID. The
 * tunnel is in *@ti, CXLMI_NO_TUNNEL or @buf, along the path to the MLD
 * (fmd_mld_path()); returns false, with nothing to send, if it has none.
 */
static bool dcd_tunnel(struct fmd_component *dev, struct cxlmi_tunnel_info *buf,
		       struct cxlmi_tunnel_info **ti)
{
	*ti = CXLMI_NO_TUNNEL;
	if (dev->type == FMD_COMPONENT_MLD)
		return fmd_mld_tunnel(fmd_to_mld(dev), buf, ti);
	return true;
}

/*
 * The endpoint the 56xxh commands of @dev go on, and in *@ti the tunnel
 * through it (dcd_tunnel()). A Multi-Headed device's go to its LD Pool CCI,
 * on the route to it (fmd_mhd_pool_route()): the CCI "for management of all
 * LDs within the device" (Section 2.5), where discovery read the pool.
 * NULL, with nothing to send, if no route to that CCI is known, or an MLD
 * has no path.
 */
static struct cxlmi_endpoint *dcd_ep(struct fmd_component *dev,
				     struct cxlmi_tunnel_info **ti,
				     struct cxlmi_tunnel_info *buf)
{
	struct cxlmi_endpoint *ep;

	if (dev->type == FMD_COMPONENT_MHD)
		return fmd_mhd_pool_route(fmd_to_mhd(dev), &ep, ti, buf) ?
		       NULL : ep;
	return dcd_tunnel(dev, buf, ti) ? dev->ep : NULL;
}

/*
 * What a DCD Management command that failed comes to. A negative @rc is
 * libcxlmi failing to carry the command: alike for a request not sent, one
 * not answered, and a response it could not read, so the device may have
 * carried it out, and the outcome is not known (-EREMOTEIO); anything else
 * is the Return Code the device gave. Initiate Dynamic
 * Capacity Add (5604h) and Release (5605h) fail with Invalid Input, Invalid
 * Extent List or Invalid Physical Address for what was asked, with
 * Resources Exhausted when the device has no room for it, and with Retry
 * Required when the LD's Dynamic Capacity Event Log would overflow (CXL
 * r4.0 Sections 7.6.7.6.5 and 7.6.7.6.6). Set DC Region Configuration
 * (5602h) "shall fail with Unsupported" when "one or more blocks are
 * allocated to the specified region" (Section 7.6.7.6.3); its other
 * Unsupported case, a Sanitize on Release that cannot be changed, is
 * refused before the command is sent.
 *
 * Returns -EINVAL, -ENOSPC, -EAGAIN (Retry Required or Busy), -EBUSY
 * (5602h Unsupported), -EREMOTEIO (outcome not known) or -EIO for anything
 * else.
 */
static int dc_cmd_errno(int rc, bool unsupported_is_busy)
{
	if (rc < 0)
		return -EREMOTEIO;

	switch (rc) {
	case CXLMI_RET_INPUT:
	case CXLMI_RET_EXTENT_LIST:
	case CXLMI_RET_PADDR:
		return -EINVAL;
	case CXLMI_RET_RESOURCEEXHAUSTED:
		return -ENOSPC;
	case CXLMI_RET_RETRY:
	case CXLMI_RET_BUSY:
		return -EAGAIN;
	case CXLMI_RET_UNSUPPORTED:
		return unsupported_is_busy ? -EBUSY : -EIO;
	default:
		return -EIO;
	}
}

static void dc_cmd_failed(struct fmd_ctx *ctx, struct fmd_component *dev,
			  const char *what, int rc)
{
	if (rc < 0)
		fmd_warn(ctx, "%s: %s: outcome not known (not sent, not answered, or "
			 "the response could not be read): %d", dev->id, what, rc);
	else
		fmd_warn(ctx, "%s: %s failed: %d (%s)", dev->id, what, rc,
			 cxlmi_cmd_retcode_tostr(rc));
}

static int dc_refresh_after(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id,
			    const char *what);
static void dc_hosts_dirty(struct fmd_component *dev, int host_id);
static void dc_tasks_judge(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id);
static bool dc_add_answer_unseen(struct fmd_ctx *ctx, struct fmd_component *dev,
				 int host_id);
static void dc_tasks_base_trim(struct fmd_ctx *ctx, struct fmd_component *dev,
			       int host_id);
static bool dc_task_host_open(struct fmd_ctx *ctx, struct fmd_component *dev,
			      int host_id);
static void dc_tasks_add_response(struct fmd_ctx *ctx, struct fmd_component *dev,
				  int host_id, uint16_t handle, const uint8_t *d);
static void dc_tasks_handles_cleared(struct fmd_ctx *ctx, struct fmd_component *dev,
				     const struct cxlmi_event_record *r, int n);

/* Host IDs a device exposes: SLD 0, MLD and MHD each LD */
static int dc_hosts(struct fmd_component *dev, int *hosts, int max)
{
	struct fmd_component *child;
	int n = 0;

	switch (dev->type) {
	case FMD_COMPONENT_SLD:
		if (max > 0)
			hosts[n++] = 0;
		break;
	case FMD_COMPONENT_MLD:
	case FMD_COMPONENT_MHD:
		fmd_for_each_child_type(dev, child, FMD_COMPONENT_LD) {
			if (n < max)
				hosts[n++] = fmd_to_ld(child)->ld_id;
		}
		break;
	default:
		break;
	}
	return n;
}

/* One region of a 5601h read, staged until every page has been read */
struct dc_region_staged {
	bool     present;
	uint64_t base_dpa, decode_len, region_len, block_size;
	uint8_t  flags;
	bool     sanitize_on_release;
};

/*
 * The host's region table becomes what @st says: a region still there is
 * updated in place, so that its component, and what refers to it, stays;
 * one no longer there goes; a new one is added. An extent of the host
 * takes the region its DPA is in now, so that none names a region that
 * has gone, even when the read of the extents after this fails.
 */
static int apply_host_regions(struct fmd_ctx *ctx, struct fmd_component *dev,
			      struct fmd_component *owner, int host_id,
			      const struct dc_region_staged *st)
{
	struct fmd_component *child, *next;
	bool have[FMD_MAX_DC_REGIONS] = { false };

	for (child = owner->first_child; child; child = next) {
		struct fmd_dc_region *r;

		next = child->next_sibling;
		if (child->type != FMD_COMPONENT_DC_REGION)
			continue;
		r = fmd_to_dc_region(child);
		if (r->region_id >= FMD_MAX_DC_REGIONS || !st[r->region_id].present ||
		    have[r->region_id]) {
			fmd_topology_remove(&ctx->topology, child);
			continue;
		}
		have[r->region_id] = true;
	}

	for (int id = 0; id < FMD_MAX_DC_REGIONS; id++) {
		struct fmd_dc_region *r;

		if (!st[id].present)
			continue;
		r = have[id] ? fmd_dc_find_region(dev, host_id, id) :
			       fmd_dc_region_add(ctx, owner, id, host_id);
		if (!r)
			return -ENOMEM;
		r->base_dpa = st[id].base_dpa;
		r->decode_len = st[id].decode_len;
		r->region_len = st[id].region_len;
		r->block_size = st[id].block_size;
		r->flags = st[id].flags;
		r->sanitize_on_release = st[id].sanitize_on_release;
	}

	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
		struct fmd_dc_extent *ext = fmd_to_dc_extent(child);
		struct fmd_dc_region *r;

		if (ext->host_id != host_id)
			continue;
		r = region_for_dpa(dev, host_id, ext->start_dpa);
		ext->region_id = r ? r->region_id : FMD_DC_REGION_NONE;
	}
	return 0;
}

/*
 * Read the host's regions with Get Host DC Region Configuration (5601h), a
 * page at a time, and change the table only once every page has been read
 * (cxl-fmd's choice). 5601h has no generation number, unlike 5603h, so a
 * table that changes between pages cannot be told from one that does not:
 * what is staged is what the pages said; a page with no regions short of
 * the Number of Available Regions is not an end. A page that fails, or such
 * a page, leaves the table, and the host's counters, as they were, and the
 * host is marked stale by the caller.
 */
static int hw_refresh_regions(struct fmd_ctx *ctx, struct fmd_component *dev,
			      struct cxlmi_endpoint *ep, struct cxlmi_tunnel_info *ti,
			      int host_id)
{
	struct cxlmi_cmd_fmapi_get_host_dc_region_config_req req = {0};
	/* room for as many region entries as the device can claim to return */
	union {
		struct cxlmi_cmd_fmapi_get_host_dc_region_config_rsp rsp;
		uint8_t room[sizeof(struct cxlmi_cmd_fmapi_get_host_dc_region_config_rsp) +
			     FMD_CCI_LIST_MAX *
			     sizeof(((struct cxlmi_cmd_fmapi_get_host_dc_region_config_rsp *)0)->region_configs[0])];
	} u = { 0 };
	struct cxlmi_cmd_fmapi_get_host_dc_region_config_rsp *rsp = &u.rsp;
	struct dc_region_staged st[FMD_MAX_DC_REGIONS] = { 0 };
	struct fmd_component *owner = fmd_dc_host_component(dev, host_id);
	struct dc_host_state hs;
	int rc;

	if (!owner)
		return -ENOENT;

	/*
	 * Region Count regions from Starting Region Index on, as many at a
	 * time as fit a response: 4h + regions * 28h + 10h (Table 7-67), and
	 * all eight do not fit the 256 bytes every CCI supports.
	 */
	for (int start = 0; start < FMD_MAX_DC_REGIONS; ) {
		int want = fmd_cci_list_fit(dev, 0x4 + 0x10, 0x28,
					    FMD_MAX_DC_REGIONS - start);

		req.host_id = host_id;
		req.region_cnt = want;
		req.start_region_id = start;

		rc = cxlmi_cmd_fmapi_get_host_dc_region_config(ep, ti, &req, rsp);
		if (rc) {
			fmd_warn(ctx, "%s: get host %d DC region config failed: %d",
				 dev->id, host_id, rc);
			return -EIO;
		}
		/* past the regions asked for, the counts after them are overwritten */
		if (rsp->regions_returned > want) {
			fmd_warn(ctx, "%s: host %d: %d DC regions returned, %d requested",
				 dev->id, host_id, rsp->regions_returned, want);
			return -EIO;
		}
		/*
		 * No regions, while the host has more from this index on:
		 * Region Count is "The maximum number of region
		 * configurations to return" (Table 7-66), never 0 here, and
		 * this page says nothing of the regions after it. They were
		 * not read to their end: taking the ones not reached as gone
		 * would remove them, and their extents with them.
		 */
		if (!rsp->regions_returned && start < rsp->num_regions) {
			fmd_warn(ctx, "%s: host %d DC regions: none of the %d "
				 "regions from index %d returned", dev->id, host_id,
				 rsp->num_regions - start, start);
			return -EAGAIN;
		}

		for (int i = 0; i < rsp->regions_returned; i++) {
			struct dc_region_staged *r = &st[start + i];

			/* "Report 0 if the region is unavailable" (Table 8-347) */
			if (rsp->region_configs[i].region_len == 0)
				continue;

			r->present = true;
			r->base_dpa = rsp->region_configs[i].base;
			r->decode_len = rsp->region_configs[i].decode_len;
			r->region_len = rsp->region_configs[i].region_len;
			r->block_size = rsp->region_configs[i].block_size;
			/*
			 * CXL r4.0 Table 7-68: Attributes1 at 20h, "Bit[2]:
			 * NonVolatile" to "Bit[6]: Read-Only", the bits of
			 * FMD_DC_REGION_*; Attributes2 at 24h, "Bit[0]:
			 * Sanitize on Release".
			 */
			r->flags = rsp->region_configs[i].attributes1;
			r->sanitize_on_release = rsp->region_configs[i].attributes2 &
						 CXLMI_DC_REGION_SANITIZE_ON_RELEASE;
		}

		start += rsp->regions_returned;
		/* Number of Available Regions, and a device with nothing more */
		if (rsp->regions_returned == 0 || start >= rsp->num_regions)
			break;
	}

	rc = apply_host_regions(ctx, dev, owner, host_id, st);
	if (rc)
		return rc;

	/* the counters after the last page's regions, and when it was read */
	if (dc_owner_state(dev, owner, &hs)) {
		*hs.extents_supported = rsp->num_extents_supported;
		*hs.extents_available = rsp->num_extents_available;
		*hs.tags_supported = rsp->num_tags_supported;
		*hs.tags_available = rsp->num_tags_available;
		*hs.regions_read = time(NULL);
	}

	return 0;
}

/*
 * The time of the service when the host's last read of its regions, or
 * of its extents, completed: when the last page was answered. Neither is
 * a time the device reports, and 5601h has no generation number, so the
 * region table is what its pages said, not a snapshot of one instant
 * (cxl-fmd's). A read that fails leaves the time of the one before.
 */
void fmd_dc_host_read_times(struct fmd_component *dev, int host_id,
			    time_t *regions, time_t *extents)
{
	struct dc_host_state st;

	*regions = *extents = 0;
	if (dc_host_state(dev, host_id, &st)) {
		*regions = *st.regions_read;
		*extents = *st.extents_read;
	}
}

enum fmd_dc_sync fmd_dc_host_sync(struct fmd_component *dev, int host_id)
{
	struct dc_host_state st;

	return dc_host_state(dev, host_id, &st) ? (enum fmd_dc_sync)*st.sync :
						 FMD_DC_SYNC_NEVER;
}

/*
 * Whether host @host_id of @dev is not known to be as it was last read. A
 * mock's host is as the mock holds it, read or not, unless a read of it
 * failed or is owed: a fault of the file.
 */
static bool dc_host_unread(struct fmd_component *dev, int host_id)
{
	enum fmd_dc_sync sync = fmd_dc_host_sync(dev, host_id);

	return likely(dev_is_hw(dev)) ? sync != FMD_DC_SYNC_OK :
					fmd_dc_sync_behind(sync);
}

/* Record how a host's 5603h read went; @rc 0 is a read that completed */
static void dc_host_synced(struct fmd_component *dev, int host_id, int rc,
			   uint32_t generation)
{
	struct dc_host_state st;

	if (!dc_host_state(dev, host_id, &st))
		return;
	if (rc) {
		*st.sync = FMD_DC_SYNC_STALE;
		*st.sync_err = rc;
	} else {
		*st.ext_gen = generation;
		*st.sync = FMD_DC_SYNC_OK;
		*st.sync_err = 0;
		*st.extents_read = time(NULL);
	}
}

/*
 * The host is to be read again: what it has may have changed and nothing
 * may say so again. Only a read that completes, through dc_host_synced(),
 * takes it back to OK; until then fmd_dcd_retry_stale() reads it.
 */
static void dc_host_dirty(struct fmd_component *dev, int host_id)
{
	struct dc_host_state st;

	if (dc_host_state(dev, host_id, &st) && *st.sync != FMD_DC_SYNC_STALE)
		*st.sync = FMD_DC_SYNC_DIRTY;
}

/*
 * Bring the host's extents in line with 5603h, the "Extent list for the
 * specified host" (Table 7-71). The list is read a page at a time, and from
 * Starting Extent Index 0 again when the Extent List Generation Number, "a
 * device-generated value that is used to indicate that the list has
 * changed", changes on a later page; a page with no extents short of its
 * Total Extent Count is not an end. Only a list read to its end is used:
 * new DPAs are added, the host's extents the device no longer lists are
 * dropped, and the rest are updated in place so their identity survives the
 * refresh. A read that fails leaves the host's extents as they were, marked
 * stale. The extents of other hosts are not touched: "The DPA ranges
 * exposed by the device to each host are independent of one another"
 * (Section 9.13.3).
 */
static int hw_refresh_extents(struct fmd_ctx *ctx, struct fmd_component *dev,
			      struct cxlmi_endpoint *ep, struct cxlmi_tunnel_info *ti,
			      int host_id)
{
	struct cxlmi_cmd_fmapi_get_dc_region_extent_lists_req req;
	struct cxlmi_cmd_fmapi_get_dc_region_extent_lists_rsp *rsp;
	struct fmd_component *child, *next;
	typeof(rsp->extents[0]) *list = NULL;
	uint32_t n = 0, cap = 0;
	uint32_t start = 0, generation = 0;
	int retries = 0;
	int rc = 0;

	rsp = calloc(1, sizeof(*rsp) + DC_EXT_LIST_PAGE * sizeof(rsp->extents[0]));
	if (!rsp) {
		/* not read: stale, as for any read that fails */
		dc_host_synced(dev, host_id, -ENOMEM, 0);
		return -ENOMEM;
	}

	for (;;) {
		memset(&req, 0, sizeof(req));
		req.host_id = host_id;
		req.extent_count = fmd_cci_list_fit(dev, sizeof(*rsp),
						    sizeof(rsp->extents[0]),
						    DC_EXT_LIST_PAGE);
		req.start_extent_index = start;

		rc = cxlmi_cmd_fmapi_get_dc_region_extent_lists(ep, ti, &req,
								rsp);
		if (rc) {
			fmd_warn(ctx, "%s: get host %d DC extent list failed: %d",
				 dev->id, host_id, rc);
			rc = -EIO;
			goto out;
		}
		FMD_CCI_LIST_CLAMP(rsp->extents_returned, DC_EXT_LIST_PAGE);

		if (start == 0) {
			generation = rsp->list_generation_num;
		} else if (rsp->list_generation_num != generation) {
			/* List changed underneath us: start over */
			if (++retries > DC_LIST_RETRIES) {
				fmd_warn(ctx, "%s: host %d DC extent list kept changing "
					 "as it was read", dev->id, host_id);
				rc = -EAGAIN;
				goto out;
			}
			n = 0;
			start = 0;
			continue;
		}

		/*
		 * No extents, while the list has more from this index on:
		 * the device "can return fewer extents" than the Extent Count
		 * asked for, never 0 here (Table 7-70), and this page says
		 * nothing of the ones after it. The list was not read to its
		 * end: dropping the extents it did not reach, as if the host
		 * had released them, would be wrong.
		 */
		if (!rsp->extents_returned && start < rsp->total_extents) {
			fmd_warn(ctx, "%s: host %d DC extent list: none of the "
				 "%u extents from index %u returned", dev->id,
				 host_id, rsp->total_extents - start, start);
			rc = -EAGAIN;
			goto out;
		}

		if (n + rsp->extents_returned > cap) {
			uint32_t ncap = 2 * (n + rsp->extents_returned);
			typeof(list) tmp = realloc(list, ncap * sizeof(*list));

			if (!tmp) {
				rc = -ENOMEM;
				goto out;
			}
			list = tmp;
			cap = ncap;
		}
		if (rsp->extents_returned)
			memcpy(&list[n], rsp->extents,
			       rsp->extents_returned * sizeof(*list));
		n += rsp->extents_returned;

		start += rsp->extents_returned;
		if (rsp->extents_returned == 0 || start >= rsp->total_extents)
			break;
	}

	for (uint32_t i = 0; i < n; i++) {
		uint64_t dpa = list[i].start_dpa;
		struct fmd_dc_extent *ext = fmd_dc_find_extent(dev, host_id, dpa);
		struct fmd_dc_region *region = region_for_dpa(dev, host_id, dpa);
		uint8_t rid = region ? region->region_id : FMD_DC_REGION_NONE;

		if (!region)
			fmd_warn(ctx, "%s: host %d extent at %#" PRIx64
				 " is in none of its regions", dev->id,
				 host_id, dpa);
		if (!ext) {
			ext = fmd_dc_extent_add(ctx, dev, host_id, dpa, list[i].len,
						list[i].tag, list[i].shared_seq, rid);
			if (!ext) {
				rc = -ENOMEM;
				goto out;
			}
		} else {
			ext->len = list[i].len;
			memcpy(ext->tag, list[i].tag, FMD_DC_TAG_LEN);
			ext->shared_seq = list[i].shared_seq;
			/* the regions were read again just before */
			ext->region_id = rid;
		}
	}

	/* Drop the host's extents the device no longer lists for it */
	for (child = dev->first_child; child; child = next) {
		struct fmd_dc_extent *ext;
		uint32_t i;

		next = child->next_sibling;
		if (child->type != FMD_COMPONENT_DC_EXTENT)
			continue;
		ext = fmd_to_dc_extent(child);
		if (ext->host_id != host_id)
			continue;
		for (i = 0; i < n && list[i].start_dpa != ext->start_dpa; i++)
			;
		if (i == n)
			fmd_topology_remove(&ctx->topology, &ext->base);
	}

out:
	dc_host_synced(dev, host_id, rc, generation);
	if (!rc)
		dc_tasks_base_trim(ctx, dev, host_id);
	free(list);
	free(rsp);
	return rc;
}

/*
 * The tag list against the extents 5603h lists. No extent is made pending
 * from it (cxl-fmd's choice): the Pending Reference Bitmap is per tag,
 * "Each 1 indicates an LD for which the tagged capacity has been added with
 * no host response yet" (Table 7-78), and a host can hold accepted capacity
 * and an add it has not answered under one tag; which of its extents, if
 * any, is that add, the bitmap does not say. An extent 5603h lists is not
 * pending; an add an LD has not answered is shown only in the tag view
 * (PendingLDs).
 */
static void dc_tags_check(struct fmd_ctx *ctx, struct fmd_component *dev)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	struct fmd_component *child;

	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
		struct fmd_dc_extent *ext = fmd_to_dc_extent(child);
		const struct fmd_dc_tag *t = fmd_dc_tag_find(dev, ext->tag);

		/*
		 * 5603h lists it for the host, and the tag list says the
		 * host neither accepted it nor has it pending: the two were
		 * read at different times.
		 */
		if (t && (dcd->tags.validity & 0x01) && ext->host_id <= FMD_DC_MAX_HOST_ID &&
		    !fmd_dc_bm_test(t->ref, ext->host_id) &&
		    !fmd_dc_bm_test(t->pend, ext->host_id))
			fmd_dbg(ctx, "%s: host %u extent at %#" PRIx64 " is not in its "
				"tag's bitmaps", dev->id, ext->host_id, ext->start_dpa);
	}
}

/* Rows a 5608h read keeps at most: Total Number of Tags is not trusted */
#define DC_TAG_LIST_MAX 4096

/*
 * Dynamic Capacity List Tags (5608h) into the device's tag list. The list
 * is read a page at a time from Starting Index 0, and read again from 0
 * when the Generation Number, which "shall change every time the remainder
 * of the command's payload would change" (Table 7-77), changes on a later
 * page. Total Number of Tags is described as "Maximum number of tags to
 * return in the response payload", the text of Max Tags; it is taken as its
 * name says, the number of tags in the list, which the command returns
 * whole, "a list of all existing tags" (cxl-fmd's reading). The read stops
 * at it, and keeps at most DC_TAG_LIST_MAX entries; a page with no tags
 * before it is not an end, and fails the read.
 *
 * Only a complete read replaces the list. 5608h is "DCO" and "DCS" in
 * Table 8-397, as every 56xxh command is: "Optional for DCDs", and
 * "Mandatory for all DCDs that implement an MCTP-based CCI". A device
 * without it answers Unsupported, and has no list; on any other failure
 * the last list is kept, and is not known to be current. Neither fails
 * the refresh, and the extents are kept either way.
 */
static int hw_refresh_tags(struct fmd_ctx *ctx, struct fmd_component *dev,
			   struct cxlmi_endpoint *ep, struct cxlmi_tunnel_info *ti)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	struct cxlmi_cmd_fmapi_dc_list_tags_req req;
	struct cxlmi_cmd_fmapi_dc_list_tags_rsp *rsp;
	struct fmd_dc_tag *v = NULL;
	uint32_t n = 0, cap = 0, start = 0, gen = 0;
	uint8_t validity = 0;
	int retries = 0;
	int rc = 0;

	/* not read, for want of memory: the last list is not known to be current */
	rsp = calloc(1, sizeof(*rsp) + DC_TAG_LIST_PAGE * sizeof(rsp->tags_list[0]));
	if (!rsp) {
		dc_tags_unread(dev);
		return -ENOMEM;
	}

	for (;;) {
		memset(&req, 0, sizeof(req));
		req.start_idx = start;
		req.tags_count = fmd_cci_list_fit(dev, sizeof(*rsp),
						  sizeof(rsp->tags_list[0]),
						  DC_TAG_LIST_PAGE);

		rc = cxlmi_cmd_fmapi_dc_list_tags(ep, ti, &req, rsp);
		if (rc == CXLMI_RET_UNSUPPORTED) {
			fmd_dbg(ctx, "%s: DC list tags unsupported", dev->id);
			dc_tags_none(dev);
			goto done;
		}
		if (rc) {
			fmd_warn(ctx, "%s: DC list tags failed: %d", dev->id, rc);
			goto failed;
		}

		FMD_CCI_LIST_CLAMP(rsp->num_tags_returned, DC_TAG_LIST_PAGE);

		if (start == 0) {
			gen = rsp->generation_num;
			validity = rsp->validity_bitmap;
		} else if (rsp->generation_num != gen) {
			/* the list changed while it was read: again from 0 */
			if (++retries > DC_LIST_RETRIES) {
				fmd_warn(ctx, "%s: DC tag list kept changing as it was read",
					 dev->id);
				goto failed;
			}
			n = 0;
			start = 0;
			continue;
		}

		/*
		 * No tags, while the list has more from this index on: Max
		 * Tags is the "Maximum number of tags to return" (Table 7-76),
		 * never 0 here, and this page says nothing of the tags after
		 * it. The list was not read to its end.
		 */
		if (!rsp->num_tags_returned && start < rsp->total_num_tags) {
			fmd_warn(ctx, "%s: DC tag list: none of the %u tags from "
				 "index %u returned", dev->id,
				 rsp->total_num_tags - start, start);
			goto failed;
		}

		if (n + rsp->num_tags_returned > DC_TAG_LIST_MAX) {
			fmd_warn(ctx, "%s: DC tag list is longer than %d tags",
				 dev->id, DC_TAG_LIST_MAX);
			goto failed;
		}
		if (n + rsp->num_tags_returned > cap) {
			uint32_t ncap = 2 * (n + rsp->num_tags_returned);
			struct fmd_dc_tag *tmp = realloc(v, ncap * sizeof(*v));

			if (!tmp) {
				dc_tags_unread(dev);
				rc = -ENOMEM;
				goto out;
			}
			v = tmp;
			cap = ncap;
		}

		for (uint32_t i = 0; i < rsp->num_tags_returned; i++) {
			struct fmd_dc_tag *t = &v[n++];

			memcpy(t->tag, rsp->tags_list[i].tag, FMD_DC_TAG_LEN);
			t->fm_ref = rsp->tags_list[i].flags & 0x01;
			memcpy(t->ref, rsp->tags_list[i].ref_bitmap, FMD_DC_LD_BITMAP_BYTES);
			memcpy(t->pend, rsp->tags_list[i].pending_ref_bitmap,
			       FMD_DC_LD_BITMAP_BYTES);
		}

		start += rsp->num_tags_returned;
		if (rsp->num_tags_returned == 0 || start >= rsp->total_num_tags)
			break;
	}

	free(dcd->tags.v);
	dcd->tags.v = v;
	dcd->tags.n = n;
	dcd->tags.gen = gen;
	dcd->tags.validity = validity;
	dcd->tags.known = true;
	dcd->tags.unsupported = false;
	dcd->tags.read_at = time(NULL);
	v = NULL;
	goto done;

failed:
	/* the last list is kept, not known to be current; nor is this Unsupported */
	dc_tags_unread(dev);
done:
	rc = 0;
	dc_tags_check(ctx, dev);
out:
	free(v);
	free(rsp);
	return rc;
}

/*
 * Mock: Dynamic Capacity List Tags (5608h) of @dev, where a device's is
 * read (hw_refresh_tags()). The list is what the mock holds
 * (dc_mock_retag()), so the read completes and changes nothing, unless a
 * fault of the file has the device answer otherwise: the list is then
 * what a device's is after the same, and stays so until a read of it
 * completes.
 */
static void dc_mock_read_tags(struct fmd_ctx *ctx, struct fmd_component *dev)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	bool acted;
	int rc;

	rc = fmd_mock_fault(ctx, dev->id, 0x5608, &acted);
	if (rc == CXLMI_RET_UNSUPPORTED) {
		fmd_dbg(ctx, "%s: DC list tags unsupported", dev->id);
		dc_tags_none(dev);
	} else if (rc) {
		fmd_warn(ctx, "%s: DC list tags failed: %d", dev->id, rc);
		dc_tags_unread(dev);
	} else if (unlikely(dcd->mock_tags_unread)) {
		dcd->mock_tags_unread = false;
		dc_mock_retag(dev);
	}
}

/*
 * Mock: the read of @hosts of @dev, as dcd_refresh_hosts_locked() makes it
 * of a device: one Get DC Region Extent Lists (5603h) for each host, then
 * the tag list. What a mock host has is what the mock holds, so a read
 * completes and changes nothing: a host that was to be read again is read.
 * A fault of the file has the device answer a read otherwise, and the host
 * is then stale, as a device's is (hw_refresh_extents()). Returns the
 * first failure. The tasks are judged on a turn of the loop
 * (fmd_dc_tasks_poll()), not here.
 */
static int dc_mock_read_hosts(struct fmd_ctx *ctx, struct fmd_component *dev,
			      const int *hosts, int n)
{
	int rc = 0;

	for (int i = 0; i < n; i++) {
		struct dc_host_state st;
		bool acted;
		int frc = fmd_mock_fault(ctx, dev->id, 0x5603, &acted);

		if (frc) {
			fmd_warn(ctx, "%s: get host %d DC extent list failed: %d",
				 dev->id, hosts[i], frc);
			dc_host_synced(dev, hosts[i], -EIO, 0);
			if (!rc)
				rc = -EIO;
		} else if (dc_host_state(dev, hosts[i], &st) &&
			   fmd_dc_sync_behind((enum fmd_dc_sync)*st.sync)) {
			dc_host_synced(dev, hosts[i], 0, *st.ext_gen);
		}
	}
	dc_mock_read_tags(ctx, dev);
	return rc;
}

/* Caller holds ctx->dcd_lock */
static int dcd_refresh_hosts_locked(struct fmd_ctx *ctx, struct fmd_component *dev,
				    const int *hosts, int n)
{
	struct cxlmi_tunnel_info tbuf, *ti;
	struct cxlmi_endpoint *ep;
	int rc = 0, r;

	if (!fmd_memdev_dcd(dev))
		return 0;
	if (unlikely(!dev_is_hw(dev)))
		return dc_mock_read_hosts(ctx, dev, hosts, n);

	ep = dcd_ep(dev, &ti, &tbuf);
	if (!ep) {
		for (int i = 0; i < n; i++)
			dc_host_synced(dev, hosts[i], -EOPNOTSUPP, 0);
		return -EOPNOTSUPP;
	}

	/*
	 * A host whose regions or extents could not be read keeps what it
	 * had, marked stale, and the other hosts and the tag list are still
	 * read: the first failure is returned (cxl-fmd's choice).
	 */
	for (int i = 0; i < n; i++) {
		r = hw_refresh_regions(ctx, dev, ep, ti, hosts[i]);
		if (r)
			dc_host_synced(dev, hosts[i], r, 0);
		else
			r = hw_refresh_extents(ctx, dev, ep, ti, hosts[i]);
		if (r && !rc)
			rc = r;
	}

	r = hw_refresh_tags(ctx, dev, ep, ti);
	if (r && !rc)
		rc = r;
	/*
	 * The extents were read before the tags, and nothing makes the two
	 * one view of the device: a host that answered an add between them is
	 * pending no more in the tag list, with what it accepted not yet in
	 * the extents read, or not all of it. Its extents are read again,
	 * after the tag list that has its answer, so that the add is judged
	 * on what the host did, and not taken to be refused or accepted in
	 * part. A read that fails leaves the host stale, and its tasks as
	 * they were.
	 */
	for (int i = 0; i < n; i++) {
		if (!dc_add_answer_unseen(ctx, dev, hosts[i]))
			continue;
		r = hw_refresh_extents(ctx, dev, ep, ti, hosts[i]);
		if (r && !rc)
			rc = r;
	}
	/* what the tasks following these hosts wait for */
	for (int i = 0; i < n; i++)
		dc_tasks_judge(ctx, dev, hosts[i]);
	return rc;
}

/*
 * @host_id in @hosts, or every host of @dev for @host_id -1: how many.
 * @hosts has room for FMD_DC_MAX_HOST_ID + 1.
 */
static int dc_host_list(struct fmd_component *dev, int host_id, int *hosts)
{
	if (host_id >= 0) {
		hosts[0] = host_id;
		return 1;
	}
	return dc_hosts(dev, hosts, FMD_DC_MAX_HOST_ID + 1);
}

/* Caller holds ctx->dcd_lock: one host, or every host for @host_id -1 */
static int dcd_refresh_locked(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id)
{
	int hosts[FMD_DC_MAX_HOST_ID + 1];
	int n = dc_host_list(dev, host_id, hosts);

	return dcd_refresh_hosts_locked(ctx, dev, hosts, n);
}

/* One host, or every host for @host_id -1, is to be read again */
static void dc_hosts_dirty(struct fmd_component *dev, int host_id)
{
	int hosts[FMD_DC_MAX_HOST_ID + 1];
	int n = dc_host_list(dev, host_id, hosts);

	for (int i = 0; i < n; i++)
		dc_host_dirty(dev, hosts[i]);
}

/*
 * The read after a command the device answered Success for. The command
 * was carried out, whatever the read says: 5604h "shall complete when the
 * device initiates the Add Capacity procedure" (CXL r4.0 Section
 * 7.6.7.6.5), 5605h "when the device initiates the Remove Capacity
 * procedure" (Section 7.6.7.6.6). A read that fails, a list that keeps
 * changing as it is read (-EAGAIN) among them, is not a failure of the
 * command, nor a reason to send it again, which a client told it failed,
 * or to retry, would do: it is FMD_DC_ACCEPTED_STALE, and the hosts it did
 * not read are read again by fmd_dcd_retry_stale(). They are marked before
 * the read, so that one that does not get as far as recording itself is
 * read again too.
 */
static int dc_refresh_after(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id,
			    const char *what)
{
	int rc;

	/* a mock's read records itself, or there is none to */
	if (likely(dev_is_hw(dev)))
		dc_hosts_dirty(dev, host_id);
	rc = dcd_refresh_locked(ctx, dev, host_id);
	/*
	 * A tag list that could not be read is stale too: an add a host has
	 * not answered shows only there (PendingLDs).
	 */
	if (!rc && fmd_dc_tags_failed(&fmd_memdev_dcd(dev)->tags))
		rc = -EIO;
	if (!rc)
		return 0;
	fmd_warn(ctx, "%s: %s was carried out, but the read after it failed (%d): "
		 "its state is stale until it is read again", dev->id, what, rc);
	return FMD_DC_ACCEPTED_STALE;
}

/*
 * The end of a command @what to @dev about @host_id (-1 for every host)
 * that the device answered @rc: failed, with the hosts read again if no
 * answer came, or carried out, with them read now (dc_refresh_after()).
 */
static int dc_cmd_done(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id,
		       const char *what, int rc, bool unsupported_is_busy)
{
	if (rc) {
		dc_cmd_failed(ctx, dev, what, rc);
		if (rc < 0)
			dc_hosts_dirty(dev, host_id);
		return dc_cmd_errno(rc, unsupported_is_busy);
	}
	return dc_refresh_after(ctx, dev, host_id, what);
}

int fmd_dcd_refresh(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id)
{
	int rc;

	pthread_mutex_lock(&ctx->dcd_lock);
	rc = dcd_refresh_locked(ctx, dev, host_id);
	pthread_mutex_unlock(&ctx->dcd_lock);
	return rc;
}

/* Whether a memory device's Get DCD Info is owed, and its retry state */
static bool *dcd_pending_of(struct fmd_component *dev, struct fmd_retry **retry)
{
	switch (dev->type) {
	case FMD_COMPONENT_SLD:
		*retry = &fmd_to_sld(dev)->dcd_retry;
		return &fmd_to_sld(dev)->dcd_pending;
	case FMD_COMPONENT_MLD:
		*retry = &fmd_to_mld(dev)->dcd_retry;
		return &fmd_to_mld(dev)->dcd_pending;
	case FMD_COMPONENT_MHD:
		*retry = &fmd_to_mhd(dev)->dcd_retry;
		return &fmd_to_mhd(dev)->dcd_pending;
	default:
		*retry = NULL;
		return NULL;
	}
}

int fmd_dcd_discover(struct fmd_ctx *ctx, struct fmd_component *dev)
{
	struct cxlmi_cmd_fmapi_get_dcd_info_rsp info = {0};
	struct cxlmi_tunnel_info tbuf, *ti;
	struct cxlmi_endpoint *ep;
	struct fmd_dcd_info *dcd;
	struct fmd_retry *retry;
	bool *pending;
	int rc;

	if (unlikely(!dev_is_hw(dev)) || !fmd_is_memdev(dev))
		return 0;

	ep = dcd_ep(dev, &ti, &tbuf);
	if (!ep) {
		fmd_dbg(ctx, "%s: no route to its LD Pool CCI: dynamic capacity "
			"not read", dev->id);
		return 0;
	}

	/*
	 * Get DCD Info (5600h). Its Possible Command Return Codes are
	 * Success, Unsupported, Internal Error and Retry Required (Section
	 * 7.6.7.6.1): only Unsupported says the device has no Dynamic
	 * Capacity. One that fails otherwise is asked again, with backoff
	 * and up to a cap (fmd_dcd_retry_pending(), cxl-fmd's policy).
	 */
	pending = dcd_pending_of(dev, &retry);
	rc = cxlmi_cmd_fmapi_get_dcd_info(ep, ti, &info);
	if (rc) {
		if (fmd_probe_result(rc) != FMD_PROBE_TRANSIENT || !pending) {
			fmd_dbg(ctx, "%s: no dynamic capacity support (%d)", dev->id, rc);
			if (pending)
				*pending = false;
			return 0;
		}
		*pending = !fmd_retry_failed(retry);
		if (*pending)
			fmd_warn(ctx, "%s: get dcd info failed for now (%d): "
				 "asked again", dev->id, rc);
		else
			fmd_err(ctx, "%s: get dcd info failed in %d tries (%d): "
				"taken as no DCD until cxl-fmd is restarted",
				dev->id, FMD_RETRY_MAX, rc);
		return -EAGAIN;
	}
	if (pending) {
		*pending = false;
		fmd_retry_reset(retry);
	}

	/*
	 * No memory for what it said is not the device saying that it has
	 * no Dynamic Capacity: it is asked again, as one that did not answer
	 */
	dcd = calloc(1, sizeof(*dcd));
	if (!dcd) {
		if (pending)
			*pending = true;
		return -ENOMEM;
	}

	dcd->num_hosts = info.num_hosts;
	dcd->num_regions = info.num_supported_dc_regions > FMD_MAX_DC_REGIONS
		? FMD_MAX_DC_REGIONS : info.num_supported_dc_regions;
	dcd->add_policies = info.capacity_selection_policies;
	dcd->release_policies = info.capacity_removal_policies;
	dcd->sanitize_cfg_mask = info.sanitize_on_release_config_mask;
	/* libcxlmi returns Total Dynamic Capacity in bytes, not in 256 MB units */
	dcd->total_dc_capacity = info.total_dynamic_capacity;
	/* region_0..7_supported_blk_sz_mask are contiguous in the packed response */
	memcpy(dcd->blk_sz_mask, &info.region_0_supported_blk_sz_mask,
	       sizeof(dcd->blk_sz_mask));

	switch (dev->type) {
	case FMD_COMPONENT_SLD:
		fmd_to_sld(dev)->dcd = dcd;
		break;
	case FMD_COMPONENT_MLD:
		fmd_to_mld(dev)->dcd = dcd;
		break;
	case FMD_COMPONENT_MHD:
		fmd_to_mhd(dev)->dcd = dcd;
		break;
	default:
		free(dcd);
		return -EINVAL;
	}

	fmd_info(ctx, "%s: DCD with %d hosts, %d regions, %" PRIu64 " MB dynamic capacity",
		 dev->id, dcd->num_hosts, dcd->num_regions,
		 (uint64_t)(dcd->total_dc_capacity / FMD_MIB));

	/*
	 * An Event Notification when the DC event log goes non-empty is asked
	 * for with the device's other logs: see fmd_device_events_enable().
	 */
	return fmd_dcd_refresh(ctx, dev, -1);
}

/*
 * Number of Available Extents (78h) and Number of Available Tags (7Ch) of
 * a Dynamic Capacity Event Record, valid "When set" is Bit[0] of its
 * Validity Flags (31h, Table 8-229), into the counters of the host the
 * record names. @d is the record from 30h on.
 */
static void dc_event_counts(struct fmd_component *dev, int host_id, const uint8_t *d)
{
	struct dc_host_state st;
	uint32_t ext, tags;

	if (!dc_host_state(dev, host_id, &st) || !(d[0x31 - 0x30] & 0x01))
		return;
	ext = (uint32_t)d[0x48] | (uint32_t)d[0x49] << 8 |
	      (uint32_t)d[0x4a] << 16 | (uint32_t)d[0x4b] << 24;
	tags = (uint32_t)d[0x4c] | (uint32_t)d[0x4d] << 8 |
	       (uint32_t)d[0x4e] << 16 | (uint32_t)d[0x4f] << 24;
	*st.extents_available = ext;
	*st.tags_available = tags;
}

/*
 * The DC event records @r (@n of them), just read, were cleared
 * (!@failed) or not: what @dcd keeps as read and not cleared. A record not
 * cleared is read again, and must not be taken as the answer to an add
 * made since (fmd_dc_task_prepare()). An Event Record Handle is "The event
 * log unique handle for this event record" (Table 8-221), with no order
 * defined, so the handles themselves are kept, not a mark.
 */
static void dc_uncleared_note(struct fmd_dcd_info *dcd,
			      const struct cxlmi_event_record *r, int n, bool failed)
{
	int k = 0;

	/* those of this page that were kept go, whatever the clear did */
	for (int i = 0; i < dcd->n_dc_uncleared; i++) {
		bool here = false;

		for (int j = 0; j < n && !here; j++)
			here = dcd->dc_uncleared[i] == r[j].handle;
		if (!here)
			dcd->dc_uncleared[k++] = dcd->dc_uncleared[i];
	}
	dcd->n_dc_uncleared = k;
	if (!failed)
		return;
	for (int j = 0; j < n; j++) {
		/* the oldest makes room: a page is what one drain leaves */
		if (dcd->n_dc_uncleared == FMD_DC_UNCLEARED_MAX) {
			memmove(dcd->dc_uncleared, dcd->dc_uncleared + 1,
				(FMD_DC_UNCLEARED_MAX - 1) * sizeof(uint16_t));
			dcd->n_dc_uncleared--;
		}
		dcd->dc_uncleared[dcd->n_dc_uncleared++] = r[j].handle;
	}
}

/*
 * Read and clear the FM-side DC event log of one device, then refresh every
 * host that an Add Capacity Response or Capacity Released record names,
 * and the tag list once. The Host ID is "the LD-ID of the host interface
 * that triggered the generation of the event" (Table 8-229), up to LD 255
 * as the 5608h bitmaps have them. The extent a record carries (38h) is not
 * applied: the host's 5603h, read again, says what the host has.
 */
static int drain_dc_events(struct fmd_ctx *ctx, struct fmd_component *dev)
{
	struct cxlmi_cmd_get_event_records_req req = { .event_log = DC_EVENT_LOG };
	struct cxlmi_cmd_get_event_records_rsp *rsp;
	struct cxlmi_cmd_clear_event_records_req *clr;
	struct cxlmi_tunnel_info tbuf, *ti;
	struct cxlmi_endpoint *ep = dcd_ep(dev, &ti, &tbuf);
	uint8_t hosts[FMD_DC_LD_BITMAP_BYTES] = { 0 };	/* bit h: host h */
	int list[FMD_DC_MAX_HOST_ID + 1], n = 0;
	bool overflow = false, named = false, nomem = false;
	uint16_t overflow_count = 0;
	uint64_t first_ns = 0, last_ns = 0;
	int rc = 0, err = 0;

	if (!ep)
		return -EOPNOTSUPP;

	rsp = calloc(1, sizeof(*rsp) +
		     FMD_EVENT_RECORDS_MAX * sizeof(rsp->records[0]));
	clr = calloc(1, sizeof(*clr) +
		     FMD_EVENT_RECORDS_MAX * sizeof(clr->handles[0]));
	if (!rsp || !clr) {
		free(rsp);
		free(clr);
		return -ENOMEM;
	}

	pthread_mutex_lock(&ctx->dcd_lock);

	for (int page = 0; page < DC_EVENT_MAX_PAGES; page++) {
		rc = cxlmi_cmd_get_event_records(ep, ti, &req, rsp,
						 FMD_EVENT_RECORDS_MAX);
		if (rc && !page)
			goto out;
		/*
		 * The pages before were cleared: what they named is refreshed
		 * below, as nothing else will name it again.
		 */
		if (rc) {
			err = rc;
			rc = 0;
			break;
		}
		if (rsp->flags & FMD_EVENT_FLAG_OVERFLOW) {
			/* records were lost: any host may have changed */
			dc_hosts_dirty(dev, -1);
			overflow = true;
			overflow_count = rsp->overflow_err_count;
			first_ns = rsp->first_overflow_timestamp;
			last_ns = rsp->last_overflow_timestamp;
		}
		if (!rsp->record_count)
			break;
		/* clr has room for no more handles than this */
		FMD_CCI_LIST_CLAMP(rsp->record_count,
				   FMD_EVENT_RECORDS_MAX);

		for (int i = 0; i < rsp->record_count; i++) {
			struct cxlmi_event_record *rec = &rsp->records[i];
			uint8_t type = rec->data[0];
			int host = fmd_dc_event_host_id(rec);

			clr->handles[i] = rec->handle;
			/*
			 * The record is gone once cleared: kept for Redfish.
			 * One that could not be kept is acted on all the
			 * same, and its page is not cleared (below).
			 */
			if (fmd_dc_record_keep(dev, rec))
				nomem = true;
			if (memcmp(rec->uuid, dc_event_uuid, sizeof(dc_event_uuid)))
				continue;
			if (!fmd_dc_event_is_fm(type))
				continue;
			if (host > FMD_DC_MAX_HOST_ID) {
				fmd_warn(ctx, "%s: DC event record names host %d, past LD 255",
					 dev->id, host);
				continue;
			}
			hosts[host / 8] |= 1 << (host % 8);
			named = true;
			if (type == FMD_DC_EVENT_ADD_RESPONSE)
				dc_tasks_add_response(ctx, dev, host, rec->handle,
						      rec->data);
			/* before the clear: the record will not name it again */
			dc_host_dirty(dev, host);
			dc_event_counts(dev, host, rec->data);
		}

		/*
		 * A page with a record that could not be kept, for want of
		 * memory, is not cleared: cleared, the record would be
		 * nowhere. It is as a page whose clear failed: read and
		 * acted on, and read again by the next drain, which keeps
		 * what this one could not.
		 */
		if (nomem) {
			fmd_warn(ctx, "%s: a DC event record could not be kept: "
				 "its page is left in the device", dev->id);
			dc_uncleared_note(fmd_memdev_dcd(dev), rsp->records,
					  rsp->record_count, true);
			err = -ENOMEM;
			break;
		}

		clr->event_log = DC_EVENT_LOG;
		clr->nr_recs = rsp->record_count;
		rc = cxlmi_cmd_clear_event_records(ep, ti, clr);
		dc_uncleared_note(fmd_memdev_dcd(dev), rsp->records,
				  rsp->record_count, rc != 0);
		if (!rc)
			dc_tasks_handles_cleared(ctx, dev, rsp->records,
						 rsp->record_count);
		if (rc) {
			err = rc;
			rc = 0;
			break;
		}
		/* read again until empty: see fmd_event_log_drain() */
	}

	if (overflow) {
		fmd_dc_log_overflowed(dev, overflow_count, first_ns, last_ns);
		fmd_warn(ctx, "%s: DC event log overflowed, refreshing all hosts", dev->id);
		rc = dcd_refresh_locked(ctx, dev, -1);
		goto out;
	}

	for (int h = 0; h <= FMD_DC_MAX_HOST_ID; h++) {
		if (!fmd_dc_bm_test(hosts, h))
			continue;
		if (!fmd_dc_host_component(dev, h)) {
			fmd_warn(ctx, "%s: DC event record names host %d, which it does not have",
				 dev->id, h);
			continue;
		}
		list[n++] = h;
	}
	if (named)
		rc = dcd_refresh_hosts_locked(ctx, dev, list, n);
	if (!rc)
		rc = err;
out:
	pthread_mutex_unlock(&ctx->dcd_lock);
	free(rsp);
	free(clr);
	return rc;
}

int fmd_dcd_poll_events(struct fmd_ctx *ctx)
{
	return fmd_dcd_poll_events_ep(ctx, NULL) < 0 ? -1 : 0;
}

/* What a DCD can be */
static const enum fmd_component_type dcd_types[] = {
	FMD_COMPONENT_SLD, FMD_COMPONENT_MLD, FMD_COMPONENT_MHD,
};

/*
 * The hardware DCDs, every one, in *@devs, which the caller frees: how
 * many, or -ENOMEM. With @drain, only those whose DC event log cxl-fmd
 * drains, and that are on @ep. fabric_lock held, either way; the array is
 * sized under the topology lock each time, as the devices can change
 * between two calls.
 */
static int dc_hw_devs(struct fmd_ctx *ctx, bool drain, struct cxlmi_endpoint *ep,
		      struct fmd_component ***devs)
{
	struct fmd_component *comp;
	int n = 0, max = 0;

	fmd_topology_rdlock(&ctx->topology);
	for (size_t t = 0; t < ARRAY_SIZE(dcd_types); t++) {
		fmd_for_each_type(&ctx->topology, comp, dcd_types[t])
			max++;
	}
	*devs = calloc(max ? max : 1, sizeof(**devs));
	if (!*devs) {
		fmd_topology_rdunlock(&ctx->topology);
		return -ENOMEM;
	}
	for (size_t t = 0; t < ARRAY_SIZE(dcd_types); t++) {
		fmd_for_each_type(&ctx->topology, comp, dcd_types[t]) {
			/* a log that is the host's is not drained */
			if (likely(dev_is_hw(comp)) && fmd_memdev_dcd(comp) &&
			    (!drain || (fmd_endpoint_owns_events(ctx, comp->ep) &&
					fmd_component_on_ep(comp, ep))) &&
			    n < max)
				(*devs)[n++] = comp;
		}
	}
	fmd_topology_rdunlock(&ctx->topology);
	return n;
}

int fmd_dcd_poll_events_ep(struct fmd_ctx *ctx, struct cxlmi_endpoint *ep)
{
	struct fmd_component **devs;
	int n, rc = 0;

	/*
	 * A drain sends commands and replaces a device's regions and extents:
	 * it has the fabric to itself, as a request that changes it does.
	 */
	pthread_rwlock_wrlock(&ctx->fabric_lock);

	/*
	 * Collect under the read lock, every device: as many as there are, no
	 * fixed bound, so that none is left out of every tick (follow-up
	 * review item 8). Each drain then runs under dcd_lock.
	 */
	n = dc_hw_devs(ctx, true, ep, &devs);
	if (n < 0) {
		pthread_rwlock_unlock(&ctx->fabric_lock);
		fmd_err(ctx, "no memory to drain the DC event logs");
		return -1;
	}

	for (int i = 0; i < n; i++) {
		int r = drain_dc_events(ctx, devs[i]);

		if (r && !rc)
			rc = r;
	}
	pthread_rwlock_unlock(&ctx->fabric_lock);
	free(devs);
	return rc ? -1 : n;
}

/*
 * Whether host @host_id of @dev is read again: STALE or DIRTY, or followed
 * by a Dynamic Capacity task. Caller holds ctx->dcd_lock.
 */
static bool dc_host_retry(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id)
{
	return fmd_dc_sync_behind(fmd_dc_host_sync(dev, host_id)) ||
	       dc_task_host_open(ctx, dev, host_id);
}

/*
 * Whether some host of @devs is STALE or DIRTY, or some tag list could not
 * be read: what fmd_dcd_retry_stale() reads again. fabric_lock is held,
 * shared is enough.
 */
static bool dc_retry_any(struct fmd_ctx *ctx, struct fmd_component **devs, int n)
{
	bool any = false;

	pthread_mutex_lock(&ctx->dcd_lock);
	for (int i = 0; i < n && !any; i++) {
		int all[FMD_DC_MAX_HOST_ID + 1];
		int nall = dc_hosts(devs[i], all, FMD_DC_MAX_HOST_ID + 1);

		any = fmd_dc_tags_failed(&fmd_memdev_dcd(devs[i])->tags);
		for (int h = 0; h < nall && !any; h++)
			any = dc_host_retry(ctx, devs[i], all[h]);
	}
	pthread_mutex_unlock(&ctx->dcd_lock);
	return any;
}

/*
 * Nothing else reads a host again once the record that named it has been
 * cleared (CXL r4.0 Section 8.2.10.2.3: "Clear Event Records provides a
 * mechanism for the host to clear events that it has consumed from the
 * device's Event Log"), nor once a command to it was accepted and the read
 * after it failed: a GET serves what was read last. The hosts whose read
 * failed (STALE), or is owed (DIRTY), are read here, with the tag list,
 * and so is a tag list that could not be read. The event thread calls this
 * on every --event-poll tick, one attempt each; with --event-poll 0 there
 * is no retry, and a host stays stale until something else reads it. The
 * devices whose DC event log is the host's are read too: their staleness
 * comes from cxl-fmd's own reads. A host a Dynamic Capacity task follows
 * is read on every tick too, current or not, so that its task sees what
 * the host does when no record says so. All of it is cxl-fmd's choice; the
 * specification has no retry policy for an FM. A host never read (NEVER)
 * is not retried.
 */
int fmd_dcd_retry_stale(struct fmd_ctx *ctx)
{
	struct fmd_component **devs;
	int n, read = 0, rc = 0;
	bool any;

	/*
	 * Most ticks have nothing to read again: that is found under the
	 * shared lock, which a GET holds too, and the exclusive one is taken
	 * only to read. What changes between the two is looked at again below.
	 * Every DCD is looked at, with no fixed bound (follow-up review
	 * item 8).
	 */
	pthread_rwlock_rdlock(&ctx->fabric_lock);
	n = dc_hw_devs(ctx, false, NULL, &devs);
	any = n > 0 && dc_retry_any(ctx, devs, n);
	pthread_rwlock_unlock(&ctx->fabric_lock);
	if (n >= 0)
		free(devs);
	if (n < 0)
		fmd_err(ctx, "no memory to read the DC hosts again");
	if (!any)
		return n < 0 ? -1 : 0;

	pthread_rwlock_wrlock(&ctx->fabric_lock);
	n = dc_hw_devs(ctx, false, NULL, &devs);
	if (n < 0) {
		pthread_rwlock_unlock(&ctx->fabric_lock);
		fmd_err(ctx, "no memory to read the DC hosts again");
		return -1;
	}

	for (int i = 0; i < n; i++) {
		struct fmd_component *dev = devs[i];
		int all[FMD_DC_MAX_HOST_ID + 1], list[FMD_DC_MAX_HOST_ID + 1];
		int nall, m = 0, r = 0;
		bool tried = true;

		pthread_mutex_lock(&ctx->dcd_lock);
		nall = dc_hosts(dev, all, FMD_DC_MAX_HOST_ID + 1);
		for (int h = 0; h < nall; h++) {
			if (dc_host_retry(ctx, dev, all[h]))
				list[m++] = all[h];
		}
		if (m) {
			fmd_dbg(ctx, "%s: reading %d DC host(s) again", dev->id, m);
			r = dcd_refresh_hosts_locked(ctx, dev, list, m);
		} else if (fmd_dc_tags_failed(&fmd_memdev_dcd(dev)->tags)) {
			struct cxlmi_tunnel_info tbuf, *ti;
			struct cxlmi_endpoint *ep = dcd_ep(dev, &ti, &tbuf);

			fmd_dbg(ctx, "%s: reading the DC tag list again", dev->id);
			r = ep ? hw_refresh_tags(ctx, dev, ep, ti) : -EOPNOTSUPP;
		} else {
			tried = false;
		}
		if (tried) {
			read++;
			/* a tag list read that fails returns 0, and stays failed */
			if (!r && fmd_dc_tags_failed(&fmd_memdev_dcd(dev)->tags))
				r = -EIO;
		}
		pthread_mutex_unlock(&ctx->dcd_lock);
		if (r && !rc)
			rc = r;
	}

	pthread_rwlock_unlock(&ctx->fabric_lock);
	free(devs);
	return rc ? -1 : read;
}

/*
 * ============================================================================
 * Operations
 * ============================================================================
 */

int fmd_dc_set_region_config(struct fmd_ctx *ctx, struct fmd_component *dev,
			     struct fmd_dc_region *region, uint64_t block_size,
			     bool sanitize_on_release)
{
	const char *what = "Set DC Region Configuration";
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	struct fmd_component *child;
	struct fmd_dc_mock_hold *hold;
	bool acted;
	int frc;

	if (!dcd || !region)
		return -ENOENT;

	/* Block size must be a supported power of two for this region */
	if (block_size == 0 || (block_size & (block_size - 1)))
		return -EINVAL;
	if (dcd->blk_sz_mask[region->region_id] &&
	    !(dcd->blk_sz_mask[region->region_id] & (1ULL << fmd_ilog2_u64(block_size))))
		return -EINVAL;

	if (sanitize_on_release != region->sanitize_on_release &&
	    !(dcd->sanitize_cfg_mask & (1 << region->region_id)))
		return -EINVAL;

	/*
	 * The device rejects reconfiguration while capacity is allocated:
	 * 5602h "shall fail with Unsupported" "When all capacity has been
	 * released from the DC Region on all hosts, and one or more blocks
	 * are allocated to the specified region" (Section 7.6.7.6.3). An
	 * extent any host holds or is offered is allocated, and so is one an
	 * FM reference keeps: that capacity "will remain allocated ... even
	 * if all DCD Extents that reference it are removed" (Section
	 * 7.6.7.6.7). The mock knows where that is; on hardware an FM
	 * reference no host holds names no region, and the device decides.
	 */
	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
		if (fmd_to_dc_extent(child)->region_id == region->region_id)
			return -EBUSY;
	}
	for (hold = dcd->mock_orphans; hold; hold = hold->next) {
		if (hold->region_id == region->region_id)
			return -EBUSY;
	}

	if (likely(dev_is_hw(dev))) {
		struct cxlmi_cmd_fmapi_set_dc_region_config_req req = {0};
		struct cxlmi_tunnel_info tbuf, *ti;
		struct cxlmi_endpoint *ep = dcd_ep(dev, &ti, &tbuf);
		int rc;

		if (!ep)
			return -EOPNOTSUPP;

		req.region_id = region->region_id;
		req.block_size = block_size;
		req.sanitize_on_release = sanitize_on_release ? 1 : 0;

		rc = cxlmi_cmd_fmapi_set_dc_region_config(ep, ti, &req, NULL);
		return dc_cmd_done(ctx, dev, -1, what, rc, true);
	}

	/*
	 * a fault of the file, taken as the same from a device, for a
	 * command that would be sent; and the read after one it carried out
	 */
	frc = fmd_mock_fault(ctx, dev->id, 0x5602, &acted);
	if (frc && !acted)
		return dc_cmd_done(ctx, dev, -1, what, frc, true);

	fmd_info(ctx, "%s: mock set DC region %u block size %" PRIu64 " MB sanitize=%d",
		 dev->id, region->region_id, (uint64_t)(block_size / FMD_MIB),
		 sanitize_on_release);
	apply_region_config(dev, region->region_id, block_size, sanitize_on_release);
	for (int h = 0; h < dcd->num_hosts; h++)
		mock_host_read_now(dev, h);
	return dc_cmd_done(ctx, dev, -1, what, frc, true);
}

/* Initiate Dynamic Capacity Add (5604h) on the device */
/*
 * What is asked of Initiate Dynamic Capacity Add that is not sent: 0 if it
 * is to be sent, a Prescriptive add of no extent or of one that is gone
 * (-EINVAL, -ENOENT), and a Length the device would refuse with Invalid
 * Input, "Always a multiple of the configured Region Block Size" (Table
 * 7-72), when the region is known (-EINVAL).
 */
static int dc_add_unsendable(struct fmd_component *dev, int host_id,
			     uint8_t policy, uint8_t region_id, uint64_t length,
			     struct fmd_dc_extent **extents, int ext_count)
{
	if (policy == FMD_DC_POLICY_PRESCRIPTIVE) {
		if (ext_count <= 0 || !extents)
			return -EINVAL;
		for (int i = 0; i < ext_count; i++) {
			if (!extents[i])
				return -ENOENT;
		}
	}
	if (policy == FMD_DC_POLICY_FREE || policy == FMD_DC_POLICY_CONTIGUOUS) {
		struct fmd_dc_region *region = fmd_dc_find_region(dev, host_id, region_id);

		if (length == 0 || (region && region->block_size &&
				    length % region->block_size))
			return -EINVAL;
	}
	return 0;
}

/* As dc_add_unsendable(), of Initiate Dynamic Capacity Release */
static int dc_release_unsendable(uint8_t policy, struct fmd_dc_extent **extents,
				 int ext_count)
{
	if (policy != FMD_DC_REL_POLICY_PRESCRIPTIVE)
		return 0;
	if (ext_count <= 0 || !extents)
		return -EINVAL;
	for (int i = 0; i < ext_count; i++) {
		if (!extents[i])
			return -ENOENT;
	}
	return 0;
}

static int hw_dc_add(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id,
		     uint8_t policy, uint8_t region_id, uint64_t length,
		     const uint8_t tag[FMD_DC_TAG_LEN],
		     struct fmd_dc_extent **extents, int ext_count)
{
	struct cxlmi_cmd_fmapi_initiate_dc_add_req *req;
	struct cxlmi_tunnel_info tbuf, *ti;
	struct cxlmi_endpoint *ep = dcd_ep(dev, &ti, &tbuf);
	int n = (policy == FMD_DC_POLICY_PRESCRIPTIVE) ? ext_count : 0;
	int rc;

	if (!ep)
		return -EOPNOTSUPP;

	rc = dc_add_unsendable(dev, host_id, policy, region_id, length, extents,
			       ext_count);
	if (rc)
		return rc;

	req = calloc(1, sizeof(*req) + n * sizeof(req->extents[0]));
	if (!req)
		return -ENOMEM;

	/*
	 * Table 7-72: Region Number and Tag are "reserved when the
	 * Selection Policy is set to Prescriptive", Length "when the
	 * Selection Policy is set to Prescriptive or Enable Shared
	 * Access". Reserved fields are sent as zero.
	 */
	req->host_id = host_id;
	req->selection_policy = policy;
	if (policy != FMD_DC_POLICY_PRESCRIPTIVE) {
		req->region_num = region_id;
		if (tag)
			memcpy(req->tag, tag, FMD_DC_TAG_LEN);
	}
	if (policy == FMD_DC_POLICY_FREE || policy == FMD_DC_POLICY_CONTIGUOUS)
		req->length = length;
	req->extent_count = n;
	for (int i = 0; i < n; i++) {
		if (!extents[i]) {
			free(req);
			return -ENOENT;
		}
		req->extents[i].start_dpa = extents[i]->start_dpa;
		req->extents[i].len = extents[i]->len;
		memcpy(req->extents[i].tag, extents[i]->tag, FMD_DC_TAG_LEN);
		req->extents[i].shared_seq = extents[i]->shared_seq;
	}

	rc = cxlmi_cmd_fmapi_initiate_dc_add(ep, ti, req);
	free(req);
	return dc_cmd_done(ctx, dev, host_id, "Initiate Dynamic Capacity Add", rc, false);
}

int fmd_dc_add(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id,
	       uint8_t policy, uint8_t region_id, uint64_t length,
	       const uint8_t tag[FMD_DC_TAG_LEN],
	       struct fmd_dc_extent **extents, int ext_count)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	uint16_t cap_bit = fmd_dc_policy_cap_bit(false, policy);

	if (!dcd || host_id < 0)
		return -ENOENT;
	/*
	 * The policies a device supports are Bits[2:0] of Supported Add
	 * Capacity Selection Policies: Free, Contiguous and Prescriptive.
	 * Bit[3] "Must be 0" (CXL r4.0 Table 7-65), so a device has no way to
	 * say it supports Enable Shared Access, and one that follows the
	 * table would have every such request refused here. It is the device
	 * that refuses it, with Invalid Input, as when the region is not
	 * Sharable (Section 7.6.7.6.5); the mock does as a device does.
	 */
	if (!cap_bit)
		return -EINVAL;
	if (!(dcd->add_policies & cap_bit) && policy != FMD_DC_POLICY_SHARED_ACCESS)
		return -EINVAL;
	if (!fmd_dc_host_component(dev, host_id))
		return -ENOENT;
	/*
	 * Enable Shared Access adds the capacity "designated by the
	 * specified tag value" (Section 7.6.7.6.5); in a Sharable region
	 * the Tag "is required" (Table 8-230). cxl-fmd takes an all-zero
	 * Tag for none.
	 */
	if (policy == FMD_DC_POLICY_SHARED_ACCESS && fmd_dc_tag_is_zero(tag))
		return -EINVAL;
	if (policy == FMD_DC_POLICY_PRESCRIPTIVE &&
	    !fmd_dc_extents_fit(dev, ext_count))
		return -E2BIG;

	if (unlikely(!dev_is_hw(dev))) {
		const char *what = "Initiate Dynamic Capacity Add";
		bool acted;
		int frc, rc;

		/*
		 * a fault of the file, taken as the same from a device: for
		 * a command that would be sent, as the others are counted
		 */
		rc = dc_add_unsendable(dev, host_id, policy, region_id, length,
				       extents, ext_count);
		if (rc)
			return rc;
		frc = fmd_mock_fault(ctx, dev->id, 0x5604, &acted);
		if (frc && !acted)
			return dc_cmd_done(ctx, dev, host_id, what, frc, false);
		rc = mock_dc_add(ctx, dev, host_id, policy, region_id, length,
				 tag, extents, ext_count);

		fmd_dc_mock_changed(dev);
		/*
		 * carried out, or refused, and the response lost; or carried
		 * out and answered, and the host read after it
		 */
		return frc || !rc ? dc_cmd_done(ctx, dev, host_id, what, frc, false) : rc;
	}

	return hw_dc_add(ctx, dev, host_id, policy, region_id, length, tag,
			 extents, ext_count);
}

bool fmd_dc_extents_fit(struct fmd_component *dev, int n)
{
	size_t limit;

	if (!dev_is_hw(dev))
		return true;
	if (dev->type == FMD_COMPONENT_MHD) {
		limit = fmd_mhd_pool_route_msg_limit(fmd_to_mhd(dev));
		if (!limit)
			limit = FMD_CCI_MSG_MIN;
	} else {
		limit = fmd_cci_msg_limit(dev);
	}
	return n >= 0 && 0x20 + (size_t)n * 0x28 <= limit;
}

/* Initiate Dynamic Capacity Release (5605h) on the device */
static int hw_dc_release(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id,
			 uint8_t policy, bool forced, bool sanitize, uint64_t length,
			 const uint8_t tag[FMD_DC_TAG_LEN],
			 struct fmd_dc_extent **extents, int ext_count)
{
	struct cxlmi_cmd_fmapi_initiate_dc_release_req *req;
	struct cxlmi_tunnel_info tbuf, *ti;
	struct cxlmi_endpoint *ep = dcd_ep(dev, &ti, &tbuf);
	int n = (policy == FMD_DC_REL_POLICY_PRESCRIPTIVE) ? ext_count : 0;
	int rc;

	if (!ep)
		return -EOPNOTSUPP;

	rc = dc_release_unsendable(policy, extents, ext_count);
	if (rc)
		return rc;

	req = calloc(1, sizeof(*req) + n * sizeof(req->extents[0]));
	if (!req)
		return -ENOMEM;

	/*
	 * Table 7-73: Length and Tag are reserved "when the Removal
	 * Policy is set to Prescriptive", and sent as zero.
	 */
	req->host_id = host_id;
	req->flags = (policy & FMD_DC_REL_POLICY_MASK) |
		     (forced ? FMD_DC_REL_FORCED_REMOVAL : 0) |
		     (sanitize ? FMD_DC_REL_SANITIZE : 0);
	if (policy != FMD_DC_REL_POLICY_PRESCRIPTIVE) {
		req->length = length;
		if (tag)
			memcpy(req->tag, tag, FMD_DC_TAG_LEN);
	}
	req->extent_count = n;
	for (int i = 0; i < n; i++) {
		if (!extents[i]) {
			free(req);
			return -ENOENT;
		}
		req->extents[i].start_dpa = extents[i]->start_dpa;
		req->extents[i].len = extents[i]->len;
		memcpy(req->extents[i].tag, extents[i]->tag, FMD_DC_TAG_LEN);
		req->extents[i].shared_seq = extents[i]->shared_seq;
	}

	rc = cxlmi_cmd_fmapi_initiate_dc_release(ep, ti, req);
	free(req);
	return dc_cmd_done(ctx, dev, host_id, "Initiate Dynamic Capacity Release", rc,
			   false);
}

int fmd_dc_release(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id,
		   uint8_t policy, bool forced, bool sanitize, uint64_t length,
		   const uint8_t tag[FMD_DC_TAG_LEN],
		   struct fmd_dc_extent **extents, int ext_count)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	uint16_t cap_bit = fmd_dc_policy_cap_bit(true, policy);

	if (!dcd || host_id < 0)
		return -ENOENT;
	if (!cap_bit || !(dcd->release_policies & cap_bit))
		return -EINVAL;
	/* Length: "Shall be > 0" unless the policy is Prescriptive (Table 7-73) */
	if (policy == FMD_DC_REL_POLICY_TAG_BASED && length == 0)
		return -EINVAL;
	if (!fmd_dc_host_component(dev, host_id))
		return -ENOENT;

	/*
	 * Releasing an extent can free it, so one that is listed twice
	 * would be used after that, and freed again.
	 */
	if (policy == FMD_DC_REL_POLICY_PRESCRIPTIVE && extents) {
		for (int i = 1; i < ext_count; i++) {
			for (int j = 0; j < i; j++) {
				if (extents[i] && extents[i] == extents[j])
					return -EINVAL;
			}
		}
		/*
		 * The Extent List is in the DPA space of the host released
		 * from: an extent of another host is not the host's, even at
		 * the same DPA (Section 9.13.3).
		 */
		for (int i = 0; i < ext_count; i++) {
			if (extents[i] && extents[i]->host_id != host_id)
				return -ENOENT;
		}
	}
	if (policy == FMD_DC_REL_POLICY_PRESCRIPTIVE &&
	    !fmd_dc_extents_fit(dev, ext_count))
		return -E2BIG;

	if (unlikely(!dev_is_hw(dev))) {
		const char *what = "Initiate Dynamic Capacity Release";
		bool acted;
		int frc, rc;

		/* a fault of the file, as for an add */
		rc = dc_release_unsendable(policy, extents, ext_count);
		if (rc)
			return rc;
		frc = fmd_mock_fault(ctx, dev->id, 0x5605, &acted);
		if (frc && !acted)
			return dc_cmd_done(ctx, dev, host_id, what, frc, false);
		rc = mock_dc_release(ctx, dev, host_id, policy, forced, length,
				     tag, extents, ext_count);

		fmd_dc_mock_changed(dev);
		/* as for an add */
		return frc || !rc ? dc_cmd_done(ctx, dev, host_id, what, frc, false) : rc;
	}

	return hw_dc_release(ctx, dev, host_id, policy, forced, sanitize, length,
			     tag, extents, ext_count);
}

/*
 * The end of Dynamic Capacity Add or Remove Reference (5606h, 5607h),
 * @what, that @dev answered @rc: failed, with the tag list to be read
 * again if no answer came, or carried out, with the list read now. @ep and
 * @ti are where a device's is read.
 */
static int dc_reference_done(struct fmd_ctx *ctx, struct fmd_component *dev,
			     const char *what, int rc, struct cxlmi_endpoint *ep,
			     struct cxlmi_tunnel_info *ti)
{
	if (rc) {
		dc_cmd_failed(ctx, dev, what, rc);
		/* the tag list is to be read again */
		if (rc < 0 && !fmd_memdev_dcd(dev)->tags.unsupported)
			dc_tags_unread(dev);
		return dc_cmd_errno(rc, false);
	}

	/* carried out: a tag list that cannot be read is stale, as above */
	if (likely(dev_is_hw(dev)))
		rc = hw_refresh_tags(ctx, dev, ep, ti);
	else
		dc_mock_read_tags(ctx, dev);
	if (rc || fmd_dc_tags_failed(&fmd_memdev_dcd(dev)->tags)) {
		fmd_warn(ctx, "%s: %s was carried out, but the tag list could not "
			 "be read after it", dev->id, what);
		return FMD_DC_ACCEPTED_STALE;
	}
	return 0;
}

static const char *dc_reference_name(bool add)
{
	return add ? "Dynamic Capacity Add Reference" :
		     "Dynamic Capacity Remove Reference";
}

/* Dynamic Capacity Add or Remove Reference (5606h, 5607h) on the device */
static int hw_dc_reference(struct fmd_ctx *ctx, struct fmd_component *dev,
			   const uint8_t tag[FMD_DC_TAG_LEN], bool add)
{
	struct cxlmi_tunnel_info tbuf, *ti;
	struct cxlmi_endpoint *ep = dcd_ep(dev, &ti, &tbuf);
	int rc;

	if (!ep)
		return -EOPNOTSUPP;
	if (add) {
		struct cxlmi_cmd_fmapi_dc_add_reference_req req;
		memcpy(req.tag, tag, FMD_DC_TAG_LEN);
		rc = cxlmi_cmd_fmapi_dc_add_reference(ep, ti, &req);
	} else {
		struct cxlmi_cmd_fmapi_dc_remove_reference_req req;
		memcpy(req.tag, tag, FMD_DC_TAG_LEN);
		rc = cxlmi_cmd_fmapi_dc_remove_reference(ep, ti, &req);
	}

	return dc_reference_done(ctx, dev, dc_reference_name(add), rc, ep, ti);
}

int fmd_dc_reference(struct fmd_ctx *ctx, struct fmd_component *dev,
		     const uint8_t tag[FMD_DC_TAG_LEN], bool add)
{
	if (!fmd_memdev_dcd(dev))
		return -ENOENT;
	/* cxl-fmd takes an all-zero Tag for none: it names no sharable tag */
	if (fmd_dc_tag_is_zero(tag))
		return -EINVAL;

	if (unlikely(!dev_is_hw(dev))) {
		const char *what = dc_reference_name(add);
		bool acted;
		int frc, rc;

		/* a fault of the file, as for an add */
		frc = fmd_mock_fault(ctx, dev->id, add ? 0x5606 : 0x5607, &acted);
		if (frc && !acted)
			return dc_reference_done(ctx, dev, what, frc, NULL, NULL);
		rc = mock_dc_reference(dev, tag, add);

		fmd_dc_mock_changed(dev);
		/*
		 * carried out, or refused, and the response lost; or carried
		 * out and answered, and the tag list read after it
		 */
		return frc || !rc ? dc_reference_done(ctx, dev, what, frc, NULL, NULL) :
				    rc;
	}

	return hw_dc_reference(ctx, dev, tag, add);
}

void fmd_dcd_retry_pending(struct fmd_ctx *ctx)
{
	char (*ids)[FMD_MAX_ID_LEN];
	struct fmd_component *comp;
	int n = 0, max = ctx->topology.root->device_count;

	/* by ID: discovering a DCD adds to the topology */
	ids = calloc(max ? max : 1, sizeof(*ids));
	if (!ids)
		return;
	for (size_t t = 0; t < ARRAY_SIZE(dcd_types); t++) {
		fmd_for_each_type(&ctx->topology, comp, dcd_types[t]) {
			struct fmd_retry *retry;
			bool *pending = dcd_pending_of(comp, &retry);

			if (n < max && *pending && fmd_retry_due(retry))
				snprintf(ids[n++], FMD_MAX_ID_LEN, "%s", comp->id);
		}
	}
	for (int i = 0; i < n; i++) {
		comp = fmd_topology_find(&ctx->topology, ids[i]);
		if (!comp || fmd_dcd_discover(ctx, comp) == -EAGAIN)
			continue;
		/* the DC log's notification, which was not asked for */
		if (fmd_memdev_dcd(comp))
			fmd_device_events_enable(ctx, comp);
	}
	free(ids);
}

/*
 * ============================================================================
 * Tasks
 * ============================================================================
 *
 * Initiate Dynamic Capacity Add "shall complete when the device initiates
 * the Add Capacity procedure" (CXL r4.0 Section 7.6.7.6.5), and Initiate
 * Dynamic Capacity Release "when the device initiates the Remove Capacity
 * procedure" (Section 7.6.7.6.6): the host answers after, in part, or not
 * at all. "This allows the host to control exactly how much of the added
 * capacity it wishes to utilize, which may be less than the amount of
 * capacity sent in the add capacity event, or even 0", and of a release
 * "The host may call Release Dynamic Capacity multiple times, returning
 * different portions of the total capacity over time" (Section 9.13.3).
 *
 * So a request the device accepted is followed by a task, which ends only
 * on what cxl-fmd sees of the host (cxl-fmd's rules, as none is given):
 *
 * - An add is Completed once capacity of it is in the host's extent list
 *   (5603h: the parts of the host's extents with the add's Tag, in its
 *   region, that the baseline did not have) and the host is not in the
 *   tag's Pending Reference Bitmap, "an LD for which the tagged capacity
 *   has been added with no host response yet" (Table 7-78). Less than was
 *   asked is reported as such. It is an Exception when the host is seen to
 *   accept none: its LD was seen in the Pending Reference Bitmap after the
 *   command and is no longer, with no capacity of the add listed in
 *   extents read after that tag list (dcd_refresh_hosts_locked()); or an
 *   Add Capacity Response record, of which "the Dynamic Capacity Extent
 *   field in this structure specifies the capacity accepted by the host"
 *   (Table 8-229), names the host with no capacity. Otherwise it runs.
 * - A release is Completed once what it named is gone from the host's
 *   extent list: the extents of a Prescriptive list, or for a Tag-based
 *   one Length bytes of the Tag, or what the host had of the Tag at the
 *   baseline when that is less. What has gone so far is reported while it
 *   runs. Nothing says a host refuses a release, so none is an Exception
 *   for that.
 * - An add of a tag is not judged while the tag list cannot be read: a
 *   delta may be another add's of the tag, and whether the host answered
 *   is not known (dc_pend()). A device with no Pending Reference Bitmap
 *   (5608h Unsupported, Validity Bitmap Bit[1] clear) and an add of no tag
 *   give no such evidence, and are judged on the extent list alone; but
 *   for an add whose host is newly in the tag's Reference Bitmap, where
 *   the list has one (Bit[0]): it is held until the extent list has the
 *   capacity (dc_judge_add()).
 * - A task whose device is gone is an Exception whose outcome is unknown.
 *   No time limit ends one, and no read that fails moves one; nothing here
 *   sends a command or frees capacity.
 *
 * That 5603h lists only what the host accepted, as Section 9.13.3 says of
 * the host's own Extent List, is cxl-fmd's reading (see dc_tags_check()).
 * One task at a time follows a host and a tag (fmd_dc_task_prepare()):
 * what is seen of a host cannot be told apart between two of them.
 */

/*
 * An extent in no region as its host was read (FMD_DC_REGION_NONE) is at
 * its DPA all the same: it is of any region asked for, so that a 5601h
 * without the region for one read neither takes capacity away nor adds
 * any.
 */
static bool range_matches(const struct fmd_dc_range *r, const uint8_t *tag, int region)
{
	return (!tag || !memcmp(r->tag, tag, FMD_DC_TAG_LEN)) &&
	       (region < 0 || r->region_id == region ||
		r->region_id == FMD_DC_REGION_NONE);
}

/*
 * The parts of the ranges of @a, of those with @tag (NULL: any) in
 * @region (-1: any), that no range of @b with @tag covers: into *@out,
 * with their sum in *@bytes. Returns how many, or -ENOMEM. A range of @b
 * covers by its DPA, whatever region it was read in: a DPA is in one
 * region, and a 5601h without it for one read gives the extents there no
 * region (range_matches()), which would be of @region in the one list and
 * of their own in the other.
 */
static int ranges_minus(const struct fmd_dc_range *a, int na,
			const struct fmd_dc_range *b, int nb,
			const uint8_t *tag, int region,
			struct fmd_dc_range **out, uint64_t *bytes)
{
	struct fmd_dc_range *v = NULL;
	int n = 0, cap = 0;

	*out = NULL;
	*bytes = 0;
	for (int i = 0; i < na; i++) {
		uint64_t s = a[i].dpa, e = a[i].dpa + a[i].len;

		if (!range_matches(&a[i], tag, region))
			continue;
		while (s < e) {
			uint64_t next = e;
			bool covered = false;

			for (int j = 0; j < nb && !covered; j++) {
				uint64_t bs = b[j].dpa, be = b[j].dpa + b[j].len;

				if (!range_matches(&b[j], tag, -1))
					continue;
				if (bs <= s && s < be) {
					covered = true;
					s = be;
				} else if (bs > s && bs < next) {
					next = bs;
				}
			}
			if (covered)
				continue;
			if (n == cap) {
				struct fmd_dc_range *tmp;

				cap = cap ? 2 * cap : 4;
				tmp = realloc(v, cap * sizeof(*v));
				if (!tmp) {
					free(v);
					return -ENOMEM;
				}
				v = tmp;
			}
			v[n] = a[i];
			v[n].dpa = s;
			v[n].len = next - s;
			*bytes += next - s;
			n++;
			s = next;
		}
	}
	*out = v;
	return n;
}

/* The host's extents, as copies: -ENOMEM, or how many */
static int host_ranges(struct fmd_component *dev, int host_id,
		       struct fmd_dc_range **out)
{
	struct fmd_component *child;
	struct fmd_dc_range *v;
	int n = 0;

	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT)
		n += fmd_to_dc_extent(child)->host_id == host_id;
	v = calloc(n ? n : 1, sizeof(*v));
	if (!v)
		return -ENOMEM;
	n = 0;
	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DC_EXTENT) {
		struct fmd_dc_extent *ext = fmd_to_dc_extent(child);

		if (ext->host_id != host_id)
			continue;
		v[n].dpa = ext->start_dpa;
		v[n].len = ext->len;
		memcpy(v[n].tag, ext->tag, FMD_DC_TAG_LEN);
		v[n].region_id = ext->region_id;
		n++;
	}
	*out = v;
	return n;
}

/* "512 MiB", or bytes when it is not a whole number of MiB */
static void size_str(uint64_t bytes, char *buf, size_t len)
{
	if (bytes % FMD_MIB)
		snprintf(buf, len, "%" PRIu64 " bytes", bytes);
	else
		snprintf(buf, len, "%" PRIu64 " MiB", (uint64_t)(bytes / FMD_MIB));
}

/* Whether @dc, a task of @kind, names capacity with @tag */
static bool dc_task_has_tag(const struct fmd_dc_task *dc, enum fmd_task_kind kind,
			    const uint8_t *tag)
{
	if (kind == FMD_TASK_DC_RELEASE && dc->policy == FMD_DC_REL_POLICY_PRESCRIPTIVE) {
		for (int i = 0; i < dc->n_req; i++) {
			if (!memcmp(dc->req[i].tag, tag, FMD_DC_TAG_LEN))
				return true;
		}
		return false;
	}
	return !memcmp(dc->tag, tag, FMD_DC_TAG_LEN);
}

/*
 * What the tag list says of whether @host_id has an add of @tag it has
 * not answered:
 * - DC_PEND_YES, DC_PEND_NO: the Pending Reference Bitmap was read, and
 *   has the host's LD or not;
 * - DC_PEND_UNKNOWN: the tag list could not be read (a 5608h that failed
 *   or kept changing), so it may say either;
 * - DC_PEND_NO_EVIDENCE: there is no bitmap to read: the tag is all zeros
 *   (no tag, so no row), the device answers 5608h Unsupported, or its
 *   Validity Bitmap Bit[1] is 0. "This bit shall be 0 for GFDs and 1 for
 *   all other device types" (Table 7-77): a DCD that clears it is taken
 *   as one without the bitmap (cxl-fmd's choice), not as a failed read,
 *   which would hold its adds for good.
 */
enum fmd_dc_pend {
	DC_PEND_NO,
	DC_PEND_YES,
	DC_PEND_UNKNOWN,
	DC_PEND_NO_EVIDENCE,
};

static enum fmd_dc_pend dc_pend(struct fmd_component *dev, int host_id,
				const uint8_t *tag)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	const struct fmd_dc_tag *t;

	if (fmd_dc_tag_is_zero(tag) || dcd->tags.unsupported)
		return DC_PEND_NO_EVIDENCE;
	if (fmd_dc_tags_failed(&dcd->tags))
		return DC_PEND_UNKNOWN;
	/* Validity Bitmap Bit[1]: the Pending Reference Bitmap is valid (Table 7-77) */
	if (!(dcd->tags.validity & 0x02))
		return DC_PEND_NO_EVIDENCE;
	t = fmd_dc_tag_find(dev, tag);
	return t && fmd_dc_bm_test(t->pend, host_id) ? DC_PEND_YES : DC_PEND_NO;
}

/*
 * Whether @host_id is in the Reference Bitmap of @tag in the tag list last
 * read, "Each 1 indicates an LD that has accepted the capacity associated
 * with this tag" (CXL r4.0 Table 7-78): 1 or 0, or -1 when that is not
 * known: no tag, no tag list read, or one without the Reference Bitmaps
 * Valid bit, when "This field is reserved" (Tables 7-77 and 7-78).
 */
static int dc_ref(struct fmd_component *dev, int host_id, const uint8_t *tag)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	const struct fmd_dc_tag *t;

	if (fmd_dc_tag_is_zero(tag) || fmd_dc_tags_failed(&dcd->tags) ||
	    dcd->tags.unsupported || !(dcd->tags.validity & 0x01))
		return -1;
	t = fmd_dc_tag_find(dev, tag);
	return t && fmd_dc_bm_test(t->ref, host_id);
}

/*
 * Whether the tag list says the host of @dc accepted capacity of its add:
 * its LD is in the Reference Bitmap of the tag now, and was not, or is
 * taken not to have been (dc_base_ref_seen()), before the add
 * (dc->base_ref), so that the bit is not for capacity the host already
 * had.
 */
static bool dc_add_ref_accepted(struct fmd_component *dev, const struct fmd_dc_task *dc)
{
	return !dc->base_ref && dc_ref(dev, dc->host_id, dc->tag) == 1;
}

/*
 * The host of the add @task is in the Pending Reference Bitmap of its tag
 * in a tag list read after the command: the device had the add. Kept in
 * the task's journal record, so that a restart does not forget it.
 */
static void dc_add_pend_seen(struct fmd_ctx *ctx, struct fmd_task *task)
{
	if (task->dc->pend_seen)
		return;
	task->dc->pend_seen = true;
	fmd_journal_dc_pend_seen(ctx, task->id);
}

/* an add that asks for a length: less than it is an add accepted in part */
static bool dc_add_sized(const struct fmd_dc_task *dc)
{
	return dc->policy == FMD_DC_POLICY_FREE || dc->policy == FMD_DC_POLICY_CONTIGUOUS;
}

static void dc_task_done(struct fmd_dc_task *dc, struct fmd_dc_range *v, int n)
{
	free(dc->done);
	dc->done = v;
	dc->n_done = n;
}

static bool ranges_same(const struct fmd_dc_range *a, int na,
			const struct fmd_dc_range *b, int nb)
{
	if (na != nb)
		return false;
	for (int i = 0; i < na; i++) {
		if (a[i].dpa != b[i].dpa || a[i].len != b[i].len ||
		    a[i].region_id != b[i].region_id ||
		    memcmp(a[i].tag, b[i].tag, FMD_DC_TAG_LEN))
			return false;
	}
	return true;
}

/*
 * A read of both lists of the host of the add @task, after its command,
 * has the @n ranges @added that its baseline has not, or none and the
 * host's LD in the Reference Bitmap of the tag where it was not before
 * (dc_add_ref_accepted()): the host accepted that, and "may release
 * Dynamic Capacity back to the device, at any time" (CXL r4.0 Section
 * 9.13.3), so it is kept, in the journal too, for a read that has
 * neither. The ranges are those last listed; a read that lists none
 * leaves them. Out of memory, what was kept stays.
 */
static void dc_add_saw(struct fmd_ctx *ctx, struct fmd_component *dev,
		       struct fmd_task *task, const struct fmd_dc_range *added, int n)
{
	struct fmd_dc_task *dc = task->dc;
	struct fmd_dc_range *v;

	if (n > 0) {
		if (ranges_same(dc->seen, dc->n_seen, added, n))
			return;
		v = malloc(n * sizeof(*v));
		if (!v)
			return;
		memcpy(v, added, n * sizeof(*v));
		free(dc->seen);
		dc->seen = v;
		dc->n_seen = n;
	} else if (!dc->ref_seen && dc_add_ref_accepted(dev, dc)) {
		dc->ref_seen = true;
	} else {
		return;
	}
	fmd_journal_dc_seen(ctx, task);
}

/* an add a zero-length Add Capacity Response may answer, or another of its host */
#define DC_AMBIGUOUS_MSG "An ambiguous Add Capacity Response, with no " \
	"capacity, was read: it may answer this add or another of this host; " \
	"waiting for the host's extent list or the tag's Pending Reference " \
	"Bitmap to decide; a DELETE of the task monitor ends the task"

/* @host_id and @tag at the end of @list of @n, the oldest making room */
static void dc_owed_push(struct fmd_dc_owed *list, int *n, int host_id,
			 const uint8_t *tag)
{
	if (*n == FMD_DC_OWED_MAX) {
		memmove(list, list + 1, (FMD_DC_OWED_MAX - 1) * sizeof(list[0]));
		(*n)--;
	}
	list[*n].host_id = host_id;
	memcpy(list[*n].tag, tag, FMD_DC_TAG_LEN);
	(*n)++;
}

/*
 * The add of @dc ended on capacity in its host's extent list, or held on
 * the tag's Reference Bitmap (dc->ref_held). Its host accepted, and the
 * device may log that as a record with capacity; if none of its host and
 * Tag was read while it ran, the next one is its own.
 */
static void dc_add_cap_due(struct fmd_component *dev, const struct fmd_dc_task *dc)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);

	if (dcd && dev_is_hw(dev) && !dc->cap_record)
		dc_owed_push(dcd->dc_cap_due, &dcd->n_dc_cap_due, dc->host_id,
			     dc->tag);
}

/*
 * The add @task, of which a read after its command showed capacity, or
 * its host's LD in the Reference Bitmap of the tag (dc_add_saw()), and of
 * which the read just made, of both lists, has neither: its host
 * accepted, and has released what it accepted. That is no refusal: the
 * task ends Completed, with what was last listed of it, if anything was,
 * as what the host accepted, and as one that has less than was asked
 * (dc->partial), as the host has none of it now.
 */
static void dc_add_end_returned(struct fmd_ctx *ctx, struct fmd_component *dev,
				struct fmd_task *task)
{
	struct fmd_dc_task *dc = task->dc;
	char got[32], msg[sizeof(task->message)];
	uint64_t bytes = 0;

	for (int i = 0; i < dc->n_seen; i++)
		bytes += dc->seen[i].len;
	size_str(bytes, got, sizeof(got));
	if (dc->n_seen) {
		snprintf(msg, sizeof(msg), "The host accepted %s of the capacity "
			 "added, in %d extent(s), and has released it since: its "
			 "extent list has none of it", got, dc->n_seen);
		/* the task ends here: what was seen is what it accepted */
		dc_task_done(dc, dc->seen, dc->n_seen);
		dc->seen = NULL;
		dc->n_seen = 0;
	} else
		snprintf(msg, sizeof(msg), "The host accepted capacity of the add "
			 "and has released it since: its LD was in the Reference "
			 "Bitmap of the tag and is not, and its extent list has "
			 "none of it; how much it accepted was not read");
	dc->partial = true;
	dc_add_cap_due(dev, dc);
	fmd_dc_task_end(ctx, task, true, FMD_TASK_OBSERVED, msg);
}

void fmd_dc_add_unanswered(struct fmd_ctx *ctx, const struct fmd_task *task)
{
	struct fmd_component *dev = fmd_topology_find(&ctx->topology, task->dc->dev_id);
	struct fmd_dcd_info *dcd = dev ? fmd_memdev_dcd(dev) : NULL;

	if (!dcd || !dev_is_hw(dev))
		return;
	/*
	 * The tag list says its host accepted, or a read showed that it
	 * had (dc_add_saw()): it is owed no zero-length record, and is due
	 * the one with capacity if none was read
	 */
	if (task->dc->ref_held || task->dc->n_seen || task->dc->ref_seen) {
		dc_add_cap_due(dev, task->dc);
		return;
	}
	/*
	 * Not one whose answer was read: a record taken as its own, or one
	 * that could be no other add's (dc->own_record)
	 */
	if (task->dc->none_record || task->dc->own_record)
		return;
	dc_owed_push(dcd->dc_owed, &dcd->n_dc_owed, task->dc->host_id,
		     task->dc->tag);
}

/* A record with capacity of @host_id and @tag: whether one was due an ended add */
static bool dc_cap_due_take(struct fmd_dcd_info *dcd, int host_id, const uint8_t *tag)
{
	for (int i = 0; i < dcd->n_dc_cap_due; i++) {
		if (dcd->dc_cap_due[i].host_id != host_id ||
		    memcmp(dcd->dc_cap_due[i].tag, tag, FMD_DC_TAG_LEN))
			continue;
		memmove(dcd->dc_cap_due + i, dcd->dc_cap_due + i + 1,
			(dcd->n_dc_cap_due - i - 1) * sizeof(dcd->dc_cap_due[0]));
		dcd->n_dc_cap_due--;
		return true;
	}
	return false;
}

/*
 * An Add Capacity Response of @host_id with @tag was read: whether an add
 * that ended unanswered may own it, which is then owed no more. A record
 * with a Tag is that of an add of that Tag, the oldest first ("The Add
 * Dynamic Capacity Response acknowledgment must be sent in the same order
 * as the Add Capacity Event Records", CXL r4.0 Section 8.2.10.9.9.3). One
 * with none is that of an add of no Tag, the oldest first; when none is
 * owed a record it may be any add's of the host, the oldest first, unless
 * @exact. @exact: the record is the answer of an add of that very Tag, all
 * zeros included, and of no other: it has capacity, and so the Tag of
 * what the host accepted, or it is zero-length, of no Tag, and an add of
 * no Tag that is followed may own it (dc_tasks_add_response()).
 */
static bool dc_owed_take(struct fmd_dcd_info *dcd, int host_id, const uint8_t *tag,
			 bool exact)
{
	int at = -1;

	for (int i = 0; i < dcd->n_dc_owed; i++) {
		if (dcd->dc_owed[i].host_id != host_id)
			continue;
		if (!memcmp(dcd->dc_owed[i].tag, tag, FMD_DC_TAG_LEN)) {
			at = i;
			break;
		}
		if (at < 0 && !exact && fmd_dc_tag_is_zero(tag))
			at = i;
	}
	if (at < 0)
		return false;
	memmove(dcd->dc_owed + at, dcd->dc_owed + at + 1,
		(dcd->n_dc_owed - at - 1) * sizeof(dcd->dc_owed[0]));
	dcd->n_dc_owed--;
	return true;
}

/* Whether an add of @host_id that ended unanswered is owed a record */
static bool dc_owed_host_has(const struct fmd_dcd_info *dcd, int host_id)
{
	for (int i = 0; i < dcd->n_dc_owed; i++) {
		if (dcd->dc_owed[i].host_id == host_id)
			return true;
	}
	return false;
}


/*
 * @task, whose command had no response that could be read
 * (dc->unknown_send), and of which a complete read of its host has just
 * shown nothing: no capacity added or gone, no pending bit, for an add
 * no bit in the tag's Reference Bitmap that was not there before it, with
 * a tag list that was read (or gives no evidence). After FMD_DC_QUIET_READS such
 * reads it ends in Exception: the device may never have had the command,
 * or the host's answer was not seen, and a hold that only an observation
 * could end would last for good. A read whose tag list failed does not
 * count, nor reset the count: it says nothing either way.
 *
 * Nor does a read that comes less than fmd_dc_quiet_floor_ms() after the
 * command, or after the last read that counted: the host is read for any
 * request that names it and for each record of it, so three reads may
 * follow a command at once, and say no more than one of a device that
 * has not yet acted on it. No rule gives a time (the host answers an
 * offer when it will); the floor makes the count last 3 of those
 * intervals at the least, and 4 ticks on the timer alone: the tick that
 * follows the command is short of the floor.
 *
 * The count runs only while nothing says the device had the command. A
 * host seen in the tag's Pending Reference Bitmap is the device's word
 * that it had the add, and that task is held, uncounted, until the host
 * answers (dc_judge_add()). So is a host in the tag's Reference Bitmap
 * where it was not before the add (dc_add_ref_accepted()): held,
 * uncounted, until its extent list has the capacity. No read says as
 * much of a release: "the
 * Extent List does contain extents that are still pending release
 * acceptance from the host" (CXL r4.0 Section 9.13.3), and both bitmaps
 * of Table 7-78 are of capacity added, so one the device never had and
 * one the host has not acted on read alike. Nor of an add with neither
 * bitmap to read. There the count is all there is.
 */
int64_t fmd_dc_quiet_floor_ms(const struct fmd_ctx *ctx)
{
	unsigned int sec = ctx->config.event_poll_sec;

	return (int64_t)(sec ? sec : FMD_DEFAULT_EVENT_POLL_SEC) * 1000;
}

static bool dc_quiet_read(struct fmd_ctx *ctx, struct fmd_task *task)
{
	struct fmd_dc_task *dc = task->dc;
	char msg[sizeof(task->message)];
	int64_t floor = fmd_dc_quiet_floor_ms(ctx), now = fmd_mono_ms();
	bool counted = now - dc->quiet_ms >= floor;

	if (!dc->unknown_send)
		return false;
	/* too soon to count: the message keeps the count it has */
	if (!counted)
		return true;
	dc->quiet_ms = now;
	if (++dc->quiet_reads < FMD_DC_QUIET_READS) {
		snprintf(task->message, sizeof(task->message), "Outcome unknown: "
			 "no response to the command could be read, and %d read(s) "
			 "of the host show nothing of it so far; the task ends after "
			 "%d, at least %u s apart", dc->quiet_reads,
			 FMD_DC_QUIET_READS, (unsigned int)(floor / 1000));
		return true;
	}
	snprintf(msg, sizeof(msg), "Outcome unknown: nothing observed. No response "
		 "to the command could be read, and %d reads of the host after it "
		 "showed nothing of it: the device may not have had it, or the "
		 "host's answer was not seen", dc->quiet_reads);
	if (task->kind == FMD_TASK_DC_ADD)
		fmd_dc_add_unanswered(ctx, task);
	fmd_dc_task_end(ctx, task, false, FMD_TASK_UNKNOWN, msg);
	return true;
}

/*
 * The baseline of the add @task is the host as it was last read before
 * the command, and "The host may release Dynamic Capacity back to the
 * device, at any time, without receiving a Release Capacity Event
 * Record" (Section 9.13.3): what the host has given back is the device's
 * to add again, at the same DPA. So capacity of the add's Tag, in its
 * region, that the baseline has and the host's extent list, just read,
 * has not is dropped from the baseline: listed again, it is capacity the
 * add brought (cxl-fmd's rule). The baseline in the task's record is
 * written again, so that a restart does not bring back what was dropped.
 * What 5603h lists at a DPA is there, even with no region for it in the
 * 5601h of that read (range_matches()).
 *
 * A release and an add at the same DPA that both fall between two reads
 * leave the list as it was, and are not seen.
 */
static void dc_base_trim(struct fmd_ctx *ctx, struct fmd_component *dev,
			 struct fmd_task *task)
{
	struct fmd_dc_task *dc = task->dc;
	struct fmd_dc_range *cur, *gone, *kept, *base;
	uint64_t bytes;
	int n, m, k, nb = 0;

	if (task->kind != FMD_TASK_DC_ADD || task->state != FMD_TASK_RUNNING)
		return;
	n = host_ranges(dev, dc->host_id, &cur);
	if (n < 0)
		return;
	m = ranges_minus(dc->base, dc->n_base, cur, n, dc->tag, dc->region_id,
			 &gone, &bytes);
	free(cur);
	if (m <= 0)
		return;
	k = ranges_minus(dc->base, dc->n_base, gone, m, dc->tag, dc->region_id,
			 &kept, &bytes);
	free(gone);
	base = k < 0 ? NULL : malloc((dc->n_base + k) * sizeof(*base));
	if (!base) {
		if (k >= 0)
			free(kept);
		return;
	}
	/* the ranges of another tag or region are not the add's to judge */
	for (int i = 0; i < dc->n_base; i++) {
		if (!range_matches(&dc->base[i], dc->tag, dc->region_id))
			base[nb++] = dc->base[i];
	}
	if (k)
		memcpy(base + nb, kept, k * sizeof(*base));
	free(kept);
	free(dc->base);
	dc->base = base;
	dc->n_base = nb + k;
	fmd_journal_dc_baseline(ctx, task);
}

/*
 * A tag list read after the command of the add @task has its host's LD
 * out of the Tag's Reference Bitmap: a bit there later is for capacity
 * the host accepted since, so it was not there before the add, whatever
 * the tag list of before the command had (as old as the baseline, and
 * wrong with it when the host released what it had of the Tag). Not from
 * hw_refresh_extents(): the tag list is read after the extents.
 */
static void dc_base_ref_seen(struct fmd_ctx *ctx, struct fmd_component *dev,
			     struct fmd_task *task)
{
	struct fmd_dc_task *dc = task->dc;

	if (task->kind != FMD_TASK_DC_ADD || task->state != FMD_TASK_RUNNING ||
	    !dc->base_ref || dc_ref(dev, dc->host_id, dc->tag) != 0)
		return;
	dc->base_ref = false;
	fmd_journal_dc_baseline(ctx, task);
}

/*
 * What the read of its host that was made before the add @task was listed
 * (the one a request makes after the command, or that of a restart's
 * discovery) has of it: the task is judged on the next, which may have
 * none of it left (dc_add_saw()).
 */
static void dc_add_saw_before(struct fmd_ctx *ctx, struct fmd_component *dev,
			      struct fmd_task *task)
{
	struct fmd_dc_range *cur, *added;
	uint64_t bytes;
	int n, m;

	n = host_ranges(dev, task->dc->host_id, &cur);
	if (n < 0)
		return;
	m = ranges_minus(cur, n, task->dc->base, task->dc->n_base, task->dc->tag,
			 task->dc->region_id, &added, &bytes);
	free(cur);
	if (m < 0)
		return;
	dc_add_saw(ctx, dev, task, added, m);
	free(added);
}

void fmd_dc_task_recovered(struct fmd_ctx *ctx, struct fmd_component *dev,
			   struct fmd_task *task)
{
	/*
	 * A mock is loaded again from its file, with no add offered: its
	 * host, seen pending in the run before, has not answered anything,
	 * and has nothing of what was seen of the add
	 */
	if (!dev_is_hw(dev)) {
		task->dc->pend_seen = false;
		free(task->dc->seen);
		task->dc->seen = NULL;
		task->dc->n_seen = 0;
		task->dc->ref_seen = false;
		return;
	}
	if (fmd_dc_host_sync(dev, task->dc->host_id) != FMD_DC_SYNC_OK)
		return;
	dc_base_trim(ctx, dev, task);
	dc_base_ref_seen(ctx, dev, task);
	/* pending in the tag list discovery read: the device has the add */
	if (task->kind != FMD_TASK_DC_ADD)
		return;
	if (dc_pend(dev, task->dc->host_id, task->dc->tag) == DC_PEND_YES)
		dc_add_pend_seen(ctx, task);
	dc_add_saw_before(ctx, dev, task);
}

static void dc_judge_add(struct fmd_ctx *ctx, struct fmd_component *dev,
			 struct fmd_task *task)
{
	struct fmd_dc_task *dc = task->dc;
	struct fmd_dc_range *cur, *added;
	char got[32], asked[32], msg[sizeof(task->message)];
	enum fmd_dc_pend pend;
	uint64_t bytes;
	int n, m;

	dc_base_ref_seen(ctx, dev, task);
	n = host_ranges(dev, dc->host_id, &cur);
	if (n < 0)
		return;
	m = ranges_minus(cur, n, dc->base, dc->n_base, dc->tag, dc->region_id,
			 &added, &bytes);
	free(cur);
	if (m < 0)
		return;
	dc_task_done(dc, added, m);

	/*
	 * A tag list that could not be read: whether the host has answered
	 * is not known, and a delta may be another add's of the tag
	 */
	pend = dc_pend(dev, dc->host_id, dc->tag);
	if (pend == DC_PEND_UNKNOWN) {
		/*
		 * A task dc_quiet_read() counts keeps its "Outcome unknown"
		 * message, as a release does: a read that does not count
		 * would leave this one standing after the list is read
		 */
		if (!dc->unknown_send || dc->pend_seen)
			snprintf(task->message, sizeof(task->message), "The tag "
				 "list could not be read: whether the host has "
				 "answered the add is not known; it is read again on "
				 "the next --event-poll tick");
		return;
	}
	/*
	 * Both lists were read: whether the add is held on the tag's
	 * Reference Bitmap is decided again from here. Not before: a tag
	 * list that could not be read says nothing of it (a host whose
	 * extent list could not be read is not judged at all,
	 * dc_tasks_judge()), and an add held before it is held still, to be
	 * ended by a DELETE of its monitor and filed as one its host
	 * accepted (fmd_dc_add_unanswered())
	 */
	dc->ref_held = false;

	if (pend == DC_PEND_YES) {
		dc_add_pend_seen(ctx, task);
		/* what is listed of it meanwhile, or the bit (dc_add_saw()) */
		dc_add_saw(ctx, dev, task, dc->done, dc->n_done);
		/*
		 * "no host response yet" (Table 7-78), in a list read after
		 * any record: one taken as this add's answer was not
		 */
		dc->none_record = false;
		dc->ambiguous_record = false;
		dc->own_record = false;
		snprintf(task->message, sizeof(task->message), "The host has not "
			 "answered the add: its LD is in the Pending Reference "
			 "Bitmap of the tag");
		return;
	}

	size_str(bytes, got, sizeof(got));
	size_str(dc->length, asked, sizeof(asked));
	if (bytes) {
		dc->partial = dc_add_sized(dc) && bytes < dc->length;
		if (dc->partial)
			snprintf(msg, sizeof(msg), "The host accepted %s of the %s "
				 "added, in %d extent(s)", got, asked, m);
		else
			snprintf(msg, sizeof(msg), "The host accepted the capacity "
				 "added: %s, in %d extent(s)", got, m);
		dc_add_cap_due(dev, dc);
		fmd_dc_task_end(ctx, task, true, FMD_TASK_OBSERVED, msg);
		return;
	}

	/*
	 * The device's two lists disagree: the tag list has the host as one
	 * that accepted, and its extent list, read after it, has none of the
	 * add. Nothing orders the two, so this is no refusal: the task runs
	 * on, and its host is read again on each tick. Nor is it a read
	 * that shows nothing of an add whose response was not read
	 * (dc_quiet_read()), seen pending or not: the bit, which was not
	 * there before the add, is the device's word that it had it, and
	 * that the host accepted; so it is of a tag list with a Reference
	 * Bitmap and no Pending Reference Bitmap (Validity Bit[1] clear,
	 * DC_PEND_NO_EVIDENCE). A device that never
	 * lists the capacity would hold it for good: a DELETE of its monitor
	 * ends it (fmd_task_cancellable())
	 */
	if (!dc->none_record && (pend == DC_PEND_NO || pend == DC_PEND_NO_EVIDENCE) &&
	    dc_add_ref_accepted(dev, dc)) {
		dc->ref_held = true;
		dc_add_saw(ctx, dev, task, NULL, 0);
		snprintf(task->message, sizeof(task->message), "The host answered "
			 "the add, and its LD is in the Reference Bitmap of the tag: "
			 "waiting for its extent list to have the capacity; a DELETE "
			 "of the task monitor ends the task");
		return;
	}

	/*
	 * Neither list has anything of the add, and a read after the command
	 * had (dc_add_saw()): the host accepted, and released it since. The
	 * capacity that was listed is the device's own word, and outweighs a
	 * zero-length record taken as this add's answer; the bit alone does
	 * not, as for an add held on it above. And the bit is gone only in a
	 * tag list that has Reference Bitmaps: one without says nothing of
	 * it, and the add is held as it was on the bit, to be neither
	 * refused on the Pending Reference Bitmap nor counted out, and ended
	 * by a DELETE of its monitor on a device that never has them again.
	 */
	if (dc->n_seen || (dc->ref_seen && !dc->none_record &&
			   dc_ref(dev, dc->host_id, dc->tag) == 0)) {
		dc_add_end_returned(ctx, dev, task);
		return;
	}
	if (dc->ref_seen && !dc->none_record && dc_ref(dev, dc->host_id, dc->tag) < 0) {
		dc->ref_held = true;
		snprintf(task->message, sizeof(task->message), "The host's LD was "
			 "in the Reference Bitmap of the tag, and the tag list has "
			 "no Reference Bitmaps now: waiting for its extent list to "
			 "have the capacity; a DELETE of the task monitor ends the "
			 "task");
		return;
	}

	if (dc->none_record || (pend == DC_PEND_NO && dc->pend_seen && !dc->ref_seen)) {
		snprintf(msg, sizeof(msg), "The host accepted none of the capacity "
			 "added: %s", dc->none_record ?
			 "an Add Capacity Response record named it with no capacity" :
			 "its LD left the Pending Reference Bitmap of the tag, and "
			 "its extent list has none of it");
		/* refused on the bitmap: its record may not have been read yet */
		fmd_dc_add_unanswered(ctx, task);
		fmd_dc_task_end(ctx, task, false, FMD_TASK_DC_REFUSED, msg);
		return;
	}
	/* a pending bit seen is the device's word that it had the add */
	if (!dc->pend_seen && !dc->ref_seen && dc_quiet_read(ctx, task))
		return;
	if (dc->ambiguous_record)
		snprintf(task->message, sizeof(task->message), "%s", DC_AMBIGUOUS_MSG);
	else
		snprintf(task->message, sizeof(task->message), "Waiting for the "
			 "host: none of the capacity added is in its extent list yet");
}

static void dc_judge_release(struct fmd_ctx *ctx, struct fmd_component *dev,
			     struct fmd_task *task)
{
	struct fmd_dc_task *dc = task->dc;
	struct fmd_dc_range *cur, *gone;
	char got[32], asked[32], msg[sizeof(task->message)];
	uint64_t bytes, total = dc->length;
	bool prescriptive = dc->policy == FMD_DC_REL_POLICY_PRESCRIPTIVE;
	int n, m;

	n = host_ranges(dev, dc->host_id, &cur);
	if (n < 0)
		return;
	if (prescriptive) {
		total = 0;
		for (int i = 0; i < dc->n_req; i++)
			total += dc->req[i].len;
		m = ranges_minus(dc->req, dc->n_req, cur, n, NULL, -1, &gone, &bytes);
	} else {
		uint64_t had = 0;

		/*
		 * Length bytes of the tag, but no more than the host had of
		 * it at the baseline: what it did not have cannot be seen to
		 * go. A baseline with none of the tag keeps Length.
		 */
		for (int i = 0; i < dc->n_base; i++) {
			if (range_matches(&dc->base[i], dc->tag, -1))
				had += dc->base[i].len;
		}
		if (had && had < total)
			total = had;
		m = ranges_minus(dc->base, dc->n_base, cur, n, dc->tag, -1,
				 &gone, &bytes);
	}
	free(cur);
	if (m < 0)
		return;
	dc_task_done(dc, gone, m);

	size_str(bytes, got, sizeof(got));
	size_str(total, asked, sizeof(asked));
	if (bytes >= total) {
		snprintf(msg, sizeof(msg), "The host released the capacity: %s, "
			 "in %d extent(s)", got, m);
		fmd_dc_task_end(ctx, task, true, FMD_TASK_OBSERVED, msg);
		return;
	}
	if (bytes) {
		/* some is gone: the device had the release */
		dc->unknown_send = false;
		snprintf(task->message, sizeof(task->message), "The host has "
			 "released %s of the %s so far", got, asked);
		return;
	}
	/* a tag list that could not be read: the read does not count */
	if (dc->unknown_send && fmd_dc_tags_failed(&fmd_memdev_dcd(dev)->tags))
		return;
	if (dc_quiet_read(ctx, task))
		return;
	snprintf(task->message, sizeof(task->message), "Waiting for the "
		 "host: none of the capacity is gone from its extent list yet");
}

static void dc_task_judge(struct fmd_ctx *ctx, struct fmd_component *dev,
			  struct fmd_task *task)
{
	if (task->kind == FMD_TASK_DC_ADD)
		dc_judge_add(ctx, dev, task);
	else
		dc_judge_release(ctx, dev, task);
}

static bool dc_task_of(const struct fmd_task *task, const struct fmd_component *dev,
		       int host_id)
{
	return task->state == FMD_TASK_RUNNING && fmd_task_is_dc(task) &&
	       task->dc->host_id == host_id && !strcmp(task->dc->dev_id, dev->id);
}

/*
 * Whether the extents of @host_id of @dev, read before the tag list, may
 * lack what the host accepted of an add that follows it. The host is
 * pending no more in the tag list just read, and the extents may have
 * been read before it answered, or while it was doing so ("The
 * acknowledgment operation may consist of multiple back-to-back Add
 * Dynamic Capacity Response messages that are linked using the More flag",
 * CXL r4.0 Section 8.2.10.9.9.3), so that none or only a part of what it
 * accepted is in them (dcd_refresh_hosts_locked()). That is so of an add
 * that would be ended on them, or held for them:
 * - one seen pending, which they would end as refused or accepted;
 * - one the tag's Reference Bitmap has (dc_add_ref_accepted()) and of
 *   which they have nothing, held until they have the capacity, so read
 *   again on every read;
 * - one of a length (dc_add_sized()) of which they have a part: seen
 *   pending or not (a restart, a response that was not read, or a host
 *   that answered before the first read), it would be ended as accepted
 *   in part on a read the host was still answering;
 * - an Enable Shared Access one of which they have anything, not seen
 *   pending: it has no Length to be short of (the field is "reserved when
 *   the Selection Policy is set to Prescriptive or Enable Shared Access",
 *   Table 7-72), and its host answers as any other may, in more than one
 *   message, so what the first read has may not be all of it.
 * Once for an add that ends on the read that follows. An add whose
 * extents could not be compared here, for want of memory, is read again
 * too: "no" would end it on a read that may be short.
 */
static bool dc_add_read_again(struct fmd_component *dev, const struct fmd_dc_task *dc)
{
	struct fmd_dc_range *cur, *added;
	uint64_t bytes = 0;
	int n, m;

	if (dc->pend_seen)
		return true;
	/* out of memory: what they lack is not known, so they are read again */
	n = host_ranges(dev, dc->host_id, &cur);
	if (n < 0)
		return true;
	m = ranges_minus(cur, n, dc->base, dc->n_base, dc->tag, dc->region_id,
			 &added, &bytes);
	free(cur);
	if (m < 0)
		return true;
	free(added);
	if (!bytes)
		return dc_add_ref_accepted(dev, dc);
	if (dc->policy == FMD_DC_POLICY_SHARED_ACCESS)
		return true;
	return dc_add_sized(dc) && bytes < dc->length;
}

static bool dc_add_answer_unseen(struct fmd_ctx *ctx, struct fmd_component *dev,
				 int host_id)
{
	struct fmd_task *task;
	enum fmd_dc_pend pend;

	if (fmd_dc_host_sync(dev, host_id) != FMD_DC_SYNC_OK)
		return false;
	for (task = ctx->tasks; task; task = task->next) {
		if (!dc_task_of(task, dev, host_id) || task->kind != FMD_TASK_DC_ADD)
			continue;
		pend = dc_pend(dev, host_id, task->dc->tag);
		/* no Pending Reference Bitmap: the Reference Bitmap alone says it answered */
		if (pend == DC_PEND_NO_EVIDENCE && !dc_add_ref_accepted(dev, task->dc))
			continue;
		if (pend != DC_PEND_NO && pend != DC_PEND_NO_EVIDENCE)
			continue;
		if (dc_add_read_again(dev, task->dc))
			return true;
	}
	return false;
}

/* @host_id of @dev was just read: its extents against each add's baseline */
static void dc_tasks_base_trim(struct fmd_ctx *ctx, struct fmd_component *dev,
			       int host_id)
{
	struct fmd_task *task;

	for (task = ctx->tasks; task; task = task->next) {
		if (dc_task_of(task, dev, host_id))
			dc_base_trim(ctx, dev, task);
	}
}

/*
 * @host_id of @dev has just been read, its extents and the tag list after
 * them: the tasks following it are judged on what was read. One whose host
 * is not known to be as read (a read that failed) is not.
 */
static void dc_tasks_judge(struct fmd_ctx *ctx, struct fmd_component *dev, int host_id)
{
	struct fmd_task *task;

	if (dc_host_unread(dev, host_id))
		return;
	for (task = ctx->tasks; task; task = task->next) {
		if (dc_task_of(task, dev, host_id))
			dc_task_judge(ctx, dev, task);
	}
}

/* Whether a task is following @host_id of @dev: it is read on every tick */
static bool dc_task_host_open(struct fmd_ctx *ctx, struct fmd_component *dev,
			      int host_id)
{
	struct fmd_task *task;

	for (task = ctx->tasks; task; task = task->next) {
		if (dc_task_of(task, dev, host_id))
			return true;
	}
	return false;
}

static bool dc_handle_uncleared(const struct fmd_dcd_info *dcd, uint16_t handle)
{
	for (int i = 0; i < dcd->n_dc_uncleared; i++) {
		if (dcd->dc_uncleared[i] == handle)
			return true;
	}
	return false;
}

/*
 * The DC event records @r (@n of them) of @dev were read again and
 * cleared: an add that kept one's handle as read before it
 * (dc->pre_handles) keeps it no more. "Event records shall be cleared from
 * the device for the device to recycle those entries for a future event"
 * (CXL r4.0 Section 8.2.10.2.2), and the next record under that handle
 * may be the add's answer.
 */
static void dc_tasks_handles_cleared(struct fmd_ctx *ctx, struct fmd_component *dev,
				     const struct cxlmi_event_record *r, int n)
{
	struct fmd_task *task;

	for (task = ctx->tasks; task; task = task->next) {
		struct fmd_dc_task *dc = task->dc;
		int k = 0;

		if (task->state != FMD_TASK_RUNNING || !fmd_task_is_dc(task) ||
		    task->kind != FMD_TASK_DC_ADD || strcmp(dc->dev_id, dev->id))
			continue;
		for (int i = 0; i < dc->n_pre_handles; i++) {
			bool here = false;

			for (int j = 0; j < n && !here; j++)
				here = dc->pre_handles[i] == r[j].handle;
			if (!here)
				dc->pre_handles[k++] = dc->pre_handles[i];
		}
		if (k == dc->n_pre_handles)
			continue;
		dc->n_pre_handles = k;
		fmd_journal_dc_pre_handles(ctx, task);
	}
}

/* Whether the record of @handle was read, and not cleared, before @dc's add */
static bool dc_record_before(const struct fmd_dc_task *dc, uint16_t handle)
{
	for (int i = 0; i < dc->n_pre_handles; i++) {
		if (dc->pre_handles[i] == handle)
			return true;
	}
	return false;
}

/*
 * An Add Capacity Response record of @host_id, of Event Record Handle
 * @handle; @d is the record from 30h, its Dynamic Capacity Extent at 38h
 * (Table 8-230: Starting DPA, Length, Tag at 10h). One with a Length of 0
 * is the host accepting none (cxl-fmd's reading: what a device sends when
 * the host accepts nothing is not said). The record names no request, "the
 * Dynamic Capacity Extent field in this structure specifies the capacity
 * accepted by the host" (Table 8-229), so which add it answers is cxl-fmd's
 * guess, made only where no other is possible:
 * - a record read, and not cleared, before the add was sent is not its
 *   answer (the handles fmd_dc_task_prepare() kept);
 * - one with a Tag is the answer to the add of that Tag;
 * - one whose Tag is all zeros, to the add if it alone is followed on that
 *   host and no add there follows a command whose response could not be
 *   read (dc->unknown_send), which may be what the host answered;
 * - neither, when an add of the host ended with no answer seen and the
 *   record may be its own (dc_owed_take()). A record of no Tag read while
 *   an add of no Tag is followed is that add's or that of an add of no
 *   Tag owed one, which alone it takes: it does not use up the record owed
 *   an add of a Tag, whose own record, read later, would then end another
 *   add of that Tag. A device may give no zero-length record a Tag, so
 *   while any add of that host is owed a record such a record may be
 *   that add's too, and takes none.
 *   Otherwise the adds it could be are left Running, with a message that
 *   says so, and are judged on the host's lists as before; a DELETE of
 *   the monitor ends one too (fmd_task_cancellable()).
 * One with capacity ends no task (the extent list says what the host has);
 * the last of its event, not one read again, is the answer of an add of
 * that host and Tag that ended unanswered, when no add of them is followed
 * and none ended on capacity, or held on the tag's Reference Bitmap,
 * before its record was read (dc_add_cap_due()).
 */
static void dc_tasks_add_response(struct fmd_ctx *ctx, struct fmd_component *dev,
				  int host_id, uint16_t handle, const uint8_t *d)
{
	const uint8_t *ext = d + 0x08, *tag = ext + 0x10;
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	struct fmd_task *task;
	bool unknown = false, zero = false, owed;
	uint64_t len = 0;
	int adds = 0;

	for (int i = 7; i >= 0; i--)
		len = len << 8 | ext[8 + i];
	if (len) {
		/*
		 * The host accepted capacity: if an add of this Tag ended
		 * unanswered, this is its answer, and it is owed no record
		 * more. Once for an answer of several records: "0 = This is
		 * the last (or the only) record associated with this event"
		 * (Flags Bit[0], More, Table 8-229), and not for one read
		 * again.
		 */
		if ((d[0x05] & 0x01) || dc_handle_uncleared(dcd, handle))
			return;
		/*
		 * Not when an add of that host and Tag is followed, or ended
		 * on capacity, or held on the tag's Reference Bitmap, with
		 * no such record read: its host accepted the same capacity,
		 * so of the two adds one answer was read, and one is still
		 * owed
		 */
		for (task = ctx->tasks; task; task = task->next) {
			if (dc_task_of(task, dev, host_id) &&
			    task->kind == FMD_TASK_DC_ADD &&
			    !dc_record_before(task->dc, handle) &&
			    !memcmp(tag, task->dc->tag, FMD_DC_TAG_LEN)) {
				task->dc->cap_record = true;
				return;
			}
		}
		if (!dc_cap_due_take(dcd, host_id, tag))
			dc_owed_take(dcd, host_id, tag, true);
		return;
	}
	for (task = ctx->tasks; task; task = task->next) {
		if (!dc_task_of(task, dev, host_id) || task->kind != FMD_TASK_DC_ADD)
			continue;
		unknown |= task->dc->unknown_send;
		adds += !dc_record_before(task->dc, handle);
		zero |= fmd_dc_tag_is_zero(task->dc->tag);
	}
	/*
	 * One read before and not cleared then is read again: what it was
	 * taken for then stands, and it is no other add's answer now. While
	 * an add of no Tag is followed, a record of no Tag takes only an add
	 * of no Tag that is owed one; with none, it is ambiguous while any
	 * add of the host is owed a record, which stays owed
	 */
	owed = dc_handle_uncleared(dcd, handle) ||
	       dc_owed_take(dcd, host_id, tag, zero);
	if (!owed && zero && fmd_dc_tag_is_zero(tag))
		owed = dc_owed_host_has(dcd, host_id);
	for (task = ctx->tasks; task; task = task->next) {
		if (!dc_task_of(task, dev, host_id) || task->kind != FMD_TASK_DC_ADD ||
		    dc_record_before(task->dc, handle))
			continue;
		if (!fmd_dc_tag_is_zero(tag) &&
		    memcmp(tag, task->dc->tag, FMD_DC_TAG_LEN))
			continue;
		if (!owed && (!fmd_dc_tag_is_zero(tag) || (adds == 1 && !unknown))) {
			task->dc->none_record = true;
		} else {
			task->dc->ambiguous_record = true;
			/* the one add there, none owed: no other's, if any's */
			task->dc->own_record |= !owed && adds == 1;
			snprintf(task->message, sizeof(task->message), "%s",
				 DC_AMBIGUOUS_MSG);
		}
	}
}

int fmd_dc_task_prepare(struct fmd_ctx *ctx, struct fmd_component *dev,
			struct fmd_task *task, const char **msg)
{
	struct fmd_dc_task *dc = task->dc;
	struct dc_host_state st;
	struct fmd_task *t;
	int n;

	snprintf(dc->dev_id, sizeof(dc->dev_id), "%s", dev->id);

	/*
	 * One task at a time for a host and a tag (cxl-fmd's choice): what
	 * the host's list and the tag's bitmaps show cannot be told apart
	 * between two. An all-zero Tag is a tag here too.
	 */
	for (t = ctx->tasks; t; t = t->next) {
		bool meet = false;

		if (!dc_task_of(t, dev, dc->host_id))
			continue;
		if (task->kind == FMD_TASK_DC_RELEASE &&
		    dc->policy == FMD_DC_REL_POLICY_PRESCRIPTIVE) {
			for (int i = 0; i < dc->n_req && !meet; i++)
				meet = dc_task_has_tag(t->dc, t->kind, dc->req[i].tag);
		} else {
			meet = dc_task_has_tag(t->dc, t->kind, dc->tag);
		}
		/*
		 * A release whose response was lost may be under way: what
		 * leaves the host's list could be either's, whatever its tag
		 * (cxl-fmd's choice)
		 */
		if (task->kind == FMD_TASK_DC_RELEASE &&
		    t->kind == FMD_TASK_DC_RELEASE && t->dc->unknown_send)
			meet = true;
		/*
		 * A zero-length Add Capacity Response of no Tag names no add:
		 * an add of no Tag goes only when no other add is followed on
		 * the host, so that such a record has one add to answer
		 * (cxl-fmd's choice)
		 */
		if (task->kind == FMD_TASK_DC_ADD && t->kind == FMD_TASK_DC_ADD &&
		    fmd_dc_tag_is_zero(dc->tag))
			meet = true;
		if (meet) {
			*msg = "Another Dynamic Capacity task is following this host "
			       "and Tag: nothing was sent. Resubmit once it is over";
			return -EALREADY;
		}
	}

	/* the baseline is the host as the device has it now */
	if (dc_host_unread(dev, dc->host_id) ||
	    fmd_dc_tags_failed(&fmd_memdev_dcd(dev)->tags)) {
		if (dcd_refresh_locked(ctx, dev, dc->host_id) == -EOPNOTSUPP) {
			*msg = "No route to the LD Pool CCI of the Multi-Headed device "
			       "is known: nothing was sent";
			return -EOPNOTSUPP;
		}
		if (dc_host_unread(dev, dc->host_id)) {
			*msg = "The host's extents could not be read before the request: "
			       "nothing was sent. Resubmit the request later";
			return -EAGAIN;
		}
	}

	/*
	 * An add of a tag whose bitmap is still not read: whether the host
	 * has an add of it it has not answered is not known
	 */
	if (task->kind == FMD_TASK_DC_ADD &&
	    dc_pend(dev, dc->host_id, dc->tag) == DC_PEND_UNKNOWN) {
		*msg = "The tag list could not be read before the request, so whether "
		       "the host has an add of this Tag it has not answered is not "
		       "known: nothing was sent. Resubmit the request later";
		return -EAGAIN;
	}

	/* an add of the tag the host has not answered: which is which? */
	if (task->kind == FMD_TASK_DC_ADD &&
	    dc_pend(dev, dc->host_id, dc->tag) == DC_PEND_YES) {
		*msg = "The host has an add of this Tag it has not answered (its LD is in "
		       "the tag's PendingLDs): nothing was sent. Resubmit once it has";
		return -EALREADY;
	}

	n = host_ranges(dev, dc->host_id, &dc->base);
	if (n < 0) {
		*msg = "No memory for the task: nothing was sent";
		return -ENOMEM;
	}
	/* the records read before the add, and still to be read again */
	if (task->kind == FMD_TASK_DC_ADD && dev_is_hw(dev)) {
		const struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);

		memcpy(dc->pre_handles, dcd->dc_uncleared,
		       dcd->n_dc_uncleared * sizeof(dcd->dc_uncleared[0]));
		dc->n_pre_handles = dcd->n_dc_uncleared;
	}
	/* in the tag's Reference Bitmap already, or not known not to be */
	if (task->kind == FMD_TASK_DC_ADD)
		dc->base_ref = dc_ref(dev, dc->host_id, dc->tag) != 0;
	dc->n_base = n;
	dc->base_gen = dc_host_state(dev, dc->host_id, &st) ? *st.ext_gen : 0;
	return 0;
}

void fmd_dc_task_start(struct fmd_ctx *ctx, struct fmd_component *dev,
		       struct fmd_task *task, bool stale)
{
	struct fmd_dc_task *dc = task->dc;

	fmd_dc_task_list(ctx, task);
	/* the read after the command, if there was one, was before the task */
	if (dev_is_hw(dev) && fmd_dc_host_sync(dev, dc->host_id) == FMD_DC_SYNC_OK) {
		dc_base_trim(ctx, dev, task);
		dc_base_ref_seen(ctx, dev, task);
	}
	if (dc->unknown_send) {
		dc->quiet_ms = fmd_mono_ms();
		snprintf(task->message, sizeof(task->message), "Outcome unknown: no "
			 "response to the command could be read, and the device may "
			 "or may not have carried it out; the task ends on what the "
			 "host shows, or after %d reads that show nothing of it, at "
			 "least %u s apart and after the command", FMD_DC_QUIET_READS,
			 (unsigned int)(fmd_dc_quiet_floor_ms(ctx) / 1000));
		return;
	}
	if (stale) {
		snprintf(task->message, sizeof(task->message), "The device accepted "
			 "the request, but the host could not be read back after it: "
			 "it is read again on the next --event-poll tick");
		return;
	}
	/* what the read after the command saw; the task is judged from the next */
	if (task->kind == FMD_TASK_DC_ADD &&
	    dc_pend(dev, dc->host_id, dc->tag) == DC_PEND_YES)
		dc_add_pend_seen(ctx, task);
	if (task->kind == FMD_TASK_DC_ADD && dev_is_hw(dev) &&
	    fmd_dc_host_sync(dev, dc->host_id) == FMD_DC_SYNC_OK &&
	    !fmd_dc_tags_failed(&fmd_memdev_dcd(dev)->tags))
		dc_add_saw_before(ctx, dev, task);
	snprintf(task->message, sizeof(task->message), "The device accepted the "
		 "request: waiting for the host");
}

/*
 * Mock: the hosts of @dev that are to be read again, or whose last read
 * failed, are read, and the tag list with them, or alone if it is what
 * could not be read: what fmd_dcd_retry_stale() reads of a device, here on
 * a turn of the loop. What a mock host has is what the mock holds, so the
 * read completes and changes nothing, unless a fault of the file has it
 * fail (dc_mock_read_hosts()).
 */
static void dc_mock_reread(struct fmd_ctx *ctx, struct fmd_component *dev)
{
	int hosts[FMD_DC_MAX_HOST_ID + 1], list[FMD_DC_MAX_HOST_ID + 1];
	int n = dc_host_list(dev, -1, hosts), m = 0;

	for (int i = 0; i < n; i++) {
		if (fmd_dc_sync_behind(fmd_dc_host_sync(dev, hosts[i])))
			list[m++] = hosts[i];
	}
	if (m) {
		fmd_dbg(ctx, "%s: reading %d DC host(s) again", dev->id, m);
		dc_mock_read_hosts(ctx, dev, list, m);
	} else if (unlikely(fmd_memdev_dcd(dev)->mock_tags_unread) &&
		   fmd_dc_tags_failed(&fmd_memdev_dcd(dev)->tags)) {
		fmd_dbg(ctx, "%s: reading the DC tag list again", dev->id);
		dc_mock_read_tags(ctx, dev);
	}
}

void fmd_dc_mock_reread(struct fmd_ctx *ctx)
{
	struct fmd_component *comp;

	pthread_mutex_lock(&ctx->dcd_lock);
	for (size_t t = 0; t < ARRAY_SIZE(dcd_types); t++) {
		fmd_for_each_type(&ctx->topology, comp, dcd_types[t]) {
			if (!dev_is_hw(comp) && fmd_memdev_dcd(comp))
				dc_mock_reread(ctx, comp);
		}
	}
	pthread_mutex_unlock(&ctx->dcd_lock);
}

void fmd_dc_tasks_poll(struct fmd_ctx *ctx)
{
	struct fmd_component *comp;
	struct fmd_task *task;

	pthread_mutex_lock(&ctx->dcd_lock);
	/* a turn of the loop for the mock's hosts, then what they did is judged */
	for (size_t t = 0; t < ARRAY_SIZE(dcd_types); t++) {
		fmd_for_each_type(&ctx->topology, comp, dcd_types[t]) {
			if (dev_is_hw(comp))
				continue;
			if (fmd_memdev_dcd(comp))
				dc_mock_reread(ctx, comp);
			fmd_dc_mock_tick(ctx, comp);
		}
	}
	for (task = ctx->tasks; task; task = task->next) {
		struct fmd_component *dev;

		if (task->state != FMD_TASK_RUNNING || !fmd_task_is_dc(task))
			continue;
		dev = fmd_topology_find(&ctx->topology, task->dc->dev_id);
		/*
		 * One made again from the journal keeps its hold until its
		 * device is found, or a DELETE of its monitor ends it
		 */
		if ((!dev || !fmd_memdev_dcd(dev)) && task->recovered) {
			task->unseen = true;
			continue;
		}
		task->unseen = false;
		if (!dev || !fmd_memdev_dcd(dev)) {
			fmd_dc_task_end(ctx, task, false, FMD_TASK_UNKNOWN,
					"The device is gone: what its host did is not known");
			continue;
		}
		/* on hardware the host is read on the --event-poll tick */
		if (dev_is_hw(dev))
			continue;
		/*
		 * a read that failed, by a fault of the file, leaves the host
		 * stale, and its tasks as they were (dc_tasks_judge())
		 */
		if (dc_host_unread(dev, task->dc->host_id))
			continue;
		dc_task_judge(ctx, dev, task);
	}
	pthread_mutex_unlock(&ctx->dcd_lock);
}

/*
 * The mock host answers the add @o, unlinked: what the file's
 * host_response says it accepts becomes its extents, the rest is given
 * back. "part" is the first half of the capacity, in whole blocks, at
 * least one (the mock's choice). An answer of none is what an Add Capacity
 * Response record of no capacity would say (dc_tasks_add_response()).
 */
static void mock_offer_answer(struct fmd_ctx *ctx, struct fmd_component *dev,
			      struct fmd_dc_mock_offer *o, enum fmd_dc_mock_answer answer)
{
	struct fmd_dc_region *region = fmd_dc_find_region(dev, o->host_id, o->region_id);
	uint64_t total = 0, keep, bs;
	bool any = false;

	if (!region)
		return;
	bs = region->block_size ? region->block_size : CXL_CAPACITY_UNIT;
	for (int i = 0; i < o->n; i++)
		total += o->pieces[i].len;
	switch (answer) {
	case FMD_DC_MOCK_ALL:
		keep = total;
		break;
	case FMD_DC_MOCK_PART:
		keep = total / 2 - (total / 2) % bs;
		if (!keep)
			keep = bs < total ? bs : total;
		break;
	default:
		keep = 0;
		break;
	}

	for (int i = 0; i < o->n && keep; i++) {
		uint64_t take = o->pieces[i].len < keep ? o->pieces[i].len : keep;

		if (fmd_dc_extent_add(ctx, dev, o->host_id, region->base_dpa + o->pieces[i].phys,
				      take, o->tag, o->pieces[i].shared_seq, o->region_id))
			any = true;
		keep -= take;
	}
	fmd_info(ctx, "%s: mock host %d answered an add: %s", dev->id, o->host_id,
		 answer == FMD_DC_MOCK_ALL ? "all of it" :
		 answer == FMD_DC_MOCK_PART ? "part of it" : "none of it");
	if (any) {
		/* a host holds it now */
		mock_orphans_drop(fmd_memdev_dcd(dev), o->tag);
	} else {
		uint8_t d[0x50] = { 0 };

		/* the extent at 38h: Length 0, the Tag at 10h of it */
		memcpy(d + 0x08 + 0x10, o->tag, FMD_DC_TAG_LEN);
		dc_tasks_add_response(ctx, dev, o->host_id, 0, d);
	}
}

/*
 * A release the host carries out, @o, unlinked: all of it, or "part", the
 * first extent of it and nothing more (a host "may call Release Dynamic
 * Capacity multiple times, returning different portions of the total
 * capacity over time", Section 9.13.3; this one stops after one).
 */
static void mock_release_answer(struct fmd_ctx *ctx, struct fmd_component *dev,
				struct fmd_dc_mock_offer *o, enum fmd_dc_mock_answer answer)
{
	mock_release_apply(ctx, dev, o->host_id, o->pieces,
			   answer == FMD_DC_MOCK_PART ? 1 : o->n);
	fmd_info(ctx, "%s: mock host %d carried out a release%s", dev->id,
		 o->host_id, answer == FMD_DC_MOCK_PART ? ", in part" : "");
}

/*
 * A turn of the event loop for what the mock host is to answer in @list:
 * each one whose turns are up is unlinked, answered @answer by @act and
 * freed; the others wait a turn less. Whether any was answered.
 */
static bool mock_answer_due(struct fmd_ctx *ctx, struct fmd_component *dev,
			    struct fmd_dc_mock_offer **list, enum fmd_dc_mock_answer answer,
			    void (*act)(struct fmd_ctx *ctx, struct fmd_component *dev,
					struct fmd_dc_mock_offer *o,
					enum fmd_dc_mock_answer answer))
{
	struct fmd_dc_mock_offer **pp, *o;
	bool changed = false;

	for (pp = list; (o = *pp); ) {
		if (answer == FMD_DC_MOCK_NEVER || o->ticks > 0) {
			if (o->ticks > 0)
				o->ticks--;
			pp = &o->next;
			continue;
		}
		*pp = o->next;
		act(ctx, dev, o, answer);
		free(o->pieces);
		free(o);
		changed = true;
	}
	return changed;
}

void fmd_dc_mock_tick(struct fmd_ctx *ctx, struct fmd_component *dev)
{
	struct fmd_dcd_info *dcd = fmd_memdev_dcd(dev);
	bool changed;

	if (!dcd || !dcd->mock_host.set)
		return;

	changed = mock_answer_due(ctx, dev, &dcd->mock_offers, dcd->mock_host.add,
				  mock_offer_answer);
	if (mock_answer_due(ctx, dev, &dcd->mock_releases, dcd->mock_host.release,
			    mock_release_answer))
		changed = true;

	if (changed)
		fmd_dc_mock_changed(dev);
}

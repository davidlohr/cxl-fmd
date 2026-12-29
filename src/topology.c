/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * CXL Fabric Manager Daemon - Topology Management
 *
 * Tree-based representation of the discovered CXL fabric.
 * Thread-safe access via rwlock.
 */

#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <inttypes.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <sys/random.h>

#include "cxl-fmd.h"


/*
 * Simple djb2 hash function
 */
static uint32_t hash_string(const char *str)
{
	uint32_t hash = 5381;
	int c;

	while ((c = *str++))
		hash = ((hash << 5) + hash) + c;

	return hash;
}

static void hash_table_insert(struct fmd_hash_table *ht, struct fmd_component *comp)
{
	uint32_t idx;

	comp->hash = hash_string(comp->id);
	idx = comp->hash % FMD_HASH_BUCKETS;

	comp->hash_next = ht->buckets[idx];
	ht->buckets[idx] = comp;
	ht->count++;
}

static void hash_table_remove(struct fmd_hash_table *ht, struct fmd_component *comp)
{
	uint32_t idx = comp->hash % FMD_HASH_BUCKETS;
	struct fmd_component **pp;

	for (pp = &ht->buckets[idx]; *pp; pp = &(*pp)->hash_next) {
		if (*pp == comp) {
			*pp = comp->hash_next;
			comp->hash_next = NULL;
			ht->count--;
			return;
		}
	}
}

static struct fmd_component *hash_table_find(struct fmd_hash_table *ht, const char *id)
{
	uint32_t hash = hash_string(id);
	uint32_t idx = hash % FMD_HASH_BUCKETS;
	struct fmd_component *comp;

	for (comp = ht->buckets[idx]; comp; comp = comp->hash_next) {
		if (comp->hash == hash && strcmp(comp->id, id) == 0)
			return comp;
	}

	return NULL;
}


/*
 * Add child to parent's children list (prepend for O(1))
 */
static void tree_add_child(struct fmd_component *parent, struct fmd_component *child)
{
	child->parent = parent;
	child->next_sibling = parent->first_child;
	parent->first_child = child;
}

/*
 * Remove child from parent's children list
 */
static void tree_remove_child(struct fmd_component *parent, struct fmd_component *child)
{
	struct fmd_component **pp;

	for (pp = &parent->first_child; *pp; pp = &(*pp)->next_sibling) {
		if (*pp == child) {
			*pp = child->next_sibling;
			child->parent = NULL;
			child->next_sibling = NULL;
			return;
		}
	}
}

void fmd_topology_rdlock(struct fmd_topology *topo)
{
	pthread_rwlock_rdlock(&topo->lock);
}

void fmd_topology_rdunlock(struct fmd_topology *topo)
{
	pthread_rwlock_unlock(&topo->lock);
}

void fmd_topology_wrlock(struct fmd_topology *topo)
{
	pthread_rwlock_wrlock(&topo->lock);
}

void fmd_topology_wrunlock(struct fmd_topology *topo)
{
	pthread_rwlock_unlock(&topo->lock);
}


/*
 * This run's boot id: 32 random bits as 8 hex characters. Should
 * getrandom() fail, the time and the process ID stand in: what is asked of
 * the id is that it differ from an earlier run's, not that it be secret.
 */
void fmd_boot_id_draw(char *buf, size_t len)
{
	uint32_t v;

	if (getrandom(&v, sizeof(v), GRND_NONBLOCK) != (ssize_t)sizeof(v))
		v = (uint32_t)time(NULL) ^ ((uint32_t)getpid() << 16);
	snprintf(buf, len, "%08" PRIx32, v);
}

int fmd_topology_init(struct fmd_topology *topo)
{
	if (!topo)
		return -1;

	memset(topo, 0, sizeof(*topo));

	if (pthread_rwlock_init(&topo->lock, NULL) != 0)
		return -1;

	/* Create fabric root */
	topo->root = fmd_fabric_create("CXL");
	if (!topo->root) {
		pthread_rwlock_destroy(&topo->lock);
		return -1;
	}

	/* Add root to hash table */
	hash_table_insert(&topo->components, &topo->root->base);

	topo->generation = 1;
	fmd_boot_id_draw(topo->boot_id, sizeof(topo->boot_id));

	return 0;
}

/*
 * Recursive cleanup helper
 */
static void cleanup_subtree(struct fmd_component *comp)
{
	struct fmd_component *child, *next;

	for (child = comp->first_child; child; child = next) {
		next = child->next_sibling;
		cleanup_subtree(child);
	}

	fmd_component_free(comp);
}

void fmd_topology_cleanup(struct fmd_topology *topo)
{
	if (!topo)
		return;

	pthread_rwlock_wrlock(&topo->lock);

	if (topo->root) {
		cleanup_subtree(&topo->root->base);
		topo->root = NULL;
	}

	/* Clear hash table */
	memset(&topo->components, 0, sizeof(topo->components));

	pthread_rwlock_unlock(&topo->lock);
	pthread_rwlock_destroy(&topo->lock);
}



/* The components fmd_rescan() says it added or removed */
static bool counted_change(const struct fmd_component *comp)
{
	switch (comp->type) {
	case FMD_COMPONENT_SWITCH:
	case FMD_COMPONENT_PORT:
	case FMD_COMPONENT_SLD:
	case FMD_COMPONENT_MLD:
	case FMD_COMPONENT_MHD:
	case FMD_COMPONENT_LD:
	case FMD_COMPONENT_HOST:
		return true;
	default:
		return false;
	}
}

/*
 * The statistic of @root that counts components of type @type, NULL for a
 * type none counts (a head is counted as part of its MHD)
 */
static int *type_count(struct fmd_fabric *root, enum fmd_component_type type)
{
	switch (type) {
	case FMD_COMPONENT_SWITCH:
		return &root->switch_count;
	case FMD_COMPONENT_PORT:
		return &root->port_count;
	case FMD_COMPONENT_SLD:
	case FMD_COMPONENT_MLD:
	case FMD_COMPONENT_MHD:
		return &root->device_count;
	case FMD_COMPONENT_LD:
		return &root->ld_count;
	case FMD_COMPONENT_DOMAIN:
		return &root->domain_count;
	case FMD_COMPONENT_CHUNK:
		return &root->chunk_count;
	case FMD_COMPONENT_HOST:
		return &root->host_count;
	default:
		return NULL;
	}
}

int fmd_topology_add(struct fmd_topology *topo, struct fmd_component *comp,
		     struct fmd_component *parent)
{
	int *count;

	if (!comp)
		return -EINVAL;
	if (!topo) {
		fmd_component_free(comp);
		return -EINVAL;
	}

	/* Default parent is root */
	if (!parent)
		parent = &topo->root->base;

	pthread_rwlock_wrlock(&topo->lock);

	/*
	 * An Id names one component: lookup would find one of two and hide
	 * the other. A second is refused before anything is changed, and
	 * freed: whatever this returns, @comp is not the caller's after it.
	 */
	if (hash_table_find(&topo->components, comp->id)) {
		pthread_rwlock_unlock(&topo->lock);
		fmd_component_free(comp);
		return -EEXIST;
	}

	/* Set fabric pointer for direct access to root */
	comp->fabric = topo->root;

	/* Reached through the same endpoint as its parent, unless it has its own */
	if (!comp->ep)
		comp->ep = parent->ep;
	if (!comp->msg_limit)
		comp->msg_limit = parent->msg_limit;

	/* Add to tree */
	tree_add_child(parent, comp);

	/* Add to hash table */
	hash_table_insert(&topo->components, comp);

	/* Update statistics */
	count = type_count(topo->root, comp->type);
	if (count)
		(*count)++;

	if (counted_change(comp))
		topo->added++;
	topo->generation++;

	pthread_rwlock_unlock(&topo->lock);

	return 0;
}

/*
 * Remove helper - removes from hash table recursively
 */
static void remove_from_hash(struct fmd_topology *topo, struct fmd_component *comp)
{
	if (counted_change(comp))
		topo->removed++;

	struct fmd_fabric *root = topo->root;
	struct fmd_component *child;
	int *count;

	fmd_for_each_child(comp, child) {
		remove_from_hash(topo, child);
	}

	hash_table_remove(&topo->components, comp);

	/* the statistics fmd_topology_add() keeps */
	count = type_count(root, comp->type);
	if (count)
		(*count)--;
}

int fmd_topology_remove(struct fmd_topology *topo, struct fmd_component *comp)
{
	if (!topo || !comp)
		return -1;

	/* Cannot remove root */
	if (comp->type == FMD_COMPONENT_ROOT)
		return -1;

	pthread_rwlock_wrlock(&topo->lock);

	/* Remove from hash table (recursively for all children) */
	remove_from_hash(topo, comp);

	/* Remove from parent's children list */
	if (comp->parent)
		tree_remove_child(comp->parent, comp);

	/* Free the subtree */
	cleanup_subtree(comp);

	topo->generation++;

	pthread_rwlock_unlock(&topo->lock);

	return 0;
}


struct fmd_component *fmd_topology_find(struct fmd_topology *topo, const char *id)
{
	struct fmd_component *comp;

	if (!topo || !id)
		return NULL;

	pthread_rwlock_rdlock(&topo->lock);
	comp = hash_table_find(&topo->components, id);
	pthread_rwlock_unlock(&topo->lock);

	return comp;
}

/* The component of Id @id if it is of type @type, or NULL */
static struct fmd_component *find_of_type(struct fmd_topology *topo,
					  const char *id,
					  enum fmd_component_type type)
{
	struct fmd_component *comp = fmd_topology_find(topo, id);

	return comp && comp->type == type ? comp : NULL;
}

struct fmd_port *fmd_switch_find_port(const struct fmd_switch *sw, int port_number)
{
	struct fmd_component *child;

	fmd_for_each_child_type(&sw->base, child, FMD_COMPONENT_PORT) {
		if (fmd_to_port(child)->port_number == port_number)
			return fmd_to_port(child);
	}
	return NULL;
}

int fmd_path_append(struct fmd_path *path, uint8_t type, uint16_t id)
{
	int len = fmd_path_len(path);

	if (type == CXLMI_TUNNEL_HOP_NONE)
		return -EINVAL;
	if (len >= CXLMI_TUNNEL_MAX_HOPS)
		return -E2BIG;
	path->hop[len].type = type;
	path->hop[len].id = id;
	return 0;
}

int fmd_path_format(const struct fmd_path *path, char *buf, size_t n)
{
	int len = fmd_path_len(path);
	size_t off = 0;

	if (n)
		buf[0] = '\0';
	for (int i = 0; i < len; i++) {
		const struct fmd_hop *hop = &path->hop[i];
		const char *sep = i ? " > " : "";
		char *at = off < n ? buf + off : NULL;
		size_t room = off < n ? n - off : 0;
		int rc;

		switch (hop->type) {
		case CXLMI_TUNNEL_HOP_PORT:
			rc = snprintf(at, room, "%sPORT %u", sep, hop->id);
			break;
		case CXLMI_TUNNEL_HOP_LD:
			rc = snprintf(at, room, "%sLD %u", sep, hop->id);
			break;
		case CXLMI_TUNNEL_HOP_LD_POOL:
			rc = snprintf(at, room, "%sLD_POOL", sep);
			break;
		case CXLMI_TUNNEL_HOP_PBR_PORT:
			rc = snprintf(at, room, "%sPBR_PORT %u", sep, hop->id);
			break;
		case CXLMI_TUNNEL_HOP_PBR_PID:
			rc = snprintf(at, room, "%sPBR_PID %03Xh", sep, hop->id);
			break;
		default:
			rc = snprintf(at, room, "%sHOP%u %u", sep, hop->type,
				      hop->id);
			break;
		}
		if (rc < 0)
			return rc;
		off += (size_t)rc;
	}
	return (int)off;
}

struct fmd_ld *fmd_device_find_ld(const struct fmd_component *dev, int ld_id)
{
	struct fmd_component *child;

	fmd_for_each_child_type(dev, child, FMD_COMPONENT_LD) {
		if (fmd_to_ld(child)->ld_id == ld_id)
			return fmd_to_ld(child);
	}
	return NULL;
}

struct fmd_head *fmd_mhd_find_head(struct fmd_mhd *mhd, int head_id)
{
	struct fmd_component *child;

	fmd_for_each_child_type(&mhd->base, child, FMD_COMPONENT_HEAD) {
		if (fmd_to_head(child)->head_id == head_id)
			return fmd_to_head(child);
	}
	return NULL;
}

uint64_t fmd_component_serial(const struct fmd_component *c)
{
	switch (c->type) {
	case FMD_COMPONENT_SWITCH:
		return fmd_to_switch(c)->identify.serial_num;
	case FMD_COMPONENT_SLD:
		return fmd_to_sld(c)->identify.serial_num;
	case FMD_COMPONENT_MLD:
		return fmd_to_mld(c)->identify.serial_num;
	case FMD_COMPONENT_MHD:
		return fmd_to_mhd(c)->identify.serial_num;
	default:
		return 0;
	}
}

struct fmd_switch *fmd_topology_find_switch(struct fmd_topology *topo, const char *id)
{
	struct fmd_component *comp =
		find_of_type(topo, id, FMD_COMPONENT_SWITCH);

	return comp ? fmd_to_switch(comp) : NULL;
}

struct fmd_port *fmd_topology_find_port(struct fmd_topology *topo,
					const char *switch_id, uint8_t port_num)
{
	struct fmd_switch *sw;
	struct fmd_port *port;
	char port_id[FMD_MAX_ID_LEN];

	sw = fmd_topology_find_switch(topo, switch_id);
	if (!sw)
		return NULL;

	/* Try direct ID lookup first */
	snprintf(port_id, sizeof(port_id), "%s_dsp%u", switch_id, port_num);
	struct fmd_component *comp =
		find_of_type(topo, port_id, FMD_COMPONENT_PORT);
	if (comp)
		return fmd_to_port(comp);

	/* Fall back to iterating children */
	pthread_rwlock_rdlock(&topo->lock);
	port = fmd_switch_find_port(sw, port_num);
	pthread_rwlock_unlock(&topo->lock);

	return port;
}

struct fmd_sld *fmd_topology_find_sld(struct fmd_topology *topo, const char *id)
{
	struct fmd_component *comp = find_of_type(topo, id, FMD_COMPONENT_SLD);

	return comp ? fmd_to_sld(comp) : NULL;
}

struct fmd_mld *fmd_topology_find_mld(struct fmd_topology *topo, const char *id)
{
	struct fmd_component *comp = find_of_type(topo, id, FMD_COMPONENT_MLD);

	return comp ? fmd_to_mld(comp) : NULL;
}

struct fmd_ld *fmd_topology_find_ld(struct fmd_topology *topo,
				    const char *device_id, uint8_t ld_id)
{
	struct fmd_component *parent;
	struct fmd_ld *ld;
	char id[FMD_MAX_ID_LEN];

	/* Try direct ID lookup first */
	snprintf(id, sizeof(id), "%s_ld%u", device_id, ld_id);
	struct fmd_component *comp = find_of_type(topo, id, FMD_COMPONENT_LD);
	if (comp)
		return fmd_to_ld(comp);

	/* Find the parent device (MLD or MHD) */
	parent = fmd_topology_find(topo, device_id);
	if (!parent)
		return NULL;

	if (parent->type != FMD_COMPONENT_MLD &&
	    parent->type != FMD_COMPONENT_MHD)
		return NULL;

	/* Fall back to iterating children */
	pthread_rwlock_rdlock(&topo->lock);
	ld = fmd_device_find_ld(parent, ld_id);
	pthread_rwlock_unlock(&topo->lock);

	return ld;
}

struct fmd_mem_domain *fmd_topology_find_domain(struct fmd_topology *topo, const char *id)
{
	struct fmd_component *comp =
		find_of_type(topo, id, FMD_COMPONENT_DOMAIN);

	return comp ? fmd_to_domain(comp) : NULL;
}

struct fmd_mem_chunk *fmd_topology_find_chunk(struct fmd_topology *topo, const char *id)
{
	struct fmd_component *comp =
		find_of_type(topo, id, FMD_COMPONENT_CHUNK);

	return comp ? fmd_to_chunk(comp) : NULL;
}


int fmd_component_count_children(struct fmd_component *comp, enum fmd_component_type type)
{
	struct fmd_component *child;
	int count = 0;

	if (!comp)
		return 0;

	fmd_for_each_child(comp, child) {
		if (child->type == type)
			count++;
	}

	return count;
}


/*
 * Initialize base component fields
 * Returns 0 on success, -1 if ID is too long
 */
static int component_init(struct fmd_component *comp, const char *id,
			  enum fmd_component_type type)
{
	if (strlen(id) >= FMD_MAX_ID_LEN)
		return -1;

	memset(comp, 0, sizeof(*comp));
	snprintf(comp->id, sizeof(comp->id), "%s", id);
	comp->type = type;
	return 0;
}

/*
 * A zeroed component of @size bytes, of type @type and Id @id: NULL if
 * there is no memory, or the Id is too long. Every component type has its
 * struct fmd_component base first, as fmd_component_free() relies on.
 */
static void *component_alloc(size_t size, const char *id,
			     enum fmd_component_type type)
{
	struct fmd_component *comp = calloc(1, size);

	if (!comp)
		return NULL;
	if (component_init(comp, id, type) < 0) {
		free(comp);
		return NULL;
	}
	return comp;
}

struct fmd_fabric *fmd_fabric_create(const char *id)
{
	return component_alloc(sizeof(struct fmd_fabric), id,
			       FMD_COMPONENT_ROOT);
}

struct fmd_switch *fmd_switch_create(const char *id)
{
	return component_alloc(sizeof(struct fmd_switch), id,
			       FMD_COMPONENT_SWITCH);
}

struct fmd_port *fmd_port_create(const char *id, uint8_t port_number)
{
	struct fmd_port *port;

	port = component_alloc(sizeof(*port), id, FMD_COMPONENT_PORT);
	if (!port)
		return NULL;
	port->port_number = port_number;
	port->state = FMD_PORT_DSP;

	return port;
}

struct fmd_sld *fmd_sld_create(const char *id)
{
	return component_alloc(sizeof(struct fmd_sld), id, FMD_COMPONENT_SLD);
}

struct fmd_mld *fmd_mld_create(const char *id)
{
	struct fmd_mld *mld;

	mld = component_alloc(sizeof(*mld), id, FMD_COMPONENT_MLD);
	if (!mld)
		return NULL;
	mld->switch_port = -1;  /* Direct-attached by default */

	return mld;
}

struct fmd_ld *fmd_ld_create(const char *id, uint8_t ld_id)
{
	struct fmd_ld *ld;

	ld = component_alloc(sizeof(*ld), id, FMD_COMPONENT_LD);
	if (!ld)
		return NULL;
	ld->ld_id = ld_id;
	ld->binding_point_id = 0xFF;  /* Unbound by default */
	ld->visible_ld_id = ld_id;    /* Default: visible ID equals internal ID */

	return ld;
}

struct fmd_mem_domain *fmd_domain_create(const char *id)
{
	return component_alloc(sizeof(struct fmd_mem_domain), id,
			       FMD_COMPONENT_DOMAIN);
}

struct fmd_mem_chunk *fmd_chunk_create(const char *id)
{
	struct fmd_mem_chunk *chunk;

	chunk = component_alloc(sizeof(*chunk), id, FMD_COMPONENT_CHUNK);
	if (!chunk)
		return NULL;

	/* address_range_type empty: not known (fmd_chunk_range_type()) */
	chunk->backing_ld = -1;		/* not LD 0 */

	return chunk;
}

/*
 * The Id of a new chunk of @domain: {domain}_chunk{boot}-{N}, {boot} this
 * run's boot id (struct fmd_topology) and N from the domain's own counter,
 * which only goes up, so that an Id a chunk had is not given to another
 * while the daemon runs, nor after a restart (cxl-fmd's choice: Ids are
 * not kept over a restart, and an old one names nothing). An Id some
 * component has already is skipped.
 * Takes the topology read lock: not to be called with it held.
 */
static void generate_chunk_id(struct fmd_topology *topo, struct fmd_mem_domain *domain,
			      char *buf, size_t len)
{
	do
		snprintf(buf, len, "%s_chunk%s-%u", domain->base.id, topo->boot_id,
			 domain->next_chunk++);
	while (fmd_topology_find(topo, buf));
}

/*
 * Whether [a, a + as) and [b, b + bs) overlap, both sizes > 0: written
 * without the sums, which need not fit in 64 bits.
 */
static bool ranges_overlap(uint64_t a, uint64_t as, uint64_t b, uint64_t bs)
{
	return a < b ? b - a < as : a - b < bs;
}

/*
 * Check if [offset, offset + size) overlaps an existing chunk.
 */
static bool chunk_overlaps(struct fmd_mem_domain *domain, uint64_t offset, uint64_t size)
{
	struct fmd_component *child;

	fmd_for_each_child_type(&domain->base, child, FMD_COMPONENT_CHUNK) {
		struct fmd_mem_chunk *c = fmd_to_chunk(child);

		if (c->size && ranges_overlap(offset, size, c->base_address, c->size))
			return true;
	}

	return false;
}

/*
 * The lowest offset at which @size bytes lie within the domain and overlap
 * no chunk (first fit), or FMD_CHUNK_OFFSET_AUTO if there is none. The
 * chunks are in no order: a candidate overlapping one moves past its end,
 * and the walk starts again until no chunk is in the way. Each move goes
 * up, so it ends.
 */
static uint64_t find_free_offset(struct fmd_mem_domain *domain, uint64_t size)
{
	struct fmd_component *child;
	uint64_t offset = 0;
	bool moved;

	if (size > domain->capacity)
		return FMD_CHUNK_OFFSET_AUTO;

	do {
		moved = false;
		fmd_for_each_child_type(&domain->base, child, FMD_COMPONENT_CHUNK) {
			struct fmd_mem_chunk *c = fmd_to_chunk(child);

			if (!c->size || !ranges_overlap(offset, size, c->base_address, c->size))
				continue;
			if (__builtin_add_overflow(c->base_address, c->size, &offset))
				return FMD_CHUNK_OFFSET_AUTO;
			moved = true;
		}
		if (offset > domain->capacity - size)
			return FMD_CHUNK_OFFSET_AUTO;
	} while (moved);

	return offset;
}

static struct fmd_mem_chunk *chunk_create_in_domain(
	struct fmd_topology *topo,
	struct fmd_mem_domain *domain,
	const char *id,
	uint64_t size,
	uint64_t offset,
	const char *address_range_type,
	int backing_ld)
{
	struct fmd_mem_chunk *chunk;
	char chunk_id[FMD_MAX_ID_LEN];

	if (!topo || !domain || size == 0)
		return NULL;

	/* Check capacity */
	if (size > domain->remaining)
		return NULL;

	/* Auto-assign offset if not specified */
	if (offset == FMD_CHUNK_OFFSET_AUTO) {
		offset = find_free_offset(domain, size);
		if (offset == FMD_CHUNK_OFFSET_AUTO)
			return NULL;
	}

	/* Within the domain */
	if (offset > domain->capacity || size > domain->capacity - offset)
		return NULL;

	/* Check for overlap with existing chunks */
	if (chunk_overlaps(domain, offset, size))
		return NULL;

	/* Generate chunk ID, unless it has one */
	if (id)
		snprintf(chunk_id, sizeof(chunk_id), "%s", id);
	else
		generate_chunk_id(topo, domain, chunk_id, sizeof(chunk_id));

	/* Create the chunk */
	chunk = fmd_chunk_create(chunk_id);
	if (!chunk)
		return NULL;

	/* Set properties */
	chunk->base_address = offset;
	chunk->size = size;

	if (address_range_type) {
		strncpy(chunk->address_range_type, address_range_type,
			sizeof(chunk->address_range_type) - 1);
	}

	chunk->backing_ld = backing_ld;

	/* Add to topology */
	if (fmd_topology_add(topo, &chunk->base, &domain->base) < 0)
		return NULL;	/* freed */

	/* Update domain remaining capacity */
	domain->remaining -= size;

	return chunk;
}

struct fmd_mem_chunk *fmd_chunk_create_in_domain(
	struct fmd_topology *topo,
	struct fmd_mem_domain *domain,
	uint64_t size,
	uint64_t offset,
	const char *address_range_type,
	int backing_ld)
{
	return chunk_create_in_domain(topo, domain, NULL, size, offset,
				      address_range_type, backing_ld);
}

struct fmd_mem_chunk *fmd_chunk_create_in_domain_id(
	struct fmd_topology *topo,
	struct fmd_mem_domain *domain,
	const char *id,
	uint64_t size,
	uint64_t offset,
	const char *address_range_type,
	int backing_ld)
{
	if (!id || !*id || fmd_topology_find(topo, id))
		return NULL;
	return chunk_create_in_domain(topo, domain, id, size, offset,
				      address_range_type, backing_ld);
}

int fmd_chunk_remove(struct fmd_topology *topo, struct fmd_mem_chunk *chunk)
{
	struct fmd_mem_domain *domain;

	if (!topo || !chunk)
		return -1;

	/* Get parent domain to update remaining capacity */
	if (chunk->base.parent && chunk->base.parent->type == FMD_COMPONENT_DOMAIN) {
		domain = fmd_to_domain(chunk->base.parent);
		domain->remaining += chunk->size;
	}

	/* Remove from topology (this also frees the chunk) */
	return fmd_topology_remove(topo, &chunk->base);
}

struct fmd_host *fmd_host_create(const char *id)
{
	struct fmd_host *host;

	host = component_alloc(sizeof(*host), id, FMD_COMPONENT_HOST);
	if (!host)
		return NULL;
	host->direct_attached = true;  /* Default to direct-attached */

	return host;
}

struct fmd_mhd *fmd_mhd_create(const char *id)
{
	return component_alloc(sizeof(struct fmd_mhd), id, FMD_COMPONENT_MHD);
}

struct fmd_head *fmd_head_create(const char *id, uint8_t head_id)
{
	struct fmd_head *head;

	head = component_alloc(sizeof(*head), id, FMD_COMPONENT_HEAD);
	if (!head)
		return NULL;
	head->head_id = head_id;
	head->state = FMD_HEAD_DISABLED;

	return head;
}

struct fmd_dc_region *fmd_dc_region_create(const char *id, uint8_t region_id,
					   uint16_t host_id)
{
	struct fmd_dc_region *region;

	region = component_alloc(sizeof(*region), id, FMD_COMPONENT_DC_REGION);
	if (!region)
		return NULL;
	region->region_id = region_id;
	region->host_id = host_id;

	return region;
}

struct fmd_dc_extent *fmd_dc_extent_create(const char *id)
{
	return component_alloc(sizeof(struct fmd_dc_extent), id,
			       FMD_COMPONENT_DC_EXTENT);
}

struct fmd_host *fmd_topology_find_host(struct fmd_topology *topo, const char *id)
{
	struct fmd_component *comp = find_of_type(topo, id, FMD_COMPONENT_HOST);

	return comp ? fmd_to_host(comp) : NULL;
}

struct fmd_mhd *fmd_topology_find_mhd(struct fmd_topology *topo, const char *id)
{
	struct fmd_component *comp = find_of_type(topo, id, FMD_COMPONENT_MHD);

	return comp ? fmd_to_mhd(comp) : NULL;
}

struct fmd_head *fmd_topology_find_head(struct fmd_topology *topo,
					const char *mhd_id, uint8_t head_id)
{
	struct fmd_mhd *mhd;
	struct fmd_head *head;
	char id[FMD_MAX_ID_LEN];

	mhd = fmd_topology_find_mhd(topo, mhd_id);
	if (!mhd)
		return NULL;

	/* Try direct ID lookup first */
	snprintf(id, sizeof(id), "%s_head%u", mhd_id, head_id);
	struct fmd_component *comp = find_of_type(topo, id, FMD_COMPONENT_HEAD);
	if (comp)
		return fmd_to_head(comp);

	/* Fall back to iterating children */
	pthread_rwlock_rdlock(&topo->lock);
	head = fmd_mhd_find_head(mhd, head_id);
	pthread_rwlock_unlock(&topo->lock);

	return head;
}


void fmd_component_free(struct fmd_component *comp)
{
	if (!comp)
		return;

	/* Devices own their DCD capability block */
	switch (comp->type) {
	case FMD_COMPONENT_SLD:
		fmd_dcd_info_free(fmd_to_sld(comp)->dcd);
		break;
	case FMD_COMPONENT_MLD:
		fmd_dcd_info_free(fmd_to_mld(comp)->dcd);
		break;
	case FMD_COMPONENT_MHD:
		fmd_dcd_info_free(fmd_to_mhd(comp)->dcd);
		break;
	case FMD_COMPONENT_SWITCH:
		/* what was read of a PBR switch: fmd_pbr_switch_read() */
		free(fmd_to_switch(comp)->pbr.targets);
		free(fmd_to_switch(comp)->pbr.tables);
		/* and what fmd_pbr_assign_pids() kept of its targets */
		free(fmd_to_switch(comp)->pbr.pid_tries);
		/* and the entries of its DRTs that fmd_pbr_sync() kept */
		free(fmd_to_switch(comp)->pbr.drt_kept);
		free(fmd_to_switch(comp)->pbr.drt_wrote);
		free(fmd_to_switch(comp)->pbr.rgt_had);
		break;
	default:
		break;
	}

	fmd_log_free(comp);

	/* All component types are allocated with calloc, so free works */
	free(comp);
}

/*
 * Resolve vPPB bindings for a switch.
 *
 * After all devices are discovered/parsed, this function resolves the
 * port and LD pointer references for each vPPB based on binding status.
 * Used by both hardware discovery and mock topology loading.
 */
void fmd_switch_resolve_vppb_bindings(struct fmd_topology *topo, struct fmd_switch *sw)
{
	int v;
	int p;

	if (!topo || !sw)
		return;

	for (v = 0; v < sw->num_vcs; v++) {
		struct fmd_vcs *vcs = &sw->vcs[v];

		for (p = 0; p < vcs->num_vppbs; p++) {
			struct fmd_vppb *vppb = &vcs->vppbs[p];

			/* nothing is left pointing at what it was bound to */
			vppb->port = NULL;
			vppb->ld = NULL;

			/* Resolve port reference */
			if (fmd_vppb_port_bound(vppb->binding_status)) {
				vppb->port = fmd_topology_find_port(topo,
								   sw->base.id,
								   vppb->bound_port_id);
			}

			/* Resolve LD reference for BoundLD */
			if (vppb->binding_status == FMD_VPPB_BOUND_LD && vppb->port) {
				struct fmd_component *mld =
					fmd_first_child_type(&vppb->port->base,
							     FMD_COMPONENT_MLD);

				if (mld)
					vppb->ld = fmd_device_find_ld(mld, vppb->bound_ld_id);
			}
		}
	}
}


/*
 * Add @comp under @parent for a device's memory resources; on an error,
 * logged, @comp is freed (by fmd_topology_add()) and the error returned.
 */
static int add_resource(struct fmd_ctx *ctx, struct fmd_component *comp,
			struct fmd_component *parent)
{
	char id[FMD_MAX_ID_LEN];
	int rc;

	snprintf(id, sizeof(id), "%s", comp->id);
	rc = fmd_topology_add(&ctx->topology, comp, parent);
	if (rc)
		fmd_err(ctx, "%s: %s not added: %s", parent->id, id,
			rc == -EEXIST ? "a component has that ID" : "error");
	return rc;
}

/*
 * The AddressRangeType of the memory of a device or LD that answered
 * Identify Memory Device @id and Get Partition Info @part: "Volatile" if
 * all of it is volatile, "PMEM" if all of it is persistent, NULL if it has
 * both or nothing is known (cxl-fmd's rule). It is the active partition:
 * Active Volatile Capacity is "the sum of the device's Volatile Only
 * capacity and the capacity that is partitioned for volatile use", Active
 * Persistent Capacity the same of persistent (CXL r4.0 Table 8-310). Both
 * are 0 when Get Partition Info was not answered; of a device with no
 * partitionable capacity ("Partition Alignment as zero", Section
 * 8.2.10.9.2.2) the Volatile Only and Persistent Only capacities of
 * Identify Memory Device (Table 8-309) are the same thing, and are used.
 */
const char *fmd_range_type(const struct cxlmi_cmd_memdev_identify_rsp *id,
			   const struct cxlmi_cmd_memdev_get_partition_info_rsp *part)
{
	uint64_t vol = part->active_vmem, pers = part->active_pmem;

	if (!vol && !pers && !id->partition_align) {
		vol = id->volatile_capacity;
		pers = id->persistent_capacity;
	}
	if (vol && !pers)
		return "Volatile";
	if (pers && !vol)
		return "PMEM";
	return NULL;
}

/*
 * Whether a chunk of @type, "Volatile" or "PMEM", can be of the memory of
 * a device or LD: some of it is of that type now, as fmd_range_type()
 * reads the active partition or Identify Memory Device, or it has
 * partitionable capacity (Total Capacity less Volatile Only and
 * Persistent Only, with a Partition Alignment) that could be (cxl-fmd's
 * rule).
 */
bool fmd_range_type_possible(const struct cxlmi_cmd_memdev_identify_rsp *id,
			     const struct cxlmi_cmd_memdev_get_partition_info_rsp *part,
			     const char *type)
{
	bool vol = !strcmp(type, "Volatile");
	uint64_t now = vol ? part->active_vmem : part->active_pmem;
	uint64_t only = vol ? id->volatile_capacity : id->persistent_capacity;

	if (now || only)
		return true;
	return fmd_partitionable(id);
}

/*
 * Whether a device or LD that answered Identify Memory Device @id has
 * partitionable capacity. Of its Partition Alignment CXL r4.0 Table 8-309
 * says "Partitionable capacity is equal to Total Capacity – Volatile Only
 * Capacity – Persistent Only Capacity. If 0, the device does not support
 * partitioning the capacity into both volatile capacity and persistent
 * capacity", and Set Partition Info (4101h) "shall fail with an
 * Unsupported error if there is no partitionable capacity (i.e., Identify
 * Memory Device reports Partition Alignment as zero)" (Section
 * 8.2.10.9.2.2). Both are checked.
 */
bool fmd_partitionable(const struct cxlmi_cmd_memdev_identify_rsp *id)
{
	return id->partition_align &&
	       id->total_capacity > id->volatile_capacity + id->persistent_capacity;
}

/* The AddressRangeType of @chunk as served: what it was made with, or null */
json_t *fmd_chunk_range_type(const struct fmd_mem_chunk *chunk)
{
	return chunk->address_range_type[0] ?
	       json_string(chunk->address_range_type) : json_null();
}

/* @chunk is of a device or LD of type fmd_range_type() */
static void set_range_type(struct fmd_mem_chunk *chunk,
			   const struct cxlmi_cmd_memdev_identify_rsp *id,
			   const struct cxlmi_cmd_memdev_get_partition_info_rsp *part)
{
	const char *type = fmd_range_type(id, part);

	snprintf(chunk->address_range_type, sizeof(chunk->address_range_type),
		 "%s", type ? type : "");
}

/*
 * Memory Resource Creation
 *
 * These functions create memory domain and chunk resources for devices.
 * Used by both hardware discovery and mock topology loading.
 */

/*
 * The domain of memory device @dev, of @capacity bytes with all of it
 * remaining, in *@domain, added under @dev. Returns 0, -ENOMEM if there is
 * no memory for it, or add_resource()'s error.
 */
static int add_domain(struct fmd_ctx *ctx, struct fmd_component *dev,
		      uint64_t capacity, struct fmd_mem_domain **domain)
{
	char id[128];

	(void)snprintf(id, sizeof(id), "%.50s_domain0", dev->id);
	*domain = fmd_domain_create(id);
	if (!*domain)
		return -ENOMEM;

	(*domain)->capacity = capacity;
	(*domain)->remaining = capacity;

	return add_resource(ctx, &(*domain)->base, dev);
}

int fmd_create_sld_memory_resources(struct fmd_ctx *ctx, struct fmd_sld *sld)
{
	struct fmd_mem_domain *domain;
	struct fmd_mem_chunk *chunk;
	char id[128];
	int rc;

	if (sld->memory_size == 0)
		return 0;

	/* Create domain */
	rc = add_domain(ctx, &sld->base, sld->memory_size, &domain);
	if (rc)
		return rc;

	/* Create chunk for existing allocation */
	(void)snprintf(id, sizeof(id), "%.50s_chunk0", sld->base.id);
	chunk = fmd_chunk_create(id);
	if (!chunk)
		return -ENOMEM;

	chunk->base_address = 0;
	chunk->size = sld->memory_size;

	set_range_type(chunk, &sld->memdev, &sld->partition);

	rc = add_resource(ctx, &chunk->base, &domain->base);
	if (rc)
		return rc;
	domain->remaining -= chunk->size;

	fmd_dbg(ctx, "%s: created domain and chunk (%" PRIu64 " MB)",
		sld->base.id, (uint64_t)(sld->memory_size / (1024ULL * 1024)));

	return 0;
}

/*
 * A chunk of Id @id for LD @ld: @size bytes at @offset of its device's
 * domain, of the memory type the LD reports. NULL if there is no memory
 * for it, or the Id is too long.
 */
static struct fmd_mem_chunk *ld_chunk_create(const char *id,
					     const struct fmd_ld *ld,
					     uint64_t offset, uint64_t size)
{
	struct fmd_mem_chunk *chunk = fmd_chunk_create(id);

	if (!chunk)
		return NULL;
	chunk->base_address = offset;
	chunk->size = size;
	set_range_type(chunk, &ld->memdev, &ld->partition);
	chunk->backing_ld = ld->ld_id;
	return chunk;
}

/*
 * The capacity of the domain of an MLD or Multi-Headed device @dev, and
 * what its LDs have allocated of it. The capacity is the device's Memory
 * Size (Get LD Info, struct fmd_mld and fmd_mhd), or if it is not known
 * the sum of the allocations, which is no more than what the device has
 * (cxl-fmd's choice). Allocations larger than the Memory Size, which the
 * device should not report, are taken to be what it has: the domain is
 * then as large as they are, with nothing left (cxl-fmd's choice).
 * @floor is the least capacity of a device of no known Memory Size: the
 * domain's, once it has one, so that what the LDs give back stays in it.
 * Returns 0, or -EOVERFLOW if the allocations do not add up in 64 bits.
 */
static int ld_pool_sizes(struct fmd_ctx *ctx, struct fmd_component *dev,
			 uint64_t floor, uint64_t *capacity, uint64_t *allocated)
{
	struct fmd_component *child;
	uint64_t pool;
	bool valid;

	*allocated = 0;
	fmd_for_each_child_type(dev, child, FMD_COMPONENT_LD) {
		if (__builtin_add_overflow(*allocated, fmd_to_ld(child)->memory_size,
					   allocated)) {
			fmd_warn(ctx, "%s: LD allocations add up to more than "
				 "64 bits", dev->id);
			return -EOVERFLOW;
		}
	}

	pool = fmd_ld_pool_field(dev, pool_capacity);
	valid = fmd_ld_pool_field(dev, pool_capacity_valid);
	*capacity = valid ? pool : *allocated > floor ? *allocated : floor;
	if (*allocated > *capacity) {
		fmd_warn(ctx, "%s: LDs have %" PRIu64 " MiB allocated, more than "
			 "the Memory Size of %" PRIu64 " MiB: the domain is taken "
			 "to be what they have", dev->id, *allocated >> 20,
			 *capacity >> 20);
		*capacity = *allocated;
	}
	return 0;
}

/*
 * The domain of an MLD or Multi-Headed device @dev, whose capacity is
 * ld_pool_sizes()', and a chunk for each LD that has memory allocated, of
 * that allocation: a domain of which nothing is allocated has none.
 */
static int create_ld_memory_resources(struct fmd_ctx *ctx, struct fmd_component *dev)
{
	struct fmd_mem_domain *domain;
	struct fmd_component *child;
	uint64_t capacity, allocated, base_addr = 0;
	char id[128];
	int rc, nchunks = 0;

	if (ld_pool_sizes(ctx, dev, 0, &capacity, &allocated))
		return 0;		/* no domain: nothing can be told of it */
	if (capacity == 0)
		return 0;

	/* Create domain (MLD or MHD = MemoryDomain per OCP model) */
	rc = add_domain(ctx, dev, capacity, &domain);
	if (rc)
		return rc;

	/* a chunk per LD with an allocation (each LD = MemoryChunk per OCP model) */
	fmd_for_each_child_type(dev, child, FMD_COMPONENT_LD) {
		struct fmd_ld *ld = fmd_to_ld(child);
		struct fmd_mem_chunk *chunk;

		if (!ld->memory_size)
			continue;

		(void)snprintf(id, sizeof(id), "%.50s_ld%u_chunk", dev->id, ld->ld_id);
		chunk = ld_chunk_create(id, ld, base_addr, ld->memory_size);
		if (!chunk)
			return -ENOMEM;

		rc = add_resource(ctx, &chunk->base, &domain->base);
		if (rc)
			return rc;
		domain->remaining -= chunk->size;	/* allocated <= capacity */
		nchunks++;

		base_addr += ld->memory_size;
	}

	fmd_dbg(ctx, "%s: created domain of %" PRIu64 " MB and %d chunks (%" PRIu64
		" MB)", dev->id, capacity >> 20, nchunks, allocated >> 20);

	return 0;
}

int fmd_create_mld_memory_resources(struct fmd_ctx *ctx, struct fmd_mld *mld)
{
	return create_ld_memory_resources(ctx, &mld->base);
}

int fmd_create_mhd_memory_resources(struct fmd_ctx *ctx, struct fmd_mhd *mhd)
{
	return create_ld_memory_resources(ctx, &mhd->base);
}

/* the lowest free range of @domain, [*off, *off + *len); false if none */
static bool first_free_range(struct fmd_mem_domain *domain, uint64_t *off,
			     uint64_t *len)
{
	struct fmd_component *child;
	uint64_t end;

	*off = find_free_offset(domain, 1);
	if (*off == FMD_CHUNK_OFFSET_AUTO)
		return false;
	end = domain->capacity;
	fmd_for_each_child_type(&domain->base, child, FMD_COMPONENT_CHUNK) {
		struct fmd_mem_chunk *c = fmd_to_chunk(child);

		if (c->size && c->base_address > *off && c->base_address < end)
			end = c->base_address;
	}
	*len = end - *off;
	return true;
}

/* a chunk of @size bytes at @offset of @domain, for @ld of @dev */
static int sync_add_chunk(struct fmd_ctx *ctx, struct fmd_component *dev,
			  struct fmd_mem_domain *domain, const struct fmd_ld *ld,
			  uint64_t offset, uint64_t size)
{
	struct fmd_mem_chunk *chunk;
	char id[FMD_MAX_ID_LEN];

	(void)snprintf(id, sizeof(id), "%.50s_ld%u_chunk", dev->id, ld->ld_id);
	if (fmd_topology_find(&ctx->topology, id))
		generate_chunk_id(&ctx->topology, domain, id, sizeof(id));
	chunk = ld_chunk_create(id, ld, offset, size);
	if (!chunk)
		return -ENOMEM;
	return add_resource(ctx, &chunk->base, &domain->base);
}

/*
 * What the chunks of @domain that @ld backs add up to, in *@size: false if
 * that does not fit in 64 bits, *@size being the sum modulo 2^64
 */
static bool ld_chunks_size(struct fmd_mem_domain *domain,
			   const struct fmd_ld *ld, uint64_t *size)
{
	struct fmd_component *child;
	bool fits = true;

	*size = 0;
	fmd_for_each_child_type(&domain->base, child, FMD_COMPONENT_CHUNK) {
		struct fmd_mem_chunk *c = fmd_to_chunk(child);

		if (c->backing_ld == ld->ld_id &&
		    __builtin_add_overflow(*size, c->size, size))
			fits = false;
	}
	return fits;
}

/*
 * The chunks of @ld add up to its allocation: see fmd_ld_domain_sync().
 * The chunks a domain has are newest first (tree_add_child()).
 */
static int sync_ld_chunks(struct fmd_ctx *ctx, struct fmd_component *dev,
			  struct fmd_mem_domain *domain, const struct fmd_ld *ld)
{
	struct fmd_component *child, *next;
	uint64_t have, off, len;
	int rc;

	if (!ld_chunks_size(domain, ld, &have))
		return -EOVERFLOW;

	if (have > ld->memory_size) {
		uint64_t lose = have - ld->memory_size;

		fmd_info(ctx, "%s: LD %u has %" PRIu64 " MB less than its chunks: "
			 "taken off them", dev->id, ld->ld_id, lose >> 20);
		for (child = domain->base.first_child; child && lose; child = next) {
			struct fmd_mem_chunk *c;

			next = child->next_sibling;
			if (child->type != FMD_COMPONENT_CHUNK)
				continue;
			c = fmd_to_chunk(child);
			if (c->backing_ld != ld->ld_id)
				continue;
			if (c->size > lose) {
				fmd_topology_wrlock(&ctx->topology);
				c->size -= lose;
				fmd_topology_wrunlock(&ctx->topology);
				lose = 0;
			} else {
				lose -= c->size;
				fmd_info(ctx, "%s: chunk %s goes", dev->id, c->base.id);
				fmd_topology_remove(&ctx->topology, &c->base);
			}
		}
		return 0;
	}

	if (have < ld->memory_size) {
		uint64_t gain = ld->memory_size - have;

		fmd_info(ctx, "%s: LD %u has %" PRIu64 " MB more than its chunks: "
			 "a chunk of it", dev->id, ld->ld_id, gain >> 20);
		off = find_free_offset(domain, gain);
		if (off != FMD_CHUNK_OFFSET_AUTO)
			return sync_add_chunk(ctx, dev, domain, ld, off, gain);
		/* in pieces, as no free range is that large */
		while (gain && first_free_range(domain, &off, &len)) {
			if (len > gain)
				len = gain;
			rc = sync_add_chunk(ctx, dev, domain, ld, off, len);
			if (rc)
				return rc;
			gain -= len;
		}
		if (gain) {
			fmd_warn(ctx, "%s: no room in the domain for %" PRIu64
				 " MB of LD %u", dev->id, gain >> 20, ld->ld_id);
			return -ENOSPC;
		}
	}
	return 0;
}

int fmd_ld_domain_sync(struct fmd_ctx *ctx, struct fmd_component *dev)
{
	struct fmd_mem_domain *domain = NULL;
	struct fmd_component *child;
	uint64_t capacity, allocated;
	int rc, err = 0;

	if (!ctx || !dev || (dev->type != FMD_COMPONENT_MLD &&
			     dev->type != FMD_COMPONENT_MHD))
		return -EINVAL;

	fmd_for_each_child_type(dev, child, FMD_COMPONENT_DOMAIN) {
		domain = fmd_to_domain(child);
		break;
	}
	if (!domain)
		return create_ld_memory_resources(ctx, dev);

	rc = ld_pool_sizes(ctx, dev, domain->capacity, &capacity, &allocated);
	if (rc)
		return rc;
	if (capacity != domain->capacity)
		fmd_info(ctx, "%s: domain of %" PRIu64 " MB, not %" PRIu64 " MB",
			 dev->id, capacity >> 20, domain->capacity >> 20);
	fmd_topology_wrlock(&ctx->topology);
	domain->capacity = capacity;
	fmd_topology_wrunlock(&ctx->topology);

	/* what LDs lost first, so that what others gained has the room */
	for (int pass = 0; pass < 2; pass++) {
		fmd_for_each_child_type(dev, child, FMD_COMPONENT_LD) {
			struct fmd_ld *ld = fmd_to_ld(child);
			uint64_t have;

			/* past 64 bits: sync_ld_chunks() says so */
			(void)ld_chunks_size(domain, ld, &have);
			if ((pass == 0) != (have > ld->memory_size))
				continue;
			rc = sync_ld_chunks(ctx, dev, domain, ld);
			if (rc && !err)
				err = rc;
		}
	}

	fmd_topology_wrlock(&ctx->topology);
	domain->remaining = capacity - allocated;	/* allocated <= capacity */
	fmd_topology_wrunlock(&ctx->topology);
	return err;
}

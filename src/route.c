/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * CXL Fabric Manager Daemon - the routes of a PBR fabric
 *
 * Which port each PBR switch sends a message out by its Destination PID
 * (fmd_route_compute()), and whether a set of such routes is safe to route
 * a fabric by (fmd_route_check()). Both work on what the topology holds
 * and nothing else: no command is sent, and nothing of the topology is
 * changed.
 *
 * "A message received or converted to PBR format at a PBR switch ingress
 * port is routed to one of the switch's egress ports, as determined by the
 * ingress port's DPID Routing Table (DRT)", which "has 4096 entries and is
 * indexed by a DPID" (CXL r4.0 Section 7.7.6.3). What goes into the tables
 * is for the FM to say, under one rule: "When messages are forwarded
 * through PBR switches from one Fabric Port to another, a dependency is
 * created - acceptance of arriving messages into one PBR Fabric Port is
 * conditional upon the ability to transmit messages out of another PBR
 * Fabric Port. [...] in topologies that contain loops, dependencies can
 * form a closed loop, thereby resulting in a deadlock. The routing table
 * programming in the PBR switches, performed by the FM, must take potential
 * deadlock into account. The dependencies must not be allowed to form a
 * closed loop." (Section 7.7.5.1)
 *
 * The routes made here follow a spanning tree of the switches: "Some
 * topologies, such as PCIe tree or fat tree, are inherently free of loops.
 * Thus, the resulting Fabric Port-forwarding dependencies are inherently
 * non-circular" (same section). Each is one port, for a table entry that
 * holds "a single physical port number" (Section 7.7.6.3), and a link that
 * is not of the tree carries nothing but what is for the Fabric Port at
 * its end: but for the links between two switches that the tree has one
 * of. A switch that uses its Routing Group Tables (fmd_pbr_rgt_usable())
 * sends what the tree has it send over that one out a Routing Group of
 * all of them, that one first: "DRT entries that contain an RGT index are
 * required when multiple egress ports need to be specified for use with
 * dynamic routing" (same section).
 *
 * Why no closed loop comes of it. Take a link in one direction as a
 * channel. A dependency goes from the channel a message comes in by to the
 * one the switch sends it out by; a channel a message arrives by, to be
 * taken by the switch or to leave the fabric at an edge port, depends on
 * nothing for it.
 *
 *  - A message to the PID of a switch, of an edge port or of the FM goes
 *    along the one path the tree has from where it is to where it is taken,
 *    so it never leaves a switch by the link it came in by.
 *  - A message to a PID of Fabric Ports of a switch T goes along the tree
 *    to a switch N at the far end of one of those ports, and N sends it
 *    over that link, by which it arrives. Each switch on the way sends it
 *    toward the N nearest to it that it may go to (fport_route()), and one
 *    step toward the nearest cannot be a step back: were it, the switch
 *    before would have been nearer to that N than to its own.
 *
 * So but for the last step of the second kind, which depends on nothing,
 * every dependency is between two channels of the tree that follow each
 * other on a path with no step back, and a chain of those is such a path
 * itself. A tree has no closed one.
 *
 * A Routing Group is of the links between a switch and the one the tree
 * has next on the way, in the same direction: take them as one channel,
 * and the dependencies are those of the tree again. A message to a PID of
 * Fabric Ports is never sent out one: it has to come in by a port that has
 * the PID.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "cxl-fmd.h"

#define NPIDS (FMD_PID_MASK + 1)

/* One end of an Inter-Switch Link, as the switch it is a port of has it */
struct isl {
	uint8_t port;
	int peer;		/* the switch at the far end */
	uint8_t peer_port;
};

struct node {
	struct fmd_switch *sw;
	uint16_t pid;
	struct isl *isl;	/* by port number */
	int nisl;
	bool rgt;		/* it uses its RGTs: fmd_pbr_rgt_usable() */
	int16_t isl_of[256];	/* by port number: its place in isl, or -1 */
	/* the tree: root is -1 for a switch that is in none */
	int root;
	int parent;		/* -1 for a root */
	uint8_t port;		/* to the parent */
	uint8_t parent_port;	/* of the parent, to this one */
	unsigned int depth;
};

/* What a PID is the PID of, among the switches that are in a tree */
enum dest_kind {
	DEST_NONE,
	DEST_SWITCH,
	DEST_EDGE,	/* a Host Edge or Downstream Edge Port: port */
	DEST_FPORT,	/* Fabric Ports of one switch */
	DEST_FM,
	DEST_CONFLICT,
};

struct dest {
	uint8_t kind;
	uint8_t port;
	int node;
};

struct graph {
	struct node *node;	/* by switch Id */
	int n;
	uint16_t fm_pid;
	struct dest dest[NPIDS];
	int conflicts;
	/* which links are taken as up: enum route_links */
	int links;
	/* the route of each switch for each PID: a port number, or -1 */
	int16_t *egress;
	/*
	 * and, of one out a Routing Group, how many ports it has, and those,
	 * the first of which is in egress: FMD_RGT_PORTS for each route
	 */
	uint8_t *ngrp;
	uint8_t *grp;
};

static void graph_free(struct graph *g)
{
	for (int i = 0; i < g->n; i++)
		free(g->node[i].isl);
	free(g->node);
	free(g->egress);
	free(g->ngrp);
	free(g->grp);
	g->node = NULL;
	g->egress = NULL;
	g->ngrp = NULL;
	g->grp = NULL;
	g->n = 0;
}

static int node_cmp(const void *a, const void *b)
{
	const struct node *x = a, *y = b;

	return strcmp(x->sw->base.id, y->sw->base.id);
}

static int isl_cmp(const void *a, const void *b)
{
	const struct isl *x = a, *y = b;

	return (int)x->port - (int)y->port;
}

/* A switch that is routed, if a tree reaches it */
static bool routable(const struct fmd_switch *sw)
{
	return sw->pbr.owner == FMD_PBR_SELF && !sw->pbr.incomplete &&
	       (sw->pbr.id.pid & FMD_PID_MASK) != FMD_PID_NONE;
}

static int node_of(const struct graph *g, const struct fmd_switch *sw)
{
	for (int i = 0; i < g->n; i++)
		if (g->node[i].sw == sw)
			return i;
	return -1;
}

/*
 * Which links are taken as up: those that are up and not left out after
 * they came up again (fmd_route_compute()); those too that are down and
 * whose going down was not taken in, which the routes were last written
 * with (fmd_route_compute_written()); those too that are being taken back
 * (fmd_route_compute_taking()); or every one (fmd_route_compute_linked())
 */
enum route_links {
	ROUTE_LINKS_UP,
	ROUTE_LINKS_WRITTEN,
	ROUTE_LINKS_TAKING,
	ROUTE_LINKS_ALL,
};

static bool link_end(const struct graph *g, const struct fmd_port *port)
{
	bool up = port->link_status == FMD_LINK_UP;

	if (port->state != FMD_PORT_FABRIC)
		return false;
	switch (g->links) {
	case ROUTE_LINKS_WRITTEN:
		return up ? !port->isl.damp :
			    !port->isl.down && !port->isl.damp;
	case ROUTE_LINKS_TAKING:
		return up && (!port->isl.damp || port->isl.taking);
	case ROUTE_LINKS_ALL:
		return true;
	default:
		return up && !port->isl.damp;
	}
}

/* The links of node @i: see fmd_route_compute() for which they are */
static int node_links(struct fmd_topology *topo, struct graph *g, int i)
{
	struct node *nd = &g->node[i];
	struct fmd_component *child;
	int n = 0;

	fmd_for_each_child_type(&nd->sw->base, child, FMD_COMPONENT_PORT)
		n++;
	if (!n)
		return 0;
	nd->isl = calloc(n, sizeof(*nd->isl));
	if (!nd->isl)
		return -ENOMEM;

	fmd_for_each_child_type(&nd->sw->base, child, FMD_COMPONENT_PORT) {
		const struct fmd_port *port = fmd_to_port(child), *far;
		int peer;

		if (!link_end(g, port) || nd->isl_of[port->port_number] >= 0 ||
		    !fmd_port_isl(topo, port))
			continue;
		far = fmd_port_peer(topo, port);
		if (!link_end(g, far) || !far->base.parent ||
		    far->base.parent->type != FMD_COMPONENT_SWITCH)
			continue;
		/*
		 * "PBR FPort may be connected only to a PBR FPort of a
		 * different PBR switch" (Section 7.7.5)
		 */
		peer = node_of(g, fmd_to_switch(far->base.parent));
		if (peer < 0 || peer == i)
			continue;
		nd->isl[nd->nisl].port = port->port_number;
		nd->isl[nd->nisl].peer = peer;
		nd->isl[nd->nisl].peer_port = far->port_number;
		nd->isl_of[port->port_number] = 0;	/* taken: set below */
		nd->nisl++;
	}
	qsort(nd->isl, nd->nisl, sizeof(*nd->isl), isl_cmp);
	for (int k = 0; k < nd->nisl; k++)
		nd->isl_of[nd->isl[k].port] = (int16_t)k;
	return 0;
}

/*
 * The tree of root @root: breadth first. The switches are in the order of
 * their Ids and the links of each in that of their ports, so a switch is
 * put behind the one nearest the root, then of the lowest Id, then out its
 * lowest port.
 */
static void tree_grow(struct graph *g, int root)
{
	bool more = true;

	g->node[root].root = root;
	g->node[root].parent = -1;
	g->node[root].depth = 0;
	for (unsigned int depth = 0; more; depth++) {
		more = false;
		for (int i = 0; i < g->n; i++) {
			const struct node *nd = &g->node[i];

			if (nd->root != root || nd->depth != depth)
				continue;
			for (int k = 0; k < nd->nisl; k++) {
				struct node *far = &g->node[nd->isl[k].peer];

				if (far->root >= 0)
					continue;
				far->root = root;
				far->parent = i;
				far->port = nd->isl[k].peer_port;
				far->parent_port = nd->isl[k].port;
				far->depth = depth + 1;
				more = true;
			}
		}
	}
}

static bool has_target(const struct node *nd, bool fabric, uint8_t port,
		       uint16_t pid)
{
	const struct fmd_pbr_switch *pbr = &nd->sw->pbr;

	if (!pbr->targets_valid)
		return false;
	for (int i = 0; i < pbr->ntargets; i++) {
		const struct fmd_pid_target *t = &pbr->targets[i];
		bool edge = t->type == FMD_PID_TARGET_HOST_EDGE ||
			    t->type == FMD_PID_TARGET_DS_EDGE;

		if (t->port != port || (t->pid & FMD_PID_MASK) != pid)
			continue;
		if (fabric ? t->type == FMD_PID_TARGET_FABRIC : edge)
			return true;
	}
	return false;
}

/* @pid is a PID of Fabric Port @port of the switch */
static bool has_fpid(const struct node *nd, uint8_t port, uint16_t pid)
{
	return has_target(nd, true, port, pid);
}

/* @pid is a PID of edge port @port of the switch */
static bool has_edge(const struct node *nd, uint8_t port, uint16_t pid)
{
	return has_target(nd, false, port, pid);
}

static void dest_add(struct graph *g, uint16_t pid, enum dest_kind kind,
		     int node, uint8_t port)
{
	struct dest *d;

	pid &= FMD_PID_MASK;
	if (pid == FMD_PID_NONE)
		return;
	d = &g->dest[pid];
	if (d->kind == DEST_NONE) {
		d->kind = kind;
		d->node = node;
		d->port = port;
	} else if (d->kind != DEST_CONFLICT &&
		   (d->kind != kind || d->node != node || d->port != port)) {
		d->kind = DEST_CONFLICT;
		g->conflicts++;
	}
}

/*
 * What each PID is the PID of. The Fabric Ports of one switch may share
 * one ("A fabric port may be assigned one PID that can be shared among
 * multiple fabric ports", Section 7.7.13.4), so the port of those is left
 * out; anything else that two have is a conflict.
 */
static void dests_find(struct graph *g)
{
	if (g->fm_pid != FMD_PID_NONE)
		dest_add(g, g->fm_pid, DEST_FM, -1, 0);
	for (int i = 0; i < g->n; i++) {
		const struct node *nd = &g->node[i];
		const struct fmd_pbr_switch *pbr = &nd->sw->pbr;

		if (nd->root < 0)
			continue;
		dest_add(g, nd->pid, DEST_SWITCH, i, 0);
		for (int k = 0; pbr->targets_valid && k < pbr->ntargets; k++) {
			const struct fmd_pid_target *t = &pbr->targets[k];

			if (t->type == FMD_PID_TARGET_FABRIC)
				dest_add(g, t->pid, DEST_FPORT, i, 0);
			else if (t->type == FMD_PID_TARGET_HOST_EDGE ||
				 t->type == FMD_PID_TARGET_DS_EDGE)
				dest_add(g, t->pid, DEST_EDGE, i, t->port);
		}
	}
}

/*
 * The switches, links, trees and PIDs of the fabric of @topo: what both
 * fmd_route_compute() and fmd_route_check() go by. With no route yet.
 */
static int graph_build(struct fmd_topology *topo, uint16_t fm_pid,
		       struct graph *g, int links)
{
	struct fmd_component *comp;
	int n = 0;

	memset(g, 0, sizeof(*g));
	g->fm_pid = fm_pid & FMD_PID_MASK;
	g->links = links;
	fmd_for_each_type(topo, comp, FMD_COMPONENT_SWITCH)
		n += routable(fmd_to_switch(comp));
	if (!n)
		return 0;
	g->node = calloc(n, sizeof(*g->node));
	g->egress = malloc((size_t)n * NPIDS * sizeof(*g->egress));
	g->ngrp = calloc((size_t)n * NPIDS, sizeof(*g->ngrp));
	g->grp = malloc((size_t)n * NPIDS * FMD_RGT_PORTS);
	if (!g->node || !g->egress || !g->ngrp || !g->grp) {
		graph_free(g);
		return -ENOMEM;
	}
	memset(g->egress, 0xff, (size_t)n * NPIDS * sizeof(*g->egress));

	fmd_for_each_type(topo, comp, FMD_COMPONENT_SWITCH) {
		struct fmd_switch *sw = fmd_to_switch(comp);
		struct node *nd = &g->node[g->n];

		if (!routable(sw))
			continue;
		nd->sw = sw;
		nd->pid = sw->pbr.id.pid & FMD_PID_MASK;
		nd->rgt = fmd_pbr_rgt_usable(sw);
		nd->root = -1;
		nd->parent = -1;
		memset(nd->isl_of, 0xff, sizeof(nd->isl_of));
		g->n++;
	}
	qsort(g->node, g->n, sizeof(*g->node), node_cmp);
	for (int i = 0; i < g->n; i++) {
		if (node_links(topo, g, i)) {
			graph_free(g);
			return -ENOMEM;
		}
	}
	/* from each switch on an endpoint of its own that is in no tree yet */
	for (int i = 0; i < g->n; i++)
		if (g->node[i].root < 0 && !g->node[i].sw->pbr.parent[0])
			tree_grow(g, i);
	dests_find(g);
	return 0;
}

static int16_t *egress(const struct graph *g, int node, uint16_t pid)
{
	return &g->egress[(size_t)node * NPIDS + pid];
}

/*
 * The ports switch @x sends @pid out, into @ports (room for
 * FMD_RGT_PORTS): how many, 0 if it has no route for it
 */
static int egress_ports(const struct graph *g, int x, uint16_t pid,
			uint8_t *ports)
{
	size_t at = (size_t)x * NPIDS + pid;

	if (g->egress[at] < 0)
		return 0;
	if (g->ngrp[at] > 1) {
		memcpy(ports, &g->grp[at * FMD_RGT_PORTS], g->ngrp[at]);
		return g->ngrp[at];
	}
	ports[0] = (uint8_t)g->egress[at];
	return 1;
}

/*
 * The route of @s for @pid, out @port, is out a Routing Group if @s uses
 * its RGTs and the port is one of several links to the switch at its far
 * end: that port, then the others by number. See fmd_route_compute().
 */
static void group_make(struct graph *g, int s, uint16_t pid, int port)
{
	const struct node *ns = &g->node[s];
	size_t at = (size_t)s * NPIDS + pid;
	uint8_t *grp = &g->grp[at * FMD_RGT_PORTS];
	int k0, n = 1;

	if (port < 0 || !ns->rgt || ns->isl_of[port] < 0)
		return;
	k0 = ns->isl_of[port];
	grp[0] = (uint8_t)port;
	for (int k = 0; k < ns->nisl && n < FMD_RGT_PORTS; k++) {
		if (k != k0 && ns->isl[k].peer == ns->isl[k0].peer)
			grp[n++] = ns->isl[k].port;
	}
	if (n > 1)
		g->ngrp[at] = (uint8_t)n;
}

/* How many links of the tree are between @a and @b, of one tree */
static unsigned int tree_dist(const struct graph *g, int a, int b)
{
	unsigned int d = 0;

	while (a != b) {
		if (g->node[a].depth >= g->node[b].depth)
			a = g->node[a].parent;
		else
			b = g->node[b].parent;
		d++;
	}
	return d;
}

/* The port of @s on the way to @t along the tree: another of its tree */
static uint8_t toward(const struct graph *g, int s, int t)
{
	while (g->node[t].depth > g->node[s].depth + 1)
		t = g->node[t].parent;
	if (g->node[t].depth == g->node[s].depth + 1 && g->node[t].parent == s)
		return g->node[t].parent_port;
	return g->node[s].port;
}

/*
 * The route of @s for @pid, a PID of Fabric Ports of @t in the same tree:
 * -1 if it has none. See fmd_route_compute(), and the top of this file for
 * why the nearest is taken.
 */
static int fport_route(const struct graph *g, int s, int t, uint16_t pid)
{
	const struct node *nt = &g->node[t];
	unsigned int best_d = 0;
	int best_n = -1, port = -1;

	for (int k = 0; k < nt->nisl; k++) {
		int n = nt->isl[k].peer;
		unsigned int d;

		if (!has_fpid(nt, nt->isl[k].port, pid))
			continue;
		if (n == s) {
			/* the far end itself: over the link (the lowest) */
			if (best_n != s || nt->isl[k].peer_port < port)
				port = nt->isl[k].peer_port;
			best_n = s;
			continue;
		}
		if (best_n == s)
			continue;
		d = tree_dist(g, s, n);
		/*
		 * Through T, and out of it by a port that has the PID: it
		 * would leave by a port it is to come in by
		 */
		if (tree_dist(g, s, t) + tree_dist(g, t, n) == d &&
		    has_fpid(nt, toward(g, t, n), pid))
			continue;
		if (best_n >= 0 && (d > best_d || (d == best_d && n >= best_n)))
			continue;
		best_d = d;
		best_n = n;
		port = toward(g, s, n);
	}
	return port;
}

static void routes_make(struct graph *g)
{
	for (int s = 0; s < g->n; s++) {
		const struct node *ns = &g->node[s];

		if (ns->root < 0)
			continue;
		for (unsigned int p = 0; p < NPIDS; p++) {
			const struct dest *d = &g->dest[p];
			uint16_t pid = (uint16_t)p;
			int port = -1;

			switch (d->kind) {
			case DEST_SWITCH:
			case DEST_EDGE:
			case DEST_FPORT:
				if (g->node[d->node].root != ns->root)
					break;
				/*
				 * that of a Fabric Port out one port: a
				 * message to it comes in by a port that has it
				 */
				if (d->kind == DEST_FPORT) {
					port = fport_route(g, s, d->node, pid);
				} else if (d->node != s) {
					port = toward(g, s, d->node);
					group_make(g, s, pid, port);
				} else if (d->kind == DEST_EDGE) {
					port = d->port;
				}
				break;
			case DEST_FM:
				if (ns->root != s) {
					port = toward(g, s, ns->root);
					group_make(g, s, pid, port);
				}
				break;
			default:
				break;
			}
			*egress(g, s, pid) = (int16_t)port;
		}
	}
}

static int route_append(struct fmd_route_set *set, const struct fmd_switch *sw,
			uint16_t pid, uint8_t port)
{
	if (set->nroutes == set->cap) {
		int cap = set->cap ? set->cap * 2 : 64;
		struct fmd_pid_route *r;

		r = realloc(set->routes, (size_t)cap * sizeof(*r));
		if (!r)
			return -ENOMEM;
		set->routes = r;
		set->cap = cap;
	}
	memset(&set->routes[set->nroutes], 0, sizeof(set->routes[0]));
	set->routes[set->nroutes].sw = sw;
	set->routes[set->nroutes].pid = pid;
	set->routes[set->nroutes].port = port;
	set->nroutes++;
	return 0;
}

int fmd_route_put(struct fmd_route_set *set, const struct fmd_switch *sw,
		  uint16_t pid, uint8_t port)
{
	for (int i = 0; i < set->nroutes; i++) {
		if (set->routes[i].sw == sw && set->routes[i].pid == pid) {
			set->routes[i].port = port;
			set->routes[i].ngroup = 0;
			return 0;
		}
	}
	return route_append(set, sw, pid, port);
}

int fmd_route_put_group(struct fmd_route_set *set, const struct fmd_switch *sw,
			uint16_t pid, const uint8_t *ports, int n)
{
	int rc;

	if (n < 1 || n > FMD_RGT_PORTS)
		return -EINVAL;
	rc = fmd_route_put(set, sw, pid, ports[0]);
	if (rc || n == 1)
		return rc;
	for (int i = 0; i < set->nroutes; i++) {
		struct fmd_pid_route *r = &set->routes[i];

		if (r->sw != sw || r->pid != pid)
			continue;
		r->ngroup = (uint8_t)n;
		memcpy(r->group, ports, (size_t)n);
		break;
	}
	return 0;
}

const struct fmd_pid_route *fmd_route_find(const struct fmd_route_set *set,
					   const struct fmd_switch *sw,
					   uint16_t pid)
{
	for (int i = 0; i < set->nroutes; i++)
		if (set->routes[i].sw == sw && set->routes[i].pid == pid)
			return &set->routes[i];
	return NULL;
}

const struct fmd_route_node *fmd_route_node(const struct fmd_route_set *set,
					    const struct fmd_switch *sw)
{
	for (int i = 0; i < set->nnodes; i++)
		if (set->tree[i].sw == sw)
			return &set->tree[i];
	return NULL;
}

void fmd_route_set_free(struct fmd_route_set *set)
{
	free(set->routes);
	free(set->tree);
	memset(set, 0, sizeof(*set));
}

static int route_compute(struct fmd_topology *topo, uint16_t fm_pid,
			 struct fmd_route_set *set, int links)
{
	struct graph g;
	int rc;

	rc = graph_build(topo, fm_pid, &g, links);
	if (rc)
		return rc;
	routes_make(&g);

	set->conflicts = g.conflicts;
	if (g.n) {
		set->tree = calloc(g.n, sizeof(*set->tree));
		if (!set->tree)
			rc = -ENOMEM;
	}
	for (int i = 0; !rc && i < g.n; i++) {
		const struct node *nd = &g.node[i];
		struct fmd_route_node *t;

		if (nd->root < 0)
			continue;
		t = &set->tree[set->nnodes++];
		t->sw = nd->sw;
		t->depth = nd->depth;
		if (nd->parent >= 0) {
			t->parent = g.node[nd->parent].sw;
			t->port = nd->port;
			t->parent_port = nd->parent_port;
		}
		for (unsigned int p = 0; !rc && p < NPIDS; p++) {
			uint8_t ports[FMD_RGT_PORTS];
			int n = egress_ports(&g, i, (uint16_t)p, ports);
			struct fmd_pid_route *r;

			if (!n)
				continue;
			rc = route_append(set, nd->sw, (uint16_t)p, ports[0]);
			if (rc || n < 2)
				continue;
			r = &set->routes[set->nroutes - 1];
			r->ngroup = (uint8_t)n;
			memcpy(r->group, ports, (size_t)n);
		}
	}
	graph_free(&g);
	if (rc)
		fmd_route_set_free(set);
	return rc;
}

int fmd_route_compute(struct fmd_topology *topo, uint16_t fm_pid,
		      struct fmd_route_set *set)
{
	return route_compute(topo, fm_pid, set, ROUTE_LINKS_UP);
}

int fmd_route_compute_written(struct fmd_topology *topo, uint16_t fm_pid,
			      struct fmd_route_set *set)
{
	return route_compute(topo, fm_pid, set, ROUTE_LINKS_WRITTEN);
}

int fmd_route_compute_linked(struct fmd_topology *topo, uint16_t fm_pid,
			     struct fmd_route_set *set)
{
	return route_compute(topo, fm_pid, set, ROUTE_LINKS_ALL);
}

int fmd_route_compute_taking(struct fmd_topology *topo, uint16_t fm_pid,
			     struct fmd_route_set *set)
{
	return route_compute(topo, fm_pid, set, ROUTE_LINKS_TAKING);
}

static int fault(struct fmd_route_result *res, enum fmd_route_fault what,
		 const struct graph *g, int node, uint16_t pid, int port)
{
	if (res) {
		res->fault = what;
		res->sw = g->node[node].sw;
		res->pid = pid;
		res->port = port < 0 ? 0 : (uint8_t)port;
	}
	return what;
}

/*
 * Whether switch @x takes a message to @pid that came in by its port
 * @ingress (-1: it is the switch's own), with no look at its routes: one
 * to its own PID ("Transactions that target this PID are processed by
 * central logic or by FW within the switch"), to the FM's on the switch
 * the FM is on, or to a PID of the Fabric Port it came in by (Sections
 * 7.7.6.5 and 7.7.6.4).
 */
static bool taken(const struct graph *g, int x, int ingress, uint16_t pid)
{
	const struct node *nd = &g->node[x];

	return pid == nd->pid ||
	       (pid == g->fm_pid && pid != FMD_PID_NONE && nd->root == x) ||
	       (ingress >= 0 && has_fpid(nd, (uint8_t)ingress, pid));
}

/*
 * Where switch @x sends a message to @pid that it does not take out
 * @port, one of its route: 1 and the link in @isl, 0 if it leaves the
 * fabric by the edge port that has the PID, and -1 if it is lost (a port
 * that is neither).
 */
static int forward(const struct graph *g, int x, uint16_t pid, uint8_t port,
		   const struct isl **isl)
{
	const struct node *nd = &g->node[x];

	if (has_edge(nd, port, pid))
		return 0;
	if (nd->isl_of[port] < 0)
		return -1;
	*isl = &nd->isl[nd->isl_of[port]];
	return 1;
}

/* Whether a message to @pid has to arrive when @s sends one */
static bool wanted(const struct graph *g, int s, uint16_t pid)
{
	const struct node *ns = &g->node[s], *nt;
	const struct dest *d = &g->dest[pid];

	switch (d->kind) {
	case DEST_SWITCH:
		return d->node != s && g->node[d->node].root == ns->root;
	case DEST_EDGE:
		return g->node[d->node].root == ns->root;
	case DEST_FM:
		return ns->root != s;
	case DEST_FPORT:
		/* from the far end of a port that has it */
		nt = &g->node[d->node];
		for (int k = 0; k < nt->nisl; k++)
			if (nt->isl[k].peer == s &&
			    has_fpid(nt, nt->isl[k].port, pid))
				return true;
		return false;
	default:
		return false;
	}
}

/*
 * What a message is followed with: of each switch and the port it came in
 * by (plus 1; 0 for none), whether it is on the way from where it was sent
 * (gen) or arrives from there (gen + 1), for the message gen is of
 */
#define WALK_INGRESS 257

struct walk {
	const struct graph *g;
	uint32_t *mark;
	uint32_t gen;
};

/*
 * Follow a message to @pid, sent from @s, from switch @x, which it came in
 * by @ingress (-1: it is the switch's own): 0 if it arrives, or the
 * fault. Out a Routing Group it goes out each port, and each has to
 * arrive. One that arrives has been through each switch once, and the
 * last perhaps twice: the switch of a Fabric Port that sent it round to
 * that port. One that comes to a switch by a port it came in by before is
 * in a loop.
 */
static int follow_at(struct walk *w, int s, int x, int ingress, uint16_t pid,
		     struct fmd_route_result *res)
{
	const struct graph *g = w->g;
	uint32_t *mark = &w->mark[(size_t)x * WALK_INGRESS +
				  (size_t)(ingress + 1)];
	uint8_t ports[FMD_RGT_PORTS];
	int n, rc;

	if (*mark == w->gen + 1)
		return 0;
	if (*mark == w->gen)
		return fault(res, FMD_ROUTE_LOOP, g, s, pid, 0);
	if (taken(g, x, ingress, pid))
		return 0;
	n = egress_ports(g, x, pid, ports);
	*mark = w->gen;
	for (int i = 0; i < (n ? n : 1); i++) {
		const struct isl *isl = NULL;
		int how = n ? forward(g, x, pid, ports[i], &isl) : -1;

		if (!how)
			continue;
		if (how < 0) {
			if (g->dest[pid].kind == DEST_FPORT &&
			    g->dest[pid].node == x && ingress >= 0)
				return fault(res, FMD_ROUTE_FPORT, g, x, pid,
					     ingress);
			return fault(res, FMD_ROUTE_UNREACHABLE, g, s, pid, 0);
		}
		rc = follow_at(w, s, isl->peer, isl->peer_port, pid, res);
		if (rc)
			return rc;
	}
	*mark = w->gen + 1;
	return 0;
}

static int follow(struct walk *w, int s, uint16_t pid,
		  struct fmd_route_result *res)
{
	w->gen += 2;
	return follow_at(w, s, s, -1, pid, res);
}

/*
 * The forwarding dependencies (Section 7.7.5.1), and whether they have a
 * closed loop. A channel is a link in one direction: an entry of isl, of
 * the switch that sends. @dep[a * n + b] is not 0 if channel a depends on
 * channel b: a PID, plus 1, that the switch at the far end of a sends on
 * out b. Each route is taken for what it would do with a message, wherever
 * one may come from, and out each port of a Routing Group.
 */
static int deps_check(const struct graph *g, struct fmd_route_result *res)
{
	int *first, *stack = NULL, *next = NULL, n = 0, rc = 0;
	uint16_t *dep = NULL;
	uint8_t *state = NULL;

	first = calloc((size_t)g->n + 1, sizeof(*first));
	if (!first)
		return -ENOMEM;
	for (int i = 0; i < g->n; i++) {
		first[i] = n;
		n += g->node[i].root < 0 ? 0 : g->node[i].nisl;
	}
	first[g->n] = n;
	if (!n)
		goto out;
	dep = calloc((size_t)n * n, sizeof(*dep));
	stack = calloc(n, sizeof(*stack));
	next = calloc(n, sizeof(*next));
	state = calloc(n, sizeof(*state));
	if (!dep || !stack || !next || !state) {
		rc = -ENOMEM;
		goto out;
	}

	for (int y = 0; y < g->n; y++) {
		if (g->node[y].root < 0)
			continue;
		for (unsigned int p = 0; p < NPIDS; p++) {
			uint8_t yp[FMD_RGT_PORTS], xp[FMD_RGT_PORTS];
			uint16_t pid = (uint16_t)p;
			int ny, nx;

			/* y takes it itself */
			if (taken(g, y, -1, pid))
				continue;
			ny = egress_ports(g, y, pid, yp);
			for (int i = 0; i < ny; i++) {
				const struct isl *in = NULL;
				int x;

				/* not sent on a link */
				if (forward(g, y, pid, yp[i], &in) <= 0)
					continue;
				x = in->peer;
				if (taken(g, x, in->peer_port, pid))
					continue;
				nx = egress_ports(g, x, pid, xp);
				for (int k = 0; k < nx; k++) {
					const struct isl *on = NULL;
					int a, b;

					if (forward(g, x, pid, xp[k], &on) <= 0)
						continue;
					a = first[y] + (int)(in - g->node[y].isl);
					b = first[x] + (int)(on - g->node[x].isl);
					if (!dep[(size_t)a * n + b])
						dep[(size_t)a * n + b] = pid + 1;
				}
			}
		}
	}

	/* depth first: a channel that is reached while it is being left */
	for (int c = 0; c < n && !rc; c++) {
		int top = 0;

		if (state[c])
			continue;
		stack[0] = c;
		next[c] = 0;
		state[c] = 1;
		while (top >= 0) {
			int a = stack[top], b = next[a]++;

			if (b == n) {
				state[a] = 2;
				top--;
				continue;
			}
			if (!dep[(size_t)a * n + b] || state[b] == 2)
				continue;
			if (state[b] == 1) {
				int y = 0;

				while (first[y + 1] <= a)
					y++;
				rc = fault(res, FMD_ROUTE_CYCLE, g, y,
					   dep[(size_t)a * n + b] - 1,
					   g->node[y].isl[a - first[y]].port);
				break;
			}
			state[b] = 1;
			next[b] = 0;
			stack[++top] = b;
		}
	}
out:
	free(first);
	free(dep);
	free(stack);
	free(next);
	free(state);
	return rc;
}

int fmd_route_check(struct fmd_topology *topo, uint16_t fm_pid,
		    const struct fmd_route_set *set,
		    struct fmd_route_result *res)
{
	struct walk w = { 0 };
	struct graph g;
	int rc;

	if (res)
		memset(res, 0, sizeof(*res));
	rc = graph_build(topo, fm_pid, &g, ROUTE_LINKS_UP);
	if (rc)
		return rc;

	/* the routes of the switches that are in a tree */
	for (int i = 0; i < set->nroutes; i++) {
		const struct fmd_pid_route *r = &set->routes[i];
		int node = node_of(&g, r->sw), n = r->ngroup;
		size_t at;
		int16_t *e;

		if (node < 0 || g.node[node].root < 0)
			continue;
		if (r->pid >= FMD_PID_NONE || n > FMD_RGT_PORTS ||
		    (n && r->group[0] != r->port)) {
			rc = -EINVAL;
			goto out;
		}
		e = egress(&g, node, r->pid);
		at = (size_t)node * NPIDS + r->pid;
		if (*e >= 0 &&
		    (*e != r->port || g.ngrp[at] != (n > 1 ? n : 0) ||
		     (n > 1 && memcmp(&g.grp[at * FMD_RGT_PORTS], r->group,
				      (size_t)n)))) {
			rc = -EINVAL;
			goto out;
		}
		*e = r->port;
		if (n > 1) {
			g.ngrp[at] = (uint8_t)n;
			memcpy(&g.grp[at * FMD_RGT_PORTS], r->group, (size_t)n);
		}
	}

	/* a PID of Fabric Ports, out one of them */
	for (int t = 0; t < g.n; t++) {
		for (unsigned int p = 0; p < NPIDS; p++) {
			uint8_t ports[FMD_RGT_PORTS];
			int n = egress_ports(&g, t, (uint16_t)p, ports);

			for (int i = 0; i < n; i++) {
				if (!has_fpid(&g.node[t], ports[i], (uint16_t)p))
					continue;
				rc = fault(res, FMD_ROUTE_FPORT, &g, t,
					   (uint16_t)p, ports[i]);
				goto out;
			}
		}
	}

	w.g = &g;
	w.mark = g.n ? calloc((size_t)g.n * WALK_INGRESS, sizeof(*w.mark)) :
		       NULL;
	if (g.n && !w.mark) {
		rc = -ENOMEM;
		goto out;
	}
	for (int s = 0; s < g.n; s++) {
		if (g.node[s].root < 0)
			continue;
		for (unsigned int p = 0; p < NPIDS; p++) {
			if (*egress(&g, s, (uint16_t)p) < 0 &&
			    !wanted(&g, s, (uint16_t)p))
				continue;
			rc = follow(&w, s, (uint16_t)p, res);
			if (rc)
				goto out;
		}
	}

	rc = deps_check(&g, res);
out:
	free(w.mark);
	graph_free(&g);
	return rc;
}

/* SPDX-License-Identifier: LGPL-2.1 */
/*
 * A PBR fabric for the tests: several PBR switches behind one libcxlmi
 * mock endpoint, which is the CCI of the first of them (the root).
 *
 * The endpoint's request handler (cxlmi_mock_set_handler()) gives every
 * command to the simulator, which finds the switch the command's tunnel
 * leads to, as a fabric would carry it there, and answers as that switch.
 * A response is written byte by byte from the payload tables of the CXL
 * specification (r4.0 table numbers are given in pbr-sim.c), not with
 * libcxlmi's structures.
 *
 * What it models:
 *
 * - Ownership, and what a component answers an FM that is not its primary
 *   FM (Section 7.7.12.2 step 1): Identify, Get Supported Logs, Get Log,
 *   Identify PBR Component and Claim Ownership, and Unsupported for
 *   everything else, Fabric Crawl Out included, so that nothing is reached
 *   through such a switch. The FM that sends is known by a UUID
 *   (sim_set_fm()): there is one FM under test.
 * - Claim Ownership (0701h) and its Invalid Input rules (Section
 *   8.2.10.8.2).
 * - PIDs: of a switch (0700h) and of its ports (5703h), which Configure
 *   PID Assignment (5704h) assigns and clears.
 * - Fabric Ports and the links between them, and what each end received
 *   from the other in its latest Link Partner Info VDM (5702h).
 * - DRTs (5707h for their descriptors, 5708h and 5709h for their entries).
 *   A hop by PID is walked through them switch by switch, and so is the way
 *   back of the reply.
 * - RGTs, of a switch a test gives them (sim_set_rgts()): Identify PBR
 *   Switch counts them, 5707h lists them after the DRTs, each DRT has one
 *   as its Associated RGT Index (5708h), and Get RGT and Set RGT (570Ah,
 *   570Bh) read and write their entries; the CEL of such a switch lists
 *   both, or Get RGT alone (no_set_rgt). A DRT entry that is an RGT index
 *   sends a message out Egress Port[0] of that entry of the DRT's RGT, the
 *   first: "Cases that require static routing must always use the first
 *   list entry" (Section 7.7.6.3), and a walk follows that. The
 *   forwarding dependencies take every valid Egress Port of it.
 * - The limit of two layers of tunnelling (Section 7.7.13.2).
 * - What a fabric manager reads of any switch, as far as discovery needs
 *   it to read a PBR switch: its ports (5100h, 5101h), a Fabric Port with a
 *   PBR component on it while its link is up, and the VCSs a test gives it
 *   with their vPPBs and what each is bound to (5200h): none unless it is
 *   given one (sim_add_vcs()).
 * - What a VCS is bound to by PID (Get PID Binding, 5705h): a Downstream
 *   ES VCS, whose USP ID is a Fabric Port, to the PID of a Host Edge Port
 *   with the latency and bandwidth of the path, and a vPPB of any other
 *   VCS to the PID 5200h gives as its Bound PID. A test sets them, or
 *   Configure PID Binding (5706h) binds and unbinds them, at once or in
 *   the background, whose outcome Background Operation Status (0002h)
 *   reports.
 * - Faults: the Nth request of an opcode to a switch is dropped, or its
 *   reply is, or it is answered a return code, or by another switch.
 * - The Message Payload a switch takes and gives: a request over its
 *   Maximum Supported Message Size, at the switch it is for or at one that
 *   is to tunnel it, and a response over its Response Message Limit, are
 *   refused.
 * - The four event logs of a switch (Get Event Records, 0100h, and Clear
 *   Event Records, 0101h): a test puts a record in one with sim_event().
 *
 * - Bind vPPB (5201h) of a Downstream Edge Port of a switch to a vPPB of
 *   one of its VCSs, at once.
 *
 * What it does not: Unbind vPPB (5202h),
 * several PIDs for one target, devices on Edge Ports, the other
 * commands of a switch (Get Response Message Limit, the MCTP
 * notifications of its event logs, background operations other than a
 * Configure PID Binding), GFDs, and hops made
 * with the Tunnel Management Command (5300h). A Fabric Crawl Out (5701h)
 * sent as a command of its own, not as a hop of a tunnel, is not unwrapped
 * either.
 *
 * The tunnel of a request is never read. The simulator makes the tunnels
 * of the paths a request could have come along, with fmd_path_tunnel(),
 * and compares each with the request's (cxlmi_tunnel_equal()): see
 * sim_handle().
 */
#ifndef FMD_TESTS_PBR_SIM_H
#define FMD_TESTS_PBR_SIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <libcxlmi.h>
#include <cxlmi/mock.h>

#include "cxl-fmd.h"

#define SIM_MAX_SWITCHES 8
#define SIM_MAX_PORTS    16	/* of one switch */
#define SIM_MAX_DRTS     4	/* of one switch */
#define SIM_MAX_RGTS     2	/* of one switch */
/* entries of an RGT: "a power-of-2-sized table with up to 256 entries" */
#define SIM_RGT_ENTRIES  16
#define SIM_RGT_PORTS    8	/* Egress Port[0] to [7], Table 7-137 */
#define SIM_DRT_ENTRIES  4096	/* "A DRT has 4096 entries", Section 7.7.6.3 */
#define SIM_MAX_FAULTS   8
#define SIM_LOG_MAX      4096
#define SIM_LOG_PAYLOAD  32

#define SIM_EVENT_LOGS   4	/* Informational, Warning, Failure, Fatal */
#define SIM_MAX_EVENTS   8	/* records one log holds */
#define SIM_EVENTS_PAGE  3	/* records one Get Event Records returns */

#define SIM_MAX_VCS      4	/* of one switch */
#define SIM_MAX_VPPBS    4	/* of one VCS */

#define SIM_PID_NONE     0x0FFF
#define SIM_ANY          (-1)

/*
 * "Components shall terminate the processing of a request that includes
 * more than two layers of tunneling and provide an Unsupported return
 * code" (Section 7.7.13.2).
 */
#define SIM_MAX_LAYERS   2

/* What a port is: the Target Type of its PID target (Table 7-122) */
enum sim_port_type {
	SIM_PORT_FABRIC = 0,
	SIM_PORT_HOST_EDGE = 1,
	SIM_PORT_DS_EDGE = 2,
};

/* Entry Type of a DRT entry (Table 7-133) */
enum sim_drt_type {
	SIM_DRT_INVALID = 0,
	SIM_DRT_PORT = 1,
	SIM_DRT_RGT = 2,
};

struct sim_drt_entry {
	uint8_t type;		/* enum sim_drt_type */
	uint8_t target;		/* the physical port number, for SIM_DRT_PORT */
};

/* An entry of an RGT, Table 7-137 */
struct sim_rgt_entry {
	uint8_t port[SIM_RGT_PORTS];	/* Egress Port[0] to [7] */
	uint8_t valid;		/* 8h: Highest Valid Entry, Bits[2:0], and
				 * Highest Primary Entry, Bits[5:3] */
	uint8_t mode;		/* 9h: Dynamic Routing Mode, Bits[2:0], and
				 * Mix Setting, Bits[5:3] */
};

/* What a port received in the latest Link Partner Info VDM (7.7.11.5.1) */
struct sim_link_partner {
	bool valid;		/* one was received */
	uint8_t far_port;
	uint16_t pid;		/* of the port that sent it */
	uint8_t dev_type;	/* of the sender */
	uint8_t id[16];		/* first 16 bytes of the sender's Identify */
	uint8_t primary[16];	/* all 0s if no primary FM is registered */
	uint8_t secondary[16];
};

struct sim_port {
	uint8_t num;
	uint8_t type;		/* enum sim_port_type */
	uint8_t vcs;		/* VCS ID of a Host Edge Port */
	uint8_t drt;		/* the DRT the port uses for what comes in */
	uint16_t pid;		/* SIM_PID_NONE if unassigned */
	int peer_sw;		/* the switch on the far end, -1 if none */
	uint8_t peer_port;
	bool up;		/* the link is up */
	struct sim_link_partner lp;
};

/* An event record: the Common Event Record Format, Table 8-221 */
struct sim_event {
	uint16_t handle;	/* nonzero, and its own in its log */
	uint8_t rec[0x80];
};

/* One event log of a switch: its records, the oldest first */
struct sim_event_log {
	int n;
	struct sim_event ev[SIM_MAX_EVENTS];
	uint16_t handles;	/* the handle given last */
	bool overflow;		/* a record was lost for want of room */
	uint16_t lost;		/* how many: Overflow Error Count */
};

/*
 * A PID target that is not a port: listed by Get PID Target List after the
 * ports. A second PID of a port (the Target ID of the port, an Instance ID
 * above 0: "Index of PID for targets that can support multiple PIDs",
 * Table 7-122), or a target of a type Table 7-122 reserves.
 */
#define SIM_MAX_TARGETS  4
struct sim_target {
	uint16_t id;		/* Target ID */
	uint8_t type;		/* Target Type, Bits[2:0] */
	uint8_t instance;	/* Instance ID */
	uint8_t port;		/* Physical Port ID */
	uint16_t pid;		/* SIM_PID_NONE if unassigned */
};

/* A vPPB, as Get Virtual CXL Switch Info gives it (Table 7-34) */
struct sim_vppb {
	uint8_t status;		/* Binding Status: 00h unbound, 02h a
				 * physical port, 03h an LD, 04h a PID */
	uint8_t port;		/* Bound Port ID, for 02h and 03h */
	uint8_t ld;		/* Bound LD ID, for 03h */
	uint16_t pid;		/* Bound PID, for 04h */
};

/*
 * A VCS. It is a Downstream ES VCS when its USP ID is a Fabric Port, and
 * what the last five say is of such a one alone: the PID it is bound to
 * (SIM_PID_NONE: unbound) and the latency and bandwidth of the path, which
 * Get PID Binding gives (Table 7-126). A test sets them, and the vPPBs
 * after vPPB 0, as it needs them.
 */
struct sim_vcs {
	uint8_t id;
	bool enabled;		/* VCS State 01h; 00h if not */
	uint8_t usp;		/* USP ID */
	int nvppbs;
	struct sim_vppb vppb[SIM_MAX_VPPBS];
	uint16_t bound_pid;
	uint64_t lat_base;
	uint16_t lat;
	uint64_t bw_base;
	uint16_t bw;
};

struct sim_switch {
	/* Identify (0001h) */
	uint16_t vendor, device, subsys_vendor, subsys;
	uint64_t serial;
	uint8_t msg_size;	/* Maximum Supported Message Size, as 2^n */
	/*
	 * Response Message Limit, as 2^n (Table 8-218): what the switch
	 * holds its responses to. No command reads or sets it.
	 */
	uint8_t rsp_size;
	/*
	 * The Device Type its ports send in the Link Partner Info VDM: "0 =
	 * PBR switch, 1 = GFD" (Section 7.7.11.5.1). It answers as a switch
	 * whatever this is: what it says of itself over a link is all that
	 * changes, for a test of what is asked out a port.
	 */
	uint8_t dev_type;

	/* Identify PBR Component (0700h) */
	uint16_t pid;
	uint16_t primary_pid;	/* SIM_PID_NONE if no primary FM */
	uint8_t primary_uuid[16];
	uint16_t secondary_pid;
	uint8_t secondary_uuid[16];

	/* Identify PBR Switch (5700h) */
	uint64_t gae_map;
	uint8_t ndrts;		/* 1 to SIM_MAX_DRTS */
	uint8_t modes;

	int nports;
	struct sim_port port[SIM_MAX_PORTS];
	int ntargets;		/* targets that are not ports */
	struct sim_target target[SIM_MAX_TARGETS];
	int nvcs;
	struct sim_vcs vcs[SIM_MAX_VCS];
	struct sim_drt_entry drt[SIM_MAX_DRTS][SIM_DRT_ENTRIES];
	/*
	 * Its RGTs (Number of RGTs, 0 for none), the one each DRT is
	 * associated with, and their entries; and whether its CEL leaves out
	 * Set RGT, which it then answers Unsupported
	 */
	uint8_t nrgts;
	uint8_t drt_rgt[SIM_MAX_DRTS];
	struct sim_rgt_entry rgt[SIM_MAX_RGTS][SIM_RGT_ENTRIES];
	bool no_set_rgt;

	unsigned int requests;	/* commands that reached it and passed the gate
				 * and the faults */
	unsigned int refused;	/* commands it answered Unsupported as it is not
				 * the sender's */
	unsigned int drt_writes; /* Set DRT commands it carried out */
	unsigned int rgt_writes; /* Set RGT commands it carried out */
	unsigned int pid_assigns; /* Configure PID Assignments it carried out */
	unsigned int binding_reads; /* Get PID Bindings it answered Success */
	unsigned int pid_binds;	/* Configure PID Bindings it carried out */
	unsigned int vppb_binds; /* Bind vPPBs it carried out */

	/*
	 * Configure PID Binding (5706h) runs in the background when set: it
	 * is answered Background Command Started, and carried out at the
	 * second Background Operation Status (0002h) that follows, which
	 * reports it complete; the first reports it in progress at 50%.
	 */
	bool pid_bg;
	struct {
		bool running;
		int polls;		/* 0002h seen while it runs */
		uint8_t req[0x1c];	/* the 5706h payload (Table 7-127) */
		uint16_t opcode;	/* of the last background command */
		uint16_t rc;		/* and its Return Code */
	} bg;

	struct sim_event_log elog[SIM_EVENT_LOGS];
	unsigned int event_reads;  /* Get Event Records it answered Success */
	unsigned int event_clears; /* Clear Event Records it carried out */
	unsigned int events_cleared; /* records those took from its logs */
};

/* What sim_fault() does to a request */
enum sim_fault_action {
	SIM_FAULT_DROP,		/* lost before the switch has it: nothing is
				 * done, and there is no reply */
	SIM_FAULT_DROP_REPLY,	/* carried out, and the reply is lost */
	SIM_FAULT_RC,		/* not carried out: answered a return code */
	SIM_FAULT_AS,		/* carried out, and answered, by the switch
				 * whose index is given in place of a return
				 * code: a message that is led to another
				 * component than the one it was for */
};

struct sim_fault {
	bool set;
	int sw;			/* a switch, or SIM_ANY */
	uint16_t opcode;
	unsigned int nth;	/* from 1 */
	unsigned int seen;
	int action;		/* enum sim_fault_action */
	uint16_t rc;
};

/* Where a request sent along a path ends */
enum sim_reach {
	SIM_REACHED,		/* at a switch, and its reply comes back */
	SIM_OVER_LIMIT,		/* more than SIM_MAX_LAYERS hops: Unsupported */
	SIM_GATED,		/* a hop is through a switch that is not the
				 * sender's: Unsupported */
	SIM_NO_PORT,		/* a hop out a port that is no PBR link:
				 * Invalid Input */
	SIM_NO_ENTRY,		/* a hop to a PID with no valid entry in the
				 * DRT: Invalid Input */
	SIM_DROPPED,		/* a hop to a PID that a later switch does not
				 * route: no reply */
	SIM_NO_RETURN,		/* at a switch, but its reply, or a refusal on
				 * the way, is not routed back: no reply */
	SIM_HOP_UNKNOWN,	/* a hop of a kind that is not modelled */
};

/* A request, as the simulator saw it */
struct sim_log_entry {
	unsigned int seq;	/* the command's number at the endpoint */
	uint16_t opcode;
	bool matched;		/* its tunnel is one of a path looked for */
	struct fmd_path path;	/* that path */
	int reach;		/* enum sim_reach */
	int sw;			/* the switch it reached, -1 if none */
	bool replied;		/* false: no reply */
	uint16_t rc;		/* the reply's return code */
	size_t payload_size;
	uint8_t payload[SIM_LOG_PAYLOAD]; /* the start of the request's */
};

struct sim_fabric {
	struct cxlmi_endpoint *ep;
	uint8_t fm_uuid[16];	/* the FM that sends the requests */

	int nsw;
	struct sim_switch sw[SIM_MAX_SWITCHES];	/* sw[0] is the endpoint's */

	struct sim_fault fault[SIM_MAX_FAULTS];

	/*
	 * A reply along a hop by PID is lost unless the switch that answers
	 * routes the PID of the FM, the primary FM PID of the first switch,
	 * back to the first switch as well as the PID of the switch that
	 * made the hop. Not set, only the latter is needed.
	 */
	bool fm_route;

	/* counters of requests */
	unsigned int handled;
	unsigned int unmatched;	/* a tunnel of no path looked for: Unsupported */
	unsigned int over_limit;
	unsigned int gated;	/* refused on the way, by a switch not ours */
	unsigned int invalid;	/* SIM_NO_PORT and SIM_NO_ENTRY */
	unsigned int lost;	/* no reply, for a route or for a fault */
	unsigned int unmodelled; /* an opcode the simulator has not: Unsupported */
	unsigned int over_size;	/* a request over the Maximum Supported Message
				 * Size of a switch it came to (Invalid Payload
				 * Length), or one whose response would be over
				 * a Response Message Limit (Invalid Input) */
	unsigned int faults;	/* faults that fired */

	/* the first SIM_LOG_MAX requests; nlog counts on past that */
	unsigned int nlog;
	struct sim_log_entry log[SIM_LOG_MAX];

	uint64_t routed[SIM_DRT_ENTRIES / 64]; /* DPIDs a DRT entry was set for */
	uint8_t rsp[0x4000];	/* the reply's payload */
};

/*
 * A fabric of no switches behind @ep, whose requests it answers from then
 * on, sent by the FM with @fm_uuid. NULL if there is no memory.
 */
struct sim_fabric *sim_new(struct cxlmi_endpoint *ep,
			   const uint8_t fm_uuid[16]);

/* @ep answers from its queued responses again; frees the fabric */
void sim_free(struct sim_fabric *sim);

/*
 * The command @opcode with the @in_size bytes at @in as its payload, given
 * to switch @sw as by its primary FM, with no tunnel, gate, fault or limit
 * and nothing logged or counted but what the command itself counts: for a
 * payload that libcxlmi does not make, one that is longer or shorter than
 * the command's. Returns the return code, with the size of the output
 * payload in @out_size if that is not NULL.
 */
uint16_t sim_raw(struct sim_fabric *sim, int sw, uint16_t opcode,
		 const uint8_t *in, size_t in_size, size_t *out_size);

/* The requests are from the FM with @fm_uuid from now on */
void sim_set_fm(struct sim_fabric *sim, const uint8_t fm_uuid[16]);

/*
 * Add a switch with @serial: no PID, no FM, no ports, one DRT with no
 * valid entry. The first one added is the endpoint's. Returns its index,
 * -1 if there is no room.
 */
int sim_add_switch(struct sim_fabric *sim, uint64_t serial);

/*
 * Add port @num of @type to switch @sw: no PID, no link, on DRT 0.
 * Returns the port, NULL if there is no room, no such switch, or the
 * switch has the port. A switch has the ports it is given, in that order,
 * as its PID targets (5703h): Target ID n is the nth port.
 */
struct sim_port *sim_add_port(struct sim_fabric *sim, int sw, uint8_t num,
			      enum sim_port_type type);

/* Port @num of switch @sw, NULL if it has none */
struct sim_port *sim_port(struct sim_fabric *sim, int sw, uint8_t num);

/*
 * A link, which is up, between Fabric Port @pa of switch @a and Fabric
 * Port @pb of switch @b. Returns 0, -1 if either is not a Fabric Port with
 * no link.
 */
int sim_link(struct sim_fabric *sim, int a, uint8_t pa, int b, uint8_t pb);

/*
 * The link of port @num of switch @sw is taken away, at both ends: each
 * is a Fabric Port with no link again, which keeps what it received, and
 * sim_link() can give it another.
 */
void sim_unlink(struct sim_fabric *sim, int sw, uint8_t num);

/*
 * The link of port @num of switch @sw goes down or comes up, at both
 * ends. A port keeps what it received over a link that is down: 5702h
 * reads "the latest" VDM (Section 7.7.13.3).
 */
void sim_link_set(struct sim_fabric *sim, int sw, uint8_t num, bool up);

/*
 * Give switch @sw the PID @pid and the primary FM @fm_pid, @fm_uuid, as a
 * Claim Ownership would have; @fm_pid SIM_PID_NONE for no primary FM
 * (@fm_uuid may then be NULL). The secondary FM is as it was.
 */
void sim_own(struct sim_fabric *sim, int sw, uint16_t pid, uint16_t fm_pid,
	     const uint8_t *fm_uuid);

/*
 * Switch @sw is reset: no PID, no primary or secondary FM, no PID on any
 * of its targets, no valid entry in its DRTs, and no VCS or vPPB bound to
 * a PID; its ports, links and the rest are as they were. Its ports send
 * a new Link Partner Info VDM, and those at the far ends of its links do.
 */
void sim_reset(struct sim_fabric *sim, int sw);

/* The PID of port @num of switch @sw becomes @pid */
void sim_port_pid(struct sim_fabric *sim, int sw, uint8_t num, uint16_t pid);

/*
 * Give switch @sw one more PID target, with no PID: listed after its ports
 * by Get PID Target List, with the Target ID @id, the Target Type @type,
 * the Instance ID @instance and the Physical Port ID @port, and assigned a
 * PID by a Configure PID Assignment that names @id and @instance. Returns
 * the target, NULL if the switch can hold no more.
 */
struct sim_target *sim_add_target(struct sim_fabric *sim, int sw, uint16_t id,
				  uint8_t type, uint8_t instance, uint8_t port);

/*
 * Give switch @sw the VCS @id, enabled, with the USP ID @usp and @nvppbs
 * vPPBs (1 to SIM_MAX_VPPBS), all unbound but vPPB 0 of a VCS whose USP ID
 * is no Fabric Port, which is bound to that port; and bound to no PID.
 * A Host Edge Port @usp is the port of that VCS from then on (the VCS ID
 * of its PID target). Returns the VCS, NULL if there is no room, no such
 * switch or port, or the switch has the VCS.
 */
struct sim_vcs *sim_add_vcs(struct sim_fabric *sim, int sw, uint8_t id,
			    uint8_t usp, int nvppbs);

/*
 * Give switch @sw @ndrts DRTs (1 to SIM_MAX_DRTS). Returns 0, -1 if it
 * cannot have that many, or a port uses one it would lose.
 */
int sim_set_drts(struct sim_fabric *sim, int sw, int ndrts);

/* Port @num of switch @sw uses DRT @drt. Returns 0 or -1. */
int sim_port_drt(struct sim_fabric *sim, int sw, uint8_t num, int drt);

/*
 * Entry @dpid of DRT @drt of switch @sw: of @type (enum sim_drt_type), to
 * @target. Returns 0, -1 if there is no such entry.
 */
int sim_drt_set(struct sim_fabric *sim, int sw, int drt, uint16_t dpid,
		uint8_t type, uint8_t target);

/*
 * Give switch @sw @nrgts RGTs (0 to SIM_MAX_RGTS; 0: none), whose entries
 * all have Egress Port[0] 0 alone, Random: DRT n is associated with RGT n
 * modulo @nrgts. A switch with RGTs supports the dynamic routing mode
 * Random if it was given none ("PBR switches that implement RGTs shall
 * support at least one of the three architected dynamic routing modes",
 * Section 7.7.6.3). Returns 0, -1 if it cannot have that many.
 */
int sim_set_rgts(struct sim_fabric *sim, int sw, int nrgts);

/* DRT @drt of switch @sw is associated with RGT @rgt. Returns 0 or -1. */
int sim_drt_rgt(struct sim_fabric *sim, int sw, int drt, int rgt);

/*
 * Entry @index of RGT @rgt of switch @sw: the @n (1 to SIM_RGT_PORTS)
 * ports of @ports, all primary, with the Dynamic Routing Mode @mode.
 * Returns 0, -1 if there is no such entry.
 */
int sim_rgt_set(struct sim_fabric *sim, int sw, int rgt, int index,
		const uint8_t *ports, int n, uint8_t mode);

/*
 * The valid ports of entry @index of RGT @rgt of switch @sw, into @ports
 * (room for SIM_RGT_PORTS): how many, -1 if there is no such entry
 */
int sim_rgt_ports(const struct sim_fabric *sim, int sw, int rgt, int index,
		  uint8_t *ports);

/*
 * A record in event log @log (0 Informational to 3 Fatal) of switch @sw,
 * with the Event Record Identifier @uuid and the @len bytes at @data from
 * 30h on, where the fields of its kind start. Returns its handle, which no
 * other record of that log of that switch has had; 0 if the log is full,
 * which then has overflowed, or if there is no such log.
 */
uint16_t sim_event(struct sim_fabric *sim, int sw, int log,
		   const uint8_t uuid[16], const uint8_t *data, size_t len);

/* How many records event log @log of switch @sw holds, -1 if none such */
int sim_events(const struct sim_fabric *sim, int sw, int log);

/*
 * The next @nth-th request (from 1) with @opcode that reaches switch @sw
 * (SIM_ANY for whichever) is treated as @action says; @rc is the return
 * code for SIM_FAULT_RC. It counts the requests that would have been
 * carried out: not those refused by the gate. A fault fires once. Returns
 * 0, -1 if there is no room for one more.
 */
int sim_fault(struct sim_fabric *sim, int sw, uint16_t opcode,
	      unsigned int nth, enum sim_fault_action action, uint16_t rc);

/*
 * Where a request the FM sends along @path ends, with the fabric as it
 * is. The switch it reaches is in @sw if that is not NULL, for SIM_REACHED
 * and for SIM_NO_RETURN when the request itself got there; -1 otherwise.
 * Nothing is counted or logged.
 */
enum sim_reach sim_route(const struct sim_fabric *sim,
			 const struct fmd_path *path, int *sw);

/*
 * The switch a message from the CCI of switch @from to the PID @dpid ends
 * at, as the DRTs route it: DRT 0 where it starts, and at each switch
 * after that the DRT of the port it came in. -1 if the first switch has no
 * valid entry for it, -2 if it is dropped further on (no valid entry, a
 * port that is no link, or a loop).
 */
int sim_walk(const struct sim_fabric *sim, int from, uint16_t dpid);

/* The log entry of the last request, NULL if none is kept */
const struct sim_log_entry *sim_last(const struct sim_fabric *sim);

/*
 * What has to hold of a fabric whatever its FM did to it, and of what it
 * was sent. Returns how many of these do not, 0 if all do, with the first
 * that does not in @why (which may be NULL):
 *
 * - every request came along a path the simulator looks for;
 * - none was sent through a switch that is not the FM's, and no switch
 *   refused a command as one of an FM that is not its primary: nothing but
 *   the five commands of Section 7.7.12.2 step 1 is sent before the claim;
 * - no request (of those the log has kept) made a hop to a PID that the
 *   DRTs did not carry there and back: a route is written before it is
 *   used;
 * - the forwarding dependencies of the DRTs as they are form no closed
 *   loop (Section 7.7.5.1): from a link, in one direction, to each link the
 *   switch at its far end sends on what came in by it. It sends on nothing
 *   that is for its own PID, nor what is for the PID of the Fabric Port it
 *   came in by, which that port takes ("received by an FPort that is bound
 *   to" the vUSP or vDSP it is for, Section 7.7.6.4). A DRT entry that is
 *   an RGT index sends it out each valid Egress Port of that RGT entry;
 * - an RGT entry of several ports that a DRT entry of a switch of the FM
 *   names has none that is no link (counted once for each DRT entry);
 * - each switch of the FM that the DRTs lead to from the first switch, by
 *   its PID, routes the PID of the first switch and that of the FM (the
 *   primary FM PID of the first switch) back to the first switch;
 * - no two of the FM's have one PID: the FM itself (the primary FM PID of
 *   the first switch), its switches and their ports, but for Fabric Ports
 *   of one switch, which may share one (Section 7.7.13.4). This counts as
 *   one thing, however many have a PID of another;
 * - the PID of a port of a switch of the FM that the first switch routes
 *   to, if the first switch has a valid entry for it, is carried to the
 *   port: no switch on the way has no valid entry for it or sends it out a
 *   port that is no link, and the switch of an edge port sends it out that
 *   port. That of a Fabric Port comes in by a port of its switch that has
 *   the PID (Section 7.7.6.4).
 */
int sim_check_invariants(const struct sim_fabric *sim, char *why, size_t len);

/*
 * What holds of a fabric once the FM has routed all of it, and not before:
 * the PID of each switch of the FM but the first is routed to it from the
 * first switch; the PID of each edge port of each switch of the FM is
 * routed to the port from the first switch; and the PID of each Fabric
 * Port that has a link to another switch of the FM is routed to it from
 * that switch (as in sim_check_invariants()). Returns how many are not,
 * with the first in @why (which may be NULL).
 */
int sim_check_routed(const struct sim_fabric *sim, char *why, size_t len);

#endif /* FMD_TESTS_PBR_SIM_H */

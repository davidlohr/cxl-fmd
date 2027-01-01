// SPDX-License-Identifier: BSD-3-Clause
/*
 * Tasks: operations a switch carries out in the background, and the
 * Dynamic Capacity adds and releases a host answers (src/dcd.c)
 *
 * "All binding operations are executed as background commands" (CXL r4.0
 * Section 7.6.7.2.2), and unbinding likewise. A switch answers Bind vPPB or
 * Unbind vPPB with Background Command Started, and the outcome is in
 * Background Operation Status (0002h): whether the operation is still in
 * progress, how far it is, and once it is complete its return code.
 *
 * A request that starts one does not wait for it. It is answered with 202
 * Accepted and a task, and the event loop asks the switch until the
 * operation is over. While it runs, a struct fmd_binding_op says what the
 * vPPB is becoming, since a vPPB being bound or unbound reads 01h; the task
 * frees it when the operation is over, however that is learnt, and the
 * Connection is then what the vPPB is. That the operation is over is
 * judged on the vPPB read again after the switch says it is, and only then
 * (task_complete()). What the vPPB read before the command is kept with
 * the op and the task: where the switch's word is not had, a vPPB that
 * reads what was asked shows the command done only if it did not read
 * that before it (task_judge()).
 *
 * The task is made before the command is sent (fmd_task_alloc()), so that
 * nothing the switch has started is left without one. A task whose switch
 * stops answering, while its vPPB reads 01h, is Interrupted and keeps its
 * op, until a read of the VCSs sees the vPPB settled (task_lost(),
 * fmd_tasks_reconcile()).
 *
 * A switch behind another, in a PBR fabric, is asked along its path
 * (fmd_switch_bg_status(), fmd_switch.path): Background Operation Status
 * is of "the interface from which this command was received" (Section
 * 8.2.10.1.2), which is the CCI of the switch the path leads to. A task
 * whose switch is no longer where its path leads is Interrupted with
 * nothing sent (fmd_tasks_poll()).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cxl-fmd.h"

/* finished tasks kept for a client to collect */
#define FMD_TASKS_KEPT 64
/* answers in a row that tell nothing before a task is lost (cxl-fmd's) */
#define FMD_TASK_TRIES 5

/* What the task's bind makes: its vPPB, port and LD, on its switch */
static void task_key(const struct fmd_task *task, struct fmd_bind_key *key)
{
	memset(key, 0, sizeof(*key));
	snprintf(key->switch_id, sizeof(key->switch_id), "%s", task->switch_id);
	key->vcs_id = task->vcs_id;
	key->vppb_id = task->vppb_id;
	key->port_id = task->port_id;
	key->ld_id = task->ld_id;
}

/* The task binds or unbinds @key: its vPPB, port, LD and Connection */
static void task_from_key(struct fmd_task *task, const struct fmd_bind_key *key)
{
	task->vcs_id = key->vcs_id;
	task->vppb_id = key->vppb_id;
	task->port_id = key->port_id;
	task->ld_id = key->ld_id;
	fmd_conn_id_format(key, task->connection_id, sizeof(task->connection_id));
}

/* The opcode of the task's command: Bind vPPB (5201h) or Unbind vPPB (5202h) */
static uint16_t task_opcode(const struct fmd_task *task)
{
	return task->kind == FMD_TASK_BIND ? 0x5201 : 0x5202;
}

void *(*fmd_task_calloc)(size_t nmemb, size_t size) = calloc;

/*
 * The next Task Id: "{boot}-{n}", n counting up from 1 in this run. With
 * the boot id of each run drawn at random, a monitor URI of an earlier run
 * answers 404 and is not given to another task (cxl-fmd's choice). A task
 * is named when it is made, before its command is sent, so that the
 * journal's record of the command carries the Id (src/journal.c); one
 * discarded leaves its number unused.
 */
void fmd_op_id(struct fmd_ctx *ctx, char *buf, size_t len)
{
	snprintf(buf, len, "%s-%d", ctx->topology.boot_id, ++ctx->task_next_id);
}

static void task_name(struct fmd_ctx *ctx, struct fmd_task *task)
{
	if (!task->id[0])
		fmd_op_id(ctx, task->id, sizeof(task->id));
}

struct fmd_task *fmd_task_alloc(struct fmd_ctx *ctx, enum fmd_task_kind kind,
				struct fmd_switch *sw,
				const struct fmd_bind_key *key)
{
	struct fmd_task *task = fmd_task_calloc(1, sizeof(*task));

	if (!task) {
		fmd_err(ctx, "%s: no task for the %s of vPPB %d in VCS %d: "
			"nothing is sent", sw->base.id,
			fmd_task_bind_verb(kind),
			key->vppb_id, key->vcs_id);
		return NULL;
	}
	task->kind = kind;
	task->state = FMD_TASK_RUNNING;
	task_from_key(task, key);
	snprintf(task->switch_id, sizeof(task->switch_id), "%s", sw->base.id);
	fmd_vppb_seen(sw, key->vcs_id, key->vppb_id, &task->before);
	task_name(ctx, task);
	return task;
}

static void task_free(struct fmd_task *task)
{
	if (task && task->dc) {
		free(task->dc->body);
		free(task->dc->req);
		free(task->dc->base);
		free(task->dc->done);
		free(task->dc->seen);
		free(task->dc);
	}
	if (task)
		free(task->pid);
	free(task);
}

void fmd_task_discard(struct fmd_task *task)
{
	task_free(task);
}

struct fmd_task *fmd_dc_task_new(struct fmd_ctx *ctx, enum fmd_task_kind kind)
{
	struct fmd_task *task = fmd_task_calloc(1, sizeof(*task));

	if (task)
		task->dc = fmd_task_calloc(1, sizeof(*task->dc));
	if (!task || !task->dc) {
		fmd_err(ctx, "no task for a Dynamic Capacity %s: nothing is sent",
			kind == FMD_TASK_DC_ADD ? "add" : "release");
		task_free(task);
		return NULL;
	}
	task->kind = kind;
	task->state = FMD_TASK_RUNNING;
	task->dc->host_id = -1;
	task_name(ctx, task);
	return task;
}

void fmd_dc_task_list(struct fmd_ctx *ctx, struct fmd_task *task)
{
	task_name(ctx, task);
	task->start = time(NULL);
	task->next = ctx->tasks;
	ctx->tasks = task;
	fmd_info(ctx, "Task %s: Dynamic Capacity %s for host %d of %s started",
		 task->id, task->kind == FMD_TASK_DC_ADD ? "add" : "release",
		 task->dc->host_id, task->dc->dev_id);
}

/* The task is over, Completed if @ok, else an Exception, for @message */
static void task_over(struct fmd_ctx *ctx, struct fmd_task *task, bool ok,
		      const char *message)
{
	task->state = ok ? FMD_TASK_COMPLETED : FMD_TASK_EXCEPTION;
	task->end = time(NULL);
	snprintf(task->message, sizeof(task->message), "%s", message);
	if (ok)
		fmd_info(ctx, "Task %s: %s", task->id, message);
	else
		fmd_err(ctx, "Task %s: %s", task->id, message);
}

static void task_end(struct fmd_ctx *ctx, struct fmd_task *task, bool ok,
		     const char *message)
{
	task_over(ctx, task, ok, message);
	fmd_journal_end(ctx, task->id, ok ? "Completed" : "Exception");
}

void fmd_dc_task_end(struct fmd_ctx *ctx, struct fmd_task *task, bool ok,
		     enum fmd_task_outcome outcome, const char *message)
{
	task->outcome = outcome;
	task_end(ctx, task, ok, message);
}

void fmd_task_end(struct fmd_ctx *ctx, struct fmd_task *task, bool ok,
		  enum fmd_task_outcome outcome, const char *message)
{
	task->outcome = outcome;
	task->percent = ok ? 100 : task->percent;
	task_end(ctx, task, ok, message);
}

void fmd_task_end_unknown(struct fmd_ctx *ctx, struct fmd_task *task,
			  const char *message)
{
	task->outcome = FMD_TASK_UNKNOWN;
	task_over(ctx, task, false, message);
	fmd_warn(ctx, "Task %s: its journal record is kept for the next start",
		 task->id);
}

void fmd_task_list(struct fmd_ctx *ctx, struct fmd_task *task)
{
	task_name(ctx, task);
	task->start = time(NULL);
	task->next = ctx->tasks;
	ctx->tasks = task;
}

struct fmd_task *fmd_task_activate(struct fmd_ctx *ctx, struct fmd_task *task,
				   uint8_t unbind_option)
{
	enum fmd_bind_op_kind op_kind = task->kind == FMD_TASK_BIND ?
					FMD_BIND_OP_BIND : FMD_BIND_OP_UNBIND;
	struct fmd_binding_op *op;
	struct fmd_bind_key key;

	task_key(task, &key);
	op = fmd_binding_op_find(ctx, key.switch_id, key.vcs_id, key.vppb_id);
	if (op && op->kind != op_kind) {
		fmd_binding_op_remove(ctx, op);
		op = NULL;
	}
	if (op)
		task->before = op->before;
	else
		op = fmd_binding_op_add(ctx, &key, op_kind, unbind_option, NULL,
					&task->before);
	if (!op) {
		/* nothing would say what the vPPB is becoming: the vPPB says */
		fmd_err(ctx, "%s: no task for the %s of vPPB %d in VCS %d",
			task->switch_id, fmd_task_bind_verb(task->kind),
			task->vppb_id, task->vcs_id);
		task_free(task);
		return NULL;
	}

	task_name(ctx, task);
	task->start = time(NULL);
	snprintf(op->task_id, sizeof(op->task_id), "%s", task->id);
	op->lost = false;

	task->next = ctx->tasks;
	ctx->tasks = task;

	if (task->before.read)
		fmd_info(ctx, "Task %s: %s of vPPB %d in VCS %d of %s started "
			 "(connection %s); the vPPB read %02xh, port %d, LD %d "
			 "before", task->id,
			 fmd_task_bind_verb(task->kind),
			 task->vppb_id, task->vcs_id, task->switch_id,
			 task->connection_id, task->before.status,
			 task->before.port_id, task->before.ld_id);
	else
		fmd_info(ctx, "Task %s: %s of vPPB %d in VCS %d of %s started "
			 "(connection %s); the vPPB was not read before",
			 task->id, fmd_task_bind_verb(task->kind),
			 task->vppb_id, task->vcs_id, task->switch_id,
			 task->connection_id);
	return task;
}

struct fmd_task *fmd_task_start(struct fmd_ctx *ctx, enum fmd_task_kind kind,
				struct fmd_switch *sw,
				const struct fmd_bind_key *key,
				uint8_t unbind_option)
{
	struct fmd_task *task = fmd_task_alloc(ctx, kind, sw, key);
	struct fmd_binding_op *op;

	if (task)
		return fmd_task_activate(ctx, task, unbind_option);
	/* nothing would follow it, or free the op: the vPPB says */
	op = fmd_binding_op_find(ctx, key->switch_id, key->vcs_id, key->vppb_id);
	if (op)
		fmd_binding_op_remove(ctx, op);
	return NULL;
}

/* The task is Interrupted: each op it follows is marked lost */
static void task_ops_lost(struct fmd_ctx *ctx, const struct fmd_task *task)
{
	struct fmd_binding_op *op;

	for (op = ctx->binding_ops; op; op = op->next) {
		if (!strcmp(op->task_id, task->id))
			op->lost = true;
	}
}

void fmd_task_interrupt(struct fmd_ctx *ctx, struct fmd_task *task,
			const char *message)
{
	task->state = FMD_TASK_INTERRUPTED;
	snprintf(task->message, sizeof(task->message), "%s", message);
	task_ops_lost(ctx, task);
	fmd_warn(ctx, "Task %s: Interrupted: %s", task->id, message);
}

/* The task is over: the op it followed goes, and the view reads the vPPB */
static void task_drop_op(struct fmd_ctx *ctx, struct fmd_task *task)
{
	struct fmd_binding_op *op;

	for (op = ctx->binding_ops; op; op = op->next) {
		if (!strcmp(op->task_id, task->id)) {
			fmd_binding_op_remove(ctx, op);
			return;
		}
	}
}

struct fmd_task *fmd_task_find(struct fmd_ctx *ctx, const char *id)
{
	struct fmd_task *task;

	if (!id)
		return NULL;
	for (task = ctx->tasks; task; task = task->next) {
		if (!strcmp(task->id, id))
			return task;
	}
	return NULL;
}

bool fmd_task_cancellable(const struct fmd_task *task)
{
	if (task && task->recovered)
		return task->state == FMD_TASK_RUNNING ||
		       task->state == FMD_TASK_INTERRUPTED;
	return task && fmd_task_is_dc(task) && task->state == FMD_TASK_RUNNING &&
	       (task->dc->unknown_send || task->dc->ref_held ||
		task->dc->ambiguous_record);
}

void fmd_task_remove(struct fmd_ctx *ctx, struct fmd_task *task)
{
	struct fmd_task **pp;

	for (pp = &ctx->tasks; *pp; pp = &(*pp)->next) {
		if (*pp == task) {
			*pp = task->next;
			/* a bind's or unbind's hold on its vPPB goes with it */
			if (fmd_task_is_vppb(task))
				task_drop_op(ctx, task);
			/* its device may yet log the host's answer to it */
			if (fmd_task_is_dc(task) && task->kind == FMD_TASK_DC_ADD &&
			    task->state == FMD_TASK_RUNNING)
				fmd_dc_add_unanswered(ctx, task);
			fmd_journal_end(ctx, task->id, "Deleted");
			task_free(task);
			return;
		}
	}
}

/* @task, made again from the journal, is listed under its earlier Id */
static void task_list_recovered(struct fmd_ctx *ctx, struct fmd_task *task,
				const char *id, bool unseen)
{
	snprintf(task->id, sizeof(task->id), "%s", id);
	task->recovered = true;
	task->unseen = unseen;
	task->start = time(NULL);
	task->next = ctx->tasks;
	ctx->tasks = task;
}

struct fmd_task *fmd_task_recover_vppb(struct fmd_ctx *ctx, const char *id,
				       enum fmd_task_kind kind,
				       const struct fmd_bind_key *key,
				       const struct fmd_vppb_seen *before,
				       uint8_t unbind_option, bool unseen)
{
	struct fmd_task *task = fmd_task_calloc(1, sizeof(*task));
	struct fmd_binding_op *op;

	if (!task)
		return NULL;
	task->kind = kind;
	task->state = FMD_TASK_INTERRUPTED;
	snprintf(task->switch_id, sizeof(task->switch_id), "%s", key->switch_id);
	task_from_key(task, key);
	task->before = *before;
	/* the op holds the vPPB, and says what it is becoming, as before */
	op = fmd_binding_op_find(ctx, key->switch_id, key->vcs_id, key->vppb_id);
	if (op)
		fmd_binding_op_remove(ctx, op);
	op = fmd_binding_op_add(ctx, key, kind == FMD_TASK_BIND ?
				FMD_BIND_OP_BIND : FMD_BIND_OP_UNBIND,
				unbind_option, id, before);
	if (!op) {
		task_free(task);
		return NULL;
	}
	op->lost = true;
	snprintf(task->message, sizeof(task->message), "Outcome unknown: cxl-fmd "
		 "restarted while this %s was under way, and %s; the vPPB is read "
		 "again until it settles, or a DELETE of the task monitor ends it",
		 fmd_task_bind_verb(kind), unseen ?
		 "the switch has not been seen since" :
		 "whether the switch carried it out is not known");
	task_list_recovered(ctx, task, id, unseen);
	fmd_warn(ctx, "Task %s: made again from the journal, Interrupted: %s",
		 task->id, task->message);
	return task;
}

struct fmd_task *fmd_task_recover_dc(struct fmd_ctx *ctx, const char *id,
				     enum fmd_task_kind kind,
				     struct fmd_dc_task *dc, bool unseen)
{
	struct fmd_task *task = fmd_task_calloc(1, sizeof(*task));

	if (!task)
		return NULL;
	task->kind = kind;
	/* followed as one whose response could not be read (dcd.c) */
	task->state = FMD_TASK_RUNNING;
	task->dc = dc;
	/* but for one the journal says the device accepted: held as it was */
	dc->unknown_send = !dc->accepted;
	dc->quiet_reads = 0;
	dc->quiet_ms = fmd_mono_ms();
	if (dc->accepted)
		snprintf(task->message, sizeof(task->message), "cxl-fmd restarted "
			 "after the device accepted the command%s; the task ends on "
			 "what the host shows, or on a DELETE of its monitor",
			 unseen ? ", and the device has not been seen since" : "");
	else
		snprintf(task->message, sizeof(task->message), "Outcome unknown: "
			 "cxl-fmd restarted after the command was sent, and %s; the "
			 "task ends on what the host shows, after %d reads %u s apart "
			 "that show nothing of it, or on a DELETE of its monitor",
			 unseen ? "the device has not been seen since" :
			 "whether the device carried it out is not known",
			 FMD_DC_QUIET_READS,
			 (unsigned int)(fmd_dc_quiet_floor_ms(ctx) / 1000) % 100000);
	task_list_recovered(ctx, task, id, unseen);
	fmd_warn(ctx, "Task %s: made again from the journal: %s", task->id,
		 task->message);
	return task;
}

bool fmd_tasks_follow(struct fmd_ctx *ctx, const struct fmd_switch *sw)
{
	struct fmd_task *task;

	for (task = ctx->tasks; task; task = task->next) {
		if (task->state != FMD_TASK_RUNNING || fmd_task_is_dc(task))
			continue;
		/* a PID binding asks the switch of the step it waits for */
		if (fmd_task_is_pid(task) ? fmd_pid_task_asks(ctx, task, sw) :
		    strcmp(task->switch_id, sw->base.id) == 0)
			return true;
	}
	return false;
}

bool fmd_tasks_running(struct fmd_ctx *ctx)
{
	struct fmd_task *task;
	bool running = false;

	/*
	 * A DC task on hardware is followed on the --event-poll timer, as
	 * its host is read then (fmd_dcd_retry_stale()); one of a mock, whose
	 * host answers on a turn of the loop, as a bind is.
	 */
	pthread_rwlock_rdlock(&ctx->fabric_lock);
	for (task = ctx->tasks; task && !running; task = task->next)
		running = task->state == FMD_TASK_RUNNING &&
			  (!fmd_task_is_dc(task) || fmd_is_mock(ctx));
	pthread_rwlock_unlock(&ctx->fabric_lock);

	return running;
}

static void task_finish(struct fmd_ctx *ctx, struct fmd_task *task, bool ok,
			const char *message)
{
	task->percent = ok ? 100 : task->percent;
	task_drop_op(ctx, task);
	task_end(ctx, task, ok, message);
}


/*
 * What the task's vPPB is now: the switch's VCSs are read again. @observed
 * is false when the task's VCS could not be read, so that what is known of
 * it is from before; a VCS that is gone was read as gone only if every VCS
 * was read (fmd_vcs_refresh()).
 */
static struct fmd_vppb *task_observe(struct fmd_ctx *ctx, struct fmd_task *task,
				     struct fmd_switch *sw, bool *observed)
{
	int rc = fmd_vcs_refresh(ctx, sw);
	struct fmd_vcs *vcs = fmd_switch_find_vcs(sw, task->vcs_id);

	*observed = vcs ? !vcs->stale : rc == 0;
	return vcs ? fmd_vcs_find_vppb(vcs, task->vppb_id) : NULL;
}

static void task_lost(struct fmd_ctx *ctx, struct fmd_task *task,
		      struct fmd_switch *sw, const char *message);

/*
 * The switch said the operation is over, and the vPPB, read again, does not
 * show it: it still reads 01h, or could not be read. The task goes on, and
 * the switch is asked again; after FMD_TASK_TRIES such answers in a row it
 * is lost.
 */
static void task_unseen(struct fmd_ctx *ctx, struct fmd_task *task,
			struct fmd_switch *sw, bool busy)
{
	fmd_warn(ctx, "Task %s: the switch says the %s is over, and vPPB %d of "
		 "VCS %d %s", task->id,
		 fmd_task_bind_verb(task->kind), task->vppb_id,
		 task->vcs_id, busy ? "still reads 01h (bind or unbind in progress)" :
		 "could not be read");
	if (++task->unobserved >= FMD_TASK_TRIES)
		task_lost(ctx, task, sw, busy ?
			  "The switch says the operation is over, and the vPPB "
			  "still reads in progress" :
			  "The switch says the operation is over, and the vPPB "
			  "could not be read");
}

/*
 * @task was followed without the switch's word on it, and its vPPB reads
 * what was asked (@what), as it did before the command, or nothing was
 * known of it then: whether the switch carried the command out is not
 * known. The Connection is what the vPPB is.
 */
static void task_unproven(struct fmd_ctx *ctx, struct fmd_task *task,
			  const char *what)
{
	char msg[sizeof(task->message)];

	task->percent = 100;
	task->rc = CXLMI_RET_SUCCESS;
	task->outcome = FMD_TASK_UNPROVEN;
	snprintf(msg, sizeof(msg), "The vPPB is %s, as it %s before %s was "
		 "sent, and the switch was not asked how it went: whether it "
		 "carried out the %s is not known", what,
		 task->before.read ? "was" : "may have been (it was not read)",
		 task->kind == FMD_TASK_BIND ? "Bind vPPB" : "Unbind vPPB",
		 fmd_task_bind_verb(task->kind));
	task_finish(ctx, task, false, msg);
}

/*
 * Whether a vPPB whose Binding Status, port and LD are @status, @port_id
 * and @ld_id holds what @task asks for: for a bind the port, and the LD for
 * 03h (Bound Port ID is "Valid only when Binding Status is 02h or 03h", and
 * Bound LD ID "Valid only when vPPB[Start vPPB] Binding Status is 03h",
 * Table 7-34); for an unbind, 00h.
 */
static bool task_asked(const struct fmd_task *task, uint8_t status,
		       uint8_t port_id, uint16_t ld_id)
{
	if (task->kind != FMD_TASK_BIND)
		return status == FMD_VPPB_UNBOUND;
	return port_id == task->port_id &&
		((task->ld_id == FMD_LD_NONE &&
		  status == FMD_VPPB_BOUND_PHYSICAL_PORT) ||
		 (task->ld_id != FMD_LD_NONE && status == FMD_VPPB_BOUND_LD &&
		  ld_id == task->ld_id));
}

/*
 * Whether the vPPB reading what @task asks for shows that the command did
 * it: only if it was read before the command and did not read that then.
 * A vPPB that held it already, or of which nothing was known, would read
 * the same had the switch never carried the command out (cxl-fmd's
 * reading).
 */
static bool task_changed_it(const struct fmd_task *task)
{
	return task->before.read &&
	       !task_asked(task, task->before.status, task->before.port_id,
			   task->before.ld_id);
}

/*
 * The outcome of @task, its vPPB read and not at 01h: @vppb, NULL if the
 * switch has no such vPPB. @rc and @logged_failed as task_complete().
 * @read_only: the switch could not be asked how it went, and the vPPB is
 * all there is to go by. Then a vPPB that reads what was asked shows it
 * done only if it did not before the command (task_changed_it()); if it
 * did, or was not read then, the task is an Exception whose outcome is not
 * known (cxl-fmd's choice). With the switch's return code, Success is the
 * switch's word, and the vPPB has to agree with it.
 */
static void task_judge(struct fmd_ctx *ctx, struct fmd_task *task,
		       const struct fmd_vppb *vppb, uint16_t rc,
		       bool logged_failed, bool read_only)
{
	bool failed = rc != CXLMI_RET_SUCCESS || logged_failed;
	const char *how = read_only ? " (read from the vPPB: the switch was "
				      "not asked how it went)" : "";
	char msg[sizeof(task->message)];

	task->percent = 100;
	/* how a failure is known: the monitor answers as the request would */
	task->rc = rc;
	task->outcome = rc != CXLMI_RET_SUCCESS ? FMD_TASK_RC : FMD_TASK_OBSERVED;

	if (task->kind == FMD_TASK_BIND) {
		/*
		 * Bound to what was asked: the port, and the LD for 03h. Bound
		 * Port ID is "Valid only when Binding Status is 02h or 03h",
		 * and Bound LD ID "Valid only when vPPB[Start vPPB] Binding
		 * Status is 03h" (Table 7-34).
		 */
		bool bound = vppb && task_asked(task, vppb->binding_status,
						vppb->bound_port_id,
						vppb->bound_ld_id);

		if (!failed && bound && read_only && !task_changed_it(task)) {
			task_unproven(ctx, task, "bound to what was asked");
			return;
		}
		if (!failed && bound) {
			struct fmd_bind_key key;

			task_key(task, &key);
			fmd_binding_mark_add(ctx, &key);
			task->binding_seq = fmd_binding_inst_seq(ctx, &key);
			snprintf(msg, sizeof(msg), "The vPPB is bound%s", how);
			task_finish(ctx, task, true, msg);
			return;
		}

		/* the host was never given the device: there is no connection */
		if (rc != CXLMI_RET_SUCCESS)
			snprintf(msg, sizeof(msg), "Bind vPPB failed: %s",
				 cxlmi_cmd_retcode_tostr(rc));
		else if (logged_failed)
			snprintf(msg, sizeof(msg), "Bind vPPB failed: the switch "
				 "logged it as failed");
		else if (read_only)
			snprintf(msg, sizeof(msg), "The vPPB is not bound to what "
				 "was asked%s", how);
		else
			snprintf(msg, sizeof(msg), "Bind vPPB completed and the "
				 "vPPB is not bound to what was asked");
		task_finish(ctx, task, false, msg);
		return;
	}

	/* unbind */
	if (!failed && (!vppb || vppb->binding_status == FMD_VPPB_UNBOUND) &&
	    read_only && !task_changed_it(task)) {
		task_unproven(ctx, task, "unbound");
		return;
	}
	if (!failed && (!vppb || vppb->binding_status == FMD_VPPB_UNBOUND)) {
		snprintf(msg, sizeof(msg), "The vPPB is unbound%s", how);
		task_finish(ctx, task, true, msg);
		return;
	}

	/* the host still has the device, and the connection stands */
	if (rc != CXLMI_RET_SUCCESS)
		snprintf(msg, sizeof(msg), "Unbind vPPB failed: %s",
			 cxlmi_cmd_retcode_tostr(rc));
	else if (logged_failed)
		snprintf(msg, sizeof(msg), "Unbind vPPB failed: the switch "
			 "logged it as failed");
	else if (read_only)
		snprintf(msg, sizeof(msg), "The vPPB is still bound%s", how);
	else
		snprintf(msg, sizeof(msg), "Unbind vPPB completed and the vPPB "
			 "is still bound");
	/*
	 * The switch did not say the unbind failed: it may have unbound,
	 * and something else bound the vPPB to the same again since. It is
	 * not known to be the binding there was.
	 */
	if (rc == CXLMI_RET_SUCCESS && !logged_failed) {
		struct fmd_bind_key key;

		task_key(task, &key);
		fmd_binding_unknown(ctx, &key);
	}
	task_finish(ctx, task, false, msg);
}

/*
 * The outcome of one task whose operation the switch says is over, with
 * return code @rc. @logged_failed: the switch recorded it as failed, with
 * no return code known.
 *
 * Judged on the vPPB as it is read now, and only then (cxl-fmd's choice):
 * a vPPB that still reads 01h is still being bound or unbound, and one that
 * could not be read says nothing either way, so the task goes on. Success
 * is not taken without a vPPB that shows it; a failure the switch reported
 * is taken without one, unless the vPPB reads 01h.
 */
static void task_complete(struct fmd_ctx *ctx, struct fmd_task *task,
			  struct fmd_switch *sw, uint16_t rc, bool logged_failed)
{
	bool failed = rc != CXLMI_RET_SUCCESS || logged_failed;
	struct fmd_vppb *vppb;
	bool observed, busy;

	/* what the switch has now */
	vppb = task_observe(ctx, task, sw, &observed);
	busy = observed && vppb && vppb->binding_status == FMD_VPPB_BUSY;
	if (busy || (!observed && !failed)) {
		task_unseen(ctx, task, sw, busy);
		return;
	}
	task_judge(ctx, task, vppb, rc, logged_failed, false);
}

/*
 * Whether a Binding Change record whose vPPB Binding Status, Port ID and LD
 * ID are @status, @port_id and @ld_id can be the end of @task's operation.
 * Of a Binding Change, 33h "contains the updated binding state of a vPPB
 * following the binding change. Successful bind and unbind operations
 * generate events to the Informational Event Log. Failed bind and unbind
 * operations generate events to the Warning Event Log" (Table 7-80), and
 * 34h and 35h likewise. Nothing in a record says which command it is of
 * (an earlier unbind of the same vPPB, or another FM's bind), so the fields
 * are used to turn a record away, never to decide an outcome (cxl-fmd's
 * choice): a successful one fits only if it shows what the task asked
 * for, a failed one only if it does not, and neither if it shows 01h.
 */
static bool record_fits(const struct fmd_task *task, bool failed,
			uint8_t status, uint8_t port_id, uint8_t ld_id)
{
	bool asked;

	if (status == FMD_VPPB_BUSY)
		return false;
	asked = task_asked(task, status, port_id, ld_id);
	return failed ? !asked : asked;
}

/*
 * The switch has recorded a Binding Change of a vPPB. If a task is following
 * a bind or unbind of it, and the record fits it (record_fits()), this is
 * its end, and the switch's own word on how it went: "Failed bind and
 * unbind operations generate events to the Warning Event Log" (Table 7-80).
 * The record has no return code: that is in Background Operation Status,
 * if the switch has run nothing since. The task is still judged on the vPPB
 * read again (task_complete()).
 */
bool fmd_task_binding_changed(struct fmd_ctx *ctx, struct fmd_switch *sw,
			      uint8_t vcs_id, uint8_t vppb_id, bool failed,
			      uint8_t status, uint8_t port_id, uint8_t ld_id)
{
	struct fmd_task *task;
	uint16_t rc = CXLMI_RET_SUCCESS;

	for (task = ctx->tasks; task; task = task->next) {
		if (task->state != FMD_TASK_RUNNING || !fmd_task_is_vppb(task) ||
		    task->vcs_id != vcs_id || task->vppb_id != vppb_id ||
		    strcmp(task->switch_id, sw->base.id) != 0)
			continue;

		if (!record_fits(task, failed, status, port_id, ld_id)) {
			fmd_info(ctx, "Task %s: a Binding Change of vPPB %d of "
				 "VCS %d (%02xh, port %d, LD %d) that is not "
				 "the end of its %s", task->id, vppb_id, vcs_id,
				 status, port_id, ld_id,
				 fmd_task_bind_verb(task->kind));
			return false;
		}
		/*
		 * A successful one that shows what the vPPB held before the
		 * command, or when nothing was known of it then, can be of
		 * an earlier bind or unbind: the switch is asked instead.
		 */
		if (!failed && !task_changed_it(task)) {
			fmd_info(ctx, "Task %s: a Binding Change of vPPB %d of "
				 "VCS %d (%02xh, port %d, LD %d) that the vPPB "
				 "%s before the %s: not taken as its end",
				 task->id, vppb_id, vcs_id, status, port_id,
				 ld_id, task->before.read ? "showed" :
				 "may have shown (it was not read)",
				 fmd_task_bind_verb(task->kind));
			return false;
		}
		if (failed) {
			int percent;

			if (fmd_switch_bg_status(ctx, sw, task_opcode(task),
						 &percent, &rc) != 0)
				rc = CXLMI_RET_SUCCESS;
		}
		task_complete(ctx, task, sw, rc, failed);
		return true;
	}
	return false;
}

/*
 * A task whose switch does not answer how its operation is going. The vPPB
 * is read again: one that no longer reads 01h says how it went (rc is not
 * known). Otherwise the task is Interrupted: Task_v1 has "the task has been
 * interrupted but is expected to restart and is therefore not complete".
 * Its op is kept, so its Connection is still Starting or Updating and a
 * DELETE of it is still refused, and fmd_tasks_reconcile() ends it on the
 * first read of the VCSs, by the events, the --rescan timer or a request,
 * that sees the vPPB settled (cxl-fmd's choice). The switch is not asked
 * about it again: Return Code is "Only valid when Percentage Complete =
 * 100" (Table 8-217), and the switch may have run another command since.
 * @sw NULL: the switch is gone, and so is what the task followed.
 */
static void task_lost(struct fmd_ctx *ctx, struct fmd_task *task,
		      struct fmd_switch *sw, const char *message)
{
	struct fmd_vppb *vppb;
	bool observed;

	if (!sw) {
		/* whether it bound or unbound before it went is not known */
		task->outcome = FMD_TASK_UNKNOWN;
		task_finish(ctx, task, false, message);
		return;
	}

	vppb = task_observe(ctx, task, sw, &observed);
	if (observed && (!vppb || vppb->binding_status != FMD_VPPB_BUSY)) {
		task_judge(ctx, task, vppb, CXLMI_RET_SUCCESS, false, true);
		return;
	}

	task->state = FMD_TASK_INTERRUPTED;
	snprintf(task->message, sizeof(task->message), "%s; the vPPB is read "
		 "again until it settles", message);
	task_ops_lost(ctx, task);
	fmd_err(ctx, "Task %s: Interrupted: %s (the vPPB %s)", task->id,
		task->message, observed ? "reads 01h" : "could not be read");
}

void fmd_tasks_reconcile(struct fmd_ctx *ctx, struct fmd_switch *sw,
			 int refresh_rc)
{
	struct fmd_task *task;

	for (task = ctx->tasks; task; task = task->next) {
		struct fmd_vcs *vcs;
		struct fmd_vppb *vppb;

		if (task->state != FMD_TASK_INTERRUPTED || !fmd_task_is_vppb(task) ||
		    strcmp(task->switch_id, sw->base.id) != 0)
			continue;
		vcs = fmd_switch_find_vcs(sw, task->vcs_id);
		if (vcs ? vcs->stale : refresh_rc != 0)
			continue;
		vppb = vcs ? fmd_vcs_find_vppb(vcs, task->vppb_id) : NULL;
		if (vppb && vppb->binding_status == FMD_VPPB_BUSY)
			continue;
		task_judge(ctx, task, vppb, CXLMI_RET_SUCCESS, false, true);
	}
}

/* forget the oldest finished tasks beyond the number kept */
static void tasks_prune(struct fmd_ctx *ctx)
{
	struct fmd_task **pp = &ctx->tasks;
	int finished = 0;

	/* the list is newest first */
	while (*pp) {
		struct fmd_task *task = *pp;

		if ((task->state == FMD_TASK_COMPLETED ||
		     task->state == FMD_TASK_EXCEPTION) &&
		    ++finished > FMD_TASKS_KEPT) {
			*pp = task->next;
			task_free(task);
			continue;
		}
		pp = &task->next;
	}
}

/*
 * Ask each switch with an operation under way how it is doing, and end the
 * Interrupted tasks of a switch that is gone. Called from
 * the event loop, which has the fabric to itself while it does: commands
 * are sent, and the VCS tables and connections change.
 */
void fmd_tasks_poll(struct fmd_ctx *ctx)
{
	struct fmd_task *task;
	bool open = false;

	pthread_rwlock_rdlock(&ctx->fabric_lock);
	for (task = ctx->tasks; task && !open; task = task->next)
		open = task->state == FMD_TASK_RUNNING ||
		       task->state == FMD_TASK_INTERRUPTED;
	pthread_rwlock_unlock(&ctx->fabric_lock);
	if (!open) {
		/* a mock host is read again with no task to wait for it, too */
		if (unlikely(fmd_is_mock(ctx))) {
			pthread_rwlock_wrlock(&ctx->fabric_lock);
			fmd_dc_mock_reread(ctx);
			pthread_rwlock_unlock(&ctx->fabric_lock);
		}
		return;
	}

	pthread_rwlock_wrlock(&ctx->fabric_lock);
	/* the Dynamic Capacity tasks: what their hosts have done */
	fmd_dc_tasks_poll(ctx);
	for (task = ctx->tasks; task; task = task->next) {
		struct fmd_switch *sw;
		uint16_t rc = 0;
		int percent = 0, status;

		if ((task->state != FMD_TASK_RUNNING &&
		     task->state != FMD_TASK_INTERRUPTED) || fmd_task_is_dc(task))
			continue;
		/* a PID binding: the switch of the step under way */
		if (fmd_task_is_pid(task)) {
			if (task->state == FMD_TASK_RUNNING)
				fmd_pid_task_poll(ctx, task);
			continue;
		}

		sw = fmd_topology_find_switch(&ctx->topology, task->switch_id);
		/*
		 * One made again from the journal waits for its switch, which
		 * may not be found yet, or for a DELETE of its monitor
		 */
		if (!sw && task->recovered)
			continue;
		if (!sw) {
			task_lost(ctx, task, NULL, "The switch is gone");
			continue;
		}
		task->unseen = false;
		/* one that is Interrupted waits for a read of the VCSs */
		if (task->state == FMD_TASK_INTERRUPTED)
			continue;
		/*
		 * A switch behind another that is not where its path leads
		 * (fmd_pbr_path_check()) is not asked: what answers there is
		 * another component, and its background operation, if it has
		 * one, is not this task's. Nor is the vPPB read, as
		 * task_lost() would. The task waits as one that is lost does,
		 * for the switch to be found and its VCSs read again.
		 */
		if (sw->pbr.unreachable) {
			fmd_task_interrupt(ctx, task, "The switch is not where "
					   "it was found; the vPPB is read "
					   "again when the switch is found");
			continue;
		}
		/*
		 * Nor a PBR switch that is not this FM's now (another FM
		 * has taken it, or it was reset: fmd_pbr_recheck()):
		 * Background Operation Status is not a command it accepts
		 * from this FM. Interrupted, as one on a switch no longer
		 * reached is.
		 */
		if (fmd_pbr_observe_only(sw)) {
			fmd_task_interrupt(ctx, task, "The switch is not this "
					   "Fabric Manager's now; the vPPB is "
					   "read again if it is");
			continue;
		}

		status = fmd_switch_bg_status(ctx, sw, task_opcode(task),
					      &percent, &rc);
		if (status < 0) {
			/* a switch that cannot be asked, several times over */
			if (++task->failed_polls >= FMD_TASK_TRIES)
				task_lost(ctx, task, sw, "The switch does not "
					  "answer Background Operation Status");
			continue;
		}
		task->failed_polls = 0;
		if (status == 0) {
			task_complete(ctx, task, sw, rc, false);
			continue;
		}
		/* in progress: the switch is working on it */
		task->percent = percent;
		task->unobserved = 0;
	}
	tasks_prune(ctx);
	pthread_rwlock_unlock(&ctx->fabric_lock);
}

void fmd_tasks_free(struct fmd_ctx *ctx)
{
	while (ctx->tasks) {
		struct fmd_task *task = ctx->tasks;

		ctx->tasks = task->next;
		task_free(task);
	}
}

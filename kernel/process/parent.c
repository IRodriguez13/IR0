/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Parent/child relationship policy shared by every ISA.
 */

#include "process_internal.h"
#include <ir0/process_exit.h>
#include <ir0/signals.h>

/*
 * Linux forget_original_parent() sends the child's pdeath_signal before
 * the ppid changes. 0 means the child asked for none.
 */
static void process_send_pdeathsig(process_t *dying)
{
	process_t *child;

	if (!dying)
		return;

	for (child = process_list; child; child = child->next)
	{
		int sig;

		if (child == dying || child->ppid != dying->task.pid)
			continue;
		if (!process_is_alive(child))
			continue;
		sig = child->pdeathsig;
		if (!valid_signal(sig))
			continue;
		(void)send_signal((int)child->task.pid, sig);
	}
}

/*
 * Tell @parent that its child @child exited: SIGCHLD, and wake a wait4
 * blocked on it (Linux do_notify_parent()).
 */
static void process_notify_parent(process_t *parent, process_t *child)
{
	const struct process_exit_services *ops = process_exit_services();

	if (ops && ops->notify_signal)
		(void)ops->notify_signal(parent->task.pid, SIGCHLD);
	if (parent->state == PROCESS_BLOCKED || process_wait_blocked(parent))
		process_wait_wake_blocked_parent(parent, child);
}

/*
 * Linux find_new_reaper(): the nearest live ancestor of @dying that set
 * PR_SET_CHILD_SUBREAPER, or NULL when init adopts the orphans.
 */
static process_t *process_find_child_subreaper(const process_t *dying)
{
	pid_t ppid = dying->ppid;
	int depth;

	for (depth = 0; ppid > 1 && depth < pid_max; depth++)
	{
		process_t *p = process_find_by_pid(ppid);

		if (!p || p == dying)
			return NULL;
		if (p->is_child_subreaper && process_is_alive(p))
			return p;
		ppid = p->ppid;
	}
	return NULL;
}

/*
 * A subreaper adopts every child, zombies included, and is notified of
 * each zombie so that its wait4 reaps them (Linux reparent_leader()).
 */
static void process_reparent_to_subreaper(process_t *dying, process_t *reaper)
{
	process_t *child;

	for (child = process_list; child; child = child->next)
	{
		if (child == dying || child == reaper ||
		    child->ppid != dying->task.pid)
			continue;
		child->ppid = reaper->task.pid;
		if (process_lifecycle_exit_reportable(child))
			process_notify_parent(reaper, child);
	}
}

void process_reparent_children(process_t *dying_parent)
{
	process_t *init;
	process_t *reaper;

	if (!dying_parent)
		return;

	process_send_pdeathsig(dying_parent);

	reaper = process_find_child_subreaper(dying_parent);
	if (reaper)
	{
		process_reparent_to_subreaper(dying_parent, reaper);
		return;
	}

	/* Init adopts the live children; the zombies are reaped here. */
	process_reap_zombies(dying_parent);
	init = process_find_by_pid(1);
	if (!init || init == dying_parent || !process_is_alive(init))
		init = NULL;

	/* No suitable init (including PID 1 exit): detach instead. */
	(void)process_lifecycle_reparent(process_list, dying_parent, init);
}

void process_notify_parent_of_exit(process_t *dying)
{
	process_t *parent = NULL;
	int parent_state_before = -1;

	if (!dying)
		return;

	if (dying->ppid > 0) {
		parent = process_find_by_pid(dying->ppid);
		if (parent)
			parent_state_before = parent->state;
		if (parent && parent->state != PROCESS_ZOMBIE)
		{
			process_notify_parent(parent, dying);
		}
		else
		{
			/* A missing/dead parent delegates reaping to init. */
			dying->ppid = 1;
			parent = process_find_by_pid(1);
			if (parent)
			{
				if (parent_state_before == -1)
					parent_state_before = parent->state;
				process_notify_parent(parent, dying);
			}
			else
			{
				dying->ppid = 0;
			}
		}
	}

	wait_exit_audit_process_exit(dying, parent, parent_state_before);
}

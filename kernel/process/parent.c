/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Parent/child relationship policy shared by every ISA.
 */

#include "process_internal.h"
#include <ir0/clock.h>
#include <ir0/process_exit.h>
#include <ir0/ptrace.h>
#include <ir0/signals.h>
#include <ir0/user_namespace.h>
#include <ir0/wait_status.h>
#include <string.h>

/*
 * prctl(PR_SET_PDEATHSIG): the thread that forked a child is gone. 0 means
 * the child asked for no signal.
 */
static void process_send_pdeathsig(const process_t *dying)
{
	process_t *child;

	for (child = process_list; child; child = child->next)
	{
		if (child == dying || child->parent_tid != dying->task.pid)
			continue;
		/* Its pid is free for another thread from now on. */
		child->parent_tid = child->ppid;
		if (process_is_alive(child) && valid_signal(child->pdeathsig))
			(void)send_signal_locked(child->pdeathsig, NULL,
						 child, 1);
	}
}

/*
 * The SIGCHLD siginfo of @child: which process, its real uid, what
 * happened (@code, a CLD_*), its @status and the CPU time it used.
 * Registry lock held.
 */
static void child_sigchld_info(siginfo_t *info, const process_t *child,
			       const process_t *parent, int code, int status)
{
	struct task_usage used;

	process_group_usage(child, &used, NULL);
	memset(info, 0, sizeof(*info));
	info->si_signo = SIGCHLD;
	info->si_code = code;
	/* Linux do_notify_parent(): the child as the parent's namespace sees it. */
	info->_sifields._sigchld.si_pid =
		pid_nr_ns_locked(child->task.pid, task_active_pid_ns(parent));
	info->_sifields._sigchld.si_uid =
		from_kuid_munged(parent->user_ns, child->uid);
	info->_sifields._sigchld.si_status = status;
	info->_sifields._sigchld.si_utime =
		(int64_t)jiffies_to_clock_t(used.utime);
	info->_sifields._sigchld.si_stime =
		(int64_t)jiffies_to_clock_t(used.stime);
}

/*
 * Tell @parent that its child @child exited: SIGCHLD with how it ended,
 * and wake the threads of it that wait for @child (Linux
 * do_notify_parent()). 1 if nobody has to collect it: the parent does not
 * care, and its waits look again at the children it has left.
 */
static int process_notify_parent(process_t *parent, process_t *child)
{
	const int autoreap = !ptrace_tracer(child) && sigchld_autoreaps(parent);
	int word = process_child_wait_status_word(child);
	siginfo_t info;
	process_t *t;

	if (WIFEXITED(word))
		child_sigchld_info(&info, child, parent, CLD_EXITED,
				   WEXITSTATUS(word));
	else
		child_sigchld_info(&info, child, parent,
				   (word & 0x80) ? CLD_DUMPED : CLD_KILLED,
				   WTERMSIG(word));
	(void)send_signal_locked(SIGCHLD, &info, parent, 1);
	process_wait_wake_blocked_parent(parent, child);
	for (t = autoreap ? process_list : NULL; t; t = t->next)
	{
		if (t->tgid == parent->tgid && process_wait_blocked(t))
			wake_up_process(t);
	}
	return autoreap;
}

void do_notify_parent_cldstop(process_t *leader, int why)
{
	process_t *parent = leader->ppid > 0 ? find_task_by_pid(leader->ppid)
					     : NULL;
	siginfo_t info;

	if (!parent)
		return;
	if (parent->sighand &&
	    !(parent->sighand->action[SIGCHLD].flags & SA_NOCLDSTOP))
	{
		child_sigchld_info(&info, leader, parent, why,
				   why == CLD_CONTINUED ? SIGCONT
							: leader->jobctl_stop_sig);
		(void)send_signal_locked(SIGCHLD, &info, parent, 1);
	}
	process_wait_wake_blocked_parent(parent, leader);
}

/*
 * Linux find_new_reaper(): the nearest live ancestor of @dying in its pid
 * namespace that set PR_SET_CHILD_SUBREAPER, or NULL when the init adopts
 * the orphans. The walk stops at the first ancestor of another level: one
 * above the namespace never adopts its tasks.
 */
static process_t *process_find_child_subreaper(const process_t *dying)
{
	unsigned int level = task_active_pid_ns(dying)->level;
	pid_t ppid = dying->ppid;

	while (ppid > 1)
	{
		process_t *p = find_task_by_pid(ppid);

		if (!p || p->tgid == dying->tgid ||
		    task_active_pid_ns(p)->level != level)
			return NULL;
		if (p->is_child_subreaper && !process_group_dead(p))
			return p;
		ppid = p->ppid;
	}
	return NULL;
}

process_t *process_reparent_children(process_t *dying)
{
	process_t *released = NULL;
	process_t *reaper;
	process_t *child;
	process_t *next;
	int adopted;
	int ended;

	process_send_pdeathsig(dying);
	if (!process_group_dead(dying))
		return NULL;
	reaper = process_find_child_subreaper(dying);
	if (!reaper)
	{
		/*
		 * Linux find_child_reaper(): the init of its pid namespace,
		 * which reaps them itself while it takes the namespace down.
		 */
		struct pid_namespace *ns = task_active_pid_ns(dying);

		if (ns->level > 0 && ns->child_reaper != dying->tgid)
			reaper = find_task_by_pid(ns->child_reaper);
	}
	adopted = reaper != NULL;
	if (!reaper)
		reaper = find_task_by_pid(1);
	/* No suitable init (its own exit included): detach instead. */
	if (reaper && (reaper->tgid == dying->tgid || process_group_dead(reaper)))
		reaper = NULL;

	for (child = process_list; child; child = next)
	{
		next = child->next;
		if (child->tgid == dying->tgid || child->ppid != dying->tgid)
			continue;
		/* One that another process traces ended only for that one yet. */
		ended = child->task.pid == child->tgid &&
			!ptrace_traced_by_other(child, dying->tgid) &&
			process_lifecycle_exit_reportable(child);
		if (ended && ptrace_tracer(child))
			ptrace_unlink(child, 0);
		if (!adopted && ended)
		{
			process_unlink(child);
			child->next = released;
			released = child;
			continue;
		}
		child->ppid = reaper ? reaper->tgid : 0;
		child->parent_tid = child->ppid;
		/* A subreaper reaps the zombies it adopts (reparent_leader()). */
		if (ended && reaper && process_notify_parent(reaper, child))
		{
			process_unlink(child);
			child->next = released;
			released = child;
		}
	}
	return released;
}

int process_notify_tracer_of_exit(process_t *p)
{
	pid_t tgid = ptrace_tracer(p);
	process_t *tracer = tgid ? find_task_by_pid(tgid) : NULL;

	if (!tgid)
		return 0;
	/* One that left before this new task was listed lets it go. */
	if (!tracer || process_group_dead(tracer))
	{
		ptrace_unlink(p, 0);
		return 0;
	}
	(void)process_notify_parent(tracer, p);
	return 1;
}

int process_notify_parent_of_exit(process_t *dying)
{
	process_t *parent;

	if (dying->ppid <= 0)
		return 0;
	parent = find_task_by_pid(dying->ppid);
	if (!parent || process_group_dead(parent))
	{
		/* A missing or dead parent leaves the reaping to init. */
		dying->ppid = 1;
		parent = find_task_by_pid(1);
	}
	if (parent)
		return process_notify_parent(parent, dying);
	dying->ppid = 0;
	return 0;
}

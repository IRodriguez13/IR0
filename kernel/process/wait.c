/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: wait.c
 * Description: wait4, zombie reaping and parent blocking policy.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "process_internal.h"
#include <ir0/wait_status.h>
#include <ir0/ptrace.h>
#include <ir0/ktm/checkpoint.h>

/*
 * Linux release_task(), first half: the zombie leaves the task list, so no
 * lookup finds it. Registry lock held; process_put_released() follows once
 * the lock is dropped. Nonzero when @p is no zombie or someone reaped it.
 */
static int process_release_locked(process_t *p)
{
	int ret = process_lifecycle_prepare_reap(p);

	if (ret == 0)
		ret = process_unlink(p);
	if (ret == 0)
	{
		process_lifecycle_publish_reaped(p);
		/* A pidfd on it hangs up (Linux pidfd_poll()). */
		wake_up(&p->wait_pidfd);
	}
	return ret;
}

/*
 * Second half: drop the registry references of the tasks on @list. The
 * stacks and the scheduler reference of a task that ended itself go in its
 * last finish_task_switch(); the reaper releases those of the tasks ended
 * off-CPU once they are off every CPU (lifetime.c). Nothing a CPU may still
 * run on is freed.
 */
void process_put_released(process_t *list)
{
	process_t *next;

	process_release_dead_off_cpu();
	for (; list; list = next)
	{
		next = list->next;
		list->next = NULL;
		KTM_CHECKPOINT(KTM_CP_PROCESS_REAP);
		put_task_struct(list);
	}
}

void process_reap_zombie_children(process_t *parent)
{
	process_t *released = NULL;
	process_t *next;
	process_t *p;
	uint64_t flags = process_registry_lock();

	for (p = process_list; p; p = next)
	{
		next = p->next;
		if (p->tgid == parent->tgid ||
		    !process_lifecycle_child_matches(parent, p, -1) ||
		    !process_lifecycle_exit_reportable(p) ||
		    ptrace_traced_by_other(p, parent->tgid))
			continue;
		/* A tracee: a thread is released, its process may be next. */
		if (p->task.pid != p->tgid || p->ppid != parent->tgid)
		{
			ptrace_unlink(p, 0);
			released = process_exit_report(p, released);
			next = process_list;
		}
		else if (process_release_locked(p) == 0)
		{
			p->next = released;
			released = p;
		}
	}
	process_registry_unlock(flags);
	process_put_released(released);
}

int process_wait_for_threads(process_t *self, int released, uint64_t *flags)
{
	const process_t *t;

	/* Blocked before the test: the last thread's end wakes it. */
	set_current_state(PROCESS_BLOCKED);
	for (t = process_list; t; t = t->next)
	{
		if (t != self && t->tgid == self->tgid &&
		    ((released && t->task.pid != t->tgid) || !process_is_zombie(t)))
			break;
	}
	if (!t)
	{
		__set_current_state(PROCESS_RUNNING);
		return 0;
	}
	process_registry_unlock(*flags);
	schedule();
	*flags = process_registry_lock();
	return 1;
}

/* The execve(2) or core dump that waits for @dying's group to end. */
static void process_wake_group_exec(const process_t *dying)
{
	process_t *t;

	for (t = process_list; t; t = t->next)
	{
		if (t->tgid == dying->tgid && t->signal &&
		    t->signal->group_exec_task == t)
			wake_up_process(t);
	}
}

/*
 * Tell of the end of zombie @p: its tracer, which collects it first, or the
 * parent of its group once the group is gone (Linux exit_notify(), and
 * __ptrace_detach() for one that lost its tracer). A thread without a tracer
 * is released. Registry lock held; @released with the tasks to put.
 */
process_t *process_exit_report(process_t *p, process_t *released)
{
	process_t *leader = p;

	process_wake_group_exec(p);
	if (p->task.pid != p->tgid)
	{
		if (process_notify_tracer_of_exit(p))
			return released;
		process_thread_usage_keep(p);
		if (process_release_locked(p) == 0)
		{
			p->next = released;
			released = p;
		}
		/* The last thread out lets wait(2) report the exited leader. */
		leader = find_task_by_pid(p->tgid);
	}
	/* Linux delay_group_leader(): the parent hears when the group is gone. */
	if (process_lifecycle_exit_reportable(leader))
	{
		if (leader != p)
			wake_up(&leader->wait_pidfd);
		if (!process_notify_tracer_of_exit(leader) &&
		    process_notify_parent_of_exit(leader) &&
		    process_release_locked(leader) == 0)
		{
			leader->next = released;
			released = leader;
		}
	}
	return released;
}

/* Body of process_exit_notify(); returns the tasks to put. */
static process_t *process_exit_notify_locked(process_t *dying)
{
	process_t *released = process_reparent_children(dying);
	process_t *leader;

	/* After its children have the parent that is told. */
	if (process_group_dead(dying))
		released = exit_ptrace(dying, released);
	released = process_exit_report(dying, released);
	leader = find_task_by_pid(dying->tgid);
	if (leader)
		signal_group_stop_check(leader);
	/* Linux do_notify_pidfd(): a pidfd on the thread reads its end. */
	wake_up(&dying->wait_pidfd);
	return released;
}

void process_exit_notify(process_t *dying)
{
	process_t *released;
	uint64_t flags;

	if (!dying)
		return;
	flags = process_registry_lock();
	released = process_exit_notify_locked(dying);
	process_registry_unlock(flags);
	process_put_released(released);
}

void process_publish_exit_notify(process_t *dying, int code)
{
	process_t *released;
	uint64_t flags;

	process_lifecycle_check_init_exit(dying, code);
	flags = process_registry_lock();
	process_lifecycle_publish_exit_locked(dying, code);
	released = process_exit_notify_locked(dying);
	process_registry_unlock(flags);
	process_put_released(released);
}

void process_reap_zombie_child(process_t *child)
{
	uint64_t flags = process_registry_lock();
	int ret = process_release_locked(child);

	process_registry_unlock(flags);
	if (ret == 0)
		process_put_released(child);
}

static int process_wait_pid_matches_child(pid_t wait_pid,
					  const process_t *parent,
					  const process_t *child)
{
	return process_lifecycle_child_matches(parent, child, wait_pid);
}

int process_wait_child_matches_blocked_target(const process_t *parent,
					      const process_t *child)
{
	return process_wait_blocked(parent) &&
	       process_wait_pid_matches_child(process_wait_target_pid(parent),
					      parent, child);
}

int process_child_wait_status_word(const process_t *child)
{
	return process_lifecycle_wait_status(child);
}

/*
 * __WNOEXIT: waitid(2) without WEXITED, an exit is not what it asks for. The
 * parent of a tracee sees it once the tracer did (Linux wait_consider_task()).
 */
static int wait_reports_exit(const process_t *waiter, const process_t *child,
			     int options)
{
	return !(options & __WNOEXIT) &&
	       process_lifecycle_exit_reportable(child) &&
	       !ptrace_traced_by_other(child, waiter->tgid);
}

/* A ptrace stop of @child that @waiter, its tracer, has to collect. */
static int wait_ptrace_stop(const process_t *waiter, const process_t *child)
{
	return ptrace_traced_by(child, waiter->tgid) &&
	       ptrace_stop_reportable(child);
}

/*
 * The stop or continue of @child that a wait of @waiter with @options
 * reports (Linux wait_task_stopped(), wait_task_continued()). A ptrace
 * stop goes to the tracer, WUNTRACED or not.
 */
static int wait_reports_jobctl(const process_t *waiter, const process_t *child,
			       int options)
{
	if (process_lifecycle_exit_reportable(child))
		return 0;
	if (ptrace_traced_by(child, waiter->tgid))
		return wait_ptrace_stop(waiter, child);
	return ((options & WUNTRACED) && child->jobctl_stop_sig) ||
	       ((options & WCONTINUED) && child->jobctl_continued);
}

static int wait_jobctl_status(const process_t *waiter, const process_t *child)
{
	if (wait_ptrace_stop(waiter, child))
		return ptrace_stop_status(child);
	return child->jobctl_stop_sig ? (child->jobctl_stop_sig << 8) | 0x7f
				      : WSTATUS_CONTINUED;
}

static int process_wait_prepare_child_wake(const process_t *parent,
				    const process_t *child, int *status_word)
{
	int options;

	if (!parent || !child || !status_word)
		return -EINVAL;
	if (!process_wait_child_matches_blocked_target(parent, child))
		return -ECHILD;
	options = process_wait_options(parent);
	if (wait_reports_exit(parent, child, options))
		*status_word = process_child_wait_status_word(child);
	else if (wait_reports_jobctl(parent, child, options))
		*status_word = wait_jobctl_status(parent, child);
	else
		return -EAGAIN;
	return 0;
}

void process_wait_wake_blocked_parent(process_t *parent, process_t *child)
{
	process_t *t;
	int status_val;

	/* Any thread of the parent may sleep in wait4, which reaps @child. */
	for (t = process_list; t; t = t->next)
	{
		if (t->tgid == parent->tgid &&
		    process_wait_prepare_child_wake(t, child, &status_val) == 0)
			wake_up_process(t);
	}
}

/* First child of @parent matching @pid whose stop or continue @options report. */
static process_t *wait_find_jobctl(process_t *parent, pid_t pid,
					  int options)
{
	process_t *p;

	for (p = process_list; p; p = p->next)
	{
		if (!process_wait_pid_matches_child(pid, parent, p))
			continue;
		if (wait_reports_jobctl(parent, p, options))
			return p;
	}
	return NULL;
}

/* All that @child used, with its children, and its uid. Registry lock held. */
static void wait_child_describe(const process_t *child, struct wait_child *out)
{
	struct task_usage children;

	process_group_usage(child, &out->usage, &children);
	task_usage_add(&out->usage, &children);
	out->uid = child->uid;
}

/*
 * Report the stop or continue of @child to the waiting parent once; the
 * child stays. Called with the registry lock held, drops it.
 */
static int wait_report_jobctl(process_t *child, int *status, int options,
			      uint64_t irq_flags)
{
	int status_val = wait_jobctl_status(process_get_current(), child);
	pid_t pid = task_pid_vnr(child);

	if (!(options & WNOWAIT))
	{
		if (wait_ptrace_stop(process_get_current(), child))
			ptrace_stop_collected(child);
		else if (child->jobctl_stop_sig)
			child->jobctl_stop_sig = 0;
		else
			child->jobctl_continued = 0;
	}
	process_registry_unlock(irq_flags);
	process_wait_state_clear(process_get_current());
	if (status)
		*status = status_val;
	return pid;
}

int process_wait(pid_t pid, int *status, int options, struct wait_child *child)
{
	process_t *p;
	int found_child;
	process_t *zombie;
	uint64_t irq_flags;
	/*
	 * wait4 contract (D1.17 / Linux waitpid):
	 *   pid > 0  — that child.
	 *   pid -1   — any child of this process.
	 *   pid  0   — any child in the caller's process group.
	 *   pid < -1 — any child whose pgid is -pid.
	 *   WNOHANG  — 0 if no matching zombie yet (never ECHILD when matches exist).
	 *   ECHILD   — no matching child relationship at all.
	 * User-mode block stores wait_target_pid; wake/resume must not complete or
	 * reap a different child (see process_wait_wake_blocked_parent / wait-resume).
	 */
	if (!process_get_current()) {
		klog_debug("KERN", "[ERROR] process_wait called without current process context\n");
		return -ESRCH;
	}

	/*
	 * wait_options for USER_MODE is seeded in sys_wait4 from pt_regs (rdx).
	 * Do not copy from the stack parameter here — it may already be clobbered.
	 */

	for (;;) {
		const int 		active_opts = (process_get_current()->mode == USER_MODE)
			? process_wait_options(process_get_current())
			: options;
		found_child = 0;
		zombie = NULL;
		irq_flags = process_registry_lock();

		for (p = process_list; p; p = p->next) {
			if (!process_wait_pid_matches_child(pid, process_get_current(), p))
				continue;

			/* Linux: a dead child has no news but its exit. */
			if ((active_opts & __WNOEXIT) &&
			    process_lifecycle_exit_reportable(p))
				continue;
			found_child = 1;
			if (wait_reports_exit(process_get_current(), p, active_opts)) {
				zombie = p;
				break;
			}
		}

		if (zombie) {
			struct wait_child used;
			process_t *parent;
			int status_val;
			pid_t reaped_pid;

			status_val = process_child_wait_status_word(zombie);
			/* Its number in the waiter's pid namespace. */
			reaped_pid = task_pid_vnr(zombie);
			wait_child_describe(zombie, &used);
			if (child)
				*child = used;
			if (active_opts & WNOWAIT)
			{
				process_registry_unlock(irq_flags);
				if (status)
					*status = status_val;
				process_wait_state_clear(process_get_current());
				return reaped_pid;
			}
			/*
			 * Linux EXIT_TRACE: what its tracer collected is still
			 * to be reported to the parent; a thread is not.
			 */
			if (zombie->task.pid != zombie->tgid ||
			    zombie->ppid != process_get_current()->tgid)
			{
				ptrace_unlink(zombie, 0);
				zombie = process_exit_report(zombie, NULL);
				process_registry_unlock(irq_flags);
				process_put_released(zombie);
				if (status)
					*status = status_val;
				process_wait_state_clear(process_get_current());
				return reaped_pid;
			}
			/* Linux wait_task_zombie(): the reaper inherits the usage. */
			parent = find_task_by_pid(process_get_current()->tgid);
			if (parent)
				task_usage_add(&parent->children_usage,
					       &used.usage);
			/* Off the list before anyone else can reap it. */
			(void)process_release_locked(zombie);
			process_registry_unlock(irq_flags);
			process_put_released(zombie);
			wait_exit_audit_process_wait_reap(reaped_pid, status_val, status);

			if (status)
				*status = status_val;
			process_wait_state_clear(process_get_current());
			/* The child's SIGCHLD stays pending (Linux wait_task_zombie()). */
			return reaped_pid;
		}

		if (!zombie)
		{
			process_t *stopped = wait_find_jobctl(
				process_get_current(), pid, active_opts);

			if (stopped)
			{
				if (child)
					wait_child_describe(stopped, child);
				return wait_report_jobctl(stopped, status,
							  active_opts,
							  irq_flags);
			}
		}

		if (!found_child)
		{
			process_registry_unlock(irq_flags);
			if (IR0_DEBUG_WAIT)
			{
				klog_debug_fmt("WAIT", "[WAIT4_WNOHANG_AUDIT] path=echild parent=%x target=%x ret=ECHILD\n", (unsigned)((uint32_t)process_get_current()->task.pid), (unsigned)((uint32_t)pid));
			}
			process_wait_state_clear(process_get_current());
			return -ECHILD;
		}

		if (active_opts & WNOHANG)
		{
			process_registry_unlock(irq_flags);
			if (IR0_DEBUG_WAIT)
			{
				klog_debug_fmt("WAIT", "[WAIT4_WNOHANG_AUDIT] path=wnohang_alive parent=%x target=%x ret=0 status_write=no\n", (unsigned)((uint32_t)process_get_current()->task.pid), (unsigned)((uint32_t)pid));
			}
			process_wait_state_clear(process_get_current());
			return 0;
		}

		/*
		 * Arm wait contract before dropping irq: child exit wake is ignored
		 * until wait_blocked is set (process_wait_wake_blocked_parent).
		 */
		if (process_get_current()->mode == USER_MODE)
		{
			wait_exit_audit_process_wait_block(pid, status);
			process_wait_state_arm(process_get_current(), pid, active_opts);
			wait_exit_audit_classify_user_frame("parent-after-wait-arm",
							    process_get_current());
		}
		else
			process_wait_state_arm(process_get_current(), pid, active_opts);

		zombie = NULL;
		for (p = process_list; p; p = p->next)
		{
			if (!process_wait_pid_matches_child(pid, process_get_current(), p))
				continue;
			if (wait_reports_exit(process_get_current(), p, active_opts))
			{
				zombie = p;
				break;
			}
		}
		/*
		 * prepare_to_wait (Linux kernel/sched/wait.c): publish BLOCKED
		 * under the same irq-save that process_wait_wake_blocked_parent
		 * takes, before releasing it. Marking BLOCKED after the restore
		 * left a window where a child exit set READY and this store
		 * clobbered it back to BLOCKED — wait4 then slept with a zombie
		 * already reaped (pipeline completes, shell never returns).
		 */
		if (!zombie)
			zombie = wait_find_jobctl(process_get_current(), pid,
							 active_opts);
		if (!zombie)
			set_current_state(PROCESS_BLOCKED);
		process_registry_unlock(irq_flags);
		if (zombie)
			continue;
		/*
		 * wait_event_interruptible: a caught signal ends the wait, and
		 * the syscall exit restarts it under SA_RESTART or fails it with
		 * EINTR. Checked after BLOCKED is published, so a signal sent
		 * in between has already set READY.
		 */
		if (signal_pending(process_get_current()))
		{
			__set_current_state(PROCESS_RUNNING);
			process_wait_state_clear(process_get_current());
			return -ERESTARTSYS;
		}

		/*
		 * BLOCKED was published under the registry lock with nothing
		 * to report, so whatever ends the wait also wakes this task;
		 * the loop scans again.
		 */
		schedule();
		__set_current_state(PROCESS_RUNNING);
	}
}

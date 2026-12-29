/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: exit.c
 * Description: process exit policy and zombie publication.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "process_internal.h"
#include <ir0/cgroup.h>
#include <ir0/coredump.h>
#include <ir0/ktm/checkpoint.h>
#include <ir0/ptrace.h>

/*
 * Teardown ownership policy
 * -------------------------
 * process_exit():
 *   - release FDs and the mm, mark PROCESS_ZOMBIE (dead for the scheduler)
 *   - process_exit_notify(): reparent children, tell the parent
 *   - does NOT free the stacks or process_t
 * finish_task_switch() after the last switch-out, on the same CPU:
 *   - frees the stacks, drops the scheduler reference (a task ended
 *     off-CPU: the reaper does, once it is off every CPU)
 * reap (wait4, or autoreap of a thread):
 *   - leaves the task list, drops the registry reference
 * last put_task_struct():
 *   - process_destroy() (idempotent clears), then frees process_t
 */

void process_pre_zombie_teardown(process_t *dying)
{
	if (!dying)
		return;

	process_resources_release_on_exit(dying);
	cgroup_task_unlink(dying);
}

__attribute__((noreturn)) void process_exit(int code)
{
	process_t *dying = process_get_current();

	if (!dying)
	{
		for (;;)
			cpu_idle();
	}
	/* Linux do_group_exit(): the group's end is the one wait(2) reports. */
	if (dying->signal && dying->signal->group_exit)
	{
		dying->exit_signal = dying->signal->group_exit_sig;
		code = dying->signal->group_exit_code;
	}
	coredump_task_exit(dying);
	if (dying->ptrace)
		ptrace_report_exit(dying, dying->exit_signal > 0 ?
						  dying->exit_signal :
						  (code & 0xff) << 8);
	/* The init of a pid namespace takes the rest of it along. */
	zap_pid_ns_processes(dying);
	process_pre_zombie_teardown(dying);
	if (IR0_DEBUG_WAIT)
		klog_debug("WAIT", "CLASSIFY ZOMBIE_IRQ_SAVED_CLEARED");

	/*
	 * Zombie, orphans adopted and parent told in one step: a wait4 on
	 * another CPU never reaps a task that still has to settle its children.
	 */
	process_publish_exit_notify(dying, code);
	KTM_CHECKPOINT(KTM_CP_PROCESS_EXIT);
#if IR0_DEBUG_PROC
	if (dying->exit_signal > 0)
	{
		klog_debug_fmt("SIGNAL", "[SIGTERM_AUDIT] process_exit pid=%x exit_signal=%x wait_status=%x", (unsigned)((uint32_t)dying->task.pid), (unsigned)((uint32_t)dying->exit_signal), (unsigned)((uint32_t)process_child_wait_status_word(dying)));
	}
	paging_ir0_mm_checkpoint("exit-before", (int32_t)dying->task.pid);
#endif

	/* Remove process from scheduler - it should no longer be scheduled.
	 * The process structure remains in memory as a zombie until reaped
	 * by the parent (via wait()), but it will not consume CPU time.
	 */
	sched_remove(dying);

	/*
	 * Switch to another process, or to the idle task when nothing is
	 * queued; this never returns here. The zombie remains in memory with
	 * its exit code for the parent to retrieve via wait().
	 */
	schedule();

	/* No runnable task: halt forever; never resume an exited user context. */
	for (;;)
		cpu_idle();
}


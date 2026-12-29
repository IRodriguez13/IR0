/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Process resource lifetime facade.  Process policy publishes lifecycle
 * transitions; this file composes common cleanup and optional owners.
 */

#include "process_internal.h"
#include <ir0/fs_struct.h>
#include <ir0/nsproxy.h>
#include <ir0/pid_namespace.h>
#include <ir0/futex.h>
#include <ir0/process_domains.h>
#include <ir0/process_exit.h>
#include <ir0/sysv_sem.h>
#include <ir0/ptrace.h>
#include <ir0/user_namespace.h>

static struct process_exit_services g_exit_ops;

void process_exit_bind_services(const struct process_exit_services *ops)
{
	if (!ops)
	{
		g_exit_ops.exit_robust_list = 0;
		g_exit_ops.clear_child_tid = 0;
		g_exit_ops.purge_wait_queues = 0;
		g_exit_ops.leave_terminal = 0;
		g_exit_ops.disarm_clock_wait = 0;
		return;
	}
	g_exit_ops = *ops;
}

const struct process_exit_services *process_exit_services(void)
{
	return &g_exit_ops;
}

void process_resources_release_on_exit(process_t *dying)
{
	if (!dying)
		return;

	if (g_exit_ops.exit_robust_list)
		g_exit_ops.exit_robust_list(dying);
	if (g_exit_ops.clear_child_tid)
		g_exit_ops.clear_child_tid(dying);
	if (g_exit_ops.purge_wait_queues)
		g_exit_ops.purge_wait_queues(dying);
	ir0_futex_drop_process(dying);
	/* Linux do_exit(): exit_sem() before the mm goes. */
	exit_sem(dying);
	/* Linux exit_ptrace(): no longer traced, and tracees let go. */
	exit_ptrace(dying);
	seccomp_filter_release(dying);
	if (dying->fork_pending_child)
		process_fork_abort_pending_on_exit(dying);
	process_mm_release_on_exit(dying);
	if (g_exit_ops.leave_terminal)
		g_exit_ops.leave_terminal(dying);
	exit_files(dying);
	/* Linux exit_fs(): a zombie keeps no cwd, so it never busies a mount. */
	exit_fs(dying);
	exit_task_namespaces(dying);
	/* Linux exit drops the handler table; the last task frees it. */
	process_signals_drop(dying);
}

void process_destroy(process_t *process)
{
	if (!process)
		return;

	process_mm_release_on_exit(process);
	if (g_exit_ops.purge_wait_queues)
		g_exit_ops.purge_wait_queues(process);
	if (g_exit_ops.disarm_clock_wait)
		g_exit_ops.disarm_clock_wait(process);

	exit_sem(process);
	exit_ptrace(process);
	seccomp_filter_release(process);
	exit_files(process);
	exit_fs(process);
	put_user_ns(process->user_ns);
	process->user_ns = NULL;
	exit_task_namespaces(process);
	detach_pid_ns(process);
	process_signals_drop(process);

	/* A task that never ran still holds its stacks. */
	put_task_stack(process);

	if (process->mm)
	{
		mm_put(process->mm);
		process->mm = NULL;
	}

	process_saved_environ_clear(process);
	process_saved_cmdline_clear(process);
	(void)process_set_exe_path(process, NULL);

	paging_ir0_mm_checkpoint("destroy-after", (int32_t)process->task.pid);
}

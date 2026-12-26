/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: core.c
 * Description: Process list, PID allocation, init, and syscall-frame resume helpers.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "process_internal.h"
#include <asm/current.h>
#include <asm/hw_breakpoint.h>
#include <ir0/task_ops.h>

static void syscall_frame_to_arch(const syscall_user_frame_t *sf,
				  arch_task_syscall_frame_t *out)
{
	if (!sf || !out)
		return;

	*out = *sf;
}

void process_init(void)
{
	process_set_current(NULL);
	process_registry_reset();
	debug_state_init();
}

/* The only reader of current; process_set_current() is the only writer. */
process_t *process_get_current(void)
{
	struct task *task = get_current();

	return task ? task_to_process(task) : NULL;
}

/*
 * Copy user context from an opaque ISA exception frame into the current task.
 * Frame classification and decoding remain architecture-owned.
 */
void process_save_user_exception_frame(void *frame)
{
	process_t *p;

	if (!frame)
		return;

	p = process_get_current();
	if (!p || p->mode != USER_MODE)
		return;

	if (!exception_frame_is_user(frame))
		return;

#if CONFIG_DEBUG_ISRABI
	klog_debug_fmt("ISR", "[ISRABI][IRQ_SAVE] pid=%x source=opaque_arch_frame",
		       (unsigned)(process_get_current()
			? (uint32_t)process_get_current()->task.pid : 0));
#endif

	task_save_user_exception_frame(&p->task, frame);

#if CONFIG_DEBUG_ISRABI
	klog_debug_fmt("ISR", "[ISRABI][IRQ_SAVE] task_ip=%llx task_sp=%llx return_user=%llx task_status=%llx", (unsigned long long)(task_get_ip(&p->task)), (unsigned long long)(task_get_sp(&p->task)), (unsigned long long)task_return_state_is_user(&p->task), (unsigned long long)(task_get_flags(&p->task)));
#endif
}

pid_t process_get_pid(void)
{
	return process_get_current() ? process_pid(process_get_current()) : 0;
}

pid_t process_get_ppid(void)
{
	return process_get_current() ? process_get_current()->ppid : 0;
}

process_t *find_task_by_pid(pid_t pid)
{
	process_t *proc;

	for (proc = process_list; proc; proc = proc->next)
	{
		if (proc->task.pid == pid)
			return proc;
	}
	return NULL;
}

process_t *find_task_by_vpid(pid_t pid)
{
	const struct pid_namespace *ns =
		task_active_pid_ns(process_get_current());

	return ns->level == 0 ? find_task_by_pid(pid)
			      : find_task_by_pid_ns(pid, ns);
}

process_t *process_find_by_pid(pid_t pid)
{
	uint64_t irq_flags = process_registry_lock();
	process_t *proc = find_task_by_pid(pid);

	process_registry_unlock(irq_flags);
	return proc;
}

/*
 * process_capture_syscall_frame_at_entry - Snapshot user GPRs at syscall entry.
 * Layout decode is ISA-private (arch_syscall_frame).
 */
void process_capture_syscall_frame_at_entry(uint64_t *frame_base, uint64_t ip)
{
	syscall_capture_frame_at_entry(process_get_current(), frame_base,
						    ip);
}

/*
 * Soft-mirror the saved syscall frame while the task still has a valid
 * userspace-return state.
 */
void process_sync_task_user_ip_from_syscall_frame(process_t *p)
{
	syscall_user_frame_t *sf;

	if (!p || p->mode != USER_MODE)
		return;
	if (!task_is_user_mode(&p->task))
		return;

	sf = &p->syscall_frame;
	task_sync_syscall_soft_mirror(&p->task, sf);
}

void process_apply_syscall_frame_to_task(task_t *task, const syscall_user_frame_t *sf,
                                         uint64_t ret)
{
	arch_task_syscall_frame_t arch_sf;

	if (!task || !sf)
		return;

	syscall_frame_to_arch(sf, &arch_sf);
	task_apply_syscall_frame(task, &arch_sf, ret);
}

void process_syscall_restore_exit_regs(uint64_t *exit_frame)
{
	syscall_restore_exit_regs(process_get_current(), exit_frame);
}

void process_restore_user_task_segments(process_t *p)
{
	if (!p || p->mode != USER_MODE)
		return;

	task_apply_user_segments(&p->task);
}

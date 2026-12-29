/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fork.c
 * Description: x86-64 fork return / TLS / syscall-frame apply for portable fork.c.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/process.h>
#include <ir0/compat.h>
#include <ir0/fork.h>
#include <ir0/tls.h>
#include <ir0/errno.h>
#include <ir0/fpu_backend.h>
#include <arch/x86-64/sources/segment.h>
#include <asm/debug_trap.h>

int fork_prepare_parent_return(struct process *parent, pid_t child_pid)
{
	if (!parent)
		return 0;

	if (parent->mode == USER_MODE)
	{
		/*
		 * Resume parent at the syscall return site with child_pid in
		 * the retval register (frame captured at fork entry).
		 */
		process_apply_syscall_frame_to_task(&parent->task,
						    &parent->syscall_frame,
						    (uint64_t)(uint32_t)child_pid);
	}
	else
		task_set_retval(&parent->task, (uint64_t)(uint32_t)child_pid);

	return 0;
}

int fork_prepare_child_return(struct process *child, struct process *parent)
{
	if (!child)
		return 0;
	/* Linux fpu_clone(): the child starts with the parent's registers. */
	if (parent && parent == process_get_current())
	{
		fpu_copy_current(&child->task);
		segments_fork(&child->task, &parent->task);
	}
	/* Linux copy_thread(): nobody watches the child yet. */
	debugregs_flush(&child->task);

	if (parent && parent->mode == USER_MODE)
	{
		process_apply_syscall_frame_to_task(&child->task,
						    &parent->syscall_frame, 0);
	}
	else
		task_set_retval(&child->task, 0);

	return 0;
}

int process_set_tls(struct process *proc, uint64_t tls)
{
	if (!proc)
		return -EINVAL;
	/* The registers of the caller, GS too, select the entry already. */
	if (in_compat_syscall())
		return set_new_tls_ia32(&proc->task,
					(const struct user_desc *)tls);
	process_tls_set(proc, tls);
	/* Linux do_set_thread_area_64(): a base goes with the null selector. */
	proc->task.arch.fs = 0;
	if (proc == process_get_current())
		tls_set_base(tls);
	return 0;
}

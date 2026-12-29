/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: context.c
 * Description: x86-64 __switch_to and kernel-entry stack (TSS) hooks.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/context.h>
#include <ir0/entry.h>
#include <ir0/context_backend.h>
#include <ir0/oops.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/fpu_backend.h>
#include <asm/context.h>
#include <asm/debug_trap.h>

#include "segment.h"
#include "tss.h"

void set_current_kernel_stack(struct process *p)
{
	process_t *proc = (process_t *)p;

	if (!proc || !proc->kstack_top)
		return;

	tss_set_rsp0(proc->kstack_top);
}

/*
 * Linux ret_from_fork: the first code of every task that starts through
 * switch_context_x64(), on that task's own stack.
 */
void ret_from_fork(task_t *last, void (*fn)(void))
{
	schedule_tail(last);
	if (fn)
	{
		fn();
		panic("ret_from_fork: kernel thread returned");
	}
	ret_from_fork_to_user();
	switch_to_user_task(&process_get_current()->task);
}

/*
 * A kernel thread that has never run holds its entry in rip; make it start
 * in ret_from_fork_asm with the entry in rbx (Linux copy_thread()). A user
 * task's first run is recognized by switch_context_x64() from its user code
 * segment and needs its own kernel stack.
 */
static void x86_prepare_first_run(task_t *next)
{
	if (next->arch.cs & 3)
		return;
	next->arch.rbx = next->arch.rip;
	next->arch.rip = (uint64_t)(uintptr_t)ret_from_fork_asm;
	next->arch.kctx_valid = 1;
}

task_t *__switch_to(task_t *prev, task_t *next)
{
	process_t *next_proc = task_to_process(next);

	if (!next->arch.kctx_valid)
		x86_prepare_first_run(next);
	if ((next->arch.cs & 3) && !next_proc->kstack_top)
		panic("__switch_to: user task without kernel stack");
	fpu_switch(prev, next);
	segments_switch(prev, next);
	debugregs_switch(prev, next);
	if (prev)
		prev->arch.kctx_valid = 1;
	return switch_context_x64(prev, next, next_proc->kstack_top);
}

/* A started task may resume on any CPU its affinity allows. */
int task_only_cpu(const process_t *p)
{
	(void)p;
	return -1;
}

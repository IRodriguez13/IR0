/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: switch.c
 * Description: ARM64 task switch: every switch is kernel to kernel
 *              (Linux cpu_switch_to) and returns "last". A task that has
 *              never run starts in ret_from_fork on its own stack.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/context.h>
#include <ir0/entry.h>
#include <ir0/context_backend.h>
#include <ir0/oops.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/task.h>
#include "switch_early.h"

/*
 * Linux ret_from_fork: the first code of every task, on its own stack, with
 * the per-CPU current already pointing at it (switch_to() order). A kernel
 * thread then runs @fn; a user task (fork child, new image) returns to EL0
 * through the common user-entry path.
 */
void ret_from_fork(task_t *last, void (*fn)(void))
{
	process_t *p;

	schedule_tail(last);
	if (fn)
	{
		fn();
		panic("ret_from_fork: kernel thread returned");
	}
	p = process_get_current();
	if (!p)
		panic("ret_from_fork: no current process");
	ret_from_fork_to_user();
	switch_to_user_task(&p->task);
}

/*
 * Every first run starts in ret_from_fork_asm: x19 carries the kernel thread
 * entry (0 for a user task), SP the task's own stack (Linux copy_thread()).
 */
static void arm64_prepare_first_run(task_t *next)
{
	process_t *proc = task_to_process(next);

	if (proc && proc->mode == USER_MODE)
	{
		if (!proc->kstack_top)
			panic("arm64: user task without kernel stack");
		next->arch.kctx[ARM64_KCTX_X19] = 0;
		next->arch.kctx[ARM64_KCTX_SP] = proc->kstack_top;
	}
	else
	{
		/* Kernel thread: entry in elr_el1, stack in sp_el0 (task_set_*). */
		next->arch.kctx[ARM64_KCTX_X19] = next->arch.elr_el1;
		next->arch.kctx[ARM64_KCTX_SP] = next->arch.sp_el0;
	}
	next->arch.kctx[ARM64_KCTX_LR] = (uint64_t)(uintptr_t)ret_from_fork_asm;
	next->arch.kctx_valid = 1;
}

task_t *switch_context_arm64(task_t *prev, task_t *next)
{
	struct arm64_cpu_ctx *prev_ctx = NULL;
	struct arm64_cpu_ctx *next_ctx;
	uint64_t next_ttbr;

	if (!next)
		return NULL;
	if (!next->arch.kctx_valid)
		arm64_prepare_first_run(next);

	if (prev)
	{
		prev->arch.kctx_valid = 1;
		prev_ctx = (struct arm64_cpu_ctx *)prev->arch.kctx;
	}
	next_ctx = (struct arm64_cpu_ctx *)next->arch.kctx;

	next_ttbr = next->arch.ttbr0_el1;
	if (next_ttbr)
		return arm64_cpu_switch_mm(prev_ctx, next_ctx, prev, next_ttbr);
	return arm64_cpu_switch(prev_ctx, next_ctx, prev);
}

/* A started task may resume on any CPU its affinity allows. */
int arch_task_only_cpu(const process_t *p)
{
	(void)p;
	return -1;
}

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fpu.c
 * Description: ARM64 per-task FP/SIMD state (v0..v31, FPSR, FPCR). The
 *              kernel is built with -mgeneral-regs-only, so the live
 *              registers always belong to the current task: __switch_to
 *              saves them eagerly and loads the next task's.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "fpsimd.h"

#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/fpu_backend.h>
#include <string.h>

static const struct user_fpsimd_state fpsimd_init_state;

static int task_is_current(const task_t *task)
{
	return process_get_current() && task == &process_get_current()->task;
}

void fpu_switch(task_t *prev, task_t *next)
{
	if (!next || prev == next)
		return;
	if (prev)
		fpsimd_save(&prev->arch.fpsimd);
	fpsimd_load(&next->arch.fpsimd);
}

void fpu_copy_current(task_t *child)
{
	if (child)
		fpsimd_save(&child->arch.fpsimd);
}

void fpu_flush_thread(task_t *task)
{
	if (!task)
		return;
	task->arch.fpsimd = fpsimd_init_state;
	if (task_is_current(task))
		fpsimd_load(&fpsimd_init_state);
}

/* Linux preserve_fpsimd_context(): the first record of __reserved. */
void fpu_save_sigcontext(const task_t *task, struct sigcontext *ctx)
{
	struct fpsimd_context *rec;
	struct user_fpsimd_state live;

	if (!task || !ctx)
		return;
	if (task_is_current(task))
		fpsimd_save(&live);
	else
		live = task->arch.fpsimd;
	rec = (struct fpsimd_context *)ctx->__reserved;
	rec->head.magic = FPSIMD_MAGIC;
	rec->head.size = sizeof(*rec);
	rec->fpsr = live.fpsr;
	rec->fpcr = live.fpcr;
	memcpy(rec->vregs, live.vregs, sizeof(rec->vregs));
	/* The next record header stays zero: the list terminator. */
	memset(ctx->__reserved + sizeof(*rec), 0, sizeof(struct _aarch64_ctx));
}

void fpu_signal_enter(void)
{
}

int fpu_sanitize_sigcontext(struct sigcontext *ctx)
{
	const struct fpsimd_context *rec;

	if (!ctx)
		return 0;
	rec = (const struct fpsimd_context *)ctx->__reserved;
	return rec->head.magic == FPSIMD_MAGIC &&
	       rec->head.size == sizeof(*rec);
}

/* Linux restore_fpsimd_context(). */
void fpu_load_sigcontext(task_t *task, const struct sigcontext *ctx)
{
	const struct fpsimd_context *rec;

	if (!task || !ctx)
		return;
	rec = (const struct fpsimd_context *)ctx->__reserved;
	memcpy(task->arch.fpsimd.vregs, rec->vregs,
	       sizeof(task->arch.fpsimd.vregs));
	task->arch.fpsimd.fpsr = rec->fpsr;
	task->arch.fpsimd.fpcr = rec->fpcr;
	if (task_is_current(task))
		fpsimd_load(&task->arch.fpsimd);
}

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: FP/SIMD state on x86-64
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: fpu_x86-64.c
 * Description: The registers of a task are never live on the CPU here:
 *              they are in the guest while it runs and in task->arch.fpu
 *              while it does not, which is all this backend works on. The
 *              rest of the vector state (the upper halves of the AVX
 *              registers) is the task's area's alone, and only its guest
 *              uses it.
 */

#include "guest_regs_x86-64.h"
#include "hosted.h"

#include <arch/x86-64/sources/fault.h>
#include <ir0/fpu_backend.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <stdint.h>
#include <string.h>

/* FNINIT control word and the power-on MXCSR (all exceptions masked). */
#define FPU_INIT_CWD 0x037fU
#define FPU_INIT_MXCSR 0x1f80U
/* Every bit of MXCSR but DAZ, as the CPUs without it report. */
#define FPU_MXCSR_MASK 0xffbfU
/* After FXSAVE's 512 bytes: the XSAVE header, then the AVX state. */
#define FPU_XSAVE_HEADER 64U

static const struct _fpstate_64 fpu_init_state = {
	.cwd = FPU_INIT_CWD,
	.mxcsr = FPU_INIT_MXCSR,
};

static const struct _fpstate_64 *task_fpu(const task_t *task)
{
	return task->arch.fpu_valid ? &task->arch.fpu : &fpu_init_state;
}

void fpu_init(void)
{
}

/* Nothing is live: each task keeps its own. */
void fpu_switch(task_t *prev, task_t *next)
{
	(void)prev;
	(void)next;
}

void fpu_copy_current(task_t *child)
{
	process_t *p = process_get_current();

	if (!child || !p)
		return;
	child->arch.fpu = *task_fpu(&p->task);
	child->arch.fpu_valid = 1;
}

void fpu_flush_thread(task_t *task)
{
	if (task)
		task->arch.fpu_valid = 0;
}

void fpu_save_sigcontext(struct sigcontext *ctx)
{
	process_t *p = process_get_current();

	if (ctx && p)
		ctx->fpstate = *task_fpu(&p->task);
}

void fpu_signal_enter(void)
{
	process_t *p = process_get_current();

	if (p)
		p->task.arch.fpu_valid = 0;
}

int fpu_sanitize_sigcontext(struct sigcontext *ctx)
{
	if (!ctx)
		return 0;
	ctx->fpstate.mxcsr &= FPU_MXCSR_MASK;
	return 1;
}

void fpu_load_sigcontext(task_t *task, const struct sigcontext *ctx)
{
	if (!task || !ctx)
		return;
	task->arch.fpu = ctx->fpstate;
	task->arch.fpu_valid = 1;
}

/* fpu.c's, from the state the guest stopped with. */
unsigned int fpu_exception_status(uint64_t vector)
{
	process_t *p = process_get_current();
	const struct _fpstate_64 *fp;
	unsigned int err;

	if (!p)
		return 0;
	fp = task_fpu(&p->task);
	if (vector == X86_TRAP_MF)
		err = (unsigned int)(fp->swd & ~fp->cwd);
	else
		err = ~(fp->mxcsr >> 7) & fp->mxcsr;
	return err;
}

/*
 * A task in its initial state also has no AVX state: the header says none of
 * it is in use, and the guest loads it as the CPU's initial one.
 */
void hosted_guest_fpu_out(struct host_guest_regs *regs, const task_t *task)
{
	memcpy(regs->vector, task_fpu(task), GUEST_FXSAVE_SIZE);
	if (!task->arch.fpu_valid)
		memset(regs->vector + GUEST_FXSAVE_SIZE, 0, FPU_XSAVE_HEADER);
}

void hosted_guest_fpu_in(const struct host_guest_regs *regs, task_t *task)
{
	memcpy(&task->arch.fpu, regs->vector, GUEST_FXSAVE_SIZE);
	task->arch.fpu_valid = 1;
}

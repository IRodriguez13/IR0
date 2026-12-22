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
#include <arch/x86-64/sources/fpu_xstate.h>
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
/* XCR0 bits of x87 and SSE; the AVX state ends at byte 832 of the image. */
#define FPU_XFEATURES_LEGACY 0x3ULL
#define FPU_XSTATE_AVX_END 832U
/* struct _fpx_sw_bytes: the last 48 bytes of the FXSAVE area. */
#define GUEST_FP_SW_BYTES 464U

/* With XSTATE_BV 0 the guest gets every component's initial state. */
static const struct fpu_xstate fpu_init_state = {
	.legacy = {
		.cwd = FPU_INIT_CWD,
		.mxcsr = FPU_INIT_MXCSR,
	},
};

/*
 * The state a task keeps: what the host's XCR0 gives the guest, up to the
 * AVX state (the host's signal frame may hold more, e.g. PKRU, which IR0
 * does not manage). 0 features: FXSAVE only.
 */
static uint64_t fpu_xfeatures;
static uint32_t fpu_xstate_size = GUEST_FXSAVE_SIZE;

static const struct fpu_xstate *task_fpu(const task_t *task)
{
	return task->arch.fpu_valid ? &task->arch.fpu : &fpu_init_state;
}

void fpu_init(void)
{
	uint32_t a, b, c, d, lo, hi;

	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
			 : "a"(1), "c"(0));
	if (!(c & (1U << 27)))
		return;
	__asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
	(void)a;
	(void)b;
	(void)d;
	(void)hi;
	fpu_xfeatures = lo & (FPU_XFEATURES_LEGACY | FPU_XFEATURE_YMM);
	fpu_xstate_size = (fpu_xfeatures & FPU_XFEATURE_YMM)
		? FPU_XSTATE_AVX_END : GUEST_FXSAVE_SIZE + 64U;
}

uint64_t fpu_xstate_features(uint32_t *size)
{
	if (size)
		*size = fpu_xstate_size;
	return fpu_xfeatures;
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

	if (!ctx || !p)
		return;
	ctx->fpstate = *task_fpu(&p->task);
	fpu_xstate_mark(&ctx->fpstate, fpu_xfeatures, fpu_xstate_size);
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
	ctx->fpstate.legacy.mxcsr &= FPU_MXCSR_MASK;
	ctx->fpstate.xstate_bv &= fpu_xfeatures;
	ctx->fpstate.xcomp_bv = 0;
	memset(ctx->fpstate.hdr_reserved, 0, sizeof(ctx->fpstate.hdr_reserved));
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
	fp = &task_fpu(&p->task)->legacy;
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
	/*
	 * Not the software bytes of the FXSAVE area: they describe the host's
	 * frame (its XSAVE size), and with another size the host restores the
	 * FXSAVE area alone.
	 */
	memcpy(regs->vector, task_fpu(task), GUEST_FP_SW_BYTES);
	memcpy(regs->vector + GUEST_FXSAVE_SIZE,
	       (const uint8_t *)task_fpu(task) + GUEST_FXSAVE_SIZE,
	       fpu_xstate_size - GUEST_FXSAVE_SIZE);
}

void hosted_guest_fpu_in(const struct host_guest_regs *regs, task_t *task)
{
	memcpy(&task->arch.fpu, regs->vector, fpu_xstate_size);
	task->arch.fpu_valid = 1;
}

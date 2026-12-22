/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fpu.c
 * Description: x86-64 per-task FP/SIMD state with XSAVE (x87, SSE, AVX)
 *              or FXSAVE where the CPU has no XSAVE. The
 *              kernel is built without SSE, so the live registers always
 *              belong to the current task: __switch_to saves them eagerly
 *              and loads the next task's (Linux eager FPU switching).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/fpu_backend.h>
#include <string.h>
#include "fault.h"
#include "fpu_xstate.h"

/* FNINIT control word and the power-on MXCSR (all exceptions masked). */
#define FPU_INIT_CWD 0x037fU
#define FPU_INIT_MXCSR 0x1f80U
/* MXCSR_MASK when FXSAVE reports 0 (SDM: every bit but DAZ). */
#define FPU_DEFAULT_MXCSR_MASK 0xffbfU
/* CPUID.1:ECX.XSAVE, CR4.OSXSAVE, and the XCR0 bits IR0 manages. */
#define FPU_CPUID_XSAVE (1U << 26)
#define FPU_CR4_OSXSAVE (1ULL << 18)
#define FPU_XFEATURE_X87 0x1ULL
#define FPU_XFEATURE_SSE 0x2ULL
#define FPU_XFEATURES_LEGACY (FPU_XFEATURE_X87 | FPU_XFEATURE_SSE)
#define FPU_LEGACY_BYTES 512u

/*
 * The initial state: with XSTATE_BV 0, XRSTOR puts every component in its
 * init state; MXCSR still comes from the image.
 */
static const struct fpu_xstate fpu_init_state = {
	.legacy = {
		.cwd = FPU_INIT_CWD,
		.mxcsr = FPU_INIT_MXCSR,
	},
};

static uint32_t fpu_mxcsr_mask = FPU_DEFAULT_MXCSR_MASK;
/* XCR0 (0: no XSAVE, FXSAVE only) and the image size it gives. */
static uint64_t fpu_xfeatures;
static uint32_t fpu_xstate_size = FPU_LEGACY_BYTES;

/*
 * XSAVE and FXSAVE need an aligned operand while the images live in task
 * and signal structures that are only 16-aligned and copied by value: the
 * instructions run on a 64-aligned buffer on the stack.
 */
struct fpu_xbuf
{
	struct fpu_xstate s;
} __attribute__((aligned(64)));

static void fpu_hw_save(struct fpu_xstate *dst)
{
	struct fpu_xbuf b;
	uint32_t lo = (uint32_t)fpu_xfeatures;
	uint32_t hi = (uint32_t)(fpu_xfeatures >> 32);

	if (fpu_xfeatures)
	{
		/* XSAVE leaves the header's reserved bytes alone: zero them. */
		memset(&b.s.xstate_bv, 0, 64);
		__asm__ volatile("xsave64 %0" : "+m"(b.s) : "a"(lo), "d"(hi));
	}
	else
		__asm__ volatile("fxsave64 %0" : "=m"(b.s.legacy));
	memcpy(dst, &b.s, fpu_xstate_size);
}

static void fpu_hw_load(const struct fpu_xstate *src)
{
	struct fpu_xbuf b;
	uint32_t lo = (uint32_t)fpu_xfeatures;
	uint32_t hi = (uint32_t)(fpu_xfeatures >> 32);

	memcpy(&b.s, src, fpu_xstate_size);
	if (fpu_xfeatures)
		__asm__ volatile("xrstor64 %0" : : "m"(b.s), "a"(lo), "d"(hi));
	else
		__asm__ volatile("fxrstor64 %0" : : "m"(b.s.legacy));
}

static int task_is_current(const task_t *task)
{
	return process_get_current() && task == &process_get_current()->task;
}

static const struct fpu_xstate *task_fpu(const task_t *task)
{
	return task->arch.fpu_valid ? &task->arch.fpu : &fpu_init_state;
}

static void cpuid_leaf(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
	__asm__ volatile("cpuid"
			 : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
			 : "a"(leaf), "c"(sub));
}

static void xsetbv0(uint64_t v)
{
	__asm__ volatile("xsetbv"
			 : : "c"(0), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

/*
 * Linux fpu__init_cpu_xstate(): CR4.OSXSAVE and XCR0 on this CPU. The boot
 * CPU picks the components (x87, SSE and, when present, the AVX upper
 * halves) and every other CPU enables the same set.
 */
static void fpu_enable_xsave(void)
{
	uint32_t r[4];
	uint64_t cr4;

	cpuid_leaf(0, 0, r);
	if (r[0] < 0xd)
		return;
	cpuid_leaf(1, 0, r);
	if (!(r[2] & FPU_CPUID_XSAVE))
		return;
	__asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
	__asm__ volatile("mov %0, %%cr4" : : "r"(cr4 | FPU_CR4_OSXSAVE) : "memory");
	if (!fpu_xfeatures)
	{
		uint64_t want;

		cpuid_leaf(0xd, 0, r);
		want = r[0] & (FPU_XFEATURES_LEGACY | FPU_XFEATURE_YMM);
		if ((want & FPU_XFEATURES_LEGACY) != FPU_XFEATURES_LEGACY)
			return;
		xsetbv0(want);
		cpuid_leaf(0xd, 0, r);
		if (r[1] > FPU_XSTATE_MAX || r[1] < FPU_LEGACY_BYTES + 64)
		{
			xsetbv0(FPU_XFEATURES_LEGACY);
			return;
		}
		fpu_xstate_size = r[1];
		fpu_xfeatures = want;
		return;
	}
	xsetbv0(fpu_xfeatures);
}

void fpu_init(void)
{
	struct fpu_xbuf probe;

	fpu_enable_xsave();
	memset(&probe, 0, sizeof(probe));
	__asm__ volatile("fninit");
	__asm__ volatile("fxsave64 %0" : "=m"(probe.s.legacy));
	if (probe.s.legacy.mxcsr_mask)
		fpu_mxcsr_mask = probe.s.legacy.mxcsr_mask;
	fpu_hw_load(&fpu_init_state);
}

uint64_t fpu_xstate_features(uint32_t *size)
{
	if (size)
		*size = fpu_xstate_size;
	return fpu_xfeatures;
}

void fpu_switch(task_t *prev, task_t *next)
{
	if (!next || prev == next)
		return;
	if (prev)
	{
		fpu_hw_save(&prev->arch.fpu);
		prev->arch.fpu_valid = 1;
	}
	fpu_hw_load(task_fpu(next));
}

void fpu_copy_current(task_t *child)
{
	if (!child)
		return;
	fpu_hw_save(&child->arch.fpu);
	child->arch.fpu_valid = 1;
}

void fpu_flush_thread(task_t *task)
{
	if (!task)
		return;
	task->arch.fpu_valid = 0;
	if (task_is_current(task))
		fpu_hw_load(&fpu_init_state);
}

void fpu_save_sigcontext(struct sigcontext *ctx)
{
	if (!ctx)
		return;
	fpu_hw_save(&ctx->fpstate);
	fpu_xstate_mark(&ctx->fpstate, fpu_xfeatures, fpu_xstate_size);
}

void fpu_signal_enter(void)
{
	fpu_hw_load(&fpu_init_state);
}

/*
 * Linux restore_fpregs_from_user(): an image from user memory must not make
 * XRSTOR fault. MXCSR keeps its defined bits; the header names only the
 * enabled components in the standard format, reserved bytes zero.
 */
int fpu_sanitize_sigcontext(struct sigcontext *ctx)
{
	if (!ctx)
		return 0;
	ctx->fpstate.legacy.mxcsr &= fpu_mxcsr_mask;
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
	if (task_is_current(task))
		fpu_hw_load(&task->arch.fpu);
}

/*
 * The exceptions of an x87 (#MF) or SSE (#XF) trap that are both raised and
 * unmasked, in the status the FPU still holds.
 */
unsigned int fpu_exception_status(uint64_t vector)
{
	unsigned int err;

	if (vector == X86_TRAP_MF)
	{
		uint16_t swd;
		uint16_t cwd;

		__asm__ volatile("fnstsw %0" : "=m"(swd));
		__asm__ volatile("fnstcw %0" : "=m"(cwd));
		err = swd & ~cwd;
	}
	else
	{
		uint32_t mxcsr;

		__asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
		err = ~(mxcsr >> 7) & mxcsr;
	}
	return err;
}

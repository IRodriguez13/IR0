/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: regset.c
 * Description: The registers of 64-bit code for ptrace(2) and core dumps (Linux
 *              arch/x86/kernel/ptrace.c, fpu/regset.c).
 */

#include "regset.h"
#include "fpu_xstate.h"
#include "segment.h"
#include <ir0/errno.h>
#include <ir0/fpu_backend.h>
#include <ir0/kmem.h>
#include <ir0/process.h>
#include <ir0/regset.h>
#include <ir0/signal_irq.h>
#include <ir0/signals.h>
#include <asm/processor-flags.h>
#include <linux/elf.h>
#include <string.h>

/* struct sigcontext starts with the first 21 of them, in the same order. */
#define SIGCONTEXT_GREGS 21
#define FLAGS_SLOT 18
#define FS_BASE_SLOT 21
#define FXSAVE_BYTES 512U
/* Of the FXSAVE area, free for software: a signal frame marks it there. */
#define FXSAVE_SW_BYTES 48U

_Static_assert(sizeof(struct _fpstate_64) == FXSAVE_BYTES,
	       "NT_PRFPREG is the FXSAVE image");

int genregs_get(struct process *t, void *to)
{
	struct sigcontext *ctx __free(kfree) = regset_context(t);
	uint64_t regs[X86_64_NGREG] = { 0 };

	if (!ctx)
		return -ENOMEM;
	memcpy(regs, &ctx->r15, SIGCONTEXT_GREGS * sizeof(uint64_t));
	if (t->task.arch.forced_tf)
		regs[FLAGS_SLOT] &= ~X86_EFLAGS_TF;
	regs[FS_BASE_SLOT] = process_tls_get(t);
	segments_get_regs(&t->task, regs);
	memcpy(to, regs, sizeof(regs));
	return (int)sizeof(regs);
}

int genregs_set(struct process *t, const void *from)
{
	struct sigcontext *ctx __free(kfree) = regset_context(t);
	uint64_t regs[X86_64_NGREG];
	int ret;

	if (!ctx)
		return -ENOMEM;
	memcpy(regs, from, sizeof(regs));
	memcpy(&ctx->r15, regs, SIGCONTEXT_GREGS * sizeof(uint64_t));
	if (!signal_sigcontext_validate_and_sanitize(ctx))
		return -EIO;
	ret = segments_set_regs(&t->task, regs);
	if (ret < 0)
		return ret;
	/* Linux set_flags(): a TF the tracer gives is the program's. */
	if (ctx->rflags & X86_EFLAGS_TF)
		t->task.arch.forced_tf = 0;
	else if (t->task.arch.forced_tf)
		ctx->rflags |= X86_EFLAGS_TF;
	signal_fill_syscall_frame_from_sigcontext(&t->syscall_frame, ctx);
	if (regs[FS_BASE_SLOT] != process_tls_get(t))
		process_tls_set(t, regs[FS_BASE_SLOT]);
	return 0;
}

/* @t gets the FP state in @ctx, if the CPU takes its MXCSR as it is. */
static int load_fpstate(struct process *t, struct sigcontext *ctx)
{
	const uint32_t mxcsr = ctx->fpstate.legacy.mxcsr;

	if (!fpu_sanitize_sigcontext(ctx) || ctx->fpstate.legacy.mxcsr != mxcsr)
		return -EINVAL;
	fpu_load_sigcontext(&t->task, ctx);
	return 0;
}

int xfpregs_get(struct process *t, void *to)
{
	struct sigcontext *ctx __free(kfree) = regset_context(t);

	if (!ctx)
		return -ENOMEM;
	memcpy(to, &ctx->fpstate.legacy, FXSAVE_BYTES);
	memset((uint8_t *)to + FXSAVE_BYTES - FXSAVE_SW_BYTES, 0,
	       FXSAVE_SW_BYTES);
	return (int)FXSAVE_BYTES;
}

int xfpregs_set(struct process *t, const void *from)
{
	struct sigcontext *ctx __free(kfree) = regset_context(t);

	if (!ctx)
		return -ENOMEM;
	memcpy(&ctx->fpstate.legacy, from, FXSAVE_BYTES);
	/* x87 and SSE are in use now, whatever the state said. */
	ctx->fpstate.xstate_bv |= 3U;
	return load_fpstate(t, ctx);
}

int xstateregs_get(struct process *t, void *to)
{
	struct sigcontext *ctx __free(kfree) = NULL;
	uint8_t *image = to;
	uint32_t size;
	const uint64_t features = fpu_xstate_features(&size);

	if (!features)
		return -ENODEV;
	ctx = regset_context(t);
	if (!ctx)
		return -ENOMEM;
	/* The host of IR0 hosted may have more in use than what is kept. */
	ctx->fpstate.xstate_bv &= features;
	memcpy(image, &ctx->fpstate, size);
	memset(image + FXSAVE_BYTES - FXSAVE_SW_BYTES, 0, FXSAVE_SW_BYTES);
	memcpy(image + FXSAVE_BYTES - FXSAVE_SW_BYTES, &features,
	       sizeof(features));
	return (int)size;
}

int xstateregs_set(struct process *t, const void *from)
{
	struct sigcontext *ctx __free(kfree) = NULL;
	uint32_t size;
	const uint64_t features = fpu_xstate_features(&size);
	unsigned int i;

	if (!features)
		return -ENODEV;
	ctx = regset_context(t);
	if (!ctx)
		return -ENOMEM;
	memcpy(&ctx->fpstate, from, size);
	/* Linux validate_user_xstate_header(). */
	if ((ctx->fpstate.xstate_bv & ~features) || ctx->fpstate.xcomp_bv)
		return -EINVAL;
	for (i = 0; i < sizeof(ctx->fpstate.hdr_reserved) /
			sizeof(ctx->fpstate.hdr_reserved[0]); i++)
	{
		if (ctx->fpstate.hdr_reserved[i])
			return -EINVAL;
	}
	return load_fpstate(t, ctx);
}

static const struct user_regset x86_64_regsets[] = {
	{ .note_name = NN_PRSTATUS, .note_type = NT_PRSTATUS,
	  .size = sizeof(uint64_t), .get = genregs_get, .set = genregs_set },
	{ .note_name = NN_PRFPREG, .note_type = NT_PRFPREG,
	  .size = sizeof(uint64_t), .get = xfpregs_get, .set = xfpregs_set },
	{ .note_name = NN_X86_XSTATE, .note_type = NT_X86_XSTATE,
	  .size = sizeof(uint64_t), .get = xstateregs_get,
	  .set = xstateregs_set },
};

const struct user_regset_view *native_regset_view(void)
{
	static const struct user_regset_view view = {
		.regsets = x86_64_regsets,
		.n = sizeof(x86_64_regsets) / sizeof(x86_64_regsets[0]),
		.machine = EM_X86_64,
	};

	return &view;
}

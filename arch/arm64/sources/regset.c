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
 * Description: The registers of ARM64 code for ptrace(2) and core dumps (Linux
 *              arch/arm64/kernel/ptrace.c).
 */

#include <ir0/errno.h>
#include <ir0/fpu_backend.h>
#include <ir0/kmem.h>
#include <ir0/process.h>
#include <ir0/regset.h>
#include <ir0/signal_irq.h>
#include <ir0/signals.h>
#include <asm/sigcontext.h>
#include <linux/elf.h>
#include <string.h>

/* Linux user_pt_regs: x0..x30, sp, pc, pstate (ELF_NGREG 34). */
#define ARM64_NGREG 34

/* Linux user_fpsimd_state. */
struct core_fpsimd
{
	__uint128_t vregs[32];
	uint32_t fpsr;
	uint32_t fpcr;
	uint32_t reserved[2];
};

_Static_assert(sizeof(struct core_fpsimd) == 528, "user_fpsimd_state");

static int gpr_get(struct process *t, void *to)
{
	struct sigcontext *ctx __free(kfree) = regset_context(t);

	if (!ctx)
		return -ENOMEM;
	memcpy(to, ctx->regs, ARM64_NGREG * sizeof(uint64_t));
	return (int)(ARM64_NGREG * sizeof(uint64_t));
}

static int gpr_set(struct process *t, const void *from)
{
	struct sigcontext *ctx __free(kfree) = regset_context(t);
	const uint64_t nr = syscall_frame_nr(&t->syscall_frame);

	if (!ctx)
		return -ENOMEM;
	memcpy(ctx->regs, from, ARM64_NGREG * sizeof(uint64_t));
	if (!signal_sigcontext_validate_and_sanitize(ctx))
		return -EIO;
	signal_fill_syscall_frame_from_sigcontext(&t->syscall_frame, ctx);
	syscall_frame_set_nr(&t->syscall_frame, nr);
	return 0;
}

static int fpr_get(struct process *t, void *to)
{
	struct sigcontext *ctx __free(kfree) = regset_context(t);
	const struct fpsimd_context *rec;
	struct core_fpsimd fp;

	if (!ctx)
		return -ENOMEM;
	rec = (const struct fpsimd_context *)ctx->__reserved;
	memset(&fp, 0, sizeof(fp));
	memcpy(fp.vregs, rec->vregs, sizeof(fp.vregs));
	fp.fpsr = rec->fpsr;
	fp.fpcr = rec->fpcr;
	memcpy(to, &fp, sizeof(fp));
	return (int)sizeof(fp);
}

static int fpr_set(struct process *t, const void *from)
{
	struct sigcontext *ctx __free(kfree) = regset_context(t);
	struct fpsimd_context *rec;
	struct core_fpsimd fp;

	if (!ctx)
		return -ENOMEM;
	memcpy(&fp, from, sizeof(fp));
	rec = (struct fpsimd_context *)ctx->__reserved;
	memcpy(rec->vregs, fp.vregs, sizeof(rec->vregs));
	rec->fpsr = fp.fpsr;
	rec->fpcr = fp.fpcr;
	fpu_load_sigcontext(&t->task, ctx);
	return 0;
}

/* TPIDR_EL0. */
static int tls_get(struct process *t, void *to)
{
	const uint64_t tls = process_tls_get(t);

	memcpy(to, &tls, sizeof(tls));
	return (int)sizeof(tls);
}

static int tls_set(struct process *t, const void *from)
{
	uint64_t tls;

	memcpy(&tls, from, sizeof(tls));
	process_tls_set(t, tls);
	return 0;
}

/* The number of the call @t is in; -1 for none. */
static int system_call_get(struct process *t, void *to)
{
	const int32_t nr = (int32_t)syscall_frame_nr(&t->syscall_frame);

	memcpy(to, &nr, sizeof(nr));
	return (int)sizeof(nr);
}

static int system_call_set(struct process *t, const void *from)
{
	int32_t nr;

	memcpy(&nr, from, sizeof(nr));
	syscall_frame_set_nr(&t->syscall_frame, (uint64_t)(int64_t)nr);
	return 0;
}

static const struct user_regset arm64_regsets[] = {
	{ .note_name = NN_PRSTATUS, .note_type = NT_PRSTATUS,
	  .size = sizeof(uint64_t), .get = gpr_get, .set = gpr_set },
	{ .note_name = NN_PRFPREG, .note_type = NT_PRFPREG,
	  .size = sizeof(uint32_t), .get = fpr_get, .set = fpr_set },
	{ .note_name = NN_ARM_TLS, .note_type = NT_ARM_TLS,
	  .size = sizeof(uint64_t), .get = tls_get, .set = tls_set },
	{ .note_name = NN_ARM_SYSTEM_CALL, .note_type = NT_ARM_SYSTEM_CALL,
	  .size = sizeof(int32_t), .get = system_call_get,
	  .set = system_call_set },
};

const struct user_regset_view *native_regset_view(void)
{
	static const struct user_regset_view view = {
		.regsets = arm64_regsets,
		.n = sizeof(arm64_regsets) / sizeof(arm64_regsets[0]),
		.machine = EM_AARCH64,
	};

	return &view;
}

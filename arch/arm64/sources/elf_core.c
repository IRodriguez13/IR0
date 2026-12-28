/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: elf_core.c
 * Description: arm64 register images of an ELF core dump.
 */

#include <ir0/elf_core.h>
#include <asm/sigcontext.h>
#include <string.h>

#define EM_AARCH64 183U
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

uint16_t elf_core_machine(void)
{
	return EM_AARCH64;
}

size_t elf_core_gregs(const struct sigcontext *ctx, uint64_t tls, void *out)
{
	(void)tls; /* tpidr_el0 is NT_ARM_TLS, not part of pr_reg. */
	memcpy(out, ctx->regs, ARM64_NGREG * sizeof(uint64_t));
	return ARM64_NGREG * sizeof(uint64_t);
}

void elf_core_set_gregs(struct sigcontext *ctx, uint64_t *tls, const void *in)
{
	(void)tls; /* tpidr_el0 is NT_ARM_TLS, not part of pr_reg. */
	memcpy(ctx->regs, in, ARM64_NGREG * sizeof(uint64_t));
}

/* All of pr_reg is in the frame. */
void elf_core_thread_gregs(const struct task *t, void *out)
{
	(void)t;
	(void)out;
}

int elf_core_set_thread_gregs(struct task *t, const void *in)
{
	(void)t;
	(void)in;
	return 0;
}

size_t elf_core_fpregs(const struct sigcontext *ctx, void *out)
{
	const struct fpsimd_context *rec =
		(const struct fpsimd_context *)ctx->__reserved;
	struct core_fpsimd fp;

	memset(&fp, 0, sizeof(fp));
	if (rec->head.magic == FPSIMD_MAGIC)
	{
		memcpy(fp.vregs, rec->vregs, sizeof(fp.vregs));
		fp.fpsr = rec->fpsr;
		fp.fpcr = rec->fpcr;
	}
	memcpy(out, &fp, sizeof(fp));
	return sizeof(fp);
}

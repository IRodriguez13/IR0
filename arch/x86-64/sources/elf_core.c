/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: elf_core.c
 * Description: x86-64 register images of an ELF core dump.
 */

#include <ir0/elf_core.h>
#include <asm/sigcontext.h>
#include <string.h>

#define EM_X86_64 62U
/* Linux x86-64 user_regs_struct: 27 registers (ELF_NGREG). */
#define X86_64_NGREG 27
/* struct sigcontext starts with the first 21 of them, in the same order. */
#define X86_64_SIGCONTEXT_GREGS 21
#define X86_64_FS_BASE 21

_Static_assert(sizeof(struct _fpstate_64) == 512,
	       "NT_PRFPREG is the 512-byte FXSAVE image");

uint16_t elf_core_machine(void)
{
	return EM_X86_64;
}

size_t elf_core_gregs(const struct sigcontext *ctx, uint64_t tls, void *out)
{
	uint64_t regs[X86_64_NGREG];

	memset(regs, 0, sizeof(regs));
	memcpy(regs, &ctx->r15, X86_64_SIGCONTEXT_GREGS * sizeof(uint64_t));
	regs[X86_64_FS_BASE] = tls;
	memcpy(out, regs, sizeof(regs));
	return sizeof(regs);
}

void elf_core_set_gregs(struct sigcontext *ctx, uint64_t *tls, const void *in)
{
	uint64_t regs[X86_64_NGREG];

	memcpy(regs, in, sizeof(regs));
	memcpy(&ctx->r15, regs, X86_64_SIGCONTEXT_GREGS * sizeof(uint64_t));
	*tls = regs[X86_64_FS_BASE];
}

size_t elf_core_fpregs(const struct sigcontext *ctx, void *out)
{
	memcpy(out, &ctx->fpstate.legacy, sizeof(ctx->fpstate.legacy));
	return sizeof(ctx->fpstate.legacy);
}

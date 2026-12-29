/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: elf_core_ia32.c
 * Description: The registers of 32-bit code in an ELF core dump and in
 *              ptrace(2) (Linux arch/x86/kernel/ptrace.c, x86_32_regsets).
 */

#include "fpu_xstate.h"
#include <ir0/compat.h>
#include <ir0/process.h>
#include <asm/segment.h>
#include <asm/sigcontext.h>
#include <string.h>

/* Slots of the native user_regs_struct, of 27 registers. */
#define X86_64_NGREG 27
#define X86_64_FS_BASE 21
#define X86_64_GS_BASE 22
/* i386 user_regs_struct: 17 registers. */
#define IA32_NGREG 17
#define IA32_EAX 6
#define IA32_FS 9
#define IA32_GS 10
#define IA32_ORIG_EAX 11
/* The errors of a system call: from -4095 on. */
#define MAX_ERRNO 4095U
#define FXSAVE_BYTES 512U
#define FSAVE_BYTES 112U
/* struct user_i387_ia32_struct: without what a signal frame adds. */
#define FPREGS_IA32_BYTES 108U
#define FSAVE_FCS 16
#define FSAVE_FOS 24

/* The slot of user_regs_struct of 64 bits for each one of i386. */
static const uint8_t ia32_slot[IA32_NGREG] = {
	5,  /* EBX */
	11, /* ECX */
	12, /* EDX */
	13, /* ESI */
	14, /* EDI */
	4,  /* EBP */
	10, /* EAX */
	23, /* DS */
	24, /* ES */
	25, /* FS */
	26, /* GS */
	15, /* ORIG_EAX */
	16, /* EIP */
	17, /* CS */
	18, /* EFLAGS */
	19, /* ESP */
	20, /* SS */
};

int compat_user_mode(const struct arch_syscall_frame *regs)
{
	return (uint16_t)regs->cs == USER32_CODE_SEL;
}

size_t compat_core_gregs(void *to, const void *native)
{
	uint64_t regs[X86_64_NGREG];
	uint32_t out[IA32_NGREG];
	unsigned int i;

	memcpy(regs, native, sizeof(regs));
	for (i = 0; i < IA32_NGREG; i++)
		out[i] = (uint32_t)regs[ia32_slot[i]];
	memcpy(to, out, sizeof(out));
	return sizeof(out);
}

/*
 * Linux putreg32(). The high halves become zero, but for the error of a
 * system call in EAX: whether the call starts again is seen in all of RAX
 * (Linux syscall_get_error()).
 */
void compat_core_set_gregs(void *native, const void *from)
{
	uint64_t regs[X86_64_NGREG];
	uint32_t in[IA32_NGREG];
	unsigned int i;

	memcpy(regs, native, sizeof(regs));
	memcpy(in, from, sizeof(in));
	/* A base goes with the selector it was loaded by. */
	if ((uint16_t)in[IA32_FS] != (uint16_t)regs[ia32_slot[IA32_FS]])
		regs[X86_64_FS_BASE] = 0;
	if ((uint16_t)in[IA32_GS] != (uint16_t)regs[ia32_slot[IA32_GS]])
		regs[X86_64_GS_BASE] = 0;
	for (i = 0; i < IA32_NGREG; i++)
		regs[ia32_slot[i]] = in[i];
	if ((int32_t)in[IA32_ORIG_EAX] >= 0 && in[IA32_EAX] >= -MAX_ERRNO)
		regs[ia32_slot[IA32_EAX]] = (uint64_t)(int64_t)(int32_t)in[IA32_EAX];
	memcpy(native, regs, sizeof(regs));
}

size_t compat_core_fpregs(const struct sigcontext *ctx, void *to)
{
	uint8_t image[FSAVE_BYTES];
	const uint32_t cs = (uint16_t)ctx->cs;
	const uint32_t ds = 0xffff0000U | USER_DATA_SEL;

	if (ia32_fsave_from_fxsave((const uint8_t *)&ctx->fpstate, FXSAVE_BYTES,
				   image, sizeof(image)) < 0)
		return 0;
	memcpy(image + FSAVE_FCS, &cs, sizeof(cs));
	memcpy(image + FSAVE_FOS, &ds, sizeof(ds));
	memcpy(to, image, FPREGS_IA32_BYTES);
	return FPREGS_IA32_BYTES;
}

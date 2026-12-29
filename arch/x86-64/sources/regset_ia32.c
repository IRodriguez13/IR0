/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: regset_ia32.c
 * Description: The registers of 32-bit code for ptrace(2) and core dumps (Linux
 *              arch/x86/kernel/ptrace.c, x86_32_regsets).
 */

#include "fpu_xstate.h"
#include "regset.h"
#include "segment.h"
#include <ir0/compat.h>
#include <ir0/errno.h>
#include <ir0/process.h>
#include <ir0/regset.h>
#include <asm/ldt.h>
#include <asm/segment.h>
#include <linux/elf.h>
#include <string.h>

/* Slots of the native user_regs_struct. */
#define X86_64_CS 17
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
#define TLS_ENTRIES (GDT_ENTRY_TLS_MAX - GDT_ENTRY_TLS_MIN + 1)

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

static int genregs32_get(struct process *t, void *to)
{
	uint64_t regs[X86_64_NGREG];
	uint32_t out[IA32_NGREG];
	int ret = genregs_get(t, regs);
	unsigned int i;

	if (ret < 0)
		return ret;
	for (i = 0; i < IA32_NGREG; i++)
		out[i] = (uint32_t)regs[ia32_slot[i]];
	memcpy(to, out, sizeof(out));
	return (int)sizeof(out);
}

/*
 * Linux putreg32(). The high halves become zero, but for the error of a
 * system call in EAX: whether the call starts again is seen in all of RAX
 * (Linux syscall_get_error()).
 */
static int genregs32_set(struct process *t, const void *from)
{
	uint64_t regs[X86_64_NGREG];
	uint32_t in[IA32_NGREG];
	int ret = genregs_get(t, regs);
	unsigned int i;

	if (ret < 0)
		return ret;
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
	return genregs_set(t, regs);
}

/* The FSAVE image of the x87 state (Linux convert_from_fxsr()). */
static int fpregs32_get(struct process *t, void *to)
{
	uint8_t fx[FXSAVE_BYTES];
	uint8_t image[FSAVE_BYTES];
	const uint32_t cs = (uint16_t)t->syscall_frame.cs;
	const uint32_t ds = 0xffff0000U | USER_DATA_SEL;
	int ret = xfpregs_get(t, fx);

	if (ret < 0)
		return ret;
	if (ia32_fsave_from_fxsave(fx, sizeof(fx), image, sizeof(image)) < 0)
		return -EINVAL;
	memcpy(image + FSAVE_FCS, &cs, sizeof(cs));
	memcpy(image + FSAVE_FOS, &ds, sizeof(ds));
	memcpy(to, image, FPREGS_IA32_BYTES);
	return (int)FPREGS_IA32_BYTES;
}

static int fpregs32_set(struct process *t, const void *from)
{
	uint8_t fx[FXSAVE_BYTES];
	int ret = xfpregs_get(t, fx);

	if (ret < 0)
		return ret;
	if (ia32_fsave_to_fxsave(from, FPREGS_IA32_BYTES, fx, sizeof(fx)) < 0)
		return -EINVAL;
	return xfpregs_set(t, fx);
}

/* The TLS entries of the GDT, for a debugger that reads a core. */
static int tls32_get(struct process *t, void *to)
{
	struct user_desc info[TLS_ENTRIES];
	uint64_t used = 0;
	unsigned int i;

	for (i = 0; i < TLS_ENTRIES; i++)
	{
		used |= t->task.arch.tls_array[i];
		tls_get_desc(&t->task, GDT_ENTRY_TLS_MIN + i, &info[i]);
	}
	if (!used)
		return -ENODEV;
	memcpy(to, info, sizeof(info));
	return (int)sizeof(info);
}

static const struct user_regset ia32_regsets[] = {
	{ .note_name = NN_PRSTATUS, .note_type = NT_PRSTATUS,
	  .size = sizeof(uint32_t), .get = genregs32_get,
	  .set = genregs32_set },
	{ .note_name = NN_PRFPREG, .note_type = NT_PRFPREG,
	  .size = sizeof(uint32_t), .get = fpregs32_get, .set = fpregs32_set },
	{ .note_name = NN_PRXFPREG, .note_type = NT_PRXFPREG,
	  .size = sizeof(uint32_t), .get = xfpregs_get, .set = xfpregs_set },
	{ .note_name = NN_X86_XSTATE, .note_type = NT_X86_XSTATE,
	  .size = sizeof(uint64_t), .get = xstateregs_get,
	  .set = xstateregs_set },
	{ .note_name = NN_386_TLS, .note_type = NT_386_TLS,
	  .size = sizeof(struct user_desc), .get = tls32_get },
};

const struct user_regset_view *compat_regset_view(void)
{
	static const struct user_regset_view view = {
		.regsets = ia32_regsets,
		.n = sizeof(ia32_regsets) / sizeof(ia32_regsets[0]),
		.machine = EM_386,
	};

	return &view;
}

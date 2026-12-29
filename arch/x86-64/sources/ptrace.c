/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: ptrace.c
 * Description: x86-64 ptrace requests (Linux arch_ptrace()).
 */

#include <ir0/ptrace.h>
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/process.h>
#include <ir0/regset.h>
#include <asm/debug_trap.h>
#include <asm/processor-flags.h>
#include <asm/ptrace-abi.h>
#include <linux/elf.h>
#include <linux/ptrace.h>
#include <string.h>

/* struct user and struct user32: the registers first, DR0 to DR7 last. */
#define USER_DEBUGREG 848U
#define USER_BYTES 912U
#define USER32_DEBUGREG 252U
#define USER32_BYTES 284U
#define NR_DEBUGREGS 8U

int user_enable_single_step(process_t *t)
{
	if (!(t->syscall_frame.rflags & X86_EFLAGS_TF))
	{
		t->syscall_frame.rflags |= X86_EFLAGS_TF;
		t->task.arch.forced_tf = 1;
	}
	return 0;
}

void user_disable_single_step(process_t *t)
{
	if (!t->task.arch.forced_tf)
		return;
	t->task.arch.forced_tf = 0;
	t->syscall_frame.rflags &= ~X86_EFLAGS_TF;
	t->task.arch.rflags &= ~X86_EFLAGS_TF;
}

/*
 * PTRACE_PEEKUSR, and PTRACE_POKEUSR if @set, of @word at @addr of struct
 * user in the ABI of the tracer. What is neither a general nor a debug
 * register reads as 0, and only a 32-bit tracer may write there, in vain.
 */
static int64_t ptrace_user_word(process_t *t, uint64_t addr, int set,
				uint64_t *word)
{
	const int compat = in_compat_syscall();
	const struct user_regset *gregs = user_regset_view(compat)->regsets;
	const size_t size = long_user_bytes();
	const uint64_t debugreg = compat ? USER32_DEBUGREG : USER_DEBUGREG;
	uint8_t *regs __free(kfree) = NULL;
	int n;

	if ((addr & (size - 1)) || addr >= (compat ? USER32_BYTES : USER_BYTES))
		return -EIO;
	if (!set)
		*word = 0;
	if (addr >= debugreg && addr < debugreg + NR_DEBUGREGS * size)
	{
		const unsigned int regno = (unsigned int)((addr - debugreg) / size);

		if (set)
			return ptrace_set_debugreg(&t->task, regno, *word);
		*word = ptrace_get_debugreg(&t->task, regno);
		return 0;
	}
	regs = kmalloc(USER_REGSET_MAX);
	if (!regs)
		return -ENOMEM;
	n = gregs->get(t, regs);
	if (n < 0)
		return n;
	if (addr >= (uint64_t)n)
		return set && !compat ? -EIO : 0;
	if (!set)
	{
		memcpy(word, regs + addr, size);
		return 0;
	}
	memcpy(regs + addr, word, size);
	return gregs->set(t, regs);
}

int64_t ptrace_isa_request(process_t *t, long request, uint64_t addr,
			   uint64_t data)
{
	void *ubuf = (void *)data;
	uint64_t word;
	int64_t ret;

	switch (request)
	{
	case PTRACE_PEEKUSR:
		ret = ptrace_user_word(t, addr, 0, &word);
		if (ret < 0)
			return ret;
		return copy_to_user(ubuf, &word, long_user_bytes()) ?
			-EFAULT : 0;
	case PTRACE_POKEUSR:
		return ptrace_user_word(t, addr, 1, &data);
	case PTRACE_GETREGS:
		return ptrace_getset_regs(t, NT_PRSTATUS, 0, ubuf);
	case PTRACE_SETREGS:
		return ptrace_getset_regs(t, NT_PRSTATUS, 1, ubuf);
	case PTRACE_GETFPREGS:
		return ptrace_getset_regs(t, NT_PRFPREG, 0, ubuf);
	case PTRACE_SETFPREGS:
		return ptrace_getset_regs(t, NT_PRFPREG, 1, ubuf);
	/* Of i386, whose GETFPREGS has the x87 state only. */
	case PTRACE_GETFPXREGS:
		return in_compat_syscall() ?
			ptrace_getset_regs(t, NT_PRXFPREG, 0, ubuf) : -EIO;
	case PTRACE_SETFPXREGS:
		return in_compat_syscall() ?
			ptrace_getset_regs(t, NT_PRXFPREG, 1, ubuf) : -EIO;
	default:
		return -EIO;
	}
}

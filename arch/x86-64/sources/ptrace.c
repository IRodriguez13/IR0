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
#include <ir0/errno.h>
#include <asm/ptrace-abi.h>
#include <linux/elf.h>

int64_t ptrace_isa_request(process_t *t, long request, uint64_t addr,
			   uint64_t data)
{
	void *ubuf = (void *)data;

	(void)addr;
	switch (request)
	{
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

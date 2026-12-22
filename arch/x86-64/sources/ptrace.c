/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: ptrace.c
 * Description: x86-64 ptrace requests (Linux arch_ptrace()).
 */

#include <ir0/ptrace.h>
#include <ir0/errno.h>
#include <asm/ptrace-abi.h>

int64_t ptrace_isa_request(process_t *t, long request, uint64_t addr,
			   uint64_t data)
{
	(void)addr;
	switch (request)
	{
	case PTRACE_GETREGS:
		return ptrace_getregs(t, (void *)data);
	case PTRACE_SETREGS:
		return ptrace_setregs(t, (const void *)data);
	default:
		return -EIO;
	}
}

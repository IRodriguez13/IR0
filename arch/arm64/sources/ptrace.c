/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: ptrace.c
 * Description: arm64 ptrace requests (Linux arch_ptrace()): the registers
 * go through PTRACE_GETREGSET, so none is ISA-only yet.
 */

#include <ir0/ptrace.h>
#include <ir0/errno.h>

int64_t ptrace_isa_request(process_t *t, long request, uint64_t addr,
			   uint64_t data)
{
	(void)t;
	(void)request;
	(void)addr;
	(void)data;
	return -EIO;
}

/* Software step (MDSCR_EL1.SS) is not there yet. */
int user_enable_single_step(process_t *t)
{
	(void)t;
	return -EIO;
}

void user_disable_single_step(process_t *t)
{
	(void)t;
}

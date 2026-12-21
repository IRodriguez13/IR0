/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: registers of a signal
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: registers_x86-64.c
 * Description: What the host saved of the CPU, on x86-64.
 */

#define _GNU_SOURCE

#include "internal.h"

#include <ucontext.h>

/* Page fault error code: the access was a write. */
#define X86_PF_WRITE 0x2

void host_fault_registers(const void *context, struct host_fault *fault)
{
	const mcontext_t *mc = &((const ucontext_t *)context)->uc_mcontext;

	fault->write = (mc->gregs[REG_ERR] & X86_PF_WRITE) != 0;
	fault->ip = (uintptr_t)mc->gregs[REG_RIP];
	fault->sp = (uintptr_t)mc->gregs[REG_RSP];
	fault->fp = (uintptr_t)mc->gregs[REG_RBP];
}

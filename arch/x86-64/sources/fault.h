/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fault.h
 * Description: x86-64 exception entry points implemented in fault.c.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

/* Architectural exception vectors (Intel SDM vol. 3 table 6-1). */
enum x86_trap
{
	X86_TRAP_DE = 0,	/* divide error */
	X86_TRAP_DB = 1,	/* debug */
	X86_TRAP_NMI = 2,	/* non-maskable interrupt: not an exception */
	X86_TRAP_BP = 3,	/* int3 */
	X86_TRAP_OF = 4,	/* into overflow */
	X86_TRAP_BR = 5,	/* bound range */
	X86_TRAP_UD = 6,	/* invalid opcode */
	X86_TRAP_NM = 7,	/* device not available */
	X86_TRAP_DF = 8,	/* double fault */
	X86_TRAP_OLD_MF = 9,	/* coprocessor segment overrun (pre-486) */
	X86_TRAP_TS = 10,	/* invalid TSS */
	X86_TRAP_NP = 11,	/* segment not present */
	X86_TRAP_SS = 12,	/* stack segment */
	X86_TRAP_GP = 13,	/* general protection */
	X86_TRAP_PF = 14,	/* page fault */
	X86_TRAP_MF = 16,	/* x87 floating point */
	X86_TRAP_AC = 17,	/* alignment check */
	X86_TRAP_MC = 18,	/* machine check */
	X86_TRAP_XF = 19,	/* SIMD floating point */
	X86_TRAP_CP = 21,	/* control protection (CET) */
	X86_NR_EXCEPTIONS = 32,
};

void page_fault_handler_x64(uint64_t *stack);
/*
 * An exception of the CPU on the frame at @stack: [vector, error code, RIP,
 * CS, RFLAGS, RSP, SS], the general registers below it (isr_stubs_64.asm).
 */
void x86_exception_handle(uint64_t vector, uint64_t *stack);
/*
 * The FPU backend: the exceptions of an x87 (#MF) or SSE (#XF) trap of the
 * current task that are both raised and unmasked (status bits).
 */
unsigned int fpu_exception_status(uint64_t vector);

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fault.h
 * Description: ISA-neutral description of a CPU fault. ISA backends decode
 *              their exception frame into struct ir0_fault; portable code
 *              (signals, panic, diagnostics) never reads vectors or ESR.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

struct page_fault_info;

/* What went wrong, independent of how the ISA numbers it. */
enum ir0_fault_kind
{
	IR0_FAULT_OTHER = 0,
	IR0_FAULT_PAGE,           /* translation or permission fault on an access */
	IR0_FAULT_PROTECTION,     /* x86 #GP/#TS/#BR/#OF/#CP */
	IR0_FAULT_STACK_SEGMENT,  /* x86 #SS */
	IR0_FAULT_ILLEGAL_INSN,   /* x86 #UD, ARM64 undefined / unknown EC */
	IR0_FAULT_ARITHMETIC,     /* x86 #DE/#MF/#XM, ARM64 FP trap */
	IR0_FAULT_ALIGNMENT,      /* ARM64 PC/SP alignment, x86 #AC */
	IR0_FAULT_BREAKPOINT,     /* ARM64 BRK, x86 #BP/#DB */
	IR0_FAULT_DOUBLE,         /* x86 #DF: never recoverable */
	IR0_FAULT_SEGMENT_NOT_PRESENT, /* x86 #NP */
	IR0_FAULT_MACHINE_CHECK,  /* x86 #MC, ARM64 SError: hardware, never recoverable */
};

struct ir0_fault
{
	enum ir0_fault_kind kind;
	unsigned int hw_code;  /* raw ISA code, printed only: x86 vector, ARM64 ESR.EC */
	uintptr_t addr;        /* faulting data address (PAGE/ALIGNMENT), else 0 */
	uintptr_t ip;
	uintptr_t sp;
	uint64_t syndrome;     /* x86 error code, ARM64 ESR_EL1 */
	uint64_t status;       /* x86 RFLAGS, ARM64 SPSR_EL1 */
	uint64_t code_seg;     /* x86 CS; 0 without segmentation */
	uint64_t stack_seg;    /* x86 SS; 0 without segmentation */
	int present;
	int write;
	int exec;
	/*
	 * Linux si_code for this class when the ISA already knows it.
	 * 0: the signal path decides (page faults use present/not-present).
	 */
	int si_code;
};

/* Fill @fault from a decoded page fault (kind = IR0_FAULT_PAGE). */
void ir0_fault_from_page_fault(struct ir0_fault *fault,
			       const struct page_fault_info *info);

/*
 * Signal a user task receives for a synchronous exception of @fault's
 * class, the one mapping for every ISA (Linux arch/x86/kernel/traps.c,
 * arch/arm64/kernel/traps.c). Page faults that the MM fault path cannot
 * resolve are SIGSEGV. Returns 0 for a class that is never a user signal
 * (x86 #DF): the caller treats the fault as fatal to the kernel.
 */
int fault_signal(const struct ir0_fault *fault);

/* Stable upper-case name for logs ("PAGE_FAULT", "INVALID_OPCODE", ...). */
const char *ir0_fault_kind_name(enum ir0_fault_kind kind);

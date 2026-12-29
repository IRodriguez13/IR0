/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fault.c
 * Description: x86-64 CPU exception entry; #PF decode dispatches to mm/fault/page_fault.c.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/extable.h>
#include <ir0/fault.h>
#include <ir0/oops.h>
#include <ir0/page_fault.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/syscall_frame.h>
#include <asm-generic/processor.h>
#include <asm/debug_trap.h>
#include <stdint.h>
#include <string.h>
#include "fault.h"

void page_fault_handler_x64(uint64_t *stack)
{
	struct page_fault_info info;
	int ret;

	ret = page_fault_decode(&info, stack ? stack[1] : 0, stack);
	if (ret < 0)
		panic("page_fault_decode failed");

	mm_page_fault_handle(&info, stack);
}

/*
 * The SIGFPE code of an x87 (#MF) or SSE (#XF) exception (Linux
 * fpu__exception_code()): the first exception that is both raised and
 * unmasked. 0 means none is, and the trap was spurious.
 */
static int fpu_exception_code(uint64_t vector)
{
	unsigned int err = fpu_exception_status(vector);

	if (err & 0x001)
		return FPE_FLTINV;
	if (err & 0x004)
		return FPE_FLTDIV;
	if (err & 0x008)
		return FPE_FLTOVF;
	if (err & 0x012)
		return FPE_FLTUND;
	if (err & 0x020)
		return FPE_FLTRES;
	return 0;
}

/*
 * Decode an exception frame into the portable fault description. Classes
 * and codes follow Linux arch/x86/kernel/traps.c; fault_signal() maps the
 * class to the signal, and a code left 0 is delivered as SI_KERNEL, as
 * Linux does for #GP, #TS, #NP, #SS, #OF and #BR.
 */
static void x86_fault_from_frame(struct ir0_fault *fault, uint64_t vector,
				 const uint64_t *stack)
{
	memset(fault, 0, sizeof(*fault));
	fault->hw_code = (unsigned int)vector;
	fault->syndrome = stack[1];
	fault->ip = (uintptr_t)stack[2];
	fault->code_seg = stack[3];
	fault->status = stack[4];
	fault->sp = (uintptr_t)stack[5];
	fault->stack_seg = stack[6];
	switch (vector)
	{
	case X86_TRAP_DE:
		fault->kind = IR0_FAULT_ARITHMETIC;
		fault->si_code = FPE_INTDIV;
		break;
	case X86_TRAP_MF:
	case X86_TRAP_XF:
		fault->kind = IR0_FAULT_ARITHMETIC;
		fault->si_code = fpu_exception_code(vector);
		break;
	case X86_TRAP_OLD_MF:
		fault->kind = IR0_FAULT_ARITHMETIC;
		fault->si_code = FPE_FLTINV;
		break;
	case X86_TRAP_DB:	/* si_code is x86_debug()'s to say */
		fault->kind = IR0_FAULT_BREAKPOINT;
		fault->addr = fault->ip;
		break;
	case X86_TRAP_BP:
		fault->kind = IR0_FAULT_BREAKPOINT;
		break;
	case X86_TRAP_UD:
		fault->kind = IR0_FAULT_ILLEGAL_INSN;
		fault->si_code = ILL_ILLOPN;
		break;
	case X86_TRAP_DF:
		fault->kind = IR0_FAULT_DOUBLE;
		break;
	case X86_TRAP_MC:
		fault->kind = IR0_FAULT_MACHINE_CHECK;
		break;
	case X86_TRAP_OF:
	case X86_TRAP_BR:
	case X86_TRAP_TS:
	case X86_TRAP_GP:
		fault->kind = IR0_FAULT_PROTECTION;
		break;
	case X86_TRAP_CP:
		fault->kind = IR0_FAULT_PROTECTION;
		fault->si_code = SEGV_CPERR;
		break;
	case X86_TRAP_NP:
		fault->kind = IR0_FAULT_SEGMENT_NOT_PRESENT;
		break;
	case X86_TRAP_SS:
		fault->kind = IR0_FAULT_STACK_SEGMENT;
		break;
	case X86_TRAP_PF:
		fault->kind = IR0_FAULT_PAGE;
		fault->addr = read_fault_address();
		break;
	case X86_TRAP_AC:
		fault->kind = IR0_FAULT_ALIGNMENT;
		fault->si_code = BUS_ADRALN;
		break;
	default:
		/*
		 * #NM (the FPU is never lazily disabled), the confidential
		 * computing traps (#VE, #HV, #VC, #SX) IR0 does not enable, and
		 * the reserved vectors: none can happen, so a kernel one is a bug.
		 */
		fault->kind = IR0_FAULT_OTHER;
		break;
	}
}

/*
 * A CPU exception the vector handlers did not consume. From user mode it
 * becomes a signal delivered on this frame; replaying the instruction
 * before the handler ran would fault again. Anything else is fatal.
 */
static void x86_exception(uint64_t vector, uint64_t *stack)
{
	process_t *current = process_get_current();
	struct ir0_fault fault;
	int sig;
	int stack_overflow;
	panic_level_t level = PANIC_KERNEL_BUG;

	x86_fault_from_frame(&fault, vector, stack);
	sig = fault_signal(&fault);
	if (exception_frame_is_user(stack) && current && sig != 0)
	{
		/* Linux math_error(): no unmasked exception raised, no signal. */
		if (fault.kind == IR0_FAULT_ARITHMETIC && fault.si_code == 0)
			return;
		force_sig_fault(sig, &fault, stack);
		return;
	}

	/* RSP in a kernel stack's guard page: overflow, or #DF delivering it. */
	stack_overflow = ir0_fault_sp_in_kstack_guard(fault.sp);
	if (stack_overflow)
		level = PANIC_STACK_OVERFLOW;
	else if (vector == X86_TRAP_DF || vector == X86_TRAP_MC)
		level = PANIC_HARDWARE_FAULT;
	panic_note_fault(&fault, current ? (unsigned int)current->task.pid : 0,
			 current ? current->comm : "(none)");
	panicex("CPU exception: see FAULT FRAME; the panic site is the reporter",
		level, __FILE__, __LINE__, "exception_frame");
}

static void x86_debug(uint64_t *stack)
{
	struct ir0_fault fault;

	if (!exception_frame_is_user(stack))
	{
		debug_trap_kernel(stack);
		return;
	}
	x86_fault_from_frame(&fault, X86_TRAP_DB, stack);
	fault.si_code = debug_trap_user(stack);
	if (fault.si_code != 0)
		force_sig_fault(SIGTRAP, &fault, stack);
}

/* A copy to or from the program that finds no page: it is told how far it got. */
static int fixup_exception(uint64_t *stack)
{
	const uintptr_t to = search_exception_tables(stack[2]);

	if (!to)
		return 0;
	stack[2] = to;
	return 1;
}

void x86_exception_handle(uint64_t vector, uint64_t *stack)
{
	if (vector == X86_TRAP_PF && !exception_frame_is_user(stack) &&
	    fixup_exception(stack))
		return;
	if (vector == X86_TRAP_DB)
		x86_debug(stack);
	else if (vector == X86_TRAP_PF)
		page_fault_handler_x64(stack);
	else
		x86_exception(vector, stack);
}

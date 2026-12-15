/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: isr_handlers.c
 * Description: C entry for every x86-64 vector: CPU exceptions, the NMI,
 *              legacy PIC lines and the local APIC vectors.
 */

#include <interrupt/idt.h>
#include <drivers/irq/i8259.h>
#include <ir0/entry.h>
#include <ir0/signals.h>
#include <ir0/oops.h>
#include <ir0/fault.h>
#include <ir0/ktm/stack_watch.h>
#include <ir0/ktm/klog.h>
#include <asm/debug_trap.h>
#include <asm/processor.h>
#include <asm/apic.h>
#include <asm/irq_vectors.h>
#include <ir0/smp.h>
#include <ir0/process.h>
#include <ir0/cpu.h>
#include <ir0/percpu.h>
#include <ir0/irq.h>
#include <config.h>
#include <string.h>
#include <arch/x86-64/sources/fault.h>
#include <ir0/net.h>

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
	X86_FIRST_PIC_VECTOR = 32,
	X86_LAST_PIC_VECTOR = 47,
};

/* Frame at @stack: [vector, error code, RIP, CS, RFLAGS, RSP, SS]. */
static int is_user_frame(const uint64_t *stack)
{
	return stack && (stack[3] & 0x3U) == 0x3U;
}

/*
 * The SIGFPE code of an x87 (#MF) or SSE (#XF) exception from the status
 * the FPU still holds (Linux fpu__exception_code()): the first exception
 * that is both raised and unmasked. 0 means none is, and the trap was
 * spurious.
 */
static int x86_fpu_exception_code(uint64_t vector)
{
	unsigned int err;

	if (vector == X86_TRAP_MF)
	{
		uint16_t swd;
		uint16_t cwd;

		__asm__ volatile("fnstsw %0" : "=m"(swd));
		__asm__ volatile("fnstcw %0" : "=m"(cwd));
		err = swd & ~cwd;
	}
	else
	{
		uint32_t mxcsr;

		__asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
		err = ~(mxcsr >> 7) & mxcsr;
	}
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
		fault->si_code = x86_fpu_exception_code(vector);
		break;
	case X86_TRAP_OLD_MF:
		fault->kind = IR0_FAULT_ARITHMETIC;
		fault->si_code = FPE_FLTINV;
		break;
	case X86_TRAP_DB:	/* not consumed by the debug-trap backend */
		fault->kind = IR0_FAULT_BREAKPOINT;
		fault->si_code = TRAP_TRACE;
		break;
	case X86_TRAP_BP:
		fault->kind = IR0_FAULT_BREAKPOINT;
		fault->si_code = TRAP_BRKPT;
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
	if (is_user_frame(stack) && current && sig != 0)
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

static void isr_handler64_dispatch(uint64_t vector, uint64_t *stack)
{
	if (vector == X86_TRAP_DB)
	{
		if (!is_user_frame(stack))
		{
			ir0_debug_handle_kernel_db(stack);
			return;
		}
		if (ir0_debug_handle_user_db(stack))
			return;
	}
	if (vector == X86_TRAP_PF)
	{
		page_fault_handler_x64(stack);
		return;
	}
	if (vector < X86_NR_EXCEPTIONS)
	{
		x86_exception(vector, stack);
		return;
	}
	/* The local APIC timer: every CPU's periodic tick. */
	if (vector == LOCAL_TIMER_VECTOR)
	{
		void *prev_frame = cpu_local_set_irq_frame(stack);

		apic_timer_interrupt();
		(void)cpu_local_set_irq_frame(prev_frame);
		return;
	}
	if (vector == CALL_FUNCTION_VECTOR)
	{
		apic_eoi();
		generic_smp_call_function_interrupt();
		return;
	}
	if (vector == RESCHEDULE_VECTOR)
	{
		apic_eoi();
		scheduler_ipi();
		return;
	}
	if (vector >= X86_FIRST_PIC_VECTOR && vector <= X86_LAST_PIC_VECTOR)
	{
		uint8_t irq = (uint8_t)(vector - X86_FIRST_PIC_VECTOR);
		void *prev_frame = cpu_local_set_irq_frame(stack);

		(void)irq_dispatch(irq);
#if CONFIG_ENABLE_NETWORKING
		net_stack_handle_irq(irq);
#endif
		(void)cpu_local_set_irq_frame(prev_frame);
		pic_send_eoi64(irq);
	}
}

/*
 * Common C entry for every vector.
 *
 * Interrupts run on the kernel stack of whatever task they preempt, and IR0
 * has no separate IRQ stack. Nesting therefore costs stack that the
 * interrupted chain already spent, which is how a #DF landed with RSP inside
 * the guard page during heavy 9p traffic. The wrapper measures both: how
 * deep the interrupted code was, and how many interrupts are stacked on top.
 *
 * Interrupt handlers run without the big lock; an exception from user mode
 * is kernel work for the task and takes it.
 */
void isr_handler64(uint64_t vector, uint64_t *stack)
{
	int from_user = is_user_frame(stack);
	int user_exception;

	/* Spurious, and every vector nothing installed (idt.c): no EOI. */
	if (vector == SPURIOUS_APIC_VECTOR)
		return;
	/*
	 * Nothing raises NMIs on purpose (no watchdog, no IPI by NMI): Linux
	 * unknown_nmi_error() reports and goes on.
	 */
	if (vector == X86_TRAP_NMI)
	{
		klog_warn_fmt("NMI", "NMI received for unknown reason on CPU%u",
			      cpu_id());
		return;
	}

	user_exception = from_user && vector < X86_NR_EXCEPTIONS;
	/* A page fault takes the big lock itself where it needs it. */
	if (user_exception && vector != X86_TRAP_PF)
		user_exception_enter();
	ktm_stack_watch((uint64_t)(uintptr_t)&vector);
	if (vector < X86_NR_EXCEPTIONS)
	{
		/*
		 * Task context (Linux irqentry_enter(), not irq_enter()): a
		 * page fault may sleep or switch, so it is neither counted
		 * as an interrupt nor held in irq_depth.
		 */
		isr_handler64_dispatch(vector, stack);
	}
	else
	{
		cpu_local_irq_enter();
		ktm_irq_nest_enter();
		isr_handler64_dispatch(vector, stack);
		ktm_irq_nest_exit();
		(void)cpu_local_irq_leave();
	}
	if (user_exception)
		user_exception_exit(stack);
	else if (from_user)
		irqentry_exit_to_user_mode(stack);
}

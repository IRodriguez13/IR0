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
#include <arch/x86-64/sources/ia32_syscall.h>
#include <ir0/net.h>

/* Vectors after the exceptions of the CPU (fault.h). */
enum
{
	X86_FIRST_PIC_VECTOR = 32,
	X86_LAST_PIC_VECTOR = 47,
};

/* Frame at @stack: [vector, error code, RIP, CS, RFLAGS, RSP, SS]. */
static int is_user_frame(const uint64_t *stack)
{
	return stack && (stack[3] & 0x3U) == 0x3U;
}


static void isr_handler64_dispatch(uint64_t vector, uint64_t *stack)
{
	if (vector < X86_NR_EXCEPTIONS)
	{
		x86_exception_handle(vector, stack);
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
	if (vector >= X86_FIRST_MSI_VECTOR &&
	    vector < X86_FIRST_MSI_VECTOR + X86_NR_MSI_VECTORS)
	{
		void *prev_frame = cpu_local_set_irq_frame(stack);

		(void)irq_dispatch((uint32_t)(vector - X86_FIRST_PIC_VECTOR));
		(void)cpu_local_set_irq_frame(prev_frame);
		apic_eoi();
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
 */
void isr_handler64(uint64_t vector, uint64_t *stack)
{
	int from_user = is_user_frame(stack);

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

	ktm_stack_watch((uint64_t)(uintptr_t)&vector);
	if (vector == IA32_SYSCALL_VECTOR)
	{
		/* It has done the exit work of a system call. */
		ia32_syscall(stack);
		return;
	}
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
	if (from_user)
		irqentry_exit_to_user_mode(stack);
}

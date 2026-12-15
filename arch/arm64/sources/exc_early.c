/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: exc_early.c
 * Description: C entry for every arm64 exception vector (vectors.S): EL1
 *              and EL0 synchronous exceptions, the SVC syscall path, IRQs,
 *              and the vectors IR0 does not handle.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "exc_early.h"
#include "irq_backend.h"
#include <ir0/irq.h>
#include <ir0/process.h>
#include <ir0/percpu.h>
#include <ir0/sched.h>
#include <stdint.h>
#include <ir0/ktm/klog.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/entry.h>
#include <ir0/oops.h>
#include <ir0/signals.h>
#include <ir0/page_fault.h>
#include <ir0/tls.h>
#include <asm/exc_frame.h>
#include <asm/esr.h>
#include <ir0/fault.h>
#include <kernel/entry/syscall_dispatch.h>

extern char ir0_el1_vectors[];

static int g_el0_svc_tagged;

int arm64_vbar_early_install(void)
{
	uint64_t vbar = (uint64_t)(uintptr_t)ir0_el1_vectors;

	if ((vbar & 0x7FFUL) != 0)
		return -EINVAL;
	__asm__ volatile("msr vbar_el1, %0" :: "r"(vbar) : "memory");
	__asm__ volatile("isb" ::: "memory");
	return 0;
}

static uint64_t arm64_read_esr(void)
{
	uint64_t esr;

	__asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
	return esr;
}

static uint64_t arm64_read_far(void)
{
	uint64_t far;

	__asm__ volatile("mrs %0, far_el1" : "=r"(far));
	return far;
}

static int frame_from_el0(const uint64_t *frame)
{
	/* SPSR.M[3:0] == EL0t */
	return (frame[ARM64_EXC_IDX_SPSR] & 0xfU) == 0;
}

/*
 * Linux tls_thread_switch(): TPIDR_EL0 is user state that EL0 may write
 * with msr at any time. Take it into the task on every entry from EL0, so
 * the syscall exit and the next switch_to() restore what the task set
 * instead of an older value.
 */
static void arm64_save_user_tls(void)
{
	uint64_t tp;

	if (!process_get_current())
		return;
	__asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
	process_tls_set(process_get_current(), tp);
}

/*
 * A fatal exception: record the fault for the panic report and stop. For
 * an EL1 frame the interrupted SP is the kernel stack just above the
 * frame; the frame's SP slot holds SP_EL0.
 */
static __attribute__((noreturn)) void arm64_exc_die(const char *why, uint64_t esr,
						    uint64_t *frame)
{
	struct ir0_fault fault;
	process_t *p = process_get_current();
	uint64_t sp = frame_from_el0(frame) ?
		frame[ARM64_EXC_IDX_SP] :
		(uint64_t)(uintptr_t)frame + ARM64_EXC_FRAME_SIZE;

	arm64_fault_from_esr(&fault, esr, frame[ARM64_EXC_IDX_ELR], sp,
			     arm64_read_far(), frame[ARM64_EXC_IDX_SPSR]);
	panic_note_fault(&fault, p ? (unsigned int)p->task.pid : 0,
			 p ? p->comm : "(none)");
	panic(why);
}

/*
 * Instruction/data abort: decode ESR/FAR and run the common demand-paging,
 * COW and SIGSEGV policy, as x86 does from its #PF vector. A kernel abort
 * passes no frame: common MM resolves it (uaccess) or panics.
 */
static void arm64_abort_to_common_mm(uint64_t esr, uint64_t *frame)
{
	struct page_fault_info info;

	if (page_fault_decode(&info, esr, frame) != 0)
		panic("arm64: abort decode failed");
	mm_page_fault_handle(&info, frame);
	/*
	 * A fault that slept (I/O, a busy lock) comes back from schedule()
	 * with IRQs on; the exception exit rewrites ELR/SPSR and must not be
	 * interrupted.
	 */
	disable_interrupts();
}

void arm64_exc_sync_el1(uint64_t *frame)
{
	uint64_t esr = arm64_read_esr();
	uint64_t ec = esr_ec(esr);

	if (ec == ESR_EC_IABT_CUR || ec == ESR_EC_DABT_CUR)
	{
		arm64_abort_to_common_mm(esr, NULL);
		return;
	}
	arm64_exc_die("arm64: unhandled EL1 synchronous exception", esr, frame);
}

/*
 * The vectors IR0 does not handle (vectors.S): an exception taken with
 * SP_EL0 at EL1, FIQ, SError, or anything from AArch32. Linux bad_mode()
 * and arm64_serror_panic(): report which one and panic.
 */
void arm64_exc_bad_mode(uint64_t *frame, unsigned int vector)
{
	static const char *const kind[4] = { "Synchronous", "IRQ", "FIQ",
					     "SError" };
	static const char *const from[4] = { "EL1t", "EL1h", "EL0 AArch64",
					     "EL0 AArch32" };
	uint64_t esr = arm64_read_esr();

	klog_error_fmt("ARM64", "Bad mode in %s handler from %s on CPU%u, ESR 0x%016llx",
		       kind[vector & 3U], from[(vector >> 2) & 3U], cpu_id(),
		       (unsigned long long)esr);
	arm64_exc_die("arm64: exception from an unhandled vector", esr, frame);
}

void arm64_exc_irq_el1(uint64_t *frame)
{
	uint32_t iar = arm64_irq_backend_ack();
	uint32_t irq = iar & 0x3ffU;
	void *prev_frame;

	if (frame_from_el0(frame))
		arm64_save_user_tls();
	cpu_local_irq_enter();
	prev_frame = cpu_local_set_irq_frame(frame);
	if (!arm64_handle_ipi(irq))
		(void)irq_dispatch(irq);
	(void)cpu_local_set_irq_frame(prev_frame);
	if (irq < 1020U)
		arm64_irq_backend_eoi(iar);
	(void)cpu_local_irq_leave();
	/* Preemption and signals on the way back to EL0 (Linux irqentry). */
	if (frame_from_el0(frame))
		irqentry_exit_to_user_mode(frame);
}

/*
 * EL0 synchronous exception that is neither a syscall nor an abort: raise
 * the Linux signal for its class. A handler runs on @frame; without one the
 * task dies, since returning would replay the instruction forever.
 */
static void arm64_el0_fault_signal(uint64_t esr, uint64_t *frame)
{
	process_t *p = process_get_current();
	struct ir0_fault fault;

	if (!p || p->mode != USER_MODE)
		panic("arm64: EL0 exception without a user task");
	arm64_fault_from_esr(&fault, esr, frame[ARM64_EXC_IDX_ELR],
			     frame[ARM64_EXC_IDX_SP], arm64_read_far(),
			     frame[ARM64_EXC_IDX_SPSR]);
	force_sig_fault(fault_signal(&fault), &fault, frame);
}

/* Linux el0_svc: the syscall ABI is x8 = number, x0..x5 = arguments. */
static void arm64_el0_svc(uint64_t *frame)
{
	int64_t ret;

	if (!g_el0_svc_tagged)
	{
		g_el0_svc_tagged = 1;
		klog_smoke("ARM64_PRODUCT_EL0_SYSCALL_OK");
	}
	/*
	 * Same entry contract as x86 syscall_64.asm: snapshot the user frame
	 * (fork, clone, sigreturn and restart read p->syscall_frame), dispatch,
	 * then reload the thread pointer of whichever task returns to EL0.
	 * The syscall body runs with IRQs on (Linux PREEMPT_NONE); they are
	 * masked again before the exit, whose ELR/SPSR writes an interrupt
	 * would overwrite. The result goes back in x0.
	 */
	process_capture_syscall_frame_at_entry(frame, frame[ARM64_EXC_IDX_ELR]);
	enable_interrupts();
	ret = syscall_dispatch(frame[8], frame[0], frame[1], frame[2],
			       frame[3], frame[4], frame[5]);
	disable_interrupts();
	frame[0] = (uint64_t)ret;
	process_syscall_restore_exit_regs(frame);
	tls_restore_current();
}

void arm64_exc_sync_lower(uint64_t *frame)
{
	uint64_t esr = arm64_read_esr();
	uint64_t ec = esr_ec(esr);

	arm64_save_user_tls();
	if (ec == ESR_EC_SVC64)
	{
		arm64_el0_svc(frame);
		return;
	}
	if (ec == ESR_EC_FPASIMD)
	{
		uint64_t cpacr;

		/* Lazy enable: retry the trapping instruction. */
		__asm__ volatile("mrs %0, cpacr_el1" : "=r"(cpacr));
		cpacr |= (3UL << 20);
		__asm__ volatile("msr cpacr_el1, %0" :: "r"(cpacr) : "memory");
		__asm__ volatile("isb" ::: "memory");
		return;
	}
	/* A page fault takes the big lock itself where it needs it. */
	if (ec == ESR_EC_IABT_LOWER || ec == ESR_EC_DABT_LOWER)
		arm64_abort_to_common_mm(esr, frame);
	else
	{
		user_exception_enter();
		arm64_el0_fault_signal(esr, frame);
		disable_interrupts();
	}
	user_exception_exit(frame);
}

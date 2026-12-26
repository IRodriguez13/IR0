/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - ARM64: exceptions from EL0
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: el0.c
 * Description: What a program's exception asks of the kernel, once its
 *              registers are in a frame: system calls, aborts and signals.
 *              No instruction of the ISA: arch/wasm, whose programs are
 *              arm64 ones, enters here too.
 */

#include "exc_early.h"

#include <asm/esr.h>
#include <asm/exc_frame.h>
#include <asm/sysreg.h>
#include <ir0/cpu.h>
#include <ir0/entry.h>
#include <ir0/fault.h>
#include <ir0/ktm/klog.h>
#include <ir0/oops.h>
#include <ir0/page_fault.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/tls.h>
#include <kernel/entry/syscall_dispatch.h>
#include <stdint.h>

static int g_el0_svc_tagged;

/*
 * Linux tls_thread_switch(): TPIDR_EL0 is user state that EL0 may write
 * with msr at any time. Take it into the task on every entry from EL0, so
 * the syscall exit and the next switch_to() restore what the task set
 * instead of an older value.
 */
void arm64_save_user_tls(void)
{
	if (!process_get_current())
		return;
	process_tls_set(process_get_current(), read_sysreg(tpidr_el0));
}

/*
 * Instruction/data abort: decode ESR/FAR and run the common demand-paging,
 * COW and SIGSEGV policy, as x86 does from its #PF vector. A kernel abort
 * passes no frame: common MM resolves it (uaccess) or panics.
 */
void arm64_abort_to_common_mm(uint64_t esr, uint64_t *frame)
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
			     frame[ARM64_EXC_IDX_SP], read_sysreg(far_el1),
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
	uint64_t esr = read_sysreg(esr_el1);
	uint64_t ec = esr_ec(esr);

	arm64_save_user_tls();
	if (ec == ESR_EC_SVC64)
	{
		arm64_el0_svc(frame);
		return;
	}
	if (ec == ESR_EC_FPASIMD)
	{
		/* Lazy enable: retry the trapping instruction. */
		write_sysreg(read_sysreg(cpacr_el1) | (3UL << 20), cpacr_el1);
		cpu_sync();
		return;
	}
	if (ec == ESR_EC_IABT_LOWER || ec == ESR_EC_DABT_LOWER)
		arm64_abort_to_common_mm(esr, frame);
	else
		arm64_el0_fault_signal(esr, frame);
	irqentry_exit_to_user_mode(frame);
}

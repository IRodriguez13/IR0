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
#include <ir0/extable.h>
#include <ir0/entry.h>
#include <ir0/oops.h>
#include <ir0/page_fault.h>
#include <asm/exc_frame.h>
#include <asm/esr.h>
#include <asm/sysreg.h>
#include <ir0/fault.h>

extern char ir0_el1_vectors[];

int arm64_vbar_early_install(void)
{
	uint64_t vbar = (uint64_t)(uintptr_t)ir0_el1_vectors;

	if ((vbar & 0x7FFUL) != 0)
		return -EINVAL;
	__asm__ volatile("msr vbar_el1, %0" :: "r"(vbar) : "memory");
	__asm__ volatile("isb" ::: "memory");
	return 0;
}

static int frame_from_el0(const uint64_t *frame)
{
	/* SPSR.M[3:0] == EL0t */
	return (frame[ARM64_EXC_IDX_SPSR] & 0xfU) == 0;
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
			     read_sysreg(far_el1), frame[ARM64_EXC_IDX_SPSR]);
	panic_note_fault(&fault, p ? (unsigned int)p->task.pid : 0,
			 p ? p->comm : "(none)");
	panic(why);
}

void arm64_exc_sync_el1(uint64_t *frame)
{
	uint64_t esr = read_sysreg(esr_el1);
	uint64_t ec = esr_ec(esr);
	uintptr_t fixup;

	if (ec == ESR_EC_IABT_CUR || ec == ESR_EC_DABT_CUR)
	{
		/* A copy to or from the program is told how far it got. */
		fixup = search_exception_tables(frame[ARM64_EXC_IDX_ELR]);
		if (fixup)
		{
			frame[ARM64_EXC_IDX_ELR] = fixup;
			return;
		}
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
	uint64_t esr = read_sysreg(esr_el1);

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

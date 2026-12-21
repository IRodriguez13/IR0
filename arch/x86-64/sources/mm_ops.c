/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: mm_ops.c
 * Description: x86-64 MM activate / TLB / IRQ save behind <ir0/tlb.h> and <ir0/cpu.h>.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/tlb.h>
#include <asm/pgtable.h>

#include <stddef.h>
#include <stdint.h>
#include <ir0/cpu.h>

void mm_activate(uintptr_t root)
{
	__asm__ volatile("mov %0, %%cr3" :: "r"(root) : "memory");
}

uintptr_t mm_current_root(void)
{
	uintptr_t root;

	__asm__ volatile("mov %%cr3, %0" : "=r"(root));
	return root;
}

void tlb_invalidate_page(uintptr_t va)
{
	unsigned long flags;
	uintptr_t rsp;

	/*
	 * Never invlpg the page backing the live RSP. A #DF had
	 * fault_rip on the reload of saved flags after invlpg with
	 * cr2 inside the current kstack page: TLB drop + missing/stale PTE
	 * under process CR3 cannot be recovered without an IRQ/DF IST walk.
	 */
	__asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
	if ((va & ~0xFFFUL) == (rsp & ~0xFFFUL))
		return;

	/*
	 * Keep IRQs off for the invlpg + return: IR0 has no IRQ stack, so a
	 * timer nest on a deep #PF path can #DF (seen as fault_rip in this
	 * function's leave epilogue with IF=1).
	 */
	flags = irq_save();
	__asm__ volatile("invlpg (%0)" :: "r"(va) : "memory");
	irq_restore(flags);
}

void tlb_invalidate_all(void)
{
	uintptr_t root = mm_current_root();

	/* Reload CR3 to flush local non-global TLB entries. */
	mm_activate(root);
}

unsigned long irq_save(void)
{
	unsigned long flags;

	__asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
	return flags;
}

void irq_restore(unsigned long flags)
{
	__asm__ volatile("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
}

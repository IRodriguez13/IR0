/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: page_fault.c
 * Description: Portable page fault policy: dispatcher, fault audit and SIGSEGV delivery.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/filemap.h>
#include <ir0/cpu.h>
#include <ir0/oom.h>
#include <ir0/oops.h>
#include <ir0/fault.h>
#include <ir0/signals.h>
#include <ir0/paging.h>
#include <ir0/tlb_sync.h>
#include <ir0/vma.h>
#include "page_fault_internal.h"

/*
 * @mapped: a mapping holds @fault_addr, so the access was forbidden
 * (SEGV_ACCERR), not to nowhere (SEGV_MAPERR), whatever the page table says
 * (Linux bad_area_access_error() and bad_area()).
 */
static void pf_user_segv(process_t *p, uint64_t *stack,
			 uint64_t fault_addr,
			 const struct page_fault_info *info, int mapped)
{
	struct ir0_fault fault;

	ir0_fault_from_page_fault(&fault, info);
	fault.addr = (uintptr_t)fault_addr;
	fault.si_code = mapped ? SEGV_ACCERR : SEGV_MAPERR;

	/* A handler runs, or USER_FAULT_FRAME is logged and the task dies. */
	if (signal_deliver_fault(SIGSEGV, &fault, stack))
		return;

	pf_diag_user_segv(p, fault_addr, info);

	/*
	 * Linux wait status must be WIFSIGNALED(SIGSEGV), not exited(139):
	 * the parent's wait(2) reports the signal through exit_signal.
	 */
	signal_exit_current(SIGSEGV);
}

static void pf_user_sigbus(uint64_t *stack, uint64_t fault_addr,
			   const struct page_fault_info *info)
{
	struct ir0_fault fault;

	/* Linux filemap_fault -> VM_FAULT_SIGBUS: si_code BUS_ADRERR, si_addr. */
	ir0_fault_from_page_fault(&fault, info);
	fault.kind = IR0_FAULT_OTHER;
	fault.addr = (uintptr_t)fault_addr;
	fault.si_code = BUS_ADRERR;
	force_sig_fault(SIGBUS, &fault, stack);
}

/*
 * Linux spurious faults: another thread handled the same page between the
 * access and this handler, so the entry allows the access now. The
 * instruction runs again.
 */
static int pf_user_spurious(const struct page_fault_info *info, process_t *p,
			    uint64_t fault_addr)
{
	uintptr_t page = (uintptr_t)fault_addr & ~(uintptr_t)(PAGE_SIZE_4KB - 1U);
	uint64_t *pte;

	pte = paging_get_pte(process_pgd(p), page);
	if (!pte || !pte_user(*pte) || pte_protnone(*pte) || !pte_young(*pte) ||
	    (info->write && !pte_write(*pte)) ||
	    (info->exec && !mm_pte_executable(*pte)))
		return 0;
	mm_tlb_fix_spurious_page(page);
	return 1;
}

static enum pf_result pf_user_resolve(const struct page_fault_info *info,
				      process_t *p, uint64_t fault_addr)
{
	if (pf_user_spurious(info, p, fault_addr))
		return PF_DONE;
	return handle_mm_fault(p, (uintptr_t)fault_addr,
			       (info->write ? PF_ACCESS_WRITE : 0) |
				       (info->exec ? PF_ACCESS_EXEC : 0));
}

void mm_page_fault_handle(const struct page_fault_info *info, void *irq_frame)
{
	uint64_t *stack = (uint64_t *)irq_frame;
	uint64_t fault_addr;
	process_t *current;
	enum pf_result result = PF_SEGV;
	unsigned long flags;
	int mapped = 0;

	if (!info)
		return;

	fault_addr = (uint64_t)info->address;
	if (!info->user)
	{
		pf_diag_fault_entry(info, stack);
		pf_kernel_fault(info, fault_addr);
		return;
	}

	current = process_get_current();
	if (!current)
		panic("[PF] userspace fault without process");
	/*
	 * Linux do_user_addr_fault(): the access came from user mode, so
	 * interrupts were on. Without them this CPU would not answer the TLB
	 * shootdown of another one that waits for it. That goes for the signal
	 * too: the task may end in it, and wait for locks on the way.
	 */
	flags = irq_save();
	enable_interrupts();
	if (current->mm && process_pgd(current))
	{
		/* Faults of threads of one program run together (Linux lock_mm_and_find_vma()). */
		mmap_read_lock(current->mm);
		pf_diag_fault_entry(info, stack);
		result = pf_user_resolve(info, current, fault_addr);
		mapped = find_vma(current, (uintptr_t)fault_addr) != NULL;
		mmap_read_unlock(current->mm);
		if (info->write && result == PF_DONE)
			filemap_balance_dirty();
	}
	/*
	 * Linux __alloc_pages_slowpath: reclaim, then at most one kill. 0 means
	 * a page was freed or another task was chosen: the access runs again.
	 */
	if (result == PF_OOM)
		result = oom_handle_alloc_failure(current, "page fault") == 0 ?
				 PF_DONE : PF_SEGV;
	if (result == PF_SEGV)
		pf_user_segv(current, stack, fault_addr, info, mapped);
	else if (result == PF_SIGBUS)
		pf_user_sigbus(stack, fault_addr, info);
	irq_restore(flags);
}

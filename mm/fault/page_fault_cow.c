/* SPDX-License-Identifier: GPL-3.0-only */

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: page_fault_cow.c
 * Description: User write to a present read-only page: copy-on-write break or SIGSEGV.
 */

#include <ir0/cpu.h>
#include <ir0/tlb_sync.h>
#include <ir0/mm_alloc.h>
#include <ir0/pmm.h>
#include <ir0/oom.h>
#include <ir0/ktm/klog.h>
#include <ir0/paging.h>
#include "page_fault_internal.h"

void pf_user_write_present(const struct page_fault_info *info,
			   uint64_t *stack, uint64_t fault_addr)
{
	process_t *current;
	uint64_t *pte;
	uint64_t entry;
	uintptr_t old_phys;
	uintptr_t new_phys;
	uint64_t vaddr_aligned;
	uint64_t map_flags;
	unsigned long irq_flags;
	unsigned pinned = 0;

	current = process_get_current();
	if (!current || !process_pgd(current))
		return;

	vaddr_aligned = fault_addr & ~0xFFFUL;
	/*
	 * IRQ-off + optional PMM pin: a sibling that shares the frame after
	 * fork(2) and breaks COW at the same time must not free it under
	 * memcpy.
	 */
	irq_flags = irq_save();
	pte = paging_get_pte(process_pgd(current), vaddr_aligned);
	/* No leaf, or a supervisor one: a hole, decided from the VMA. */
	if (!pte || !pte_user_page(*pte))
	{
		irq_restore(irq_flags);
		pf_user_not_present(info, stack, fault_addr);
		return;
	}
	if (!pte_user(*pte) || !pte_cow(*pte) || pte_write(*pte))
	{
		uint64_t pte_val = *pte;

		irq_restore(irq_flags);
		klog_info_fmt("PF",
				"[PF] write-fault no-COW pid=%x addr=%llx pte=%llx\n",
				(unsigned)((uint32_t)current->task.pid),
				(unsigned long long)fault_addr,
				(unsigned long long)pte_val);
		pf_user_segv(current, stack, fault_addr, info);
		return;
	}

	entry = *pte;
	old_phys = mm_pte_phys(entry);
	if (pmm_frame_refcount(old_phys) > 0)
	{
		pmm_frame_get(old_phys);
		pinned = 1;
	}

	/*
	 * Always copy on PAGE_COW — never promote the shared frame in
	 * place. A undercounted pmm_frame_get after fork (or a raced
	 * sibling) would otherwise leave the parent mapped RO+COW to
	 * the same phys while the child writes through a RW PTE,
	 * corrupting the parent's .data/.bss (seen as ip/addr=0 SEGV
	 * when several forked children write the same pages).
	 */
	new_phys = mm_alloc_frame(MM_ALLOC_ATOMIC);
	if (!new_phys)
	{
		size_t tot = 0;
		size_t used = 0;
		size_t free_fr = 0;

		if (pinned)
			pmm_frame_put(old_phys);
		irq_restore(irq_flags);
		pmm_stats(&tot, &used, &free_fr);
		klog_info_fmt("PF",
				"[PF] COW OOM pid=%x addr=%llx refs=%u used=%u free=%u\n",
				(unsigned)((uint32_t)current->task.pid),
				(unsigned long long)fault_addr,
				(unsigned)pmm_frame_refcount(old_phys),
				(unsigned)used,
				(unsigned)free_fr);
		/*
		 * Return 0: reclaim freed a page, or the killer chose another
		 * task. The faulting instruction runs again. Killing this
		 * task does not return. Anything else fails the fault.
		 */
		if (oom_handle_alloc_failure(current, "cow") == 0)
			return;
		pf_user_segv(current, stack, fault_addr, info);
		return;
	}

	paging_copy_phys_page(new_phys, old_phys);

	map_flags = mm_pte_mapping_flags(entry) | PAGE_USER | PAGE_RW;
	map_flags &= ~(PAGE_COW | PAGE_GLOBAL);
	if (mm_pte_executable(entry))
		map_flags |= PAGE_EXEC;

	if (map_page_in_directory(process_pgd(current), vaddr_aligned,
				  new_phys, map_flags) != 0)
	{
		pmm_free_frame(new_phys);
		if (pinned)
			pmm_frame_put(old_phys);
		irq_restore(irq_flags);
		pf_user_segv(current, stack, fault_addr, info);
		return;
	}

	if (pinned)
		pmm_frame_put(old_phys);
	mm_tlb_sync_page(process_pgd(current), (uintptr_t)vaddr_aligned);
	/* The copied frame may hold code: same rule as a fresh exec mapping. */
	if (map_flags & PAGE_EXEC)
		paging_sync_icache_user(process_pgd(current),
					(uintptr_t)vaddr_aligned, PAGE_SIZE_4KB);
	irq_restore(irq_flags);
	return;
}

/* SPDX-License-Identifier: GPL-3.0-only */

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: page_fault_user.c
 * Description: User faults: VMA lookup, anonymous zero pages, not-present and read-protection faults.
 */

#include <ir0/cpu.h>
#include <ir0/tlb_sync.h>
#include <ir0/mm_alloc.h>
#include <ir0/pmm.h>
#include <ir0/oom.h>
#include <ir0/paging.h>
#include <ir0/abi/mmap_contract.h>
#include <ir0/filemap.h>
#include <ir0/swap.h>
#include "page_fault_internal.h"
#include <mm/uaccess/user_va.h>

int pf_addr_in_heap(process_t *p, uint64_t fa)
{
	uint64_t heap_lo;
	uint64_t heap_hi;

	if (!p)
		return 0;

	heap_lo = (uint64_t)process_heap_start(p);
	heap_hi = (uint64_t)process_heap_end(p);
	if (heap_hi <= heap_lo)
		return 0;
	/*
	 * heap_start==0 with a live brk end: do NOT snap to USER_HEAP_BASE
	 * (0x20000000) — that excluded the low brk image and skipped identity
	 * promote (write-fault no-COW pte=…063 !USER at ~0x9fb000).
	 */
	if (heap_lo == 0)
		heap_lo = mm_user_va_start();

	/* The page that holds the break is heap to its end, as in Linux. */
	heap_hi = (heap_hi + PAGE_SIZE_4KB - 1U) & ~(uint64_t)(PAGE_SIZE_4KB - 1U);
	return (fa >= heap_lo && fa < heap_hi);
}

int pf_addr_in_stack(process_t *p, uint64_t fa)
{
	uint64_t lo;
	uint64_t hi;

	if (!p)
		return 0;

	lo = (uint64_t)process_stack_start(p);
	hi = lo + (uint64_t)process_stack_size(p);
	if (lo == 0 || hi <= lo)
	{
		lo = (uint64_t)USER_STACK_TOP - (uint64_t)USER_STACK_SIZE;
		hi = (uint64_t)USER_STACK_TOP;
	}
	return (fa >= lo && fa < hi);
}

/*
 * Map a zeroed private frame at the page of @addr in @p. Returns 0, or -1
 * when no frame or no page-table slot could be had.
 */
static int pf_map_zero_page(process_t *p, uint64_t addr, uint64_t map_flags)
{
	uintptr_t phys_addr = mm_alloc_frame(MM_ALLOC_ATOMIC);

	if (phys_addr == 0)
		return -1;
	paging_zero_phys_page(phys_addr);
	if (map_page_in_directory(process_pgd(p), addr & ~0xFFFUL, phys_addr,
				  map_flags) != 0)
	{
		pmm_free_frame(phys_addr);
		return -1;
	}
	mm_tlb_sync_page(process_pgd(p), addr & ~0xFFFUL);
	return 0;
}

/*
 * Linux do_anonymous_page (mm/memory.c): install a private zeroed USER leaf.
 * Heap, stack, and anonymous mmap VMAs share this path for !present faults.
 */
static void pf_demand_zero_page(process_t *current, uint64_t fault_addr,
				uint64_t map_flags, uint64_t *stack,
				const struct page_fault_info *info)
{
	if (pf_map_zero_page(current, fault_addr, map_flags) == 0)
		return;
	/*
	 * Linux __alloc_pages_slowpath: reclaim, then at most one kill, then
	 * one retry. Return 0 means a page was freed or another task was
	 * killed. Killing this task does not return here.
	 */
	if (oom_handle_alloc_failure(current, "demand-zero") != 0 ||
	    pf_map_zero_page(current, fault_addr, map_flags) != 0)
		pf_user_segv(current, stack, fault_addr, info);
}

/*
 * Leaf flags for a zeroed page at @addr of @p, for a write (@write) or an
 * instruction fetch (@exec): @mr when it is an anonymous VMA that allows
 * the access, else a heap or stack hole. 0 when no anonymous page may be
 * created there (the access gets SIGSEGV).
 */
static uint64_t pf_anon_leaf_flags(process_t *p, const struct mmap_region *mr,
				   uint64_t addr, int write, int exec)
{
	uint64_t map_flags = PAGE_USER;

	if (!mr)
	{
		/* The heap is never executable (Linux VM_DATA_DEFAULT_FLAGS). */
		if (pf_addr_in_heap(p, addr))
			return exec ? 0 : PAGE_USER | PAGE_RW;
		if (!pf_addr_in_stack(p, addr))
			return 0;
		return PAGE_USER | PAGE_RW | (exec ? PAGE_EXEC : 0);
	}
	if ((mr->flags & IR0_MAP_ANONYMOUS) == 0 || mr->prot == 0 ||
	    (write && (mr->prot & 0x2) == 0) || /* PROT_WRITE */
	    (exec && (mr->prot & 0x4) == 0))    /* PROT_EXEC */
		return 0;
	if (mr->prot & 0x2)
		map_flags |= PAGE_RW;
	if (mr->prot & 0x4)
		map_flags |= PAGE_EXEC;
	return map_flags;
}

/*
 * pf_fault_in_user - Map the not-present page of @addr in @p for a kernel
 * access on its behalf (Linux fixup_user_fault()): the copy faults the page
 * in as the same user access would. Only zero-fill anonymous pages are
 * made here; file and swapped pages need I/O, which a copy that may run on
 * the interrupt return path cannot wait for. Returns 0 when the page is
 * mapped now, -1 when the access fails.
 */
int pf_fault_in_user(process_t *p, uintptr_t addr, int write)
{
	struct mmap_region *mr;
	uint64_t map_flags;
	uint64_t *pte;

	if (!p || !process_pgd(p) || !mm_user_va_ok(addr, 1))
		return -1;
	pte = paging_get_pte(process_pgd(p), addr & ~0xFFFUL);
	if (pte && (pte_user_page(*pte) || mm_pte_is_swap(*pte)))
		return -1;
	mr = find_vma(p, addr);
	if (mr && mr->file_id != 0)
		return -1;
	map_flags = pf_anon_leaf_flags(p, mr, addr, write, 0);
	if (map_flags == 0)
		return -1;
	return pf_map_zero_page(p, addr, map_flags);
}

/*
 * Linux filemap_fault for a file VMA: map the cached file page, or SIGBUS
 * when the page lies past the end of the file. A MAP_PRIVATE page is
 * mapped copy-on-write: a store faults again and takes a private copy.
 */
static void pf_file_page(process_t *current, struct mmap_region *mr,
			 const struct page_fault_info *info, uint64_t *stack,
			 uint64_t fault_addr)
{
	uint64_t va = fault_addr & ~0xFFFULL;
	uint64_t map_flags = PAGE_USER;
	uintptr_t phys;

	if (mr->prot == 0 || (info->write && (mr->prot & 0x2) == 0) ||
	    (info->exec && (mr->prot & 0x4) == 0))
	{
		pf_user_segv(current, stack, fault_addr, info);
		return;
	}
	if ((mr->prot & 0x2) && (mr->flags & IR0_MAP_SHARED)) /* PROT_WRITE */
		map_flags |= PAGE_RW;
	else if (mr->prot & 0x2)
		map_flags |= PAGE_COW;
	if (mr->prot & 0x4) /* PROT_EXEC */
		map_flags |= PAGE_EXEC;
	if (filemap_get_page(mr->file_id,
			     mr->pgoff + (va - (uintptr_t)mr->addr) / PAGE_SIZE_4KB,
			     &phys) != 0)
	{
		pf_user_sigbus(current, stack, fault_addr, info);
		return;
	}
	if (map_page_in_directory(process_pgd(current), va, phys, map_flags) != 0)
	{
		pmm_frame_put(phys);
		pf_user_segv(current, stack, fault_addr, info);
		return;
	}
	if (map_flags & PAGE_EXEC)
		paging_sync_icache_user(process_pgd(current), va, PAGE_SIZE_4KB);
}

/* User access to a page with no valid descriptor (demand paging, swap-in). */
void pf_user_not_present(const struct page_fault_info *info, uint64_t *stack,
			 uint64_t fault_addr)
{
	process_t *current;
	int write = info->write;
	int insn_fetch = info->exec;

	if (!mm_user_va_ok((uintptr_t)fault_addr, 1))
	{
		current = process_get_current();
		if (current)
			pf_user_segv(current, stack, fault_addr, info);
		return;
	}

	current = process_get_current();
	if (!current || !process_pgd(current))
		return;

	{
		uint64_t *swap_pte;
		uint64_t map_flags = PAGE_USER | PAGE_RW;
		struct mmap_region *swap_mr;

		swap_pte = paging_get_pte(process_pgd(current),
					  (uintptr_t)(fault_addr & ~0xFFFULL));
		if (swap_pte && mm_pte_is_swap(*swap_pte))
		{
			swap_mr = find_vma(current, fault_addr);
			if (swap_mr)
			{
				map_flags = PAGE_USER;
				if (swap_mr->prot & 0x2)
					map_flags |= PAGE_RW;
				if (swap_mr->prot & 0x4)
					map_flags |= PAGE_EXEC;
			}
			if (ir0_swap_in_page(current,
					     (uintptr_t)fault_addr,
					     map_flags) == 0)
				return;
			pf_user_segv(current, stack, fault_addr, info);
			return;
		}
	}

	{
		struct mmap_region *mr = find_vma(current, fault_addr);
		uint64_t map_flags;

		if (mr && mr->file_id != 0)
		{
			pf_file_page(current, mr, info, stack, fault_addr);
			return;
		}
		map_flags = pf_anon_leaf_flags(current, mr, fault_addr, write,
					       insn_fetch);
		if (map_flags == 0)
		{
			pf_user_segv(current, stack, fault_addr, info);
			return;
		}
		pf_demand_zero_page(current, fault_addr, map_flags, stack, info);
	}
}

/*
 * Read fault on a present leaf. A supervisor leaf is a hole of the process:
 * the not-present path decides from the VMA. 0 when the page is the
 * process's own, so the access broke its protection.
 */
int pf_user_read_present(const struct page_fault_info *info, uint64_t *stack,
			 uint64_t fault_addr)
{
	process_t *current = process_get_current();
	uint64_t *pte;

	if (!current || !process_pgd(current))
		return 1;
	pte = paging_get_pte(process_pgd(current), fault_addr & ~0xFFFUL);
	if (pte && pte_user_page(*pte))
		return 0;
	pf_user_not_present(info, stack, fault_addr);
	return 1;
}

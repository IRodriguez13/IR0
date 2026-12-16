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
 * Description: User faults: the page an access needs, from the mapping it falls in.
 */

#include <ir0/errno.h>
#include <ir0/mm_alloc.h>
#include <ir0/mman.h>
#include <ir0/page_fault.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/swap.h>
#include <ir0/tlb_sync.h>
#include <ir0/vma.h>
#include <mm/uaccess/user_va.h>
#include "page_fault_internal.h"

/* Pages mapped at a read fault when they are there (Linux fault_around_bytes). */
#define PF_AROUND_PAGES 16U

static int pf_addr_in_heap(process_t *p, uint64_t fa)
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

static int pf_addr_in_stack(process_t *p, uint64_t fa)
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
 * Linux do_anonymous_page (mm/memory.c): map a zeroed private frame at the
 * page of @addr in @p, for the heap, the stack and anonymous VMAs.
 */
static enum pf_result pf_map_zero_page(process_t *p, uint64_t addr,
				       uint64_t map_flags)
{
	uintptr_t phys_addr = mm_alloc_frame(MM_ALLOC_ATOMIC);

	if (phys_addr == 0)
		return PF_OOM;
	paging_zero_phys_page(phys_addr);
	if (map_page_in_directory(process_pgd(p), addr & ~0xFFFUL, phys_addr,
				  map_flags) != 0)
	{
		pmm_free_frame(phys_addr);
		return PF_OOM;
	}
	mm_tlb_fix_spurious_page(addr & ~0xFFFUL);
	return PF_DONE;
}

/* Leaf flags of a private page of @vma that the process owns alone. */
static uint64_t pf_vma_leaf_flags(const struct mmap_region *vma)
{
	return PAGE_USER | ((vma->prot & PROT_WRITE) ? PAGE_RW : 0) |
	       ((vma->prot & PROT_EXEC) ? PAGE_EXEC : 0);
}

/*
 * Leaf flags of a page of the object of @vma. A private one is copied at the
 * first write. A shared one whose object wants to hear of that write first
 * (@told: it has) is mapped read-only until then.
 */
static uint64_t pf_object_leaf_flags(const struct mmap_region *vma, int told)
{
	uint64_t flags = pf_vma_leaf_flags(vma);

	if (!(flags & PAGE_RW))
		return flags;
	if (!(vma->flags & MAP_SHARED))
		return (flags & ~PAGE_RW) | PAGE_COW;
	if (vma->vm_ops->page_mkwrite && !told)
		flags &= ~PAGE_RW;
	return flags;
}

/* Map frame @phys, whose reference the entry takes, at @page. */
static enum pf_result pf_map_frame(process_t *p, uintptr_t page, uintptr_t phys,
				   uint64_t flags)
{
	if (map_page_in_directory(process_pgd(p), page, phys, flags) != 0)
	{
		pmm_frame_put(phys);
		return PF_OOM;
	}
	if (flags & PAGE_EXEC)
		paging_sync_icache_user(process_pgd(p), page, PAGE_SIZE_4KB);
	mm_tlb_fix_spurious_page(page);
	return PF_DONE;
}

/* Linux do_fault_around(): map the neighbours of @page that are resident. */
static void pf_map_around(process_t *p, struct mmap_region *vma, uintptr_t page)
{
	uintptr_t start = page & ~((uintptr_t)PF_AROUND_PAGES * PAGE_SIZE_4KB - 1);
	uintptr_t end = start + (uintptr_t)PF_AROUND_PAGES * PAGE_SIZE_4KB;
	uintptr_t va;

	if (start < (uintptr_t)vma->addr)
		start = (uintptr_t)vma->addr;
	if (end > (uintptr_t)vma->addr + vma->length)
		end = (uintptr_t)vma->addr + vma->length;
	for (va = start; va < end; va += PAGE_SIZE_4KB)
	{
		uint64_t *pte = paging_get_pte(process_pgd(p), va);
		uintptr_t phys;

		if (pte && (pte_user_page(*pte) || mm_pte_is_swap(*pte)))
			continue;
		if (vma->vm_ops->fault(vma, vma_pgoff(vma, va), VMA_FAULT_CACHED,
				       &phys) == 0 &&
		    pf_map_frame(p, va, phys, pf_object_leaf_flags(vma, 0)) !=
			    PF_DONE)
			return;
	}
}

/*
 * A page of the object of @vma that is not mapped yet (Linux do_fault()). A
 * write to a private mapping gets its copy at once.
 */
static enum pf_result pf_object_page(process_t *p, struct mmap_region *vma,
				     uintptr_t page, unsigned int access)
{
	uint64_t pgoff = vma_pgoff(vma, page);
	int write = (access & PF_ACCESS_WRITE) != 0;
	enum pf_result result;
	uintptr_t phys;
	uintptr_t copy;
	int ret;

	if (!vma->vm_ops->fault)
		return PF_SIGBUS;
	ret = vma->vm_ops->fault(vma, pgoff, 0, &phys);
	if (ret != 0)
		return ret == -ENOMEM ? PF_OOM : PF_SIGBUS;
	if (write && !(vma->flags & MAP_SHARED))
	{
		copy = mm_alloc_frame(MM_ALLOC_ATOMIC);
		if (copy)
			paging_copy_phys_page(copy, phys);
		pmm_frame_put(phys);
		return copy ? pf_map_frame(p, page, copy, pf_vma_leaf_flags(vma)) :
			      PF_OOM;
	}
	if (write && vma->vm_ops->page_mkwrite &&
	    vma->vm_ops->page_mkwrite(vma, pgoff) != 0)
	{
		pmm_frame_put(phys);
		return PF_SIGBUS;
	}
	result = pf_map_frame(p, page, phys, pf_object_leaf_flags(vma, write));
	if (result == PF_DONE && !write && !(vma->vm_flags & VMA_RAND_READ))
		pf_map_around(p, vma, page);
	return result;
}

/* Swap the page of @page back in. */
static enum pf_result pf_swap_page(process_t *p, const struct mmap_region *vma,
				   uintptr_t page)
{
	return ir0_swap_in_page(p->mm, page,
				vma ? pf_vma_leaf_flags(vma) :
				      PAGE_USER | PAGE_RW) == 0 ?
		       PF_DONE : PF_SIGBUS;
}

/* A write to a mapped page whose entry does not allow it (Linux do_wp_page()). */
static enum pf_result pf_write_page(process_t *p, struct mmap_region *vma,
				    uintptr_t page, uint64_t *pte)
{
	uintptr_t phys = mm_pte_phys(*pte);

	if (pte_cow(*pte))
		return paging_cow_unshare(process_pgd(p), page, 1) == 0 ?
			       PF_DONE : PF_OOM;
	if (!vma || !(vma->flags & MAP_SHARED) || !vma->vm_ops ||
	    !vma->vm_ops->page_mkwrite)
		return PF_SEGV;
	if (vma->vm_ops->page_mkwrite(vma, vma_pgoff(vma, page)) != 0)
		return PF_SIGBUS;
	if (map_page_in_directory(process_pgd(p), page, phys,
				  pf_object_leaf_flags(vma, 1)) != 0)
		return PF_OOM;
	mm_tlb_fix_spurious_page(page);
	return PF_DONE;
}

/* The region of @addr, the heap or the stack allows the access. */
static int pf_access_ok(process_t *p, const struct mmap_region *vma,
			uintptr_t addr, unsigned int access, int mapped)
{
	if (vma)
		return vma->prot != PROT_NONE &&
		       (!(access & PF_ACCESS_WRITE) || (vma->prot & PROT_WRITE)) &&
		       (!(access & PF_ACCESS_EXEC) || (vma->prot & PROT_EXEC));
	/* The heap is never executable (Linux VM_DATA_DEFAULT_FLAGS). */
	if (pf_addr_in_heap(p, addr))
		return !(access & PF_ACCESS_EXEC);
	/* The exec image has no region: its entries say what they allow. */
	return mapped || pf_addr_in_stack(p, addr);
}

enum pf_result handle_mm_fault(process_t *p, uintptr_t addr, unsigned int access)
{
	uintptr_t page = addr & ~(uintptr_t)(PAGE_SIZE_4KB - 1U);
	struct mmap_region *vma;
	uint64_t flags;
	uint64_t *pte;
	int mapped;

	if (!mm_user_va_ok(addr, 1))
		return PF_SEGV;
	pte = paging_get_pte(process_pgd(p), page);
	/* A supervisor leaf is a hole of the process. */
	mapped = pte && pte_user_page(*pte);
	vma = find_vma(p, addr);
	if (!pf_access_ok(p, vma, addr, access,
			  mapped || (pte && mm_pte_is_swap(*pte))))
		return PF_SEGV;
	if (mapped)
		return (access & PF_ACCESS_WRITE) ?
			       pf_write_page(p, vma, page, pte) : PF_SEGV;
	if (pte && mm_pte_is_swap(*pte))
		return pf_swap_page(p, vma, page);
	if (vma && vma->vm_ops)
		return pf_object_page(p, vma, page, access);
	flags = PAGE_USER | PAGE_RW;
	if (vma)
		flags = pf_vma_leaf_flags(vma);
	else if (access & PF_ACCESS_EXEC)
		flags |= PAGE_EXEC;
	return pf_map_zero_page(p, page, flags);
}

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

/*
 * Linux do_anonymous_page (mm/memory.c): map a zeroed private frame at the
 * page of @addr in @p.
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

/*
 * Leaf flags of a page of the object of @vma. A private one is copied at the
 * first write. A shared one whose object wants to hear of that write first
 * (@told: it has) is mapped read-only until then.
 */
static uint64_t pf_object_leaf_flags(const struct mmap_region *vma, int told)
{
	uint64_t flags = prot_leaf_flags(vma->prot);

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
	ret = vma->vm_ops->fault(vma, pgoff, VMA_FAULT_CACHED, &phys);
	if (ret != 0)
	{
		ret = vma->vm_ops->fault(vma, pgoff, 0, &phys);
		/* A new page of shmem is only zeros. */
		if (ret == 0 && !file_is(vma->file, FILE_SHMEM))
			p->used.maj_flt++;
	}
	if (ret != 0)
		return ret == -ENOMEM ? PF_OOM : PF_SIGBUS;
	if (write && !(vma->flags & MAP_SHARED))
	{
		copy = mm_alloc_frame(MM_ALLOC_ATOMIC);
		if (copy)
			paging_copy_phys_page(copy, phys);
		pmm_frame_put(phys);
		return copy ? pf_map_frame(p, page, copy, prot_leaf_flags(vma->prot)) :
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
	/* MADV_RANDOM: no readahead (Linux swap_vma_readahead()). */
	switch (ir0_swap_in_page(p->mm, page,
				 (vma->vm_flags & VMA_RAND_READ) ? page + PAGE_SIZE_4KB : vma_end(vma),
				 prot_leaf_flags(vma->prot)))
	{
	case 0:
		p->used.maj_flt++;
		return PF_DONE;
	case -ENOMEM:
		return PF_OOM;
	default:
		return PF_SIGBUS;
	}
}

/* A write to a mapped page whose entry does not allow it (Linux do_wp_page()). */
static enum pf_result pf_write_page(process_t *p, struct mmap_region *vma,
				    uintptr_t page, uint64_t *pte)
{
	uintptr_t phys = mm_pte_phys(*pte);

	if (pte_cow(*pte))
		return paging_cow_unshare(process_pgd(p), page, 1) == 0 ?
			       PF_DONE : PF_OOM;
	if (!(vma->flags & MAP_SHARED) || !vma->vm_ops ||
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

static int pf_access_ok(const struct mmap_region *vma, unsigned int access)
{
	return vma->prot != PROT_NONE &&
	       (!(access & PF_ACCESS_WRITE) || (vma->prot & PROT_WRITE)) &&
	       (!(access & PF_ACCESS_EXEC) || (vma->prot & PROT_EXEC));
}

static enum pf_result do_handle_mm_fault(process_t *p, uintptr_t addr,
					 unsigned int access)
{
	uintptr_t page = addr & ~(uintptr_t)(PAGE_SIZE_4KB - 1U);
	struct mmap_region *vma = find_vma(p, addr);
	uint64_t *pte;

	if (!vma || !mm_user_va_ok(addr, 1) || !pf_access_ok(vma, access))
		return PF_SEGV;
	pte = paging_get_pte(process_pgd(p), page);
	/* A supervisor leaf is a hole of the process. */
	if (pte && pte_user_page(*pte))
		return (access & PF_ACCESS_WRITE) ?
			       pf_write_page(p, vma, page, pte) : PF_SEGV;
	if (pte && mm_pte_is_swap(*pte))
		return pf_swap_page(p, vma, page);
	if (vma->vm_ops)
		return pf_object_page(p, vma, page, access);
	return pf_map_zero_page(p, page, prot_leaf_flags(vma->prot));
}

enum pf_result handle_mm_fault(process_t *p, uintptr_t addr, unsigned int access)
{
	uint64_t major = p->used.maj_flt;
	enum pf_result result = do_handle_mm_fault(p, addr, access);

	if (result == PF_DONE && p->used.maj_flt == major)
		p->used.min_flt++;
	return result;
}

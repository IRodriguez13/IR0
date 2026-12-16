/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: swap_reclaim.c
 * Description: Anonymous swap-out/in, PTE lifecycle, and process-context reclaim.
 */

#include "swap_internal.h"
#include <ir0/abi/mmap_contract.h>
#include <ir0/mm_alloc.h>
#include <ir0/page.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/swap.h>
#include <ir0/vma.h>
#include <ir0/tlb_sync.h>

#ifndef TEST_HOST

int ir0_swap_dup_pte(uint64_t pte)
{
	unsigned type;
	uint64_t offset;

	if (!mm_pte_is_swap(pte))
		return 0;
	mm_pte_swap_decode(pte, &type, &offset);
	return ir0_swap_slot_get(type, offset);
}

int ir0_swap_drop_pte(uint64_t pte)
{
	unsigned type;
	uint64_t offset;

	if (!mm_pte_is_swap(pte))
		return 0;
	mm_pte_swap_decode(pte, &type, &offset);
	return ir0_swap_slot_put(type, offset);
}

/*
 * Write the private page at @va to a slot and free its frame. The mmap_lock
 * of @mm is held, as for all below.
 */
static int swap_out_page(mm_struct_t *mm, uintptr_t va)
{
	uint64_t *pte = paging_get_pte(mm->page_directory, va);
	uintptr_t phys;
	unsigned type;
	uint64_t offset;
	uint64_t present;
	int rc;

	/* A PROT_NONE page would come back accessible: keep it resident. */
	if (!pte || !mm_pte_present(*pte) || !pte_user(*pte) ||
	    pte_protnone(*pte))
		return -ENOENT;
	phys = mm_pte_phys(*pte);
	if (pmm_frame_refcount(phys) != 1)
		return -EBUSY;
	rc = ir0_swap_slot_alloc(&type, &offset);
	if (rc < 0)
		return rc;
	/*
	 * Unmap on every CPU, then write (Linux try_to_unmap() before
	 * pageout()): a thread could otherwise still change the page after it
	 * was written.
	 */
	present = *pte;
	*pte = mm_make_swap_pte(type, offset);
	mm_tlb_sync_page(mm->page_directory, va);
	rc = ir0_swap_write_page(type, offset, phys_to_virt(phys));
	if (rc < 0)
	{
		*pte = present;
		(void)ir0_swap_slot_put(type, offset);
		return rc;
	}
	pmm_frame_put(phys);
	ir0_swap_count_page(0);
	return 0;
}

int ir0_swap_in_page(mm_struct_t *mm, uintptr_t va, uint64_t map_flags)
{
	uint64_t *pte = paging_get_pte(mm->page_directory, va);
	unsigned type;
	uint64_t offset;
	uintptr_t frame;
	int rc;

	if (!pte || !mm_pte_is_swap(*pte))
		return -ENOENT;
	mm_pte_swap_decode(*pte, &type, &offset);
	frame = mm_alloc_frame(MM_ALLOC_ATOMIC);
	if (!frame)
		return -ENOMEM;
	rc = ir0_swap_read_page(type, offset, phys_to_virt(frame));
	if (rc == 0)
		rc = map_page_in_directory(mm->page_directory, va, frame,
					   map_flags);
	if (rc < 0)
	{
		pmm_free_frame(frame);
		return rc;
	}
	(void)ir0_swap_slot_put(type, offset);
	if (map_flags & PAGE_EXEC)
		paging_sync_icache_user(mm->page_directory, va, PAGE_SIZE_4KB);
	mm_tlb_sync_page(mm->page_directory, va);
	ir0_swap_count_page(1);
	return 0;
}

uint64_t ir0_swap_out_range(mm_struct_t *mm, uintptr_t start, uintptr_t end,
			    uint64_t target)
{
	uint64_t done = 0;
	uintptr_t va;

	for (va = start & PAGE_FRAME_MASK; va < end && done < target;
	     va += PAGE_SIZE_4KB)
	{
		int rc = swap_out_page(mm, va);

		if (rc == 0)
			done++;
		else if (rc == -ENOSPC)
			break;
	}
	return done;
}

/* The private memory of @mm, up to @target pages of it. */
static uint64_t swap_out_mm(mm_struct_t *mm, uint64_t target)
{
	uint64_t done = 0;
	struct mmap_region *r;

	if (!mm->page_directory)
		return 0;
	for (r = mm->mmap_list; r && done < target; r = r->next)
	{
		if (vma_is_anonymous(r))
			done += ir0_swap_out_range(mm, (uintptr_t)r->addr,
						   (uintptr_t)r->addr + r->length,
						   target - done);
	}
	done += ir0_swap_out_range(mm, mm->heap_start, mm->heap_end,
				   target - done);
	return done + ir0_swap_out_range(mm, mm->stack_start,
					 mm->stack_start + mm->stack_size,
					 target - done);
}

/* Bring the pages of [start, end) that area @type holds back. */
static int swap_in_range(mm_struct_t *mm, uintptr_t start, uintptr_t end,
			 unsigned type, uint64_t map_flags)
{
	uintptr_t va;

	for (va = start & PAGE_FRAME_MASK; va < end; va += PAGE_SIZE_4KB)
	{
		uint64_t *pte = paging_get_pte(mm->page_directory, va);
		uint64_t offset;
		unsigned area;
		int rc;

		if (!pte || !mm_pte_is_swap(*pte))
			continue;
		mm_pte_swap_decode(*pte, &area, &offset);
		rc = area == type ? ir0_swap_in_page(mm, va, map_flags) : 0;
		if (rc != 0)
			return rc;
	}
	return 0;
}

static int swap_in_mm(mm_struct_t *mm, unsigned type)
{
	struct mmap_region *r;
	int rc = 0;

	if (!mm->page_directory)
		return 0;
	for (r = mm->mmap_list; r && rc == 0; r = r->next)
	{
		if (vma_is_anonymous(r))
			rc = swap_in_range(mm, (uintptr_t)r->addr,
					   (uintptr_t)r->addr + r->length, type,
					   prot_leaf_flags(r->prot));
	}
	if (rc == 0)
		rc = swap_in_range(mm, mm->heap_start, mm->heap_end, type,
				   PAGE_USER | PAGE_RW);
	if (rc == 0)
		rc = swap_in_range(mm, mm->stack_start,
				   mm->stack_start + mm->stack_size, type,
				   PAGE_USER | PAGE_RW);
	return rc;
}

/* The address space of the task with the lowest pid above *@pid, or NULL. */
static mm_struct_t *swap_next_mm(pid_t *pid)
{
	mm_struct_t *mm;
	process_t *p;

	while ((p = find_get_next_task(*pid)) != NULL)
	{
		*pid = p->task.pid;
		mm = get_task_mm(p);
		put_task_struct(p);
		if (mm)
			return mm;
	}
	return NULL;
}

int ir0_swap_try_reclaim(uint64_t target, uint64_t *reclaimed)
{
	mm_struct_t *mm;
	pid_t pid = 0;

	if (!reclaimed)
		return -EINVAL;
	*reclaimed = 0;
	if (ir0_swap_area_count() == 0)
		return -ENOSPC;
	while (*reclaimed < target && (mm = swap_next_mm(&pid)) != NULL)
	{
		/* Reclaim may run in a task that holds its own already. */
		if (mmap_write_trylock(mm))
		{
			*reclaimed += swap_out_mm(mm, target - *reclaimed);
			mmap_write_unlock(mm);
		}
		mm_put(mm);
	}
	return *reclaimed > 0 ? 0 : -ENOSPC;
}

int ir0_swap_drain_area(unsigned type)
{
	mm_struct_t *mm;
	pid_t pid = 0;
	int rc = 0;

	while (rc == 0 && ir0_swap_slot_busy(type) &&
	       (mm = swap_next_mm(&pid)) != NULL)
	{
		mmap_write_lock(mm);
		rc = swap_in_mm(mm, type);
		mmap_write_unlock(mm);
		mm_put(mm);
	}
	if (rc != 0)
		return rc;
	return ir0_swap_slot_busy(type) ? -EBUSY : 0;
}

#else /* TEST_HOST */

int ir0_swap_dup_pte(uint64_t pte)
{
	(void)pte;
	return 0;
}

int ir0_swap_drop_pte(uint64_t pte)
{
	(void)pte;
	return 0;
}

int ir0_swap_in_page(mm_struct_t *mm, uintptr_t va, uint64_t map_flags)
{
	(void)mm;
	(void)va;
	(void)map_flags;
	return -ENOSYS;
}

int ir0_swap_try_reclaim(uint64_t target, uint64_t *reclaimed)
{
	(void)target;
	if (reclaimed)
		*reclaimed = 0;
	return -ENOSPC;
}

int ir0_swap_drain_area(unsigned type)
{
	return ir0_swap_slot_busy(type) ? -EBUSY : 0;
}

#endif /* TEST_HOST */

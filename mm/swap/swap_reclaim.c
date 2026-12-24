/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: swap_reclaim.c
 * Description: Anonymous swap-out/in, PTE lifecycle, and process-context reclaim.
 */

#include "swap_internal.h"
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

/*
 * Up to @target private pages of [start, end) to swap. Where the walk
 * stopped goes to *@stop when it is given.
 */
static uint64_t swap_out_walk(mm_struct_t *mm, uintptr_t start, uintptr_t end,
			      uint64_t target, uintptr_t *stop)
{
	uint64_t done = 0;
	uintptr_t va = start & PAGE_FRAME_MASK;

	while (va < end && done < target)
	{
		uintptr_t next = paging_next_leaf_table(mm->page_directory, va);
		int rc;

		if (!next)
			break;
		if (next != va)
		{
			va = next;
			continue;
		}
		rc = swap_out_page(mm, va);
		va += PAGE_SIZE_4KB;
		if (rc == 0)
			done++;
		else if (rc == -ENOSPC)
			break;
	}
	if (stop)
		*stop = va;
	return done;
}

uint64_t ir0_swap_out_range(mm_struct_t *mm, uintptr_t start, uintptr_t end,
			    uint64_t target)
{
	return swap_out_walk(mm, start, end, target, NULL);
}

/*
 * Up to @target pages of the private memory of @mm from @from on; where the
 * walk stopped goes to *@stop.
 */
static uint64_t swap_out_mm(mm_struct_t *mm, uintptr_t from, uint64_t target,
			    uintptr_t *stop)
{
	uint64_t done = 0;
	struct mmap_region *r;

	*stop = from;
	if (!mm->page_directory)
		return 0;
	for (r = mm->mmap_list; r && done < target; r = r->next)
	{
		uintptr_t start = (uintptr_t)r->addr;

		if (!vma_is_anonymous(r) || (r->vm_flags & VMA_LOCKED) || vma_end(r) <= from)
			continue;
		done += swap_out_walk(mm, start < from ? from : start, vma_end(r),
				      target - done, stop);
	}
	return done;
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
					   vma_end(r), type,
					   prot_leaf_flags(r->prot));
	}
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

/*
 * Where the last pass stopped, the task and the address (Linux 2.4
 * swap_out()'s mm and swap_address): the next one goes on from there, so
 * passes under pressure do not walk the pages behind it again.
 */
static pid_t swap_scan_pid;
static uintptr_t swap_scan_va;

/* Reclaim passes are serialised (mm_reclaim_run): the cursor needs no lock. */
int ir0_swap_try_reclaim(uint64_t target, uint64_t *reclaimed)
{
	mm_struct_t *mm;
	pid_t first = swap_scan_pid;
	pid_t pid = first > 0 ? first - 1 : 0;
	uintptr_t from = swap_scan_va;
	uintptr_t stop;
	int wrapped = 0;

	if (!reclaimed)
		return -EINVAL;
	*reclaimed = 0;
	if (ir0_swap_area_count() == 0)
		return -ENOSPC;
	while (*reclaimed < target)
	{
		mm = swap_next_mm(&pid);
		if (!mm)
		{
			/* Past the last task: once round from the first. */
			if (wrapped)
				break;
			wrapped = 1;
			pid = 0;
			from = 0;
			continue;
		}
		if (wrapped && pid > first)
		{
			mm_put(mm);
			break;
		}
		if (pid != swap_scan_pid)
			from = 0;
		stop = 0;
		/* Reclaim may run in a task that holds its own already. */
		if (mmap_write_trylock(mm))
		{
			*reclaimed += swap_out_mm(mm, from, target - *reclaimed, &stop);
			mmap_write_unlock(mm);
		}
		mm_put(mm);
		swap_scan_pid = pid;
		swap_scan_va = *reclaimed < target ? UINTPTR_MAX : stop;
		from = 0;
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

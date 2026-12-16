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
#include <ir0/page.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/swap.h>
#include <ir0/vma.h>
#include <ir0/tlb_sync.h>

#ifndef TEST_HOST

static uintptr_t g_emergency[2];
static uint8_t g_emergency_used[2];
static uintptr_t g_bounce_phys;
/* The bounce page and the emergency frames; inside an mmap_lock. */
static DEFINE_MUTEX(swap_io_lock);

static uintptr_t alloc_frame_or_reserve(void)
{
	uintptr_t frame = pmm_alloc_frame();
	unsigned i;

	if (frame)
		return frame;
	for (i = 0; i < 2U; i++)
	{
		if (g_emergency[i] && !g_emergency_used[i])
		{
			g_emergency_used[i] = 1;
			return g_emergency[i];
		}
	}
	return 0;
}

static void free_frame_or_reserve(uintptr_t frame)
{
	unsigned i;

	for (i = 0; i < 2U; i++)
	{
		if (frame == g_emergency[i])
		{
			g_emergency_used[i] = 0;
			return;
		}
	}
	pmm_free_frame(frame);
}

static void ensure_bounce(void)
{
	if (!g_bounce_phys)
		g_bounce_phys = pmm_alloc_frame();
	if (!g_emergency[0])
		g_emergency[0] = pmm_alloc_frame();
	if (!g_emergency[1])
		g_emergency[1] = pmm_alloc_frame();
}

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

static int swap_out_page(mm_struct_t *mm, uintptr_t va)
{
	uint64_t *pte;
	uintptr_t phys;
	unsigned type;
	uint64_t offset;
	uint64_t present;
	int rc;

	if (!mm->page_directory)
		return -EINVAL;
	ensure_bounce();
	if (!g_bounce_phys)
		return -ENOMEM;
	va &= ~(uintptr_t)(PAGE_SIZE_4KB - 1U);
	pte = paging_get_pte(mm->page_directory, va);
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
	 * Unmap on every CPU, then copy (Linux try_to_unmap() before
	 * pageout()): a thread could otherwise still write to the page after it
	 * was copied.
	 */
	present = *pte;
	*pte = mm_make_swap_pte(type, offset);
	mm_tlb_sync_page(mm->page_directory, va);
	paging_copy_phys_page(g_bounce_phys, phys);
	rc = ir0_swap_write_page(type, offset, phys_to_virt(g_bounce_phys));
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

static int swap_in_page(mm_struct_t *mm, uintptr_t va, uint64_t map_flags)
{
	uint64_t *pte;
	unsigned type;
	uint64_t offset;
	uintptr_t frame;
	int rc;

	if (!mm->page_directory)
		return -EINVAL;
	ensure_bounce();
	if (!g_bounce_phys)
		return -ENOMEM;
	va &= ~(uintptr_t)(PAGE_SIZE_4KB - 1U);
	pte = paging_get_pte(mm->page_directory, va);
	if (!pte || !mm_pte_is_swap(*pte))
		return -ENOENT;
	mm_pte_swap_decode(*pte, &type, &offset);
	rc = ir0_swap_read_page(type, offset, phys_to_virt(g_bounce_phys));
	if (rc < 0)
		return rc;
	frame = alloc_frame_or_reserve();
	if (!frame)
		return -ENOMEM;
	paging_copy_phys_page(frame, g_bounce_phys);
	if (map_flags == 0)
		map_flags = PAGE_USER | PAGE_RW;
	rc = map_page_in_directory(mm->page_directory, va, frame, map_flags);
	if (rc < 0)
	{
		free_frame_or_reserve(frame);
		return rc;
	}
	(void)ir0_swap_slot_put(type, offset);
	mm_tlb_sync_page(mm->page_directory, va);
	ir0_swap_count_page(1);
	return 0;
}

int ir0_swap_in_page(mm_struct_t *mm, uintptr_t va, uint64_t map_flags)
{
	int ret;

	mutex_lock(&swap_io_lock);
	ret = swap_in_page(mm, va, map_flags);
	mutex_unlock(&swap_io_lock);
	return ret;
}

static int ir0_swap_out_page(mm_struct_t *mm, uintptr_t va)
{
	int ret;

	mutex_lock(&swap_io_lock);
	ret = swap_out_page(mm, va);
	mutex_unlock(&swap_io_lock);
	return ret;
}

static int try_range(mm_struct_t *mm, uintptr_t start, uintptr_t end,
		     int swap_in, unsigned want_type, uint64_t *reclaimed)
{
	uintptr_t va;

	if (end <= start)
		return 0;
	start &= ~(uintptr_t)(PAGE_SIZE_4KB - 1U);
	for (va = start; va < end; va += PAGE_SIZE_4KB)
	{
		uint64_t *pte = paging_get_pte(mm->page_directory, va);

		if (!pte)
			continue;
		if (swap_in)
		{
			unsigned type;
			uint64_t off;

			if (!mm_pte_is_swap(*pte))
				continue;
			mm_pte_swap_decode(*pte, &type, &off);
			if (want_type != (unsigned)-1 && type != want_type)
				continue;
			if (ir0_swap_in_page(mm, va, PAGE_USER | PAGE_RW) == 0)
			{
				if (reclaimed)
					(*reclaimed)++;
				return 1;
			}
		}
		else if (mm_pte_present(*pte) && pte_user(*pte) &&
			 ir0_swap_out_page(mm, va) == 0)
		{
			if (reclaimed)
				(*reclaimed)++;
			return 1;
		}
	}
	return 0;
}

static int walk_mm(mm_struct_t *mm, int swap_in, unsigned want_type,
			uint64_t *reclaimed)
{
	struct mmap_region *r;
	uintptr_t stack_lo;
	uintptr_t stack_hi;

	if (!mm->page_directory)
		return 0;
	if (try_range(mm, (uintptr_t)mm->heap_start,
		      (uintptr_t)mm->heap_end, swap_in, want_type,
		      reclaimed))
		return 1;
	stack_lo = (uintptr_t)mm->stack_start;
	stack_hi = stack_lo + (uintptr_t)mm->stack_size;
	if (try_range(mm, stack_lo, stack_hi, swap_in, want_type, reclaimed))
		return 1;
	for (r = mm->mmap_list; r; r = r->next)
	{
		if (!vma_is_anonymous(r))
			continue;
		if (try_range(mm, (uintptr_t)r->addr,
			      (uintptr_t)r->addr + r->length, swap_in, want_type,
			      reclaimed))
			return 1;
	}
	return 0;
}

/*
 * The address space of the task with the lowest pid above *@pid, locked and
 * referenced, or NULL after the last one. One whose lock is taken is passed
 * over: reclaim may run in a task that already holds its own.
 */
static mm_struct_t *swap_next_mm(pid_t *pid)
{
	mm_struct_t *mm;
	process_t *p;

	while ((p = find_get_next_task(*pid)) != NULL)
	{
		*pid = p->task.pid;
		mm = get_task_mm(p);
		put_task_struct(p);
		if (mm && mmap_write_trylock(mm))
			return mm;
		mm_put(mm);
	}
	return NULL;
}

static void swap_put_mm(mm_struct_t *mm)
{
	mmap_write_unlock(mm);
	mm_put(mm);
}

int ir0_swap_try_reclaim(uint64_t target, uint64_t *reclaimed)
{
	mm_struct_t *mm;
	pid_t pid = 0;
	uint64_t got = 0;

	if (!reclaimed)
		return -EINVAL;
	*reclaimed = 0;
	if (ir0_swap_area_count() == 0)
		return -ENOSPC;
	ensure_bounce();
	while (got < target && (mm = swap_next_mm(&pid)) != NULL)
	{
		while (got < target && walk_mm(mm, 0, (unsigned)-1, &got))
			;
		swap_put_mm(mm);
	}
	*reclaimed = got;
	return got > 0 ? 0 : -ENOSPC;
}

int ir0_swap_drain_area(unsigned type)
{
	mm_struct_t *mm;
	pid_t pid;
	unsigned rounds = 0;
	uint64_t dummy;

	while (ir0_swap_slot_busy(type) && rounds < 64U)
	{
		int progress = 0;

		pid = 0;
		while ((mm = swap_next_mm(&pid)) != NULL)
		{
			dummy = 0;
			if (walk_mm(mm, 1, type, &dummy))
				progress = 1;
			swap_put_mm(mm);
		}
		if (!progress)
			break;
		rounds++;
	}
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

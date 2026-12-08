/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: brk.c
 * Description: brk(2): grow or shrink the program break without overlapping mmap regions.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <mm/brk.h>
#include <ir0/ktm/klog.h>
#include <ir0/process.h>
#include <ir0/paging.h>

/*
 * Does [lo, hi) overlap any registered mmap region of @proc?
 * Linux find_vma_intersection equivalent for the brk growth check.
 */
static int brk_range_hits_mmap(process_t *proc, uintptr_t lo, uintptr_t hi)
{
	struct mmap_region *r;

	for (r = process_mmap_list(proc); r != NULL; r = r->next)
	{
		uintptr_t r_lo = (uintptr_t)r->addr;
		uintptr_t r_hi = r_lo + (r->length ? r->length : 1);

		if (lo < r_hi && r_lo < hi)
			return 1;
	}
	return 0;
}

int64_t mm_brk(void *addr)
{
	uintptr_t heap_lo;
	uintptr_t new_brk;
	uintptr_t current_brk;

	if (!process_get_current())
		return -ESRCH;

	klog_debug_fmt("BRK", "req pid=%x addr=%llx hs=%llx he=%llx\n",
			(unsigned)((uint32_t)process_get_current()->task.pid),
			(unsigned long long)(uintptr_t)addr,
			(unsigned long long)(uint64_t)process_heap_start(process_get_current()),
			(unsigned long long)(uint64_t)process_heap_end(process_get_current()));

	/* brk(NULL) / brk(0): return current program break (Linux ABI). */
	if (!addr)
	{
		if (process_heap_start(process_get_current()) == 0 &&
		    process_heap_end(process_get_current()) == 0)
		{
			process_set_heap_start(process_get_current(), USER_HEAP_BASE);
			process_set_heap_end(process_get_current(), USER_HEAP_BASE);
		}
		return (int64_t)process_heap_end(process_get_current());
	}

	new_brk = (uintptr_t)addr;
	current_brk = process_heap_end(process_get_current());
	heap_lo = process_heap_start(process_get_current());

	/*
	 * Processes without ELF exec init (legacy smokes): fall back to
	 * USER_HEAP_BASE. Post-exec images set heap_start/end from PT_LOAD
	 * (already snapped to USER_HEAP_BASE by elf_compute_initial_brk).
	 */
	if (heap_lo == 0 && current_brk == 0)
	{
		heap_lo = USER_HEAP_BASE;
		process_set_heap_start(process_get_current(), heap_lo);
		process_set_heap_end(process_get_current(), heap_lo);
		current_brk = heap_lo;
	}

	/*
	 * Linux brk(2) never returns -errno. A rejected request keeps the
	 * current program break, the only failure brk(2) reports.
	 */
	if (!mm_user_range_mappable(new_brk, 0) || new_brk < heap_lo ||
	    new_brk > heap_lo + USER_HEAP_MAX_SIZE)
		return (int64_t)current_brk;

	/*
	 * Linux do_brk_flags: the break never grows over an existing mapping.
	 * A PROT_NONE MAP_FIXED mapping above the break must stop it; growing
	 * across it left the kernel treating the page as heap while the VMA
	 * still said PROT_NONE, so the first heap access took a SIGSEGV.
	 * Returning the unchanged break is how brk(2) reports failure.
	 */
	/*
	 * Linux SYSCALL_DEFINE1(brk) also reserves a guard page past the new
	 * break (find_vma_intersection(mm, oldbrk, newbrk + PAGE_SIZE)). IR0
	 * does not yet: an allocator that parks a PROT_NONE guard right above
	 * the break it set would then fail to grow. Known divergence.
	 */
	if (new_brk > current_brk &&
	    brk_range_hits_mmap(process_get_current(), current_brk, new_brk))
		return (int64_t)current_brk;

	/* If expanding heap, map only pages past the current break. */
	if (new_brk > current_brk)
	{
		uintptr_t start_page =
			(current_brk + PAGE_SIZE_4KB - 1) &
			(uintptr_t)PAGE_FRAME_MASK;
		uintptr_t end_page = (new_brk + PAGE_SIZE_4KB - 1) &
				     (uintptr_t)PAGE_FRAME_MASK;
		size_t size_to_map;

		if (end_page > start_page)
		{
			size_to_map = end_page - start_page;
			if (map_user_region_in_directory(process_pgd(process_get_current()),
							 start_page, size_to_map,
							 PAGE_RW) != 0)
				return (int64_t)process_heap_end(process_get_current());
		}
	}
	else if (new_brk < current_brk)
	{
		uintptr_t old_end = current_brk;

		for (uintptr_t page = (new_brk + (PAGE_SIZE_4KB - 1)) &
				      (uintptr_t)PAGE_FRAME_MASK;
		     page < old_end;
		     page += PAGE_SIZE_4KB)
			unmap_page_in_directory(process_pgd(process_get_current()), page);
	}

	process_set_heap_end(process_get_current(), new_brk);
	return (int64_t)new_brk;
}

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
#include <config.h>
#include <ir0/errno.h>
#include <ir0/mm.h>
#include <ir0/mman.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/vma.h>

static uintptr_t page_up(uintptr_t addr)
{
	return (addr + PAGE_SIZE_4KB - 1) & (uintptr_t)PAGE_FRAME_MASK;
}

int64_t mm_brk(void *addr)
{
	process_t *p = process_get_current();
	uintptr_t brk = (uintptr_t)addr;
	uintptr_t start;
	uintptr_t old;
	uintptr_t end;

	if (!p)
		return -ESRCH;
	if (!process_heap_start(p))
	{
		/* A task no program was loaded into. */
		process_set_heap_start(p, USER_HEAP_BASE);
		process_set_heap_end(p, USER_HEAP_BASE);
	}
	start = process_heap_start(p);
	old = process_heap_end(p);
	/* brk(2) never returns an error: the break stays where it was. */
	if (brk < start || brk > start + USER_HEAP_MAX_SIZE ||
	    !mm_user_range_mappable(p, brk, 0))
		return (int64_t)old;
	process_set_heap_end(p, brk);
	brk = page_up(brk);
	end = page_up(old);
	/*
	 * Linux keeps a page free after the new break too. IR0 does not yet: an
	 * allocator that parks a PROT_NONE guard right above the break it set
	 * would then fail to grow. Known divergence.
	 */
	if (brk < end ? mm_unmap_range(p, brk, end) != 0 :
	    brk > end && (process_user_va_range_overlaps(p, end, brk - end) ||
			  mm_mmap_region(p, NULL, end, brk - end,
					 PROT_READ | PROT_WRITE,
					 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
					 0) < 0))
		process_set_heap_end(p, old);
	return (int64_t)process_heap_end(p);
}

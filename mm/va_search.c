/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: va_search.c
 * Description: Free user virtual address search: top-down mmap placement and hint checks.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <config.h>
#include <ir0/mm.h>
#include <ir0/mm_range.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/vma.h>
#include <asm/pgtable.h>

int mm_user_range_mappable(uintptr_t addr, size_t size)
{
	return mm_user_range_ok(addr, size, mm_user_va_start(),
				mm_user_va_end());
}

/* Linux vm_unmapped_area(), top-down: the highest hole that @length fits in. */
uintptr_t mm_pick_free_va_topdown(process_t *proc, size_t length)
{
	uintptr_t stack = proc->mode == USER_MODE && process_stack_start(proc) ?
				  (uintptr_t)process_stack_start(proc) :
				  USER_STACK_BASE;
	uintptr_t limit = stack - PAGE_SIZE_4KB - USER_STACK_MMAP_GAP;
	uintptr_t hole = USER_MMAP_START;
	uintptr_t best = 0;
	const struct mmap_region *vma = process_mmap_list(proc);

	for (; hole < limit; vma = vma->next)
	{
		uintptr_t end = vma && (uintptr_t)vma->addr < limit ?
					(uintptr_t)vma->addr : limit;

		if (end > hole && end - hole >= length)
			best = end - length;
		if (!vma)
			break;
		if (vma_end(vma) > hole)
			hole = vma_end(vma);
	}
	return best;
}

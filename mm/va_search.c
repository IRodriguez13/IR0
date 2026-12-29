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
#include <ir0/compat.h>
#include <ir0/mm.h>
#include <ir0/mm_range.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/vma.h>
#include <asm/pgtable.h>

int mm_user_range_mappable(const process_t *p, uintptr_t addr, size_t size)
{
	return mm_user_range_ok(addr, size, mm_user_va_start(),
				p->mm ? p->mm->task_size : mm_user_va_end());
}

/* The top of [lo, hi) clipped to [low, high) if @length fits there, else 0. */
static uintptr_t hole_top(uintptr_t lo, uintptr_t hi, uintptr_t low, uintptr_t high,
			  size_t length)
{
	if (lo < low)
		lo = low;
	if (hi > high)
		hi = high;
	return hi > lo && hi - lo >= length ? hi - length : 0;
}

/* The highest fit in the holes between the regions under @node. */
static uintptr_t subtree_top(const struct rb_node *node, uintptr_t low, uintptr_t high,
			     size_t length)
{
	const struct mmap_region *vma;
	uintptr_t va;

	if (!node)
		return 0;
	vma = rb_entry(node, struct mmap_region, vm_rb);
	if (vma->rb_subtree_gap < length || vma->rb_subtree_end <= low ||
	    vma->rb_subtree_start >= high)
		return 0;
	/* Highest first: the right subtree, the holes beside @vma, the left. */
	if ((va = subtree_top(node->rb_right, low, high, length)))
		return va;
	if (node->rb_right &&
	    (va = hole_top(vma_end(vma),
			   rb_entry(node->rb_right, struct mmap_region, vm_rb)->rb_subtree_start,
			   low, high, length)))
		return va;
	if (node->rb_left &&
	    (va = hole_top(rb_entry(node->rb_left, struct mmap_region, vm_rb)->rb_subtree_end,
			   (uintptr_t)vma->addr, low, high, length)))
		return va;
	return subtree_top(node->rb_left, low, high, length);
}

/* Linux vm_unmapped_area(), top-down: the highest hole that @length fits in. */
uintptr_t mm_pick_free_va_topdown(process_t *proc, size_t length)
{
	uintptr_t stack = proc->mode == USER_MODE && process_stack_start(proc) ?
				  (uintptr_t)process_stack_start(proc) :
				  USER_STACK_BASE;
	uintptr_t limit = stack - PAGE_SIZE_4KB - USER_STACK_MMAP_GAP;
	const struct rb_node *root = proc->mm ? proc->mm->mm_rb.rb_node : NULL;
	const struct mmap_region *top;
	uintptr_t va;

	/* The caller gets it in a register of 32 bits. */
	if (in_compat_syscall() && limit > COMPAT_TASK_SIZE)
		limit = COMPAT_TASK_SIZE;
	if (!root)
		return hole_top(USER_MMAP_START, limit, USER_MMAP_START, limit, length);
	top = rb_entry(root, struct mmap_region, vm_rb);
	if ((va = hole_top(top->rb_subtree_end, limit, USER_MMAP_START, limit, length)))
		return va;
	if ((va = subtree_top(root, USER_MMAP_START, limit, length)))
		return va;
	return hole_top(USER_MMAP_START, top->rb_subtree_start, USER_MMAP_START, limit, length);
}

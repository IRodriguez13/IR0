/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: mmap.c
 * Description: Per-process VMA list: split, merge, unmap, protection change and object mappings.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <mm/mmap.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/mman.h>
#include <ir0/process.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/swap.h>
#include <ir0/vma.h>

int mm_enough_memory(uint64_t pages)
{
	struct ir0_swap_stats swap;

	ir0_swap_get_stats(&swap);
	return pages <= pmm_total_frames() + swap.totalswap_pages;
}

/*
 * Compute the page-aligned bounds of a VMA. Returns -1 when the stored
 * length cannot be aligned without wrapping.
 */
static int mm_vma_bounds(const struct mmap_region *region, uintptr_t *start,
			 uintptr_t *end)
{
	uintptr_t region_start;
	size_t aligned_length;

	if (!region || !start || !end)
		return -1;
	if (region->length > UINTPTR_MAX - (PAGE_SIZE_4KB - 1))
		return -1;
	region_start = (uintptr_t)region->addr & PAGE_FRAME_MASK;
	aligned_length = (region->length + PAGE_SIZE_4KB - 1) & PAGE_FRAME_MASK;
	if (region_start > UINTPTR_MAX - aligned_length)
		return -1;
	*start = region_start;
	*end = region_start + aligned_length;
	return 0;
}

/* Hold the object of @vma, a copy of another region. */
static void vma_hold(struct mmap_region *vma)
{
	if (vma->file)
		get_file(vma->file);
	if (vma->vm_ops && vma->vm_ops->open)
		vma->vm_ops->open(vma);
}

struct mmap_region *vma_dup(const struct mmap_region *src)
{
	struct mmap_region *vma = kmalloc(sizeof(*vma));

	if (!vma)
		return NULL;
	*vma = *src;
	vma->next = NULL;
	vma_hold(vma);
	return vma;
}

void vma_free(struct mmap_region *vma)
{
	if (vma->vm_ops && vma->vm_ops->close)
		vma->vm_ops->close(vma);
	if (vma->file)
		fput(vma->file);
	kfree(vma);
}

void vma_free_list(struct mmap_region *list)
{
	while (list)
	{
		struct mmap_region *next = list->next;

		vma_free(list);
		list = next;
	}
}

/* Move the start of @vma up to @start. */
static void vma_trim_head(struct mmap_region *vma, uintptr_t start)
{
	vma->length -= start - (uintptr_t)vma->addr;
	vma->pgoff = vma->vm_ops ? vma_pgoff(vma, start) : 0;
	vma->addr = (void *)start;
	vma->hint_addr = (void *)start;
}

/* @b follows @a in memory; do they also follow in the same object? */
static int mm_vma_file_contiguous(const struct mmap_region *a,
				  const struct mmap_region *b)
{
	if (a->file != b->file || a->vm_ops != b->vm_ops)
		return 0;
	return !a->vm_ops || b->pgoff == vma_pgoff(a, (uintptr_t)b->addr);
}

/*
 * Coalesce contiguous VMAs that share prot and flags.  The list is built by
 * prepending, so two address-adjacent regions need not be list-adjacent;
 * scan the whole list until no merge is possible.  O(n^2) is fine here: the
 * list only tracks sys_mmap regions and stays short.
 */
static void mm_merge_adjacent_vmas(void)
{
	struct mmap_region **head = process_mmap_list_p(process_get_current());
	struct mmap_region *a;
	int merged;

	if (!head)
		return;

	do {
		merged = 0;
		for (a = *head; a && !merged; a = a->next)
		{
			struct mmap_region **link = &a->next;
			struct mmap_region *b;
			uintptr_t a_start;
			uintptr_t a_end;

			if (mm_vma_bounds(a, &a_start, &a_end) != 0)
				continue;
			for (b = a->next; b; b = b->next)
			{
				uintptr_t b_start;
				uintptr_t b_end;
				uintptr_t start;
				uintptr_t end;

				if (b->prot != a->prot || b->flags != a->flags ||
				    b->vm_flags != a->vm_flags ||
				    mm_vma_bounds(b, &b_start, &b_end) != 0)
				{
					link = &b->next;
					continue;
				}
				if (!(a_end == b_start &&
				      mm_vma_file_contiguous(a, b)) &&
				    !(b_end == a_start &&
				      mm_vma_file_contiguous(b, a)))
				{
					link = &b->next;
					continue;
				}
				if (b_start < a_start)
					a->pgoff = b->pgoff;
				start = a_start < b_start ? a_start : b_start;
				end = a_end > b_end ? a_end : b_end;
				a->addr = (void *)start;
				a->length = end - start;
				*link = b->next;
				vma_free(b);
				merged = 1;
				break;
			}
		}
	} while (merged);
}

/*
 * Split the VMAs that straddle @start or @end so that each VMA lies wholly
 * inside or outside [start, end) (Linux split_vma()). The nodes are
 * allocated first: on -ENOMEM the list is unchanged.
 */
static int mm_vma_split_at(uintptr_t start, uintptr_t end)
{
	struct mmap_region *walk;
	struct mmap_region *spares = NULL;
	int need = 0;

	for (walk = process_mmap_list(process_get_current()); walk; walk = walk->next)
	{
		uintptr_t rs;
		uintptr_t re;

		if (mm_vma_bounds(walk, &rs, &re) != 0)
			continue;
		need += (rs < start && start < re) + (rs < end && end < re);
	}
	while (need-- > 0)
	{
		struct mmap_region *node = kmalloc(sizeof(*node));

		if (!node)
		{
			while (spares)
			{
				walk = spares->next;
				kfree(spares);
				spares = walk;
			}
			return -ENOMEM;
		}
		node->next = spares;
		spares = node;
	}
	for (walk = process_mmap_list(process_get_current()); walk; walk = walk->next)
	{
		uintptr_t rs;
		uintptr_t re;
		uintptr_t at;
		struct mmap_region *right;

		if (mm_vma_bounds(walk, &rs, &re) != 0)
			continue;
		if (rs < start && start < re)
			at = start;
		else if (rs < end && end < re)
			at = end;
		else
			continue;
		/* The right part is visited next and may be split at @end. */
		right = spares;
		spares = right->next;
		*right = *walk;
		vma_hold(right);
		vma_trim_head(right, at);
		walk->length = at - rs;
		walk->next = right;
	}
	return 0;
}

int mm_detach_vma_range(uintptr_t start, uintptr_t end,
			struct mmap_region **detached)
{
	struct mmap_region **link = process_mmap_list_p(process_get_current());

	*detached = NULL;
	if (!link || start >= end)
		return 0;
	if (mm_vma_split_at(start, end) != 0)
		return -ENOMEM;
	while (*link)
	{
		struct mmap_region *vma = *link;
		uintptr_t rs;
		uintptr_t re;

		if (mm_vma_bounds(vma, &rs, &re) != 0 || re <= start || rs >= end)
		{
			link = &vma->next;
			continue;
		}
		*link = vma->next;
		vma->next = *detached;
		*detached = vma;
	}
	return 0;
}

int mm_unmap_range(uintptr_t start, uintptr_t end)
{
	struct mmap_region *gone;

	if (mm_detach_vma_range(start, end, &gone) != 0)
		return -ENOMEM;
	unmap_user_region_in_directory(process_pgd(process_get_current()), start,
				       end);
	/* After the pages: the last mapping of a file writes them back. */
	vma_free_list(gone);
	return 0;
}

/*
 * mprotect(2) on the VMA list: the regions are split so that /proc/pid/maps
 * reports what applies to each range, and merged again when they match. The
 * caller updates the page tables. 0 or -ENOMEM, list unchanged.
 */
int mm_apply_vma_prot(uintptr_t start, uintptr_t end, int prot)
{
	struct mmap_region *walk;

	if (!process_get_current() || start >= end)
		return 0;
	if (mm_vma_split_at(start, end) != 0)
		return -ENOMEM;
	for (walk = process_mmap_list(process_get_current()); walk; walk = walk->next)
	{
		uintptr_t rs;
		uintptr_t re;

		if (mm_vma_bounds(walk, &rs, &re) == 0 && re > start && rs < end)
			walk->prot = prot;
	}
	mm_merge_adjacent_vmas();
	return 0;
}

int mm_vma_set_flags(uintptr_t start, uintptr_t end, unsigned int set,
		     unsigned int clear)
{
	struct mmap_region *walk;

	if (!process_get_current() || start >= end)
		return 0;
	if (mm_vma_split_at(start, end) != 0)
		return -ENOMEM;
	for (walk = process_mmap_list(process_get_current()); walk; walk = walk->next)
	{
		uintptr_t rs;
		uintptr_t re;

		if (mm_vma_bounds(walk, &rs, &re) != 0 || re <= start || rs >= end)
			continue;
		walk->vm_flags = (walk->vm_flags & ~clear) | set;
	}
	mm_merge_adjacent_vmas();
	return 0;
}

int remap_pfn_range(struct mmap_region *vma, uintptr_t phys, uint64_t prot)
{
	address_space_root_t root = process_pgd(process_get_current());
	uintptr_t va = (uintptr_t)vma->addr;
	uint64_t flags = PAGE_USER | prot;
	size_t off;

	if (vma->prot & PROT_WRITE)
		flags |= PAGE_RW;
	vma->vm_flags |= VMA_PFNMAP | VMA_DONTDUMP;
	for (off = 0; off < vma->length; off += PAGE_SIZE_4KB)
	{
		if (map_page_in_directory(root, va + off, phys + off, flags) != 0)
		{
			unmap_user_region_in_directory(root, va, va + off);
			return -ENOMEM;
		}
	}
	return 0;
}

/* Unmap the pages of @mapping from @first on out of @mm. mmap_lock held. */
static void mm_unmap_mapping(mm_struct_t *mm, const void *mapping,
			     uint64_t first)
{
	struct mmap_region *vma;

	for (vma = mm->mmap_list; vma; vma = vma->next)
	{
		uintptr_t start = (uintptr_t)vma->addr;
		uintptr_t end = start + vma->length;
		uint64_t npages = vma->length / PAGE_SIZE_4KB;

		if (vma->mapping != mapping || vma->pgoff + npages <= first)
			continue;
		if (first > vma->pgoff)
			start += (first - vma->pgoff) * PAGE_SIZE_4KB;
		unmap_user_region_in_directory(mm->page_directory, start, end);
	}
}

void unmap_mapping_range(const void *mapping, uint64_t first)
{
	process_t *p;
	pid_t pid = 0;

	while ((p = find_get_next_task(pid)) != NULL)
	{
		mm_struct_t *mm = get_task_mm(p);

		pid = p->task.pid;
		put_task_struct(p);
		if (!mm)
			continue;
		mmap_write_lock(mm);
		if (mm->page_directory)
			mm_unmap_mapping(mm, mapping, first);
		mmap_write_unlock(mm);
		mm_put(mm);
	}
}

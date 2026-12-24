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
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/mm_struct.h>
#include <ir0/mman.h>
#include <ir0/process.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/swap.h>
#include <ir0/tlb_sync.h>
#include <ir0/vma.h>

int mm_enough_memory(uint64_t pages)
{
	struct ir0_swap_stats swap;

	ir0_swap_get_stats(&swap);
	return pages <= pmm_total_frames() + swap.totalswap_pages;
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

static struct mmap_region *vma_rb(const struct rb_node *node)
{
	return rb_entry(node, struct mmap_region, vm_rb);
}

/* The span and the largest inner hole of @node's subtree (Linux rb_subtree_gap). */
static void vma_compute(struct rb_node *node)
{
	struct mmap_region *vma = vma_rb(node);
	uintptr_t start = (uintptr_t)vma->addr;
	uintptr_t end = vma_end(vma);
	uintptr_t gap = 0;

	if (node->rb_left)
	{
		const struct mmap_region *left = vma_rb(node->rb_left);

		gap = left->rb_subtree_gap;
		if (start - left->rb_subtree_end > gap)
			gap = start - left->rb_subtree_end;
		vma->rb_subtree_start = left->rb_subtree_start;
	}
	else
		vma->rb_subtree_start = start;
	if (node->rb_right)
	{
		const struct mmap_region *right = vma_rb(node->rb_right);

		if (right->rb_subtree_gap > gap)
			gap = right->rb_subtree_gap;
		if (right->rb_subtree_start - end > gap)
			gap = right->rb_subtree_start - end;
		vma->rb_subtree_end = right->rb_subtree_end;
	}
	else
		vma->rb_subtree_end = end;
	vma->rb_subtree_gap = gap;
}

static const struct rb_augment_callbacks vma_aug = { .compute = vma_compute };

static void vma_tree_insert(mm_struct_t *mm, struct mmap_region *vma)
{
	struct rb_node **link = &mm->mm_rb.rb_node;
	struct rb_node *parent = NULL;

	while (*link)
	{
		parent = *link;
		link = vma->addr < vma_rb(parent)->addr ? &parent->rb_left : &parent->rb_right;
	}
	rb_link_node(&vma->vm_rb, parent, link);
	rb_insert_augmented(&vma->vm_rb, &mm->mm_rb, &vma_aug);
}

/* Take @vma, which *@link points at, off both orders of @mm. */
static void vma_unlink(mm_struct_t *mm, struct mmap_region **link)
{
	struct mmap_region *vma = *link;

	*link = vma->next;
	rb_erase_augmented(&vma->vm_rb, &mm->mm_rb, &vma_aug);
}

void vma_tree_build(mm_struct_t *mm)
{
	struct mmap_region *vma;

	mm->mm_rb.rb_node = NULL;
	for (vma = mm->mmap_list; vma; vma = vma->next)
		vma_tree_insert(mm, vma);
}

void vma_link(mm_struct_t *mm, struct mmap_region *vma)
{
	struct mmap_region **link = &mm->mmap_list;

	while (*link && (*link)->addr < vma->addr)
		link = &(*link)->next;
	vma->next = *link;
	*link = vma;
	vma_tree_insert(mm, vma);
}

void vma_set_length(struct mmap_region *vma, size_t length)
{
	vma->length = length;
	rb_propagate(&vma->vm_rb, &vma_aug);
}

/* @b starts where @a ends: can one region stand for both? */
static int vma_mergeable(const struct mmap_region *a, const struct mmap_region *b)
{
	return vma_end(a) == (uintptr_t)b->addr && a->prot == b->prot &&
	       a->flags == b->flags && a->vm_flags == b->vm_flags &&
	       a->file == b->file && a->vm_ops == b->vm_ops &&
	       a->vm_private_data == b->vm_private_data &&
	       a->policy.mode == b->policy.mode &&
	       a->policy.flags == b->policy.flags &&
	       a->policy.nodes == b->policy.nodes &&
	       (!a->vm_ops || b->pgoff == vma_pgoff(a, (uintptr_t)b->addr));
}

void vma_merge(mm_struct_t *mm, uintptr_t start, uintptr_t end)
{
	struct mmap_region *vma = mm->mmap_list;

	while (vma && vma->next && (uintptr_t)vma->next->addr <= end)
	{
		struct mmap_region *next = vma->next;

		if (vma_end(vma) < start || !vma_mergeable(vma, next))
		{
			vma = next;
			continue;
		}
		vma_unlink(mm, &vma->next);
		vma_set_length(vma, vma->length + next->length);
		vma_free(next);
	}
}

/*
 * Split the region that holds both sides of @at (Linux split_vma()). 0 or
 * -ENOMEM.
 */
static int vma_split(process_t *p, uintptr_t at)
{
	struct mmap_region *vma = find_vma(p, at);
	struct mmap_region *right;

	if (!vma || (uintptr_t)vma->addr == at)
		return 0;
	right = vma_dup(vma);
	if (!right)
		return -ENOMEM;
	right->length = vma_end(vma) - at;
	right->pgoff = vma->vm_ops ? vma_pgoff(vma, at) : 0;
	right->addr = (void *)at;
	vma_set_length(vma, at - (uintptr_t)vma->addr);
	right->next = vma->next;
	vma->next = right;
	vma_tree_insert(p->mm, right);
	return 0;
}

/* No region crosses @start or @end afterwards. 0 or -ENOMEM. */
static int vma_split_range(process_t *p, uintptr_t start, uintptr_t end)
{
	int ret = vma_split(p, start);

	if (ret == 0)
		ret = vma_split(p, end);
	if (ret != 0)
		vma_merge(p->mm, start, start);
	return ret;
}

int mm_unmap_range(process_t *p, uintptr_t start, uintptr_t end)
{
	struct mmap_region **link = &p->mm->mmap_list;
	struct mmap_region *gone = NULL;
	uint64_t total = 0;

	if (vma_split_range(p, start, end) != 0)
		return -ENOMEM;
	while (*link)
	{
		struct mmap_region *vma = *link;

		total += (uint64_t)vma->length;
		if ((uintptr_t)vma->addr < start || (uintptr_t)vma->addr >= end)
		{
			link = &vma->next;
			continue;
		}
		vma_unlink(p->mm, link);
		vma->next = gone;
		gone = vma;
	}
	/* Linux update_hiwater_vm(): what was mapped before this goes. */
	if (gone && p->mm && total > p->mm->hiwater_vm)
		p->mm->hiwater_vm = total;
	unmap_user_region_in_directory(process_pgd(p), start, end);
	/* After the pages: the last mapping of a file writes them back. */
	vma_free_list(gone);
	return 0;
}

int mm_move_range(process_t *p, uintptr_t from, size_t len, uintptr_t to,
		  int keep_old)
{
	address_space_root_t root = process_pgd(p);
	struct mmap_region **link = &p->mm->mmap_list;
	struct mmap_region *old = NULL;
	struct mmap_region *vma;
	uintptr_t off;

	if (vma_split_range(p, from, from + len) != 0)
		return -ENOMEM;
	vma = find_vma(p, from);
	/* Tables for the new place first: nothing fails once pages move. */
	for (off = 0; off < len; off += PAGE_SIZE_4KB)
	{
		if (paging_install_pte(root, to + off, 0) != 0)
			goto fail;
	}
	if (keep_old && !(old = vma_dup(vma)))
		goto fail;
	while (*link != vma)
		link = &(*link)->next;
	vma_unlink(p->mm, link);
	for (off = 0; off < len; off += PAGE_SIZE_4KB)
	{
		uint64_t *pte = paging_get_pte(root, from + off);

		if (!pte || !*pte)
			continue;
		(void)paging_install_pte(root, to + off, *pte);
		*pte = 0;
	}
	mm_tlb_sync_all(root);
	if (vma->prot & PROT_EXEC)
		paging_sync_icache_user(root, to, len);
	vma->addr = (void *)to;
	vma_link(p->mm, vma);
	vma_merge(p->mm, to, to + len);
	if (old)
	{
		vma_link(p->mm, old);
		vma_merge(p->mm, from, from + len);
	}
	return 0;
fail:
	vma_merge(p->mm, from, from + len);
	return -ENOMEM;
}

int mm_apply_vma_prot(process_t *p, uintptr_t start, uintptr_t end, int prot)
{
	struct mmap_region *vma;

	if (vma_split_range(p, start, end) != 0)
		return -ENOMEM;
	for (vma = process_mmap_list(p); vma; vma = vma->next)
	{
		if ((uintptr_t)vma->addr >= start && (uintptr_t)vma->addr < end)
			vma->prot = prot;
	}
	vma_merge(p->mm, start, end);
	return 0;
}

int mm_vma_set_flags(process_t *p, uintptr_t start, uintptr_t end,
		     unsigned int set, unsigned int clear)
{
	struct mmap_region *vma;

	if (vma_split_range(p, start, end) != 0)
		return -ENOMEM;
	for (vma = process_mmap_list(p); vma; vma = vma->next)
	{
		if ((uintptr_t)vma->addr >= start && (uintptr_t)vma->addr < end)
			vma->vm_flags = (vma->vm_flags & ~clear) | set;
	}
	vma_merge(p->mm, start, end);
	return 0;
}

int mm_vma_set_policy(process_t *p, uintptr_t start, uintptr_t end,
		      const struct mempolicy_spec *policy)
{
	struct mmap_region *vma;

	if (vma_split_range(p, start, end) != 0)
		return -ENOMEM;
	for (vma = process_mmap_list(p); vma; vma = vma->next)
	{
		if ((uintptr_t)vma->addr >= start && (uintptr_t)vma->addr < end)
			vma->policy = *policy;
	}
	vma_merge(p->mm, start, end);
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

/* Clear the write bit of the present pages of @mapping in @mm. mmap_lock held. */
static void mm_wrprotect_mapping(mm_struct_t *mm, const void *mapping,
				 uint64_t first, uint64_t count)
{
	struct mmap_region *vma;

	for (vma = mm->mmap_list; vma; vma = vma->next)
	{
		uint64_t npages = vma->length / PAGE_SIZE_4KB;
		uint64_t from = first > vma->pgoff ? first : vma->pgoff;
		uint64_t to = first + count < vma->pgoff + npages ? first + count
								  : vma->pgoff + npages;
		int changed = 0;

		if (vma->mapping != mapping || !(vma->flags & MAP_SHARED))
			continue;
		for (; from < to; from++)
		{
			uintptr_t va = (uintptr_t)vma->addr +
				       (from - vma->pgoff) * PAGE_SIZE_4KB;
			uint64_t *pte = paging_get_pte(mm->page_directory, va);

			if (!pte || !pte_user(*pte) || !pte_write(*pte))
				continue;
			mm_pte_wrprotect(pte);
			changed = 1;
		}
		if (changed)
			mm_tlb_sync_all(mm->page_directory);
	}
}

void mapping_wrprotect_range(const void *mapping, uint64_t first, uint64_t count)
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
			mm_wrprotect_mapping(mm, mapping, first, count);
		mmap_write_unlock(mm);
		mm_put(mm);
	}
}

int install_special_mapping(process_t *p, uintptr_t start, const void *data,
			    size_t len)
{
	size_t size = (len + PAGE_SIZE_4KB - 1) & (size_t)PAGE_FRAME_MASK;
	long ret;

	mmap_write_lock(p->mm);
	ret = mm_mmap_region(p, NULL, start, size, PROT_READ | PROT_WRITE,
			     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, 0);
	if (ret > 0)
		ret = mm_populate(p, start, start + size, 1);
	mmap_write_unlock(p->mm);
	if (ret == 0)
		ret = copy_to_user_mm(process_pgd(p), start, data, len);
	if (ret != 0)
		return (int)ret;
	mmap_write_lock(p->mm);
	ret = mm_apply_vma_prot(p, start, start + size, PROT_READ | PROT_EXEC);
	if (ret == 0 &&
	    protect_user_region_in_directory(process_pgd(p), start, size,
					     PAGE_EXEC) != 0)
		ret = -ENOMEM;
	mmap_write_unlock(p->mm);
	return (int)ret;
}

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: pages.c
 * Description: The pages of a file that is nowhere but in memory.
 */

#include <ir0/errno.h>
#include <ir0/page.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/shmem_pages.h>
#include <ir0/vma.h>
#include <ir0/vmstat.h>
#include <string.h>

#define PAGE_SZ PAGE_SIZE_4KB

void shmem_pages_init(struct shmem_pages *sp, struct shmem_limit *limit)
{
	memset(sp, 0, sizeof(*sp));
	mutex_init(&sp->lock);
	sp->limit = limit;
}

/* Drop the pages from @index on. */
static void drop_from(struct shmem_pages *sp, uint64_t index)
{
	uintptr_t phys;

	for (; (phys = page_tree_next(&sp->tree, &index)) != 0; index++)
	{
		(void)page_tree_store(&sp->tree, index, 0);
		pmm_free_frame(phys);
		shmem_account_page(-1);
		sp->resident--;
		if (sp->limit)
			atomic64_sub(1, &sp->limit->used);
	}
}

void shmem_pages_destroy(struct shmem_pages *sp)
{
	drop_from(sp, 0);
	page_tree_destroy(&sp->tree);
}

int shmem_pages_lookup(struct shmem_pages *sp, uint64_t index, bool make,
		       gfp_t gfp, uintptr_t *phys)
{
	int ret = -ENOMEM;

	*phys = page_tree_load(&sp->tree, index);
	if (*phys || !make)
		return 0;
	if (sp->limit &&
	    (uint64_t)atomic64_fetch_add(1, &sp->limit->used) >= sp->limit->max)
	{
		ret = -ENOSPC;
		goto uncharge;
	}
	*phys = mm_alloc_frame(gfp);
	if (!*phys)
		goto uncharge;
	paging_zero_phys_page(*phys);
	if (page_tree_store(&sp->tree, index, *phys) != 0)
	{
		pmm_free_frame(*phys);
		*phys = 0;
		goto uncharge;
	}
	sp->resident++;
	shmem_account_page(1);
	return 0;

uncharge:
	if (sp->limit)
		atomic64_sub(1, &sp->limit->used);
	return ret;
}

int shmem_pages_get(struct shmem_pages *sp, uint64_t index, bool make,
		    gfp_t gfp, uintptr_t *phys)
{
	int ret;

	mutex_lock(&sp->lock);
	ret = shmem_pages_lookup(sp, index, make, gfp, phys);
	if (*phys)
		pmm_frame_get(*phys);
	mutex_unlock(&sp->lock);
	return ret;
}

int shmem_pages_fault(struct shmem_pages *sp, uint64_t pgoff, unsigned int flags,
		      uintptr_t *phys)
{
	const bool make = !(flags & VMA_FAULT_CACHED);
	int ret = -EFAULT;

	mutex_lock(&sp->lock);
	if (pgoff < sp->size / PAGE_SZ + (sp->size % PAGE_SZ != 0))
	{
		ret = shmem_pages_lookup(sp, pgoff, make, GFP_KERNEL, phys);
		if (ret == 0 && !*phys)
			ret = -EAGAIN;
		if (ret == 0)
			pmm_frame_get(*phys);
	}
	mutex_unlock(&sp->lock);
	return ret;
}

void shmem_pages_resize(struct shmem_pages *sp, uint64_t size)
{
	if (size < sp->size)
	{
		shmem_pages_zero(sp, size, size - size % PAGE_SZ + PAGE_SZ);
		drop_from(sp, size / PAGE_SZ + (size % PAGE_SZ != 0));
	}
	sp->size = size;
}

void shmem_pages_zero(struct shmem_pages *sp, uint64_t from, uint64_t to)
{
	uint64_t index = from / PAGE_SZ;
	uintptr_t phys;

	for (; (phys = page_tree_next(&sp->tree, &index)) != 0 &&
	       index * PAGE_SZ < to; index++)
	{
		uint64_t base = index * PAGE_SZ;
		size_t start = base < from ? (size_t)(from - base) : 0;
		size_t end = to - base < PAGE_SZ ? (size_t)(to - base) : PAGE_SZ;

		memset((char *)phys_to_virt(phys) + start, 0, end - start);
	}
}

int shmem_pages_populate(struct shmem_pages *sp, uint64_t from, uint64_t to,
			 gfp_t gfp)
{
	uintptr_t phys;
	uint64_t index;
	int ret = 0;

	for (index = from / PAGE_SZ; ret == 0 && index * PAGE_SZ < to; index++)
		ret = shmem_pages_lookup(sp, index, true, gfp, &phys);
	return ret;
}

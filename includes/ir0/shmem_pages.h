/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: shmem_pages.h
 * Description: The pages of a file that is nowhere but in memory.
 */

#pragma once

#include <ir0/atomic.h>
#include <ir0/mm_alloc.h>
#include <ir0/mutex.h>
#include <ir0/page_tree.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* How many pages the files of a mount have together, and may have. */
struct shmem_limit
{
	atomic64_t used;
	uint64_t max;
};

/*
 * What a memfd, a SysV segment and a file of tmpfs hold. A page is made at the
 * first write or mapping that needs it, and read(2) and mappings use that one.
 */
struct shmem_pages
{
	/*
	 * All below. Inside mmap_lock and i_data_sem, so never held over a copy
	 * to or from user memory: that takes a reference on the page instead.
	 */
	struct mutex lock;
	uint64_t size; /* bytes; the owner changes it to grow */
	struct page_tree tree;
	uint64_t resident;
	uint64_t swapped;
	struct shmem_limit *limit; /* NULL: none */
	bool locked; /* its pages do not go to swap (SHM_LOCK) */
	/*
	 * The files that have pages, for reclaim, which has @busy while it is at
	 * this one; both under the lock of that list. It goes on at @scan_at.
	 */
	struct shmem_pages *next;
	struct shmem_pages *prev;
	bool busy;
	uint64_t scan_at;
};

void shmem_pages_init(struct shmem_pages *sp, struct shmem_limit *limit);
/* @sp has no user left: its pages go. */
void shmem_pages_destroy(struct shmem_pages *sp);
/* At boot: pages that nobody maps go to swap when memory is short. */
void shmem_pages_reclaim_init(void);
/* Pages it has, wherever they are. */
static inline uint64_t shmem_pages_count(const struct shmem_pages *sp)
{
	return READ_ONCE(sp->resident) + READ_ONCE(sp->swapped);
}
/* What a lookup may do, or has to see to. */
#define SHMEM_MAKE	1U /* a hole gets a page */
#define SHMEM_INSIDE	2U /* -EFAULT past the size */

/*
 * The frame of page @index in *@phys: 0, 0 with *@phys 0 for a hole without
 * SHMEM_MAKE, -ENOSPC past the limit, -ENOMEM, or -EIO: a page in swap comes
 * back first. sp->lock held; it is let go to wait for memory.
 */
int shmem_pages_lookup(struct shmem_pages *sp, uint64_t index, unsigned int how,
		       gfp_t gfp, uintptr_t *phys);
/* The same without the lock, with a reference for the caller on the frame. */
int shmem_pages_get(struct shmem_pages *sp, uint64_t index, unsigned int how,
		    gfp_t gfp, uintptr_t *phys);
/* vm_operations.fault of a mapping of @sp. */
int shmem_pages_fault(struct shmem_pages *sp, uint64_t pgoff, unsigned int flags,
		      uintptr_t *phys);
/*
 * The size is @size now, and what was past it reads as zeros if it grows again.
 * Mappings keep the pages until unmap_mapping_range(). 0, or -errno and nothing
 * changed: the last page is in swap and does not come back. sp->lock held.
 */
int shmem_pages_resize(struct shmem_pages *sp, uint64_t size);
/*
 * Zeros in bytes [@from, @to), in the pages that every mapping has: 0, or
 * -errno as above. sp->lock held.
 */
int shmem_pages_zero(struct shmem_pages *sp, uint64_t from, uint64_t to);
/* Make the pages of bytes [@from, @to): 0 or -errno. sp->lock held. */
int shmem_pages_populate(struct shmem_pages *sp, uint64_t from, uint64_t to,
			 gfp_t gfp);
/* vm_operations.can_unmap and reclaim of a mapping of @sp. */
bool shmem_pages_can_unmap(struct shmem_pages *sp, uint64_t pgoff, uintptr_t phys);
unsigned int shmem_pages_reclaim(struct shmem_pages *sp, uint64_t pgoff,
				 unsigned int npages);
/* swapoff(2): what area @type holds of these comes back. 0 or -errno. */
int shmem_pages_unuse(unsigned int type);

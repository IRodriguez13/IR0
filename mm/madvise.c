/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: madvise.c
 * Description: madvise(2): access hints, discard, fork and dump advice (Linux mm/madvise.c).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <mm/map_sys.h>
#include <mm/mmap.h>
#include <ir0/filemap.h>
#include <ir0/mm.h>
#include <ir0/mman.h>
#include <ir0/mm_struct.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/tlb_sync.h>
#include <string.h>

/* Linux asm-generic/mman-common.h advice values. */
#define MADV_NORMAL	0
#define MADV_RANDOM	1
#define MADV_SEQUENTIAL	2
#define MADV_WILLNEED	3
#define MADV_DONTNEED	4
#define MADV_FREE	8
#define MADV_REMOVE	9
#define MADV_DONTFORK	10
#define MADV_DOFORK	11
#define MADV_DONTDUMP	16
#define MADV_DODUMP	17
#define MADV_WIPEONFORK	18
#define MADV_KEEPONFORK	19
#define MADV_COLD	20
#define MADV_PAGEOUT	21

/*
 * Linux madvise_behavior_valid() for this kernel's configuration: no
 * CONFIG_KSM (MADV_MERGEABLE), no CONFIG_TRANSPARENT_HUGEPAGE
 * (MADV_HUGEPAGE), no CONFIG_MEMORY_FAILURE (MADV_HWPOISON), so those
 * are EINVAL as they are on such a Linux build.
 */
static int madvise_valid(int advice)
{
	switch (advice)
	{
	case MADV_NORMAL:
	case MADV_RANDOM:
	case MADV_SEQUENTIAL:
	case MADV_WILLNEED:
	case MADV_DONTNEED:
	case MADV_FREE:
	case MADV_REMOVE:
	case MADV_DONTFORK:
	case MADV_DOFORK:
	case MADV_DONTDUMP:
	case MADV_DODUMP:
	case MADV_WIPEONFORK:
	case MADV_KEEPONFORK:
	case MADV_COLD:
	case MADV_PAGEOUT:
		return 1;
	default:
		return 0;
	}
}

static int vma_is_private_anon(const struct mmap_region *vma)
{
	return (vma->flags & MAP_ANONYMOUS) && (vma->flags & MAP_TYPE) == MAP_PRIVATE;
}

/* Drop the pages of [start, end): the next access faults in zeros. */
static void madvise_zap(process_t *p, uintptr_t start, uintptr_t end)
{
	unmap_user_region_in_directory(process_pgd(p), start, end);
}

/*
 * MADV_DONTNEED on a private file mapping: the private copies go and each
 * page maps the file again (Linux zaps; the next fault reads the file).
 * A page past the end of the file is left unmapped (SIGBUS on access).
 */
static void madvise_refile(process_t *p, struct mmap_region *vma,
			   uintptr_t start, uintptr_t end)
{
	address_space_root_t root = process_pgd(p);
	uint64_t flags = PAGE_USER;
	uintptr_t va;

	if (vma->prot & PROT_WRITE)
		flags |= PAGE_COW;
	if (vma->prot & PROT_EXEC)
		flags |= PAGE_EXEC;
	if (vma->prot == PROT_NONE)
		flags |= PAGE_PROTNONE;
	for (va = start; va < end; va += PAGE_SIZE_4KB)
	{
		uint64_t *pte = paging_get_pte(root, va);
		uintptr_t phys;
		uint64_t idx = vma->pgoff + (va - (uintptr_t)vma->addr) / PAGE_SIZE_4KB;

		if (!pte || !pte_user_page(*pte))
			continue;
		/* The new reference keeps the cache alive across the unmap. */
		if (filemap_get_page(vma->file_id, idx, &phys) != 0)
		{
			(void)unmap_page_in_directory(root, va);
			continue;
		}
		if (mm_pte_phys(*pte) == phys)
		{
			pmm_frame_put(phys);
			continue;
		}
		(void)unmap_page_in_directory(root, va);
		if (map_page_in_directory(root, va, phys, flags) != 0)
			pmm_frame_put(phys);
		mm_tlb_sync_page(root, va);
	}
}

/* Zero the resident pages of a shared mapping in place (MADV_REMOVE). */
static void madvise_zero_present(process_t *p, uintptr_t start, uintptr_t end)
{
	address_space_root_t root = process_pgd(p);
	uintptr_t va;

	for (va = start; va < end; va += PAGE_SIZE_4KB)
	{
		uint64_t *pte = paging_get_pte(root, va);

		if (pte && pte_user_page(*pte))
			memset(phys_to_virt(mm_pte_phys(*pte)), 0, PAGE_SIZE_4KB);
	}
}

/* Apply @advice to [start, end), all inside @vma. 0 or -errno. */
static int madvise_vma(process_t *p, struct mmap_region *vma, uintptr_t start,
		       uintptr_t end, int advice)
{
	int shared = (vma->flags & MAP_TYPE) != MAP_PRIVATE;

	switch (advice)
	{
	case MADV_NORMAL:
		return mm_vma_set_flags(start, end, 0, VMA_SEQ_READ | VMA_RAND_READ);
	case MADV_RANDOM:
		return mm_vma_set_flags(start, end, VMA_RAND_READ, VMA_SEQ_READ);
	case MADV_SEQUENTIAL:
		return mm_vma_set_flags(start, end, VMA_SEQ_READ, VMA_RAND_READ);
	case MADV_DONTFORK:
		return mm_vma_set_flags(start, end, VMA_DONTCOPY, 0);
	case MADV_DOFORK:
		return mm_vma_set_flags(start, end, 0, VMA_DONTCOPY);
	case MADV_DONTDUMP:
		return mm_vma_set_flags(start, end, VMA_DONTDUMP, 0);
	case MADV_DODUMP:
		return mm_vma_set_flags(start, end, 0, VMA_DONTDUMP);
	case MADV_WIPEONFORK:
	case MADV_KEEPONFORK:
		/* Linux: private anonymous memory only. */
		if (!vma_is_private_anon(vma))
			return -EINVAL;
		return advice == MADV_WIPEONFORK ?
			mm_vma_set_flags(start, end, VMA_WIPEONFORK, 0) :
			mm_vma_set_flags(start, end, 0, VMA_WIPEONFORK);
	case MADV_FREE:
		/* Linux madvise_free_single_vma(): anonymous only. */
		if (!(vma->flags & MAP_ANONYMOUS))
			return -EINVAL;
		/* Freeing now is a valid MADV_FREE outcome. */
		return madvise_vma(p, vma, start, end, MADV_DONTNEED);
	case MADV_DONTNEED:
		/*
		 * Private anonymous pages go and fault back as zeros. A
		 * private file page maps the file again. Shared pages keep
		 * their contents, which a Linux refault reads back as well.
		 */
		if (vma_is_private_anon(vma))
			madvise_zap(p, start, end);
		else if (!shared && vma->file_id)
			madvise_refile(p, vma, start, end);
		return 0;
	case MADV_REMOVE:
		/* Linux madvise_remove(): a writable shared mapping only. */
		if (!shared || (vma->vm_flags & VMA_NOMAYWRITE))
			return -EACCES;
		if (vma->file_id)
			return filemap_punch(vma->file_id,
					     vma->pgoff + (start - (uintptr_t)vma->addr) /
							  PAGE_SIZE_4KB,
					     (end - start) / PAGE_SIZE_4KB);
		madvise_zero_present(p, start, end);
		return 0;
	default:
		/*
		 * MADV_WILLNEED, MADV_COLD, MADV_PAGEOUT: hints about pages
		 * that are resident already or reclaimed by memory pressure.
		 */
		return 0;
	}
}

/*
 * A range mapped outside the VMA list (exec image, heap, stack). Only the
 * hints apply, and MADV_DONTNEED / MADV_FREE drop heap and stack pages,
 * which fault back as zeros.
 */
static int madvise_other(process_t *p, uintptr_t start, uintptr_t end,
			 int advice)
{
	uintptr_t heap_lo = (uintptr_t)process_heap_start(p);
	uintptr_t heap_hi = (uintptr_t)process_heap_end(p);
	uintptr_t stack_lo = (uintptr_t)process_stack_start(p);
	uintptr_t stack_hi = stack_lo + (uintptr_t)process_stack_size(p);
	int anon = (start >= heap_lo && end <= ((heap_hi + PAGE_SIZE_4KB - 1) &
						PAGE_FRAME_MASK)) ||
		   (start >= stack_lo && end <= stack_hi);

	switch (advice)
	{
	case MADV_NORMAL:
	case MADV_RANDOM:
	case MADV_SEQUENTIAL:
	case MADV_WILLNEED:
	case MADV_COLD:
	case MADV_PAGEOUT:
		return 0;
	case MADV_DONTNEED:
	case MADV_FREE:
		if (anon)
			madvise_zap(p, start, end);
		return 0;
	default:
		/* IR0 keeps no VMA here to carry the flag. */
		return -EINVAL;
	}
}

static void madvise_lower(uintptr_t *best, uintptr_t va, uintptr_t lo,
			  uintptr_t hi)
{
	if (hi > lo && lo > va && lo < *best)
		*best = lo;
}

/*
 * Start of the first mapping above the hole at @va, or @end: the walk
 * skips a hole in one step instead of page by page over a range that may
 * span the whole address space.
 */
static uintptr_t madvise_next_mapping(process_t *p, uintptr_t va,
				      uintptr_t end)
{
	struct mmap_region *r;
	uintptr_t best = end;
	unsigned int i;

	for (r = process_mmap_list(p); r; r = r->next)
		madvise_lower(&best, va, (uintptr_t)r->addr,
			      (uintptr_t)r->addr + r->length);
	if (p->mm)
	{
		for (i = 0; i < p->mm->image.nr_segs; i++)
			madvise_lower(&best, va,
				      (uintptr_t)p->mm->image.segs[i].start &
					      PAGE_FRAME_MASK,
				      (uintptr_t)p->mm->image.segs[i].end);
	}
	madvise_lower(&best, va, (uintptr_t)process_heap_start(p) & PAGE_FRAME_MASK,
		      (uintptr_t)process_heap_end(p));
	madvise_lower(&best, va, (uintptr_t)process_stack_start(p),
		      (uintptr_t)process_stack_start(p) +
			      (uintptr_t)process_stack_size(p));
	return best;
}

int mm_madvise(void *addr, size_t len, int advice)
{
	process_t *p = process_get_current();
	uintptr_t start = (uintptr_t)addr;
	uintptr_t end;
	uintptr_t va;
	int unmapped = 0;

	if (!p)
		return -ESRCH;
	/* Linux do_madvise(): advice, alignment, then the range. */
	if (!madvise_valid(advice))
		return -EINVAL;
	if (start & (PAGE_SIZE_4KB - 1))
		return -EINVAL;
	if (len > SIZE_MAX - (PAGE_SIZE_4KB - 1))
		return -EINVAL;
	len = (len + PAGE_SIZE_4KB - 1) & (size_t)PAGE_FRAME_MASK;
	end = start + len;
	if (end < start)
		return -EINVAL;
	if (end == start)
		return 0;
	if (!mm_user_range_mappable(start, len))
		return -ENOMEM;

	/* Mapped parts take the advice; a hole makes the result ENOMEM. */
	for (va = start; va < end;)
	{
		struct mmap_region *vma;
		uintptr_t next = mm_mapping_end(p, va, &vma);
		int ret;

		if (next == 0)
		{
			unmapped = 1;
			va = madvise_next_mapping(p, va, end);
			continue;
		}
		if (next > end)
			next = end;
		ret = vma ? madvise_vma(p, vma, va, next, advice) :
			    madvise_other(p, va, next, advice);
		if (ret != 0)
			return ret;
		va = next;
	}
	return unmapped ? -ENOMEM : 0;
}

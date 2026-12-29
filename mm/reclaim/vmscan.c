/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: vmscan.c
 * Description: Reclaim of the memory that programs have mapped: pages of files,
 *              that can be read again, and private ones, that go to swap.
 */

#include <ir0/clock.h>
#include <ir0/filemap.h>
#include <ir0/paging.h>
#include <ir0/mm_struct.h>
#include <ir0/pmm.h>
#include <ir0/reclaim.h>
#include <ir0/swap.h>
#include <ir0/tlb_sync.h>
#include <ir0/vma.h>
#include <ir0/vmstat.h>

#define SCAN_BATCH MM_RECLAIM_BATCH
/*
 * Turns over all of memory before a pass gives up. In the first ones a page
 * that was used since the last look stays, and has to be used again to stay the
 * next time; in the last none does.
 */
#define SCAN_TURNS 3U
#define SCAN_AGE_MS 10U
/*
 * The share of RAM in pages of files, as 1/n, under which the used ones stay in
 * the last turn too: they are the code that runs, and is read back at once.
 * Without it a system out of memory reads its programs for ever instead of
 * ending one (Linux sc->file_is_tiny, and MGLRU's min_ttl_ms).
 */
#define SCAN_FEW_FILES 16U

/* What a pass takes, besides pages of files. */
struct scan_control
{
	bool swap; /* there is room in swap */
	bool anon; /* and mmap_lock is held for writing, for private pages */
	bool old;  /* leave the private pages that were used */
	bool old_files; /* leave the pages of files that were used */
	bool sole; /* and those that others have mapped */
};

/*
 * Where the next pass goes on, as a clock hand: tasks up to scan_pid were seen
 * in this turn, and of the one after it, scan_at, the memory below scan_va.
 * Passes run one at a time (mm_reclaim_run()), which guards these and
 * mm->scan_turn.
 */
static pid_t scan_pid;
static pid_t scan_at;
static uintptr_t scan_va;
static unsigned int scan_turn = 1;

/*
 * Take the page of @pte, which is @pgoff of the object of @vma, out of its page
 * table, if the object keeps it: its frame, or 0. page_table_lock is held, so
 * no fault puts one there meanwhile.
 */
static uintptr_t unmap_object_page(struct mmap_region *vma, uint64_t *pte,
				   uint64_t pgoff, const struct scan_control *sc)
{
	uintptr_t phys;

	if (!pte || !mm_pte_present(*pte) || !pte_user_page(*pte))
		return 0;
	/* Written through this entry, or about to be: not clean. */
	if (pte_write(*pte) && !vma->vm_ops->to_swap)
		return 0;
	if ((vma->vm_ops->to_swap ? sc->old : sc->old_files) &&
	    ptep_test_and_clear_young(pte))
		return 0;
	phys = mm_pte_phys(*pte);
	/* The cache's reference, and that of the entry. */
	if (sc->sole && pmm_frame_refcount(phys) != 2)
		return 0;
	/* A private mapping may have its own copy there. */
	if (!vma->vm_ops->can_unmap(vma, pgoff, phys))
		return 0;
	*pte = 0;
	return phys;
}

/*
 * ir0_swap_out_range() for the pages of the object of @vma. One that other
 * page tables have too leaves this one, and is free when the last does.
 */
static uint64_t unmap_object_range(mm_struct_t *mm, struct mmap_region *vma,
				   uintptr_t start, uintptr_t end,
				   uint64_t target,
				   const struct scan_control *sc, uintptr_t *stop)
{
	uintptr_t frames[SCAN_BATCH];
	uintptr_t va = start;
	uint64_t done = 0;

	while (va < end && done < target)
	{
		uintptr_t next = paging_next_leaf_table(mm->page_directory, va);
		uint64_t pgoff;
		uintptr_t last = 0;
		unsigned int looked;
		unsigned int n = 0;
		unsigned int i;

		if (!next)
			break;
		if (next != va)
		{
			va = next;
			continue;
		}
		/* Its holder may want memory, and wait for this pass. */
		if (!mutex_trylock(&mm->page_table_lock))
		{
			va += SCAN_BATCH * PAGE_SIZE_4KB;
			continue;
		}
		pgoff = vma_pgoff(vma, va);
		for (looked = 0; looked < SCAN_BATCH && va < end;
		     looked++, va += PAGE_SIZE_4KB)
		{
			frames[n] = unmap_object_page(vma,
						      paging_get_pte(mm->page_directory, va),
						      pgoff + looked, sc);
			if (frames[n])
			{
				last = va;
				n++;
			}
		}
		if (n == 1)
			mm_tlb_sync_page(mm->page_directory, last);
		else if (n != 0)
			mm_tlb_sync_all(mm->page_directory);
		mutex_unlock(&mm->page_table_lock);
		if (n == 0)
			continue;
		for (i = 0; i < n; i++)
			pmm_frame_put(frames[i]);
		done += vma->vm_ops->reclaim(vma, pgoff, looked);
	}
	*stop = va;
	return done;
}

/* Free about @target pages of @vma from @start on, up to @end. */
static uint64_t scan_range(mm_struct_t *mm, struct mmap_region *vma,
			   uintptr_t start, uintptr_t end, uint64_t target,
			   const struct scan_control *sc, uintptr_t *stop)
{
	if (vma->vm_flags & VMA_LOCKED)
		return 0;
	if (vma_is_anonymous(vma))
		return sc->swap && sc->anon ? ir0_swap_out_range(mm, start, end, target,
						     sc->old, stop) : 0;
	if (vma->vm_ops->can_unmap && (sc->swap || !vma->vm_ops->to_swap))
		return unmap_object_range(mm, vma, start, end, target, sc, stop);
	return 0;
}

/*
 * The same over the memory of @mm from @from on. mmap_lock held, for writing to
 * take private pages.
 */
static uint64_t scan_mm(mm_struct_t *mm, uintptr_t from, uint64_t target,
			const struct scan_control *sc, uintptr_t *stop)
{
	struct mmap_region *vma;
	uint64_t done = 0;

	*stop = from;
	if (!mm->page_directory)
		return 0;
	for (vma = mm->mmap_list; vma && done < target; vma = vma->next)
	{
		uintptr_t start = (uintptr_t)vma->addr;

		if (vma_end(vma) <= from)
			continue;
		done += scan_range(mm, vma, start < from ? from : start,
				   vma_end(vma), target - done, sc, stop);
	}
	return done;
}

/*
 * scan_mm() with the lock of @mm, that this task itself may hold, or one that
 * waits for memory: as it can be had. In a program that faults all the time
 * that is for reading, which is enough for the pages of files and of memory
 * that is shared.
 */
static uint64_t scan_locked(mm_struct_t *mm, uintptr_t from, uint64_t target,
			    const struct scan_control *sc, uintptr_t *stop)
{
	struct scan_control files = *sc;
	uint64_t done;

	*stop = from;
	if (mmap_write_trylock(mm))
	{
		done = scan_mm(mm, from, target, sc, stop);
		mmap_write_unlock(mm);
		return done;
	}
	if (!mmap_read_trylock(mm))
		return 0;
	files.anon = false;
	done = scan_mm(mm, from, target, &files, stop);
	mmap_read_unlock(mm);
	return done;
}

static bool scan_swap_room(void)
{
	struct ir0_swap_stats st;

	ir0_swap_get_stats(&st);
	return st.freeswap_pages != 0;
}

static bool scan_few_files(void)
{
	return global_node_page_state(NR_FILE_PAGES) <
	       pmm_total_frames() / SCAN_FEW_FILES;
}

/*
 * One address space after the other, which many tasks may share, until @target
 * pages are free (Linux 2.4 swap_out(), and how MGLRU ages pages today).
 */
static int vmscan_scan(void *ctx, uint64_t target, uint64_t *reclaimed)
{
	struct scan_control sc = { .swap = scan_swap_room(), .anon = true, .old = true,
				   .old_files = true };
	unsigned int turns = 0;
	uint64_t done = 0;

	(void)ctx;
	if (target < SCAN_BATCH)
		target = SCAN_BATCH;
	while (done < target)
	{
		pid_t pid = scan_pid;
		mm_struct_t *mm = get_next_mm(&pid);
		uintptr_t stop = 0;

		if (!mm)
		{
			scan_pid = 0;
			scan_at = 0;
			scan_turn++;
			if (++turns == SCAN_TURNS)
				break;
			if (turns == SCAN_TURNS - 1)
			{
				sc.old = false;
				sc.old_files = scan_few_files();
				/* What was left before would be left again. */
				if (sc.old_files && !sc.swap)
					break;
			}
			/* All of them were in use: time to use them again. */
			if (done == 0)
				(void)clock_sleep(SCAN_AGE_MS);
			continue;
		}
		if (mm->scan_turn != scan_turn)
		{
			done += scan_locked(mm, pid == scan_at ? scan_va : 0,
					    target - done, &sc, &stop);
			if (done < target)
				mm->scan_turn = scan_turn;
		}
		mm_put(mm);
		scan_pid = done < target ? pid : pid - 1;
		scan_at = pid;
		scan_va = stop;
	}
	/* What nobody has mapped, wherever it is. */
	if (done == 0)
		done = filemap_reclaim_mapped(target,
					      global_node_page_state(NR_FILE_PAGES));
	*reclaimed = done;
	return 0;
}

static uint64_t vmscan_count(void *ctx)
{
	struct ir0_swap_stats st;

	(void)ctx;
	ir0_swap_get_stats(&st);
	return st.freeswap_pages + global_node_page_state(NR_FILE_PAGES);
}

static const struct ir0_reclaimer vmscan_reclaimer = {
	.name = "mapped memory",
	.count = vmscan_count,
	.scan = vmscan_scan,
	.gfp = __GFP_IO, /* it writes pages to the swap device */
};

void vmscan_init(void)
{
	(void)mm_reclaimer_register(&vmscan_reclaimer);
}

void mm_page_out_range(mm_struct_t *mm, struct mmap_region *vma,
		       uintptr_t start, uintptr_t end)
{
	const struct scan_control sc = { .swap = scan_swap_room(), .anon = true,
					 .sole = true };
	uintptr_t stop;

	(void)scan_range(mm, vma, start, end, UINT64_MAX, &sc, &stop);
}

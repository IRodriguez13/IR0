/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: swap_reclaim.c
 * Description: Anonymous swap-out/in, PTE lifecycle, and process-context reclaim.
 */

#include "swap_internal.h"
#include <ir0/clock_wait.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/ktm/klog.h>
#include <ir0/mm_alloc.h>
#include <ir0/page.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/swap.h>
#include <ir0/timekeeping.h>
#include <ir0/vma.h>
#include <ir0/mutex.h>
#include <string.h>
#include <ir0/tlb_sync.h>

/* swapoff(2) that waits this long says so once. */
#define SWAP_DRAIN_WARN_NS (10ULL * NSEC_PER_SEC)

/* Pages one swap request moves (Linux SWAP_CLUSTER_MAX, and readahead's window). */
#define SWAP_CLUSTER 32U
#define SWAP_READAHEAD 8U

#ifndef TEST_HOST

int ir0_swap_dup_pte(uint64_t pte)
{
	unsigned type;
	uint64_t offset;

	if (!mm_pte_is_swap(pte))
		return 0;
	mm_pte_swap_decode(pte, &type, &offset);
	return ir0_swap_slot_get(type, offset);
}

int ir0_swap_drop_pte(uint64_t pte)
{
	unsigned type;
	uint64_t offset;

	if (!mm_pte_is_swap(pte))
		return 0;
	mm_pte_swap_decode(pte, &type, &offset);
	return ir0_swap_slot_put(type, offset);
}

/*
 * The pages of a request go through here, so a run of slots is one
 * request whatever frames hold them. The first swapon allocates it and it
 * stays: reclaim cannot allocate, and a swap entry needs an area.
 */
static DEFINE_MUTEX(swap_cluster_lock);
static uint8_t *swap_cluster_buf;

int ir0_swap_cluster_init(void)
{
	int rc = 0;

	mutex_lock(&swap_cluster_lock);
	if (!swap_cluster_buf)
	{
		swap_cluster_buf = kmalloc_aligned((size_t)SWAP_CLUSTER * PAGE_SIZE_4KB,
						   PAGE_SIZE_4KB);
		if (!swap_cluster_buf)
			rc = -ENOMEM;
	}
	mutex_unlock(&swap_cluster_lock);
	return rc;
}

/* The entry of @va when its page may go to swap, else NULL. */
static uint64_t *swap_candidate(mm_struct_t *mm, uintptr_t va)
{
	uint64_t *pte = paging_get_pte(mm->page_directory, va);

	/* A PROT_NONE page would come back accessible: keep it resident. */
	if (!pte || !mm_pte_present(*pte) || !pte_user(*pte) || pte_protnone(*pte))
		return NULL;
	if (pmm_frame_refcount(mm_pte_phys(*pte)) != 1)
		return NULL;
	return pte;
}

/*
 * Write the private pages from @va on (up to @max, below @end) to a run
 * of slots in one request and free their frames. The mmap_lock of @mm is
 * held, as for all below. How many went (0: @va may not), or -errno;
 * *@advance says how many pages were looked at.
 */
static int swap_out_cluster(mm_struct_t *mm, uintptr_t va, uintptr_t end,
			    unsigned max, unsigned *advance)
{
	uint64_t *ptes[SWAP_CLUSTER];
	uint64_t saved[SWAP_CLUSTER];
	unsigned type;
	uint64_t offset;
	unsigned n = 0;
	unsigned i;
	int rc;

	if (max > SWAP_CLUSTER)
		max = SWAP_CLUSTER;
	while (n < max && va + (uintptr_t)n * PAGE_SIZE_4KB < end &&
	       (ptes[n] = swap_candidate(mm, va + (uintptr_t)n * PAGE_SIZE_4KB)) != NULL)
		n++;
	*advance = n ? n : 1;
	if (n == 0)
		return 0;
	rc = ir0_swap_slot_alloc(&type, &offset, n);
	if (rc < 0)
		return rc;
	n = (unsigned)rc;
	*advance = n;
	/*
	 * Unmap on every CPU, then copy and write (Linux try_to_unmap()
	 * before pageout()): a thread could otherwise still change a page
	 * after it was written.
	 */
	for (i = 0; i < n; i++)
	{
		saved[i] = *ptes[i];
		*ptes[i] = mm_make_swap_pte(type, offset + i);
	}
	if (n == 1)
		mm_tlb_sync_page(mm->page_directory, va);
	else
		mm_tlb_sync_all(mm->page_directory);
	mutex_lock(&swap_cluster_lock);
	for (i = 0; i < n; i++)
		memcpy(swap_cluster_buf + (size_t)i * PAGE_SIZE_4KB,
		       phys_to_virt(mm_pte_phys(saved[i])), PAGE_SIZE_4KB);
	rc = ir0_swap_write_pages(type, offset, n, swap_cluster_buf);
	mutex_unlock(&swap_cluster_lock);
	if (rc < 0)
	{
		for (i = 0; i < n; i++)
		{
			*ptes[i] = saved[i];
			(void)ir0_swap_slot_put(type, offset + i);
		}
		return rc;
	}
	for (i = 0; i < n; i++)
	{
		pmm_frame_put(mm_pte_phys(saved[i]));
		ir0_swap_count_page(0);
	}
	return (int)n;
}

int ir0_swap_in_page(mm_struct_t *mm, uintptr_t va, uintptr_t end, uint64_t map_flags)
{
	uint64_t *pte = paging_get_pte(mm->page_directory, va);
	uintptr_t frames[SWAP_READAHEAD];
	unsigned type;
	uint64_t offset;
	unsigned n = 1;
	unsigned i;
	int rc;

	if (!pte || !mm_pte_is_swap(*pte))
		return -ENOENT;
	mm_pte_swap_decode(*pte, &type, &offset);
	/* Readahead: the pages after it whose slots follow its own. */
	while (n < SWAP_READAHEAD && va + (uintptr_t)n * PAGE_SIZE_4KB < end)
	{
		uint64_t *next = paging_get_pte(mm->page_directory,
						va + (uintptr_t)n * PAGE_SIZE_4KB);
		unsigned t;
		uint64_t o;

		if (!next || !mm_pte_is_swap(*next))
			break;
		mm_pte_swap_decode(*next, &t, &o);
		if (t != type || o != offset + n)
			break;
		n++;
	}
	for (i = 0; i < n; i++)
	{
		frames[i] = mm_alloc_frame(GFP_NOWAIT);
		if (!frames[i])
			break;
	}
	if (i == 0)
		return -ENOMEM;
	n = i;
	if (n == 1)
		rc = ir0_swap_read_pages(type, offset, 1, phys_to_virt(frames[0]));
	else
	{
		mutex_lock(&swap_cluster_lock);
		rc = ir0_swap_read_pages(type, offset, n, swap_cluster_buf);
		for (i = 0; rc == 0 && i < n; i++)
			memcpy(phys_to_virt(frames[i]), swap_cluster_buf + (size_t)i * PAGE_SIZE_4KB,
			       PAGE_SIZE_4KB);
		mutex_unlock(&swap_cluster_lock);
	}
	/*
	 * Faults run under mmap_lock held for reading: another thread may have
	 * brought a page in during the read. Only an entry still the slot it
	 * was gets the frame.
	 */
	mutex_lock(&mm->page_table_lock);
	for (i = 0; i < n; i++)
	{
		uintptr_t at = va + (uintptr_t)i * PAGE_SIZE_4KB;
		const uint64_t *now = paging_get_pte(mm->page_directory, at);
		unsigned t;
		uint64_t o;
		int here = 0;

		if (now && mm_pte_is_swap(*now))
		{
			mm_pte_swap_decode(*now, &t, &o);
			here = t == type && o == offset + i;
		}
		if (rc == 0 && here)
			rc = map_page_in_directory(mm->page_directory, at, frames[i], map_flags);
		if (rc < 0 || !here)
		{
			pmm_free_frame(frames[i]);
			continue;
		}
		(void)ir0_swap_slot_put(type, offset + i);
		if (map_flags & PAGE_EXEC)
			paging_sync_icache_user(mm->page_directory, at, PAGE_SIZE_4KB);
		mm_tlb_sync_page(mm->page_directory, at);
		ir0_swap_count_page(1);
	}
	mutex_unlock(&mm->page_table_lock);
	/* What readahead could not bring stays in swap; the page asked for may not. */
	return mm_pte_is_swap(*pte) ? (rc < 0 ? rc : -EIO) : 0;
}

/*
 * Up to @target private pages of [start, end) to swap. Where the walk
 * stopped goes to *@stop when it is given.
 */
static uint64_t swap_out_walk(mm_struct_t *mm, uintptr_t start, uintptr_t end,
			      uint64_t target, uintptr_t *stop)
{
	uint64_t done = 0;
	uintptr_t va = start & PAGE_FRAME_MASK;

	while (va < end && done < target)
	{
		uintptr_t next = paging_next_leaf_table(mm->page_directory, va);
		int rc;

		if (!next)
			break;
		if (next != va)
		{
			va = next;
			continue;
		}
		unsigned advance;

		rc = swap_out_cluster(mm, va, end,
				      target - done < SWAP_CLUSTER ? (unsigned)(target - done) : SWAP_CLUSTER,
				      &advance);
		va += (uintptr_t)advance * PAGE_SIZE_4KB;
		if (rc > 0)
			done += (uint64_t)rc;
		else if (rc == -ENOSPC)
			break;
	}
	if (stop)
		*stop = va;
	return done;
}

uint64_t ir0_swap_out_range(mm_struct_t *mm, uintptr_t start, uintptr_t end,
			    uint64_t target)
{
	return swap_out_walk(mm, start, end, target, NULL);
}

/*
 * Up to @target pages of the private memory of @mm from @from on; where the
 * walk stopped goes to *@stop.
 */
static uint64_t swap_out_mm(mm_struct_t *mm, uintptr_t from, uint64_t target,
			    uintptr_t *stop)
{
	uint64_t done = 0;
	struct mmap_region *r;

	*stop = from;
	if (!mm->page_directory)
		return 0;
	for (r = mm->mmap_list; r && done < target; r = r->next)
	{
		uintptr_t start = (uintptr_t)r->addr;

		if (!vma_is_anonymous(r) || (r->vm_flags & VMA_LOCKED) || vma_end(r) <= from)
			continue;
		done += swap_out_walk(mm, start < from ? from : start, vma_end(r),
				      target - done, stop);
	}
	return done;
}

/* Bring the pages of [start, end) that area @type holds back; a signal ends it. */
static int swap_in_range(mm_struct_t *mm, uintptr_t start, uintptr_t end,
			 unsigned type, uint64_t map_flags)
{
	uintptr_t va;

	for (va = start & PAGE_FRAME_MASK; va < end; va += PAGE_SIZE_4KB)
	{
		uint64_t *pte = paging_get_pte(mm->page_directory, va);
		uint64_t offset;
		unsigned area;
		int rc;

		if (!pte || !mm_pte_is_swap(*pte))
			continue;
		mm_pte_swap_decode(*pte, &area, &offset);
		if (area != type)
			continue;
		if (signal_pending(process_get_current()))
			return -ERESTARTSYS;
		rc = ir0_swap_in_page(mm, va, end, map_flags);
		if (rc != 0)
			return rc;
	}
	return 0;
}

static int swap_in_mm(mm_struct_t *mm, unsigned type)
{
	struct mmap_region *r;
	int rc = 0;

	if (!mm->page_directory)
		return 0;
	for (r = mm->mmap_list; r && rc == 0; r = r->next)
	{
		if (vma_is_anonymous(r))
			rc = swap_in_range(mm, (uintptr_t)r->addr,
					   vma_end(r), type,
					   prot_leaf_flags(r->prot));
	}
	return rc;
}

/* The address space of the task with the lowest pid above *@pid, or NULL. */
static mm_struct_t *swap_next_mm(pid_t *pid)
{
	mm_struct_t *mm;
	process_t *p;

	while ((p = find_get_next_task(*pid)) != NULL)
	{
		*pid = p->task.pid;
		mm = get_task_mm(p);
		put_task_struct(p);
		if (mm)
			return mm;
	}
	return NULL;
}

/*
 * Where the last pass stopped, the task and the address (Linux 2.4
 * swap_out()'s mm and swap_address): the next one goes on from there, so
 * passes under pressure do not walk the pages behind it again.
 */
static pid_t swap_scan_pid;
static uintptr_t swap_scan_va;

/* Reclaim passes are serialised (mm_reclaim_run): the cursor needs no lock. */
int ir0_swap_try_reclaim(uint64_t target, uint64_t *reclaimed)
{
	mm_struct_t *mm;
	pid_t first = swap_scan_pid;
	pid_t pid = first > 0 ? first - 1 : 0;
	uintptr_t from = swap_scan_va;
	uintptr_t stop;
	int wrapped = 0;

	if (!reclaimed)
		return -EINVAL;
	*reclaimed = 0;
	if (ir0_swap_area_count() == 0)
		return -ENOSPC;
	while (*reclaimed < target)
	{
		mm = swap_next_mm(&pid);
		if (!mm)
		{
			/* Past the last task: once round from the first. */
			if (wrapped)
				break;
			wrapped = 1;
			pid = 0;
			from = 0;
			continue;
		}
		if (wrapped && pid > first)
		{
			mm_put(mm);
			break;
		}
		if (pid != swap_scan_pid)
			from = 0;
		stop = 0;
		/* Reclaim may run in a task that holds its own already. */
		if (mmap_write_trylock(mm))
		{
			*reclaimed += swap_out_mm(mm, from, target - *reclaimed, &stop);
			mmap_write_unlock(mm);
		}
		mm_put(mm);
		swap_scan_pid = pid;
		swap_scan_va = *reclaimed < target ? UINTPTR_MAX : stop;
		from = 0;
	}
	return *reclaimed > 0 ? 0 : -ENOSPC;
}

/* Bring back what area @type holds of every task there is now. */
static int swap_drain_pass(unsigned type)
{
	mm_struct_t *mm;
	pid_t pid = 0;
	int rc = 0;

	while (rc == 0 && ir0_swap_slot_busy(type) &&
	       (mm = swap_next_mm(&pid)) != NULL)
	{
		mmap_write_lock(mm);
		rc = swap_in_mm(mm, type);
		mmap_write_unlock(mm);
		mm_put(mm);
	}
	return rc;
}

/*
 * Linux try_to_unuse(): the memory of a task that was killed is of no task any
 * more while its last user gives it back, with its slots, at its own pace. So
 * a pass can leave some, and there is no limit to how many passes: a slot that
 * nobody gives back is a leak, that shows in the log and in /proc/swaps.
 */
int ir0_swap_drain_area(unsigned type)
{
	uint64_t warn_at = ktime_get_ns() + SWAP_DRAIN_WARN_NS;
	int rc;

	for (;;)
	{
		rc = swap_drain_pass(type);
		if (rc != 0 || !ir0_swap_slot_busy(type))
			return rc;
		if (ir0_clock_wait_block_until(ktime_get_ns() + NSEC_PER_MSEC) != 0)
			return -ERESTARTSYS;
		if (warn_at && ktime_get_ns() >= warn_at)
		{
			klog_warn_fmt("SWAP", "swapoff: area %u still has slots of no task", type);
			warn_at = 0;
		}
	}
}

#else /* TEST_HOST */

int ir0_swap_cluster_init(void)
{
	return 0;
}

int ir0_swap_dup_pte(uint64_t pte)
{
	(void)pte;
	return 0;
}

int ir0_swap_drop_pte(uint64_t pte)
{
	(void)pte;
	return 0;
}

int ir0_swap_in_page(mm_struct_t *mm, uintptr_t va, uintptr_t end, uint64_t map_flags)
{
	(void)mm;
	(void)va;
	(void)end;
	(void)map_flags;
	return -ENOSYS;
}

int ir0_swap_try_reclaim(uint64_t target, uint64_t *reclaimed)
{
	(void)target;
	if (reclaimed)
		*reclaimed = 0;
	return -ENOSPC;
}

int ir0_swap_drain_area(unsigned type)
{
	return ir0_swap_slot_busy(type) ? -EBUSY : 0;
}

#endif /* TEST_HOST */

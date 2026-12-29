/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: pages.c
 * Description: The pages of a file that is nowhere but in memory, or in swap.
 */

#include <ir0/clock.h>
#include <ir0/errno.h>
#include <ir0/page.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/reclaim.h>
#include <ir0/shmem_pages.h>
#include <ir0/signals.h>
#include <ir0/spinlock.h>
#include <ir0/swap.h>
#include <ir0/vma.h>
#include <ir0/vmstat.h>
#include <string.h>

#define PAGE_SZ PAGE_SIZE_4KB
/*
 * A value of the tree: a frame, whose low bits say that it was used since
 * reclaim looked last, or a slot of swap (Linux xa_mk_value()).
 */
#define VAL_SWAP 1u
#define VAL_USED 2u
#define VAL_FLAGS ((uintptr_t)(PAGE_SZ - 1))
#define SWAP_TYPE_SHIFT 1
#define SWAP_OFFSET_SHIFT 4 /* IR0_SWAP_MAX_AREAS is 8 */

static ir0_spinlock_t list_lock = IR0_SPINLOCK_INIT(IR0_LOCK_RECLAIM);
/* A ring: the next one to look at. */
static struct shmem_pages *list_head;
static uint64_t list_count;

static uintptr_t swap_value(unsigned int type, uint64_t offset)
{
	return (uintptr_t)offset << SWAP_OFFSET_SHIFT |
	       (uintptr_t)type << SWAP_TYPE_SHIFT | VAL_SWAP;
}

static unsigned int swap_value_type(uintptr_t val)
{
	return (unsigned int)(val >> SWAP_TYPE_SHIFT) % IR0_SWAP_MAX_AREAS;
}

static uint64_t swap_value_offset(uintptr_t val)
{
	return val >> SWAP_OFFSET_SHIFT;
}

/* @sp has its first page. */
static void list_add(struct shmem_pages *sp)
{
	unsigned long flags = ir0_spin_lock_irqsave(&list_lock);

	if (!list_head)
	{
		sp->next = sp;
		sp->prev = sp;
		list_head = sp;
	}
	else
	{
		sp->next = list_head;
		sp->prev = list_head->prev;
		sp->prev->next = sp;
		list_head->prev = sp;
	}
	list_count++;
	ir0_spin_unlock_irqrestore(&list_lock, flags);
}

/* @sp goes, once reclaim is not at it. */
static void list_del(struct shmem_pages *sp)
{
	unsigned long flags;
	bool busy;

	if (!sp->next)
		return;
	for (;;)
	{
		flags = ir0_spin_lock_irqsave(&list_lock);
		busy = sp->busy;
		if (!busy)
		{
			sp->prev->next = sp->next;
			sp->next->prev = sp->prev;
			if (list_head == sp)
				list_head = sp->next != sp ? sp->next : NULL;
			list_count--;
		}
		ir0_spin_unlock_irqrestore(&list_lock, flags);
		if (!busy)
			return;
		(void)clock_sleep(1);
	}
}

/* The next file, busy, or NULL: there is none, or another one has it. */
static struct shmem_pages *list_take(void)
{
	unsigned long flags = ir0_spin_lock_irqsave(&list_lock);
	struct shmem_pages *sp = list_head;

	if (sp)
	{
		list_head = sp->next;
		if (sp->busy)
			sp = NULL;
		else
			sp->busy = true;
	}
	ir0_spin_unlock_irqrestore(&list_lock, flags);
	return sp;
}

static void list_put(struct shmem_pages *sp)
{
	unsigned long flags = ir0_spin_lock_irqsave(&list_lock);

	sp->busy = false;
	ir0_spin_unlock_irqrestore(&list_lock, flags);
}

void shmem_pages_init(struct shmem_pages *sp, struct shmem_limit *limit)
{
	memset(sp, 0, sizeof(*sp));
	mutex_init(&sp->lock);
	sp->limit = limit;
}

static uint64_t shmem_pages_end(const struct shmem_pages *sp)
{
	return sp->size / PAGE_SZ + (sp->size % PAGE_SZ != 0);
}

/* Page @index is a hole again; its value was @val. */
static void drop_page(struct shmem_pages *sp, uint64_t index, uintptr_t val)
{
	(void)page_tree_store(&sp->tree, index, 0);
	if (val & VAL_SWAP)
	{
		(void)ir0_swap_slot_put(swap_value_type(val), swap_value_offset(val));
		sp->swapped--;
	}
	else
	{
		pmm_free_frame(val & ~VAL_FLAGS);
		shmem_account_page(-1);
		sp->resident--;
	}
	if (sp->limit)
		atomic64_sub(1, &sp->limit->used);
}

/* Drop the pages from @index on. */
static void drop_from(struct shmem_pages *sp, uint64_t index)
{
	uintptr_t val;

	for (; (val = page_tree_next(&sp->tree, &index)) != 0; index++)
		drop_page(sp, index, val);
}

/* Page @index comes back to @phys from the slot that @val names. */
static int swap_in(struct shmem_pages *sp, uint64_t index, uintptr_t val,
		   uintptr_t phys)
{
	if (ir0_swap_read_pages(swap_value_type(val), swap_value_offset(val), 1,
				phys_to_virt(phys)) != 0)
		return -EIO;
	(void)page_tree_store(&sp->tree, index, phys | VAL_USED);
	(void)ir0_swap_slot_put(swap_value_type(val), swap_value_offset(val));
	ir0_swap_count_page(1);
	sp->swapped--;
	sp->resident++;
	shmem_account_page(1);
	return 0;
}

/* The hole at @index gets @phys, all zeros. */
static int add_page(struct shmem_pages *sp, uint64_t index, uintptr_t phys)
{
	int ret = 0;

	if (sp->limit &&
	    (uint64_t)atomic64_fetch_add(1, &sp->limit->used) >= sp->limit->max)
		ret = -ENOSPC;
	if (ret == 0)
	{
		paging_zero_phys_page(phys);
		ret = page_tree_store(&sp->tree, index, phys | VAL_USED);
	}
	if (ret != 0)
	{
		if (sp->limit)
			atomic64_sub(1, &sp->limit->used);
		return ret;
	}
	sp->resident++;
	shmem_account_page(1);
	if (!sp->next)
		list_add(sp);
	return 0;
}

void shmem_pages_destroy(struct shmem_pages *sp)
{
	list_del(sp);
	drop_from(sp, 0);
	page_tree_destroy(&sp->tree);
}

int shmem_pages_lookup(struct shmem_pages *sp, uint64_t index, unsigned int how,
		       gfp_t gfp, uintptr_t *phys)
{
	uintptr_t frame = 0;
	uintptr_t val;
	int ret;

	*phys = 0;
	for (;;)
	{
		val = page_tree_load(&sp->tree, index);
		ret = (how & SHMEM_INSIDE) && index >= shmem_pages_end(sp) ? -EFAULT : 0;
		if (ret != 0 || (val && !(val & VAL_SWAP)) ||
		    (!val && !(how & SHMEM_MAKE)))
			break;
		if (frame)
		{
			ret = val ? swap_in(sp, index, val, frame)
				  : add_page(sp, index, frame);
			if (ret == 0)
			{
				*phys = frame;
				return 0;
			}
			break;
		}
		/* The pages that make room for it may be those of @sp. */
		mutex_unlock(&sp->lock);
		frame = mm_alloc_frame(gfp);
		mutex_lock(&sp->lock);
		if (!frame)
			return -ENOMEM;
	}
	if (frame)
		pmm_free_frame(frame);
	if (ret != 0 || !val)
		return ret;
	if (!(val & VAL_USED))
		(void)page_tree_store(&sp->tree, index, val | VAL_USED);
	*phys = val & ~VAL_FLAGS;
	return 0;
}

int shmem_pages_get(struct shmem_pages *sp, uint64_t index, unsigned int how,
		    gfp_t gfp, uintptr_t *phys)
{
	int ret;

	mutex_lock(&sp->lock);
	ret = shmem_pages_lookup(sp, index, how, gfp, phys);
	if (*phys)
		pmm_frame_get(*phys);
	mutex_unlock(&sp->lock);
	return ret;
}

int shmem_pages_fault(struct shmem_pages *sp, uint64_t pgoff, unsigned int flags,
		      uintptr_t *phys)
{
	const bool cached = flags & VMA_FAULT_CACHED;
	int ret;

	mutex_lock(&sp->lock);
	/* Who asks for what is at hand does not wait for the disk. */
	if (cached && (page_tree_load(&sp->tree, pgoff) & VAL_SWAP))
		ret = -EAGAIN;
	else
		ret = shmem_pages_lookup(sp, pgoff, SHMEM_INSIDE | (cached ? 0 : SHMEM_MAKE),
					 GFP_KERNEL, phys);
	if (ret == 0 && !*phys)
		ret = -EAGAIN;
	if (ret == 0)
		pmm_frame_get(*phys);
	mutex_unlock(&sp->lock);
	return ret;
}

int shmem_pages_resize(struct shmem_pages *sp, uint64_t size)
{
	int ret = 0;

	if (size < sp->size)
	{
		if (size % PAGE_SZ)
			ret = shmem_pages_zero(sp, size,
					       size - size % PAGE_SZ + PAGE_SZ);
		if (ret != 0)
			return ret;
		sp->size = size;
		drop_from(sp, shmem_pages_end(sp));
	}
	sp->size = size;
	return 0;
}

int shmem_pages_zero(struct shmem_pages *sp, uint64_t from, uint64_t to)
{
	uint64_t index = from / PAGE_SZ;
	uintptr_t val;

	for (; (val = page_tree_next(&sp->tree, &index)) != 0 &&
	       index * PAGE_SZ < to; index++)
	{
		uint64_t base = index * PAGE_SZ;
		size_t start = base < from ? (size_t)(from - base) : 0;
		size_t end = to - base < PAGE_SZ ? (size_t)(to - base) : PAGE_SZ;
		uintptr_t phys;
		int ret;

		/* No mapping has a page that is in swap. */
		if ((val & VAL_SWAP) && start == 0 && end == PAGE_SZ)
		{
			drop_page(sp, index, val);
			continue;
		}
		ret = shmem_pages_lookup(sp, index, 0, GFP_NOFS, &phys);
		if (ret != 0)
			return ret;
		memset((char *)phys_to_virt(phys) + start, 0, end - start);
	}
	return 0;
}

int shmem_pages_populate(struct shmem_pages *sp, uint64_t from, uint64_t to,
			 gfp_t gfp)
{
	uintptr_t phys;
	uint64_t index;
	int ret = 0;

	for (index = from / PAGE_SZ; ret == 0 && index * PAGE_SZ < to; index++)
		ret = shmem_pages_lookup(sp, index, SHMEM_MAKE, gfp, &phys);
	return ret;
}

/*
 * Write the pages from @index on that nobody else has, @max at most, to slots
 * that follow each other: how many went; *@looked says how many it is done
 * with. With @old, those used since the last look stay. sp->lock held, and no
 * mapping gets a page without it.
 */
static unsigned int swap_out(struct shmem_pages *sp, uint64_t index,
			     unsigned int max, bool old, unsigned int *looked)
{
	uintptr_t frames[MM_RECLAIM_BATCH];
	unsigned int type;
	uint64_t offset;
	unsigned int n = 0;
	unsigned int i;
	int ret;

	*looked = 1;
	while (n < max && n < MM_RECLAIM_BATCH)
	{
		uintptr_t val = page_tree_load(&sp->tree, index + n);

		if (!val || (val & VAL_SWAP) ||
		    pmm_frame_refcount(val & ~VAL_FLAGS) != 1)
			break;
		if (old && (val & VAL_USED))
		{
			(void)page_tree_store(&sp->tree, index + n, val & ~(uintptr_t)VAL_USED);
			break;
		}
		frames[n++] = val & ~VAL_FLAGS;
	}
	if (n == 0)
		return 0;
	ret = ir0_swap_out_frames(frames, n, &type, &offset);
	if (ret <= 0)
		return 0;
	n = (unsigned int)ret;
	for (i = 0; i < n; i++)
	{
		(void)page_tree_store(&sp->tree, index + i, swap_value(type, offset + i));
		pmm_free_frame(frames[i]);
	}
	sp->resident -= n;
	sp->swapped += n;
	shmem_account_page(-(int64_t)n);
	*looked = n;
	return n;
}

bool shmem_pages_can_unmap(struct shmem_pages *sp, uint64_t pgoff, uintptr_t phys)
{
	bool ours;

	/* The task that wants memory may have it. */
	if (sp->locked || !mutex_trylock(&sp->lock))
		return false;
	ours = (page_tree_load(&sp->tree, pgoff) & ~(uintptr_t)VAL_USED) == phys;
	mutex_unlock(&sp->lock);
	return ours;
}

unsigned int shmem_pages_reclaim(struct shmem_pages *sp, uint64_t pgoff,
				 unsigned int npages)
{
	unsigned int done = 0;
	unsigned int looked;

	if (!mutex_trylock(&sp->lock))
		return 0;
	for (; npages; npages -= looked, pgoff += looked)
		done += swap_out(sp, pgoff, npages, false, &looked);
	mutex_unlock(&sp->lock);
	return done;
}

/* Up to @target pages of @sp, from where the last look stopped. */
static uint64_t scan_one(struct shmem_pages *sp, uint64_t target)
{
	uint64_t index = sp->scan_at;
	uint64_t done = 0;
	unsigned int looked;

	if (sp->locked || !mutex_trylock(&sp->lock))
		return 0;
	while (done < target && page_tree_next(&sp->tree, &index) != 0)
	{
		done += swap_out(sp, index, MM_RECLAIM_BATCH, true, &looked);
		index += looked;
	}
	sp->scan_at = done < target ? 0 : index;
	mutex_unlock(&sp->lock);
	return done;
}

/*
 * One turn over the files: a page used since the last one stays, and what is
 * mapped is for mm/reclaim/vmscan.c. When all of them were used, one turn more:
 * who writes a file larger than memory uses each page once.
 */
static int shmem_scan(void *ctx, uint64_t target, uint64_t *reclaimed)
{
	const uint64_t files = READ_ONCE(list_count);
	uint64_t looked;
	uint64_t done = 0;

	(void)ctx;
	for (looked = 0; looked < files || (done == 0 && looked < 2 * files); looked++)
	{
		struct shmem_pages *sp = list_take();

		if (!sp)
			continue;
		done += scan_one(sp, target - done);
		list_put(sp);
		if (done >= target)
			break;
	}
	*reclaimed = done;
	return 0;
}

static uint64_t shmem_reclaimable(void *ctx)
{
	struct ir0_swap_stats st;
	uint64_t pages = global_node_page_state(NR_SHMEM);

	(void)ctx;
	ir0_swap_get_stats(&st);
	return pages < st.freeswap_pages ? pages : st.freeswap_pages;
}

static const struct ir0_reclaimer shmem_reclaimer = {
	.name = "shared memory",
	.count = shmem_reclaimable,
	.scan = shmem_scan,
	.gfp = __GFP_IO, /* it writes pages to the swap device */
};

void shmem_pages_reclaim_init(void)
{
	(void)mm_reclaimer_register(&shmem_reclaimer);
}

static int unuse_one(struct shmem_pages *sp, unsigned int type)
{
	uint64_t index = 0;
	uintptr_t phys;
	uintptr_t val;
	int ret = 0;

	mutex_lock(&sp->lock);
	for (; ret == 0 && sp->swapped &&
	       (val = page_tree_next(&sp->tree, &index)) != 0; index++)
	{
		if (!(val & VAL_SWAP) || swap_value_type(val) != type)
			continue;
		ret = signal_pending(process_get_current()) ? -ERESTARTSYS :
			      shmem_pages_lookup(sp, index, 0, GFP_KERNEL, &phys);
	}
	mutex_unlock(&sp->lock);
	return ret;
}

int shmem_pages_unuse(unsigned int type)
{
	uint64_t left = READ_ONCE(list_count);
	int ret = 0;

	for (; left && ret == 0; left--)
	{
		struct shmem_pages *sp = list_take();

		if (!sp)
			continue;
		ret = unuse_one(sp, type);
		list_put(sp);
	}
	return ret;
}

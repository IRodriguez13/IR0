/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: pmm.c
 * Description: Physical Memory Manager implementation
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/pmm.h>
#include <ir0/boot_memory.h>
#include <ir0/kasan.h>
#include <ir0/kmem.h>
#include <ir0/page.h>
#include <ir0/process.h>
#include <ir0/oops.h>
#include <ir0/spinlock.h>
#include <string.h>

/* INTERNAL STATE                                                            */

struct pmm_bank
{
	uintptr_t base;
	size_t frames;
	size_t first_frame;
};

static struct
{
	uintptr_t mem_start;      /* Lowest managed physical address */
	uintptr_t mem_end;        /* Exclusive high envelope of managed RAM */
	size_t total_frames;      /* Total number of 4KB frames */
	uint8_t *bitmap;          /* Bitmap: 1 bit per frame (1=used, 0=free) */
	size_t used_frames;       /* Number of allocated frames */
	int initialized;          /* Initialization flag */
	struct pmm_bank banks[PMM_MAX_MEMORY_BANKS];
	size_t bank_count;
} pmm = {0};

/*
 * Buddy allocator (Linux mm/page_alloc.c): free memory is blocks of 2^order
 * frames, each aligned to its size in physical frame numbers, on one list
 * per order. A block's frames are linked by index; pmm_block_order holds a
 * free block's order at its first frame, PMM_NOT_FREE elsewhere. A block
 * and its buddy merge when both are free, inside one bank.
 */
#define PMM_MAX_ORDER 18U		/* 1 GiB blocks */
#define PMM_NIL UINT32_MAX
#define PMM_NOT_FREE 0xFFU
static uint32_t pmm_free_head[PMM_MAX_ORDER + 1];
static uint32_t *pmm_free_next;
static uint32_t *pmm_free_prev;
static uint8_t *pmm_block_order;
static uint8_t *pmm_owner_class_tab;
static int32_t *pmm_frame_owner_pid;
static uint32_t *pmm_frame_refs;
static uint64_t pmm_diag_double_free;
static uint32_t pmm_diag_events;

/* Guards the frame bitmap, reference counts and statistics. */
static ir0_spinlock_t pmm_lock = IR0_SPINLOCK_INIT(IR0_LOCK_PMM);

/* Owner pids pmm_owner_audit() copies per pmm_lock section. */
#define PMM_AUDIT_BATCH 32

static void pmm_panic_mem(const char *msg)
{
	panicex(msg, PANIC_MEM, __FILE__, __LINE__, __func__);
}

static int pmm_frame_index(uintptr_t phys_addr, size_t *out_index)
{
	size_t bank_index;

	if (!pmm.initialized)
		return -1;
	phys_addr &= ~(PMM_FRAME_SIZE - 1);
	for (bank_index = 0; bank_index < pmm.bank_count; bank_index++)
	{
		uintptr_t bank_base = pmm.banks[bank_index].base;
		uintptr_t bank_end = bank_base +
			(uintptr_t)(pmm.banks[bank_index].frames * PMM_FRAME_SIZE);

		if (phys_addr >= bank_base && phys_addr < bank_end)
		{
			*out_index = pmm.banks[bank_index].first_frame +
				(phys_addr - bank_base) / PMM_FRAME_SIZE;
			return 0;
		}
	}
	return -1;
}

static uintptr_t pmm_frame_phys_locked(size_t frame_index)
{
	size_t bank_index;

	for (bank_index = 0; bank_index < pmm.bank_count; bank_index++)
	{
		size_t first = pmm.banks[bank_index].first_frame;
		size_t frames = pmm.banks[bank_index].frames;

		if (frame_index >= first && frame_index - first < frames)
			return pmm.banks[bank_index].base +
				(uintptr_t)((frame_index - first) * PMM_FRAME_SIZE);
	}
	return 0;
}

/* BITMAP OPERATIONS (caller must hold pmm_lock)                            */

static inline void bitmap_set(size_t frame_index)
{
	pmm.bitmap[frame_index / 8] |= (1 << (frame_index % 8));
}

static inline void bitmap_clear(size_t frame_index)
{
	pmm.bitmap[frame_index / 8] &= ~(1 << (frame_index % 8));
}

static inline int bitmap_test(size_t frame_index)
{
	return (pmm.bitmap[frame_index / 8] & (1 << (frame_index % 8))) != 0;
}

static void pmm_owner_clear_locked(size_t frame_index)
{
	if (pmm_owner_class_tab)
		pmm_owner_class_tab[frame_index] = PMM_OWNER_NONE;
	if (pmm_frame_owner_pid)
		pmm_frame_owner_pid[frame_index] = -1;
}

static void pmm_owner_on_alloc_locked(size_t frame_index)
{
	pmm_owner_class_t cls = PMM_OWNER_KERNEL;
	int32_t pid = -1;

	if (process_get_current() && process_get_current()->mode == USER_MODE)
	{
		pid_t owner_pid = process_get_pid();

		if (owner_pid > 0)
		{
			cls = PMM_OWNER_USER;
			pid = (int32_t)owner_pid;
		}
	}

	if (pmm_owner_class_tab)
		pmm_owner_class_tab[frame_index] = (uint8_t)cls;
	if (pmm_frame_owner_pid)
		pmm_frame_owner_pid[frame_index] = pid;
}

static void pmm_owner_on_get_locked(size_t frame_index)
{
	uint32_t refs;

	if (!pmm_owner_class_tab || !pmm_frame_refs)
		return;

	refs = pmm_frame_refs[frame_index];
	if (refs >= 2 &&
	    pmm_owner_class_tab[frame_index] == PMM_OWNER_USER)
	{
		pmm_owner_class_tab[frame_index] = PMM_OWNER_SHARED;
		if (pmm_frame_owner_pid)
			pmm_frame_owner_pid[frame_index] = -1;
	}
}

static void pmm_owner_set_locked(size_t frame_index, pmm_owner_class_t cls,
                                 int32_t pid)
{
	uint32_t refs = 0;

	if (!pmm_owner_class_tab)
		return;

	if (pmm_frame_refs)
		refs = pmm_frame_refs[frame_index];

	if (refs >= 2 && cls == PMM_OWNER_USER)
		cls = PMM_OWNER_SHARED;

	if (cls == PMM_OWNER_SHARED || refs >= 2)
	{
		pmm_owner_class_tab[frame_index] = PMM_OWNER_SHARED;
		if (pmm_frame_owner_pid)
			pmm_frame_owner_pid[frame_index] = -1;
		return;
	}

	pmm_owner_class_tab[frame_index] = (uint8_t)cls;
	if (pmm_frame_owner_pid)
	{
		if (cls == PMM_OWNER_USER && pid > 0)
			pmm_frame_owner_pid[frame_index] = pid;
		else
			pmm_frame_owner_pid[frame_index] = -1;
	}
}

/* The bank of frame @frame_index; pmm_lock held or not yet published. */
static const struct pmm_bank *pmm_bank_of(size_t frame_index)
{
	size_t i;

	for (i = 0; i < pmm.bank_count; i++)
	{
		if (frame_index >= pmm.banks[i].first_frame &&
		    frame_index - pmm.banks[i].first_frame < pmm.banks[i].frames)
			return &pmm.banks[i];
	}
	return NULL;
}

static void pmm_list_add(unsigned order, size_t idx)
{
	uint32_t head = pmm_free_head[order];

	pmm_block_order[idx] = (uint8_t)order;
	pmm_free_prev[idx] = PMM_NIL;
	pmm_free_next[idx] = head;
	if (head != PMM_NIL)
		pmm_free_prev[head] = (uint32_t)idx;
	pmm_free_head[order] = (uint32_t)idx;
}

static void pmm_list_del(unsigned order, size_t idx)
{
	uint32_t next = pmm_free_next[idx];
	uint32_t prev = pmm_free_prev[idx];

	if (prev != PMM_NIL)
		pmm_free_next[prev] = next;
	else
		pmm_free_head[order] = next;
	if (next != PMM_NIL)
		pmm_free_prev[next] = prev;
	pmm_block_order[idx] = PMM_NOT_FREE;
}

/* The buddy of the block of @order at @idx, or PMM_NIL outside its bank. */
static size_t pmm_buddy(size_t idx, unsigned order)
{
	const struct pmm_bank *bank = pmm_bank_of(idx);
	uintptr_t pfn;
	uintptr_t base_pfn;
	uintptr_t buddy;

	if (!bank)
		return PMM_NIL;
	base_pfn = bank->base / PMM_FRAME_SIZE;
	pfn = base_pfn + (idx - bank->first_frame);
	buddy = pfn ^ ((uintptr_t)1 << order);
	if (buddy < base_pfn || buddy - base_pfn + ((size_t)1 << order) > bank->frames)
		return PMM_NIL;
	return bank->first_frame + (buddy - base_pfn);
}

/* Give the block of @order at @idx back, merged with its free buddies. */
static void pmm_free_block_locked(size_t idx, unsigned order)
{
	while (order < PMM_MAX_ORDER)
	{
		size_t buddy = pmm_buddy(idx, order);

		if (buddy == PMM_NIL || pmm_block_order[buddy] != order)
			break;
		pmm_list_del(order, buddy);
		if (buddy < idx)
			idx = buddy;
		order++;
	}
	pmm_list_add(order, idx);
}

/* Free the frames [@first, @first + @count) of one bank as aligned blocks. */
static void pmm_free_run_locked(size_t first, size_t count)
{
	const struct pmm_bank *bank = pmm_bank_of(first);
	uintptr_t pfn;
	unsigned order;

	if (!bank)
		return;
	pfn = bank->base / PMM_FRAME_SIZE + (first - bank->first_frame);
	while (count)
	{
		order = 0;
		while (order < PMM_MAX_ORDER && !(pfn & ((uintptr_t)1 << order)) &&
		       ((size_t)2 << order) <= count)
			order++;
		pmm_free_block_locked(first, order);
		first += (size_t)1 << order;
		pfn += (uintptr_t)1 << order;
		count -= (size_t)1 << order;
	}
}

/*
 * The frame metadata: refcounts, buddy links, owners, the used bitmap. It
 * scales with RAM, so it comes from RAM (Linux's memmap from memblock): the
 * end of the largest bank, reached through the direct map, which that bank
 * then no longer offers. Host tests have no direct map: their heap.
 */
static uint8_t *pmm_meta_alloc(struct pmm_bank *banks, size_t count, size_t bytes)
{
#ifdef TEST_HOST
	(void)banks;
	(void)count;
	return kcalloc(1, bytes);
#else
	size_t frames = (bytes + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
	struct pmm_bank *best = NULL;
	uint8_t *meta;
	size_t i;

	for (i = 0; i < count; i++)
	{
		if (banks[i].frames > frames &&
		    (!best || banks[i].frames > best->frames))
			best = &banks[i];
	}
	if (!best)
		return NULL;
	best->frames -= frames;
	meta = phys_to_virt(best->base + best->frames * PMM_FRAME_SIZE);
	memset(meta, 0, frames * PMM_FRAME_SIZE);
	return meta;
#endif
}

int pmm_init_ranges(const struct ir0_phys_range *ranges, size_t count)
{
	struct ir0_phys_range normalized[PMM_MAX_MEMORY_BANKS];
	struct pmm_bank banks[PMM_MAX_MEMORY_BANKS];
	uint8_t *meta;
	size_t meta_bytes;
	size_t bitmap_size;
	size_t i;
	size_t accepted;
	size_t total_frames = 0;

	if (pmm.initialized || !ranges || count == 0 ||
	    count > PMM_MAX_MEMORY_BANKS)
		return -1;
	if (boot_memory_normalize_ranges(ranges, count, normalized,
					 PMM_MAX_MEMORY_BANKS, &accepted) != 0)
		return -1;

	for (i = 0; i < accepted; i++)
	{
		banks[i].base = normalized[i].base;
		banks[i].frames = normalized[i].size / PMM_FRAME_SIZE;
		if (banks[i].frames > SIZE_MAX - total_frames)
			return -1;
		total_frames += banks[i].frames;
	}
	if (accepted == 0 || total_frames == 0 || total_frames >= PMM_NIL)
		return -1;

	/* Sized for every frame; the few the metadata takes stay unused. */
	bitmap_size = (total_frames + 7U) / 8U;
	meta_bytes = total_frames * (3 * sizeof(uint32_t) + sizeof(int32_t) + 2) + bitmap_size;
	meta = pmm_meta_alloc(banks, accepted, meta_bytes);
	if (!meta)
	{
#if DEBUG_PMM
		klog_debug("PMM", "cannot allocate the frame metadata");
#endif
		return -1;
	}
	total_frames = 0;
	for (i = 0; i < accepted; i++)
	{
		banks[i].first_frame = total_frames;
		total_frames += banks[i].frames;
	}

	pmm_frame_refs = (uint32_t *)meta;
	pmm_free_next = pmm_frame_refs + total_frames;
	pmm_free_prev = pmm_free_next + total_frames;
	pmm_frame_owner_pid = (int32_t *)(pmm_free_prev + total_frames);
	pmm_owner_class_tab = (uint8_t *)(pmm_frame_owner_pid + total_frames);
	pmm_block_order = pmm_owner_class_tab + total_frames;
	pmm.bitmap = pmm_block_order + total_frames;
	for (i = 0; i < total_frames; i++)
	{
		pmm_owner_class_tab[i] = PMM_OWNER_NONE;
		pmm_frame_owner_pid[i] = -1;
		pmm_block_order[i] = PMM_NOT_FREE;
	}
	for (i = 0; i <= PMM_MAX_ORDER; i++)
		pmm_free_head[i] = PMM_NIL;

	for (i = 0; i < accepted; i++)
		pmm.banks[i] = banks[i];
	pmm.bank_count = accepted;
	pmm.total_frames = total_frames;
	pmm.mem_start = banks[0].base;
	pmm.mem_end = banks[accepted - 1].base +
		(uintptr_t)(banks[accepted - 1].frames * PMM_FRAME_SIZE);
	pmm.used_frames = 0;
	pmm_diag_double_free = 0;
	pmm_diag_events = 0;
	/* From the top down, so the lowest blocks head their lists. */
	for (i = accepted; i-- > 0;)
		pmm_free_run_locked(banks[i].first_frame, banks[i].frames);
	pmm.initialized = 1;

#if DEBUG_PMM
	klog_debug("PMM", "initialized");
#endif
	return 0;
}

uintptr_t pmm_alloc_frames(size_t count)
{
	unsigned long irq_flags;
	uintptr_t ret = 0;
	unsigned order = 0;
	unsigned k;
	size_t idx = PMM_NIL;
	size_t i;

	if (!pmm.initialized || count == 0 || count > pmm.total_frames)
		return 0;
	while (order <= PMM_MAX_ORDER && ((size_t)1 << order) < count)
		order++;
	if (order > PMM_MAX_ORDER)
		return 0;

	irq_flags = ir0_spin_lock_irqsave(&pmm_lock);
	/* The smallest free block that holds it, halved down to its order. */
	for (k = order; k <= PMM_MAX_ORDER; k++)
	{
		if (pmm_free_head[k] != PMM_NIL)
		{
			idx = pmm_free_head[k];
			pmm_list_del(k, idx);
			break;
		}
	}
	if (idx != PMM_NIL)
	{
		while (k > order)
		{
			k--;
			pmm_list_add(k, idx + ((size_t)1 << k));
		}
		/* An exact count: what the order rounds up goes back. */
		if (count < ((size_t)1 << order))
			pmm_free_run_locked(idx + count, ((size_t)1 << order) - count);
		for (i = 0; i < count; i++)
		{
			bitmap_set(idx + i);
			pmm.used_frames++;
			pmm_frame_refs[idx + i] = 1;
			pmm_owner_on_alloc_locked(idx + i);
			if (pmm_diag_events < 2048U && IR0_DEBUG_PMM)
				pmm_diag_events++;
		}
		ret = pmm_frame_phys_locked(idx);
		kasan_unpoison_range(phys_to_virt(ret), count * PMM_FRAME_SIZE);
	}

	ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);

	if (ret == 0)
	{
#if DEBUG_PMM
		klog_debug("PMM", "out of physical memory");
#endif
	}

	return ret;
}

uintptr_t pmm_alloc_frame(void)
{
	return pmm_alloc_frames(1);
}

void pmm_frame_get(uintptr_t phys_addr)
{
	unsigned long irq_flags;
	size_t frame_index;

	if (pmm_frame_index(phys_addr, &frame_index) != 0)
		return;

	irq_flags = ir0_spin_lock_irqsave(&pmm_lock);

	if (!bitmap_test(frame_index))
	{
		ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);
		return;
	}

	if (!pmm_frame_refs)
	{
		ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);
		return;
	}

	if (pmm_frame_refs[frame_index] >= UINT32_MAX)
		pmm_panic_mem("PMM: refcount overflow on frame_get");

	pmm_frame_refs[frame_index]++;
	pmm_owner_on_get_locked(frame_index);

	ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);
}

void pmm_frame_put(uintptr_t phys_addr)
{
	unsigned long irq_flags;
	size_t frame_index;

	if (pmm_frame_index(phys_addr, &frame_index) != 0)
	{
#if DEBUG_PMM
		klog_debug("PMM", "put: invalid address");
#endif
		return;
	}

	irq_flags = ir0_spin_lock_irqsave(&pmm_lock);

	if (!bitmap_test(frame_index))
	{
		pmm_diag_double_free++;
		ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);
		pmm_panic_mem("PMM: double free detected");
		return;
	}

	if (pmm_frame_refs)
	{
		if (pmm_frame_refs[frame_index] == 0)
		{
			ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);
			pmm_panic_mem("PMM: put with zero refcount on used frame");
			return;
		}

		if (pmm_frame_refs[frame_index] > 1)
		{
			pmm_frame_refs[frame_index]--;
			ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);
			return;
		}

		pmm_frame_refs[frame_index] = 0;
	}

	kasan_poison_range(phys_to_virt(pmm_frame_phys_locked(frame_index)),
			   PMM_FRAME_SIZE);
	bitmap_clear(frame_index);
	pmm.used_frames--;
	pmm_owner_clear_locked(frame_index);
	pmm_free_block_locked(frame_index, 0);
	if (pmm_diag_events < 2048U && IR0_DEBUG_PMM)
		pmm_diag_events++;

	ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);

#if DEBUG_PMM
	klog_debug("PMM", "frame freed");
#endif
}

unsigned pmm_frame_refcount(uintptr_t phys_addr)
{
	unsigned long irq_flags;
	unsigned refs = 0;
	size_t frame_index;

	if (pmm_frame_index(phys_addr, &frame_index) != 0)
		return 0;

	irq_flags = ir0_spin_lock_irqsave(&pmm_lock);

	if (bitmap_test(frame_index) && pmm_frame_refs)
		refs = (unsigned)pmm_frame_refs[frame_index];

	ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);
	return refs;
}

void pmm_frame_set_owner_class(uintptr_t phys_addr, pmm_owner_class_t cls,
                               int32_t pid)
{
	unsigned long irq_flags;
	size_t frame_index;

	if (pmm_frame_index(phys_addr, &frame_index) != 0)
		return;

	irq_flags = ir0_spin_lock_irqsave(&pmm_lock);

	if (!bitmap_test(frame_index))
	{
		ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);
		return;
	}

	pmm_owner_set_locked(frame_index, cls, pid);

	ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);
}

pmm_owner_class_t pmm_frame_owner_class(uintptr_t phys_addr)
{
	unsigned long irq_flags;
	pmm_owner_class_t cls = PMM_OWNER_NONE;
	size_t frame_index;

	if (pmm_frame_index(phys_addr, &frame_index) != 0)
		return PMM_OWNER_NONE;

	irq_flags = ir0_spin_lock_irqsave(&pmm_lock);

	if (bitmap_test(frame_index) && pmm_owner_class_tab)
		cls = (pmm_owner_class_t)pmm_owner_class_tab[frame_index];

	ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);
	return cls;
}

void pmm_free_frame(uintptr_t phys_addr)
{
	pmm_frame_put(phys_addr);
}

uintptr_t pmm_get_start(void)
{
	return pmm.mem_start;
}

uintptr_t pmm_get_end(void)
{
	return pmm.mem_end;
}

void pmm_stats(size_t *total_frames, size_t *used_frames, size_t *free_frames)
{
	unsigned long irq_flags;

	if (!pmm.initialized)
		return;

	irq_flags = ir0_spin_lock_irqsave(&pmm_lock);

	if (total_frames)
		*total_frames = pmm.total_frames;

	if (used_frames)
		*used_frames = pmm.used_frames;

	if (free_frames)
		*free_frames = pmm.total_frames - pmm.used_frames;

	ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);
}

void pmm_owner_audit(uint64_t *orphan_frames, uint64_t *double_free,
                     uint64_t *alive_owner_missing)
{
	unsigned long irq_flags;
	uint64_t orphan = 0;
	uint64_t alive_missing = 0;
	uint64_t doubles = 0;
	int32_t pids[PMM_AUDIT_BATCH];
	size_t n;
	size_t i = 0;
	size_t k;

	if (!pmm.initialized)
		return;

	/*
	 * pmm_lock is a leaf and the process registry the outermost lock
	 * (smp-scheduler-design.md D8): copy a batch of owner pids under
	 * pmm_lock, drop it, then look them up.
	 */
	do
	{
		n = 0;
		irq_flags = ir0_spin_lock_irqsave(&pmm_lock);
		if (pmm_owner_class_tab)
		{
			for (; i < pmm.total_frames && n < PMM_AUDIT_BATCH; i++)
			{
				pmm_owner_class_t cls;

				if (!bitmap_test(i))
					continue;

				cls = (pmm_owner_class_t)pmm_owner_class_tab[i];

				if (cls == PMM_OWNER_NONE)
				{
					orphan++;
					continue;
				}

				if (cls == PMM_OWNER_USER && pmm_frame_owner_pid &&
				    pmm_frame_owner_pid[i] > 0)
					pids[n++] = pmm_frame_owner_pid[i];
			}
		}
		doubles = pmm_diag_double_free;
		ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);

		for (k = 0; k < n; k++)
		{
			if (process_find_by_pid((pid_t)pids[k]) == NULL)
				alive_missing++;
		}
	} while (n == PMM_AUDIT_BATCH);

	if (orphan_frames)
		*orphan_frames = orphan;
	if (double_free)
		*double_free = doubles;
	if (alive_owner_missing)
		*alive_owner_missing = alive_missing;
}

int pmm_frame_is_used(size_t frame_index)
{
	unsigned long irq_flags;
	int used = 0;

	if (!pmm.initialized || frame_index >= pmm.total_frames)
		return 0;

	irq_flags = ir0_spin_lock_irqsave(&pmm_lock);
	used = bitmap_test(frame_index) ? 1 : 0;
	ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);
	return used;
}

int32_t pmm_frame_owner(size_t frame_index)
{
	unsigned long irq_flags;
	int32_t owner = -1;

	if (!pmm.initialized || frame_index >= pmm.total_frames ||
	    !pmm_frame_owner_pid)
		return -1;

	irq_flags = ir0_spin_lock_irqsave(&pmm_lock);

	if (bitmap_test(frame_index) && pmm_owner_class_tab &&
	    pmm_owner_class_tab[frame_index] == PMM_OWNER_USER &&
	    pmm_frame_owner_pid)
	{
		owner = pmm_frame_owner_pid[frame_index];
	}

	ir0_spin_unlock_irqrestore(&pmm_lock, irq_flags);
	return owner;
}

uintptr_t pmm_frame_phys(size_t frame_index)
{
	if (!pmm.initialized || frame_index >= pmm.total_frames)
		return 0;
	return pmm_frame_phys_locked(frame_index);
}

size_t pmm_total_frames(void)
{
	if (!pmm.initialized)
		return 0;
	return pmm.total_frames;
}

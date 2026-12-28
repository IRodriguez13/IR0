/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: test_allocator.c
 * Description: Boot-time kernel heap tests (kmalloc/kcalloc/kfree), run
 *              after heap_init() without a process context.
 */

#include <tests/ktest/ktest_harness.h>
#include <ir0/boot_memory.h>
#include <ir0/clock.h>
#include <ir0/kmem.h>
#include <ir0/mm_port.h>
#include <ir0/page_table_pool.h>
#include <ir0/pmm.h>
#include <ir0/reclaim.h>
#include <mm/alloc/allocator.h>
#include <mm/alloc/slab.h>
#include <stdint.h>
#include <string.h>

/* Bound for one calibration wait: far beyond any sane tick period. */
#define HEAP_TICK_SPIN_LIMIT 400000000UL
#define HEAP_LOCKED_TICKS 4
/* Past the fixed heap by this much, in objects of this size. */
#define SLAB_TEST_PAST_HEAP (8UL << 20)
#define SLAB_TEST_OBJ 256U

static int heap_hook_armed;
static unsigned long heap_hook_spins;
static uint64_t heap_hook_ticks;

void ktest_allocator(void)
{
	KTEST_BEGIN("allocator");

	void *p = kmalloc(64);
	KASSERT(p != NULL);
	memset(p, 0xAB, 64);
	kfree(p);

	void *q = kmalloc(128);
	KASSERT(q != NULL);
	kfree(q);

	{
		size_t backward_before;
		size_t backward_after;
		void *left;
		void *right;
		void *guard;

		/* The heap backend itself: kmalloc() serves these from slabs. */
		heap_coalesce_stats(NULL, &backward_before);
		left = heap_alloc(256);
		right = heap_alloc(256);
		guard = heap_alloc(64);
		KASSERT(left != NULL);
		KASSERT(right != NULL);
		KASSERT(guard != NULL);
		KASSERT_EQ(heap_free(left), HEAP_BLOCK_OK);
		KASSERT_EQ(heap_free(right), HEAP_BLOCK_OK);
		heap_coalesce_stats(NULL, &backward_after);
		KASSERT_EQ(backward_after, backward_before + 1);
		KASSERT_EQ(heap_free(guard), HEAP_BLOCK_OK);
	}

	{
		uint32_t *arr = kcalloc(16, sizeof(*arr));
		size_t i;

		KASSERT(arr != NULL);
		if (arr)
		{
			for (i = 0; i < 16; i++)
				KASSERT_EQ(arr[i], 0);
			kfree(arr);
		}
		KASSERT(kcalloc(SIZE_MAX / 2 + 1, 2) == NULL);
		KASSERT(kmalloc(0) == NULL);
	}

	{
		struct ir0_reclaim_result result;
		uintptr_t frame;

		frame = page_table_frame_alloc(GFP_ATOMIC);
		KASSERT(frame != 0);
		KASSERT(!boot_memory_range_is_reserved(frame, PMM_FRAME_SIZE));
		KASSERT_EQ(pmm_frame_owner_class(frame), PMM_OWNER_PAGE_TABLE);
		page_table_frame_free(frame);
		KASSERT_EQ(mm_reclaim_run(1, GFP_KERNEL, &result), 0);
		KASSERT_EQ(result.reclaimed_pages, 1);
	}

	KTEST_END();
}

/*
 * The PMM must never own a frame the kernel keeps using: firmware
 * reservations, the DTB, the initrd or the fixed kernel heap window.
 */
void ktest_pmm_skips_reserved_ranges(void)
{
	KTEST_BEGIN("pmm_skips_reserved_ranges");
	KASSERT_EQ(boot_memory_check_pmm(), 0);
	KTEST_END();
}

/*
 * /sys/kernel/mm prints the third heap statistic as
 * SlabAllocs: the number of live heap allocations, not a byte count.
 */
void ktest_allocator_stats(void)
{
	size_t used_before;
	size_t used_mid;
	size_t used_after;
	size_t allocs_before;
	size_t allocs_mid;
	size_t allocs_after;
	void *a;
	void *b;
	void *c;

	KTEST_BEGIN("allocator_stats");

	ir0_mm_alloc_stats(NULL, &used_before, &allocs_before);
	a = kmalloc(1000);
	b = kmalloc(1000);
	c = kmalloc(1000);
	KASSERT(a != NULL);
	KASSERT(b != NULL);
	KASSERT(c != NULL);
	ir0_mm_alloc_stats(NULL, &used_mid, &allocs_mid);
	kfree(a);
	kfree(b);
	kfree(c);
	ir0_mm_alloc_stats(NULL, &used_after, &allocs_after);

	KASSERT(used_mid >= used_before + 3 * 1000);
	KASSERT_EQ(used_after, used_before);
	KASSERT_EQ(allocs_mid, allocs_before + 3);
	KASSERT_EQ(allocs_after, allocs_before);

	KTEST_END();
}

/*
 * Read the tick count until it moves or @limit reads pass; returns the
 * reads spent. The test needs the CPU held on purpose (it simulates a long
 * heap critical section), so this is a bounded loop of clock reads, not a
 * wait. Calibration and the hook use the same loop, so a count measured
 * with IRQs on spans the same wall time inside the hook.
 */
static unsigned long heap_spin_ticks(unsigned long limit)
{
	uint64_t start = clock_get_tick_count();
	unsigned long n;

	for (n = 0; n < limit; n++)
	{
		if (clock_get_tick_count() != start)
			break;
	}
	return n;
}

void heap_locked_test_hook(void)
{
	uint64_t start;
	unsigned long i;

	if (!heap_hook_armed)
		return;
	heap_hook_armed = 0;
	start = clock_get_tick_count();
	for (i = 0; i < HEAP_LOCKED_TICKS; i++)
		(void)heap_spin_ticks(heap_hook_spins);
	heap_hook_ticks = clock_get_tick_count() - start;
}

/*
 * kmalloc/kfree run from IRQ and network paths, so the heap critical
 * section must mask IRQs: a timer IRQ must not be taken inside it. The
 * hook spins about HEAP_LOCKED_TICKS tick periods (calibrated with IRQs
 * on) inside heap_alloc's critical section; the tick count must not move.
 */
void ktest_heap_masks_irqs(void)
{
	void *p;

	KTEST_BEGIN("heap_masks_irqs");

	/* Align to a tick edge, then time one full period with IRQs on. */
	(void)heap_spin_ticks(HEAP_TICK_SPIN_LIMIT);
	heap_hook_spins = heap_spin_ticks(HEAP_TICK_SPIN_LIMIT);
	KASSERT(heap_hook_spins > 0);
	KASSERT(heap_hook_spins < HEAP_TICK_SPIN_LIMIT);

	/* kmalloc() takes a size class; the heap backend is the fallback. */
	heap_hook_ticks = UINT64_MAX;
	heap_hook_armed = 1;
	p = kmalloc(32);
	heap_hook_armed = 0;
	KASSERT(p != NULL);
	kfree(p);
	KASSERT_EQ(heap_hook_ticks, 0);

	heap_hook_ticks = UINT64_MAX;
	heap_hook_armed = 1;
	p = heap_alloc(32);
	heap_hook_armed = 0;
	KASSERT(p != NULL);
	KASSERT_EQ(heap_free(p), HEAP_BLOCK_OK);
	KASSERT_EQ(heap_hook_ticks, 0);

	KTEST_END();
}

/*
 * kfree must recognise what is not a live kmalloc block: a kmalloc_aligned
 * pointer, an interior pointer, and a stale pointer whose old header a
 * coalesce absorbed and a later allocation zeroed (is_free reads 0 there,
 * so the plain double-free check passes it).
 */
void ktest_heap_block_check(void)
{
	uint8_t *interior;
	void *aligned;
	void *a;
	void *b;
	void *c;
	void *guard;

	KTEST_BEGIN("heap_block_check");

	a = heap_alloc(64);
	b = heap_alloc(64);
	guard = heap_alloc(64);
	KASSERT(a != NULL);
	KASSERT(b != NULL);
	KASSERT(guard != NULL);
	KASSERT_EQ(heap_block_check(a), HEAP_BLOCK_OK);
	KASSERT_EQ(heap_block_check(b), HEAP_BLOCK_OK);

	/* b coalesces into a; the merged block heads the free list. */
	KASSERT_EQ(heap_free(a), HEAP_BLOCK_OK);
	KASSERT_EQ(heap_block_check(a), HEAP_BLOCK_FREE);
	KASSERT_EQ(heap_free(b), HEAP_BLOCK_OK);
	c = heap_alloc(150);
	KASSERT(c == a);
	KASSERT_EQ(heap_block_check(c), HEAP_BLOCK_OK);
	KASSERT_EQ(heap_block_check(b), HEAP_BLOCK_BAD);
	KASSERT_EQ(heap_free(c), HEAP_BLOCK_OK);
	KASSERT_EQ(heap_free(guard), HEAP_BLOCK_OK);

	interior = heap_alloc(256);
	KASSERT(interior != NULL);
	KASSERT_EQ(heap_block_check(interior + 64), HEAP_BLOCK_BAD);
	KASSERT_EQ(heap_free(interior), HEAP_BLOCK_OK);

	aligned = kmalloc_aligned(64, 64);
	KASSERT(aligned != NULL);
	KASSERT_EQ(heap_block_check(aligned), HEAP_BLOCK_BAD);
	kfree_aligned(aligned);

	KTEST_END();
}

/*
 * A large kmalloc() comes from the page allocator: it does not depend on
 * the fixed heap, which small objects fragment. A block bigger than the
 * whole heap works, comes zeroed, and kfree() gives its frames back.
 */
void ktest_kmalloc_large(void)
{
	size_t total;
	size_t used;
	size_t free_before;
	size_t free_after;
	size_t size = SIMPLE_HEAP_SIZE + PMM_FRAME_SIZE;
	uint8_t *big;
	uint8_t *mid;

	KTEST_BEGIN("kmalloc_large");
	pmm_stats(&total, &used, &free_before);
	big = kmalloc(size);
	KASSERT(big != NULL);
	if (big)
	{
		KASSERT_EQ(big[0], 0);
		KASSERT_EQ(big[size / 2], 0);
		KASSERT_EQ(big[size - 1], 0);
		big[0] = 1;
		big[size - 1] = 2;
		KASSERT_EQ(heap_block_check(big), HEAP_BLOCK_BAD);
		kfree(big);
	}
	pmm_stats(&total, &used, &free_after);
	KASSERT_EQ(free_after, free_before);

	/* A page takes one frame, and starts it. */
	big = kmalloc(PMM_FRAME_SIZE);
	KASSERT(big != NULL);
	if (big)
	{
		KASSERT_EQ((uintptr_t)big % PMM_FRAME_SIZE, 0);
		KASSERT_EQ(big[PMM_FRAME_SIZE - 1], 0);
		memset(big, 0xa5, PMM_FRAME_SIZE);
		pmm_stats(&total, &used, &free_after);
		KASSERT_EQ(free_after, free_before - 1);
		kfree(big);
	}
	pmm_stats(&total, &used, &free_after);
	KASSERT_EQ(free_after, free_before);

	mid = kcalloc(16, 4096);
	KASSERT(mid != NULL);
	if (mid)
	{
		KASSERT_EQ(mid[65535], 0);
		kfree(mid);
	}
	KTEST_END();
}

/*
 * Small kernel objects grow with RAM (Linux kmalloc-N caches): more of them
 * than the fixed heap holds, a double free and an interior pointer are
 * refused without freeing, and the frames go back when they are freed.
 */
void ktest_slab_grows_past_heap(void)
{
	size_t bytes = SIMPLE_HEAP_SIZE + SLAB_TEST_PAST_HEAP;
	size_t free_bytes;
	size_t n;
	size_t used_before;
	size_t used_after;
	size_t got = 0;
	uint8_t **objs;
	uint8_t *one;
	size_t i;

	KTEST_BEGIN("slab_grows_past_heap");

	/* Within half of free RAM: a large heap on a small test machine. */
	pmm_stats(NULL, NULL, &free_bytes);
	free_bytes *= PMM_FRAME_SIZE;
	if (bytes > free_bytes / 2)
		bytes = free_bytes / 2;
	n = bytes / SLAB_TEST_OBJ;
	ir0_mm_alloc_stats(NULL, &used_before, NULL);
	objs = kcalloc(n, sizeof(*objs));
	KASSERT(objs != NULL);
	if (objs)
	{
		for (i = 0; i < n; i++)
		{
			objs[i] = kmalloc(SLAB_TEST_OBJ);
			if (!objs[i])
				break;
			objs[i][0] = (uint8_t)i;
			objs[i][SLAB_TEST_OBJ - 1] = (uint8_t)i;
			got++;
		}
		KASSERT_EQ(got, n);
		for (i = 0; i < got; i++)
		{
			KASSERT_EQ(objs[i][0], (uint8_t)i);
			KASSERT_EQ(objs[i][SLAB_TEST_OBJ - 1], (uint8_t)i);
		}
		for (i = 0; i < got; i++)
			kfree(objs[i]);
		kfree(objs);
	}

	one = kmalloc(SLAB_TEST_OBJ);
	KASSERT(one != NULL);
	KASSERT_EQ(slab_free(one + 16), HEAP_BLOCK_BAD);
	KASSERT_EQ(slab_free(one), HEAP_BLOCK_OK);
	KASSERT_EQ(slab_free(one), HEAP_BLOCK_FREE);

	ir0_mm_alloc_stats(NULL, &used_after, NULL);
	KASSERT_EQ(used_after, used_before);

	KTEST_END();
}

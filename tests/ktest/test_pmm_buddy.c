/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: test_pmm_buddy.c
 * Description: The buddy allocator: power-of-two runs aligned to their
 * size, exact counts, and blocks that merge back when their frames free.
 */

#include <tests/ktest/ktest_harness.h>
#include <ir0/pmm.h>

#define BUDDY_HUGE_FRAMES 512U		/* 2 MiB, a PMD leaf */
#define BUDDY_ODD_FRAMES 3U

/*
 * A 2 MiB run is 2 MiB aligned; freed frame by frame it merges back, so
 * the same block is there again. An odd count takes exactly that many.
 */
void ktest_pmm_buddy_contract(void)
{
	size_t used_before;
	size_t used_after;
	uintptr_t run;
	uintptr_t again;
	uintptr_t odd;
	unsigned i;

	KTEST_BEGIN("pmm_buddy_contract");
	pmm_stats(NULL, &used_before, NULL);
	run = pmm_alloc_frames(BUDDY_HUGE_FRAMES);
	KASSERT(run != 0);
	KASSERT_EQ(run & (BUDDY_HUGE_FRAMES * PMM_FRAME_SIZE - 1), 0);
	for (i = 0; run && i < BUDDY_HUGE_FRAMES; i++)
		pmm_free_frame(run + i * PMM_FRAME_SIZE);
	/* The last ones wait on this CPU's list. */
	pmm_drain_all();
	again = pmm_alloc_frames(BUDDY_HUGE_FRAMES);
	KASSERT_EQ(again, run);
	for (i = 0; again && i < BUDDY_HUGE_FRAMES; i++)
		pmm_free_frame(again + i * PMM_FRAME_SIZE);

	odd = pmm_alloc_frames(BUDDY_ODD_FRAMES);
	KASSERT(odd != 0);
	pmm_stats(NULL, &used_after, NULL);
	KASSERT_EQ(used_after, used_before + BUDDY_ODD_FRAMES);
	for (i = 0; odd && i < BUDDY_ODD_FRAMES; i++)
	{
		KASSERT_EQ(pmm_frame_refcount(odd + i * PMM_FRAME_SIZE), 1);
		pmm_free_frame(odd + i * PMM_FRAME_SIZE);
	}
	pmm_stats(NULL, &used_after, NULL);
	KASSERT_EQ(used_after, used_before);
	KTEST_END();
}

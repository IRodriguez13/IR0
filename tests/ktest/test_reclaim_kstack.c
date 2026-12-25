/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: test_reclaim_kstack.c
 * Description: A kernel stack, as fork and clone take it, reclaims before it
 *              fails (Linux GFP_KERNEL) (kernel.ktest).
 */

#include <tests/ktest/ktest_harness.h>
#include <ir0/errno.h>
#include <ir0/page.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/reclaim.h>
#include <stdint.h>

/*
 * Every free frame is taken into the stash, which a reclaimer gives back
 * as reclaim asks: memory a swap-out or a cache drop would free. The
 * stash links its frames through their first word.
 */
static uintptr_t kstack_stash;
static uint64_t kstack_stash_left;

static void kstack_stash_push(uintptr_t frame)
{
	*(uintptr_t *)phys_to_virt(frame) = kstack_stash;
	kstack_stash = frame;
	kstack_stash_left++;
}

static uintptr_t kstack_stash_pop(void)
{
	uintptr_t frame = kstack_stash;

	if (frame)
	{
		kstack_stash = *(uintptr_t *)phys_to_virt(frame);
		kstack_stash_left--;
	}
	return frame;
}

static uint64_t kstack_stash_count(void *ctx)
{
	(void)ctx;
	return kstack_stash_left;
}

static int kstack_stash_scan(void *ctx, uint64_t target, uint64_t *reclaimed)
{
	uintptr_t frame;

	(void)ctx;
	while (*reclaimed < target && (frame = kstack_stash_pop()) != 0)
	{
		pmm_free_frame(frame);
		(*reclaimed)++;
	}
	return 0;
}

static const struct ir0_reclaimer kstack_stash_reclaimer = {
	.name = "ktest-kstack",
	.count = kstack_stash_count,
	.scan = kstack_stash_scan,
};

void ktest_reclaim_kstack(void)
{
	static process_t child;
	uintptr_t frame;
	int rc;

	KTEST_BEGIN("reclaim_kstack");
	rc = mm_reclaimer_register(&kstack_stash_reclaimer);
	KASSERT(rc == 0 || rc == -EEXIST);
	while ((frame = pmm_alloc_frame()) != 0)
		kstack_stash_push(frame);
	KASSERT(kstack_stash_left > 0);
	rc = process_kernel_stack_alloc(&child);
	KASSERT_EQ(rc, 0);
	if (rc == 0)
		process_kernel_stack_free(&child);
	while ((frame = kstack_stash_pop()) != 0)
		pmm_free_frame(frame);
	KTEST_END();
}

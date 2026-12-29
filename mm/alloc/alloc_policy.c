/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: alloc_policy.c
 * Description: Bounded portable frame allocation and direct-reclaim policy,
 *              and the memalloc scopes that narrow it (Linux gfp flags,
 *              sched/mm.h memalloc_noio_save()).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/mm_alloc.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/oom.h>
#include <ir0/reclaim.h>
#include <ir0/signals.h>

#define MM_DIRECT_RECLAIM_ROUNDS 2U
/* One frame in this many is kept for the kernel: 32 MiB of 4 GiB. */
#define MM_RESERVE_SHARE 128U
/* And a cache does not take the last of these: 64 MiB of 4 GiB. */
#define MM_CACHE_FREE_SHARE 64U
/* process_t memalloc_flags (Linux PF_MEMALLOC_NOIO, PF_MEMALLOC_NOFS). */
#define MEMALLOC_NOIO 0x1U
#define MEMALLOC_NOFS 0x2U

static unsigned int memalloc_save(unsigned int flag)
{
	process_t *p = process_get_current();
	unsigned int old;

	if (!p)
		return 0;
	old = p->memalloc_flags & flag;
	p->memalloc_flags |= flag;
	return old;
}

static void memalloc_restore(unsigned int flag, unsigned int old)
{
	process_t *p = process_get_current();

	if (p)
		p->memalloc_flags = (p->memalloc_flags & ~flag) | (old & flag);
}

unsigned int memalloc_noio_save(void)
{
	return memalloc_save(MEMALLOC_NOIO);
}

void memalloc_noio_restore(unsigned int flags)
{
	memalloc_restore(MEMALLOC_NOIO, flags);
}

unsigned int memalloc_nofs_save(void)
{
	return memalloc_save(MEMALLOC_NOFS);
}

void memalloc_nofs_restore(unsigned int flags)
{
	memalloc_restore(MEMALLOC_NOFS, flags);
}

gfp_t current_gfp_context(gfp_t gfp)
{
	process_t *p = process_get_current();

	if (!p)
		return gfp;
	if (p->memalloc_flags & MEMALLOC_NOIO)
		gfp &= ~(__GFP_IO | __GFP_FS);
	else if (p->memalloc_flags & MEMALLOC_NOFS)
		gfp &= ~__GFP_FS;
	return gfp;
}

int mm_frames_at_reserve(void)
{
	size_t total;
	size_t free;

	pmm_stats(&total, NULL, &free);
	return free <= total / MM_RESERVE_SHARE;
}

int mm_frames_low(void)
{
	size_t total;
	size_t free;

	pmm_stats(&total, NULL, &free);
	return free <= total / MM_RESERVE_SHARE + MM_RECLAIM_BATCH;
}

int mm_cache_may_grow(void)
{
	size_t total;
	size_t free;

	wakeup_kswapd();
	pmm_stats(&total, NULL, &free);
	return free > total / MM_CACHE_FREE_SHARE;
}

/* A frame after a bounded direct reclaim of what @gfp allows, or 0. */
static uintptr_t alloc_frame_reclaim(gfp_t gfp)
{
	unsigned int round;

	for (round = 0; round < MM_DIRECT_RECLAIM_ROUNDS; round++)
	{
		struct ir0_reclaim_result result;
		uintptr_t frame;

		if (mm_reclaim_run(1, gfp, &result) != 0 ||
		    result.reclaimed_pages == 0)
			break;
		/* One of those it freed, however many others wait for them. */
		frame = pmm_alloc_frame();
		if (frame != 0)
			return frame;
	}
	return 0;
}

uintptr_t mm_alloc_frame(gfp_t gfp)
{
	process_t *cur = process_get_current();
	uintptr_t frame = 0;

	wakeup_kswapd();
	if ((gfp & __GFP_HIGH) || !mm_frames_at_reserve())
		frame = pmm_alloc_frame();
	if (frame != 0 || !(gfp & __GFP_DIRECT_RECLAIM))
		return frame;

	/*
	 * Linux __alloc_pages_slowpath(): one frame for GFP_KERNEL does not fail
	 * while there is a process to kill. Whoever is being killed takes the
	 * last frames instead, to be gone soon. Without __GFP_FS or __GFP_IO the
	 * caller holds locks the victim may need: it gives up.
	 */
	gfp = current_gfp_context(gfp);
	for (;;)
	{
		frame = alloc_frame_reclaim(gfp);
		if (frame != 0 || (gfp & GFP_KERNEL) != GFP_KERNEL)
			return frame;
		if (fatal_signal_pending(cur))
			return pmm_alloc_frame();
		if (oom_handle_alloc_failure(cur, "kernel allocation") != 0)
			return 0;
		if (!mm_frames_at_reserve())
			frame = pmm_alloc_frame();
		if (frame != 0)
			return frame;
	}
}

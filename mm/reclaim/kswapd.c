/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: kswapd.c
 * Description: The thread that frees memory before it is short, so programs do
 *              not wait for it (Linux mm/vmscan.c kswapd()).
 */

#include <ir0/atomic.h>
#include <ir0/clock.h>
#include <ir0/filemap.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/reclaim.h>
#include <ir0/sched.h>

/*
 * Of all memory, what is free when it starts, in 1/256: 80 MiB of 4 GiB. More
 * than a cache leaves (mm_cache_may_grow()), or caches would stop growing
 * first. And when it stops: 128 MiB.
 */
#define KSWAPD_LOW 5U
#define KSWAPD_HIGH 8U
#define KSWAPD_UNIT 256U
/* Pages it asks for at a time. */
#define KSWAPD_BATCH 64U
/* Its rest after a pass that freed nothing, twice as long each time up to the last. */
#define KSWAPD_REST_MS 5U
#define KSWAPD_REST_MOST_MS 1000U

static process_t *kswapd_task;
/* It waits for memory to be low, and does not rest from a pass. */
static bool kswapd_idle;

static bool kswapd_below(unsigned int share)
{
	size_t total;
	size_t free;

	pmm_stats(&total, NULL, &free);
	return free < total / KSWAPD_UNIT * share;
}

void wakeup_kswapd(void)
{
	if (READ_ONCE(kswapd_idle) && kswapd_below(KSWAPD_LOW))
		(void)wake_up_process(kswapd_task);
}

static void kswapd(void)
{
	unsigned int rest = KSWAPD_REST_MS;

	kswapd_task = process_get_current();
	for (;;)
	{
		struct ir0_reclaim_result result = { 0 };

		set_current_state(PROCESS_BLOCKED);
		smp_store_release(&kswapd_idle, true);
		if (!kswapd_below(KSWAPD_LOW))
			schedule();
		WRITE_ONCE(kswapd_idle, false);
		__set_current_state(PROCESS_RUNNING);
		while (kswapd_below(KSWAPD_HIGH))
		{
			if (mm_reclaim_run(KSWAPD_BATCH, GFP_KERNEL, &result) == 0 &&
			    result.reclaimed_pages != 0)
			{
				rest = KSWAPD_REST_MS;
				(void)cond_resched();
				continue;
			}
			/* Pages that wait for the disk are clean after. */
			if (nr_dirty_file_pages() != 0)
				filemap_writeback_all();
			(void)clock_sleep(rest);
			if (rest < KSWAPD_REST_MOST_MS)
				rest *= 2;
		}
	}
}

void kswapd_init(void)
{
	(void)spawn_kernel(kswapd, "kswapd0");
}

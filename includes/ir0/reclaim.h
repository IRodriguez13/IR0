/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: reclaim.h
 * Description: Generic memory-pressure reclaimer facade.
 */

#pragma once

#include <ir0/gfp.h>
#include <stdint.h>

/* The /proc/sys/vm/drop_caches bits (Linux drop_caches_sysctl_handler()). */
#define RECLAIM_DROP_PAGECACHE	1U	/* clean copies of what a disk holds */
#define RECLAIM_DROP_SLAB	2U	/* memory the kernel keeps for reuse */

/* Pages that a pass frees at least, and looks at together (Linux SWAP_CLUSTER_MAX). */
#define MM_RECLAIM_BATCH	32U

struct ir0_reclaimer
{
    const char *name;
    uint64_t (*count)(void *ctx);
    int (*scan)(void *ctx, uint64_t target_pages, uint64_t *reclaimed_pages);
    void *ctx;
    /* The drop_caches bit that gives all of it back; 0: not a cache. */
    unsigned int drop;
    /* What its scan does beyond freeing: __GFP_IO when it writes pages out. */
    gfp_t gfp;
};

struct ir0_reclaim_result
{
    uint64_t reclaimable_pages;
    uint64_t reclaimed_pages;
    uint32_t reclaimers_scanned;
    uint32_t reclaimers_failed;
};

/* Reclaimers have static lifetime and are normally registered during boot. */
int mm_reclaimer_register(const struct ir0_reclaimer *reclaimer);

/*
 * Invoke registered reclaimers without allocating memory: those whose gfp
 * needs are within @gfp, as current_gfp_context() narrows it. -EAGAIN
 * without __GFP_DIRECT_RECLAIM. A nested reclaim returns -EBUSY so
 * allocation failure paths cannot recurse indefinitely.
 */
int mm_reclaim_run(uint64_t target_pages, gfp_t gfp, struct ir0_reclaim_result *result);

struct mm_struct;
struct mmap_region;

/*
 * Free the pages of [start, end), in @vma of @mm, that can come back and that
 * nobody else has, used or not. The mmap_lock of @mm is held for writing.
 */
void mm_page_out_range(struct mm_struct *mm, struct mmap_region *vma,
		       uintptr_t start, uintptr_t end);
/* Register the reclaim of memory that programs have mapped: after the caches. */
void vmscan_init(void);

/* The thread that frees memory when little is left, and its wake if so. */
void kswapd_init(void);
void wakeup_kswapd(void);

/* Give back all of every cache whose drop bit is in @mask: the pages freed. */
uint64_t mm_drop_caches(unsigned int mask);

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: reclaim.c
 * Description: Allocation-free registry and dispatcher for memory reclaimers.
 */

#include <ir0/reclaim.h>
#include <ir0/errno.h>
#include <ir0/mutex.h>
#include <ir0/spinlock.h>

#define IR0_RECLAIMER_MAX 16

static const struct ir0_reclaimer *reclaimers[IR0_RECLAIMER_MAX];
static uint32_t reclaimer_count;
/* Guards the reclaimer table. */
static ir0_spinlock_t reclaimer_lock = IR0_SPINLOCK_INIT(IR0_LOCK_RECLAIM);
/*
 * One reclaim pass at a time. Another task waits for it and then scans
 * itself: a pass that sleeps on swap I/O must not leave it to the OOM
 * killer. The pass's own allocations do not reclaim again (Linux
 * PF_MEMALLOC): they get -EBUSY.
 */
static DEFINE_MUTEX(reclaim_mutex);

int mm_reclaimer_register(const struct ir0_reclaimer *reclaimer)
{
    unsigned long irq_flags;
    uint32_t i;

    if (!reclaimer || !reclaimer->name || !reclaimer->name[0] ||
        !reclaimer->scan)
        return -EINVAL;

    irq_flags = ir0_spin_lock_irqsave(&reclaimer_lock);
    for (i = 0; i < reclaimer_count; i++)
    {
        if (reclaimers[i] == reclaimer)
        {
            ir0_spin_unlock_irqrestore(&reclaimer_lock, irq_flags);
            return -EEXIST;
        }
    }
    if (reclaimer_count >= IR0_RECLAIMER_MAX)
    {
        ir0_spin_unlock_irqrestore(&reclaimer_lock, irq_flags);
        return -ENOSPC;
    }
    reclaimers[reclaimer_count++] = reclaimer;
    ir0_spin_unlock_irqrestore(&reclaimer_lock, irq_flags);
    return 0;
}

/* The registered reclaimers, as they are now; the count. */
static uint32_t reclaimers_snapshot(const struct ir0_reclaimer **snapshot)
{
    unsigned long irq_flags = ir0_spin_lock_irqsave(&reclaimer_lock);
    uint32_t count = reclaimer_count;
    uint32_t i;

    for (i = 0; i < count; i++)
        snapshot[i] = reclaimers[i];
    ir0_spin_unlock_irqrestore(&reclaimer_lock, irq_flags);
    return count;
}

uint64_t mm_drop_caches(unsigned int mask)
{
    const struct ir0_reclaimer *snapshot[IR0_RECLAIMER_MAX];
    uint64_t freed = 0;
    uint32_t count;
    uint32_t i;

    mutex_lock(&reclaim_mutex);
    count = reclaimers_snapshot(snapshot);
    for (i = 0; i < count; i++)
    {
        const struct ir0_reclaimer *r = snapshot[i];
        uint64_t reclaimed = 0;

        if (!(r->drop & mask) || !r->count)
            continue;
        if (r->scan(r->ctx, r->count(r->ctx), &reclaimed) == 0)
            freed += reclaimed;
    }
    mutex_unlock(&reclaim_mutex);
    return freed;
}

int mm_reclaim_run(uint64_t target_pages, gfp_t gfp, struct ir0_reclaim_result *result)
{
    const struct ir0_reclaimer *snapshot[IR0_RECLAIMER_MAX];
    struct ir0_reclaim_result local = {0};
    uint32_t count;
    uint32_t i;
    int rc = 0;

    if (!result || target_pages == 0)
        return -EINVAL;
    gfp = current_gfp_context(gfp);
    if (!(gfp & __GFP_DIRECT_RECLAIM))
        return -EAGAIN;
    if (mutex_is_held(&reclaim_mutex))
        return -EBUSY;
    mutex_lock(&reclaim_mutex);

    count = reclaimers_snapshot(snapshot);

    for (i = 0; i < count && local.reclaimed_pages < target_pages; i++)
    {
        uint64_t reclaimed = 0;
        uint64_t remaining = target_pages - local.reclaimed_pages;
        const struct ir0_reclaimer *reclaimer = snapshot[i];

        /* A pass that may not do what this reclaimer does skips it. */
        if (reclaimer->gfp & ~gfp)
            continue;
        if (reclaimer->count)
        {
            uint64_t available = reclaimer->count(reclaimer->ctx);

            if (UINT64_MAX - local.reclaimable_pages < available)
                local.reclaimable_pages = UINT64_MAX;
            else
                local.reclaimable_pages += available;
            if (available == 0)
                continue;
        }

        local.reclaimers_scanned++;
        rc = reclaimer->scan(reclaimer->ctx, remaining, &reclaimed);
        if (rc != 0)
        {
            local.reclaimers_failed++;
            continue;
        }
        if (reclaimed > remaining)
            reclaimed = remaining;
        local.reclaimed_pages += reclaimed;
    }

    *result = local;
    mutex_unlock(&reclaim_mutex);
    return 0;
}

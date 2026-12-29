/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: oom_kill.c
 * Description: Linux-style OOM killer integration: collect victims from the
 *              process registry, pick one with the pure policy in oom.c and
 *              deliver SIGKILL before the allocator retries.
 *
 * Linux reference: mm/oom_kill.c (out_of_memory / select_bad_process /
 * oom_kill_process) and __alloc_pages_slowpath, which runs the killer only
 * after direct reclaim has failed: the hook kills only when a pass of the
 * registered reclaimers (file pages, swap, ...) frees nothing.
 */

#include <ir0/oom.h>
#include <ir0/atomic.h>
#include <ir0/clock.h>
#include <ir0/mm_alloc.h>
#include <ir0/reclaim.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/swap.h>
#include <ir0/process.h>
#include <ir0/mm_struct.h>
#include <ir0/pmm.h>
#include <ir0/percpu.h>
#include <ir0/cpu.h>
#include <ir0/mman.h>
#include <ir0/paging.h>
#include <ir0/vma.h>
#include <ir0/ktm/klog.h>
#include <string.h>

/* How long a victim may take to go before another one is chosen. */
#define OOM_VICTIM_MS 1000U
/*
 * Passes in a row that free next to nothing before the killer. Linux has 16;
 * one here goes over all of memory twice and lets programs run in between.
 */
#define MAX_RECLAIM_RETRIES 4U

static atomic64_t oom_kills;
/* Held while a victim is chosen; it guards the two below. */
static unsigned long oom_scan_active;
static pid_t oom_victim_pid;
static uint64_t oom_victim_since;
/* Address spaces of victims that still hold frames, and when the last was chosen. */
static atomic64_t oom_victims;
static uint64_t oom_killed_at;

/*
 * The caller may hold locks, its own mmap_lock among them, so this waits for
 * none: a program that is changing its mappings counts as it last did.
 * @process has a reference.
 */
static void oom_candidate_project(process_t *process,
				  struct ir0_oom_candidate *out)
{
	mm_struct_t *mm = get_task_mm(process);

	memset(out, 0, sizeof(*out));
	out->pid = process->task.pid;
	out->flags = IR0_OOM_CANDIDATE_USER;
	/* One that is dying had its turn. */
	out->flags |= process_is_alive(process) && !signal_group_dying(process) ?
			      IR0_OOM_CANDIDATE_ALIVE : IR0_OOM_CANDIDATE_SKIP;
	out->score_adj = process->oom_score_adj;
	if (!mm)
		return;
	out->flags |= IR0_OOM_CANDIDATE_HAS_MM;
	if (mmap_read_trylock(mm))
	{
		struct mm_page_count count;

		mm_count_user_pages(mm, &count);
		mm->oom_pages = count.resident + count.swapped + count.tables;
		mmap_read_unlock(mm);
	}
	out->pages = mm->oom_pages;
	mm_put(mm);
}

/* A task that is being killed and has its memory still, referenced, or NULL. */
static process_t *oom_dying_task(void)
{
	pid_t pid = 0;
	process_t *t;

	while ((t = find_get_next_task(pid)) != NULL)
	{
		pid = t->task.pid;
		if (t->mode == USER_MODE && process_is_alive(t) && t->mm &&
		    signal_group_dying(t))
			break;
		put_task_struct(t);
	}
	return t;
}

/* Is every program that runs on @mm being killed? */
static int oom_mm_is_dying(const mm_struct_t *mm)
{
	uint64_t flags = process_registry_lock();
	process_t *t;

	for (t = process_list; t; t = t->next)
	{
		if (t->mm == mm && process_is_alive(t) && !signal_group_dying(t))
			break;
	}
	process_registry_unlock(flags);
	return t == NULL;
}

/*
 * Take the private pages of the dying @victim (Linux oom_reaper), which may
 * be waiting for a lock that the one who needs the memory holds. It never
 * goes back to user mode; its copies from user space fail from here on.
 */
static void oom_reap(process_t *victim)
{
	mm_struct_t *mm = get_task_mm(victim);
	struct mmap_region *r;

	if (!mm)
		return;
	if (oom_mm_is_dying(mm) && mm->page_directory && mm->owns_tables &&
	    mmap_write_trylock(mm))
	{
		if (!mm->oom_reaped)
		{
			mm->oom_reaped = 1;
			for (r = mm->mmap_list; r; r = r->next)
			{
				if (vma_is_anonymous(r) && !(r->flags & MAP_SHARED))
					unmap_user_region_in_directory(mm->page_directory,
								       (uintptr_t)r->addr,
								       vma_end(r));
			}
		}
		mmap_write_unlock(mm);
	}
	mm_put(mm);
}

/*
 * Linux oom_evaluate_task(): a victim that has not freed its memory yet is
 * helped and waited for, not joined by a second one, unless it takes too long.
 */
static int oom_victim_is_dying(void)
{
	process_t *victim = oom_dying_task();
	uint64_t now = clock_get_uptime_milliseconds();
	int wait;

	/* No task any more, and its frames are still on their way back. */
	if (!victim)
		return atomic64_read(&oom_victims) > 0 &&
		       now - oom_killed_at < OOM_VICTIM_MS;
	if (victim->task.pid != oom_victim_pid)
	{
		oom_victim_pid = victim->task.pid;
		oom_victim_since = now;
	}
	oom_reap(victim);
	wait = now - oom_victim_since < OOM_VICTIM_MS;
	put_task_struct(victim);
	return wait;
}

void exit_oom_victim(void)
{
	atomic64_sub(1, &oom_victims);
}

/* Linux mark_oom_victim(). */
static void mark_oom_victim(mm_struct_t *mm)
{
	if (mm->oom_victim)
		return;
	mm->oom_victim = 1;
	atomic64_add(1, &oom_victims);
	oom_killed_at = clock_get_uptime_milliseconds();
}

uint64_t oom_kill_count(void)
{
    return (uint64_t)atomic64_read(&oom_kills);
}

/* @reclaim: what the pass before the kill did; the log says it (Linux dump_header()). */
static int oom_kill_process(struct process *victim, const char *reason,
			    const struct ir0_reclaim_result *reclaim)
{
    struct ir0_swap_stats swap;
    mm_struct_t *mm;
    size_t free = 0;
    int pid;

    if (!victim)
        return -EINVAL;

    pid = (int)victim->task.pid;
    if (pid <= 1)
        return -EPERM;

    /*
     * Linux logs the victim before signalling so a hang inside teardown still
     * leaves the audit trail on the serial console.
     */
    pmm_stats(NULL, NULL, &free);
    ir0_swap_get_stats(&swap);
    klog_info_fmt("OOM",
                    "[OOM] kill pid=%d comm=%s reason=%s free=%u swapfree=%u scans=%u failed=%u",
                    pid, victim->comm[0] ? victim->comm : "(none)",
                    reason ? reason : "unknown", (unsigned)free,
                    (unsigned)swap.freeswap_pages,
                    (unsigned)reclaim->reclaimers_scanned,
                    (unsigned)reclaim->reclaimers_failed);
    atomic64_add(1, &oom_kills);

    /* The victim frees its memory itself, on its way back to user mode. */
    mm = get_task_mm(victim);
    if (mm)
        mark_oom_victim(mm);
    if (send_signal(pid, SIGKILL) != 0)
    {
        atomic64_sub(1, &oom_kills);
        mm_put(mm);
        return -ESRCH;
    }
    mm_put(mm);
    return 0;
}

static int oom_kill_one(const process_t *origin, const char *reason,
			const struct ir0_reclaim_result *reclaim)
{
	struct ir0_oom_candidate candidate;
	struct ir0_oom_candidate best;
	uint64_t total = (uint64_t)pmm_total_frames();
	process_t *victim = NULL;
	process_t *t;
	pid_t pid = 0;
	int rc;

	while ((t = find_get_next_task(pid)) != NULL)
	{
		pid = t->task.pid;
		/* A process once, not each of its threads. */
		if (t->mode == USER_MODE && pid == t->tgid)
			oom_candidate_project(t, &candidate);
		else
			memset(&candidate, 0, sizeof(candidate));
		if (!oom_candidate_better(&candidate, victim ? &best : NULL,
					  total))
		{
			put_task_struct(t);
			continue;
		}
		if (victim)
			put_task_struct(victim);
		victim = t;
		best = candidate;
	}
	if (!victim)
	{
		klog_info_fmt("OOM",
			      "[OOM] no eligible victim (origin=%d reason=%s)",
			      (int)origin->task.pid, reason);
		return -ESRCH;
	}
	rc = oom_kill_process(victim, reason, reclaim);
	put_task_struct(victim);
	return rc;
}

static int oom_out_of_memory(const process_t *origin, const char *reason,
			     const struct ir0_reclaim_result *reclaim)
{
	int rc = 0;

	/* One choice at a time; who comes meanwhile tries its access again. */
	if (!test_and_set_bit_lock(0, &oom_scan_active))
	{
		/*
		 * Memory may have come back since the caller's pass, that of the
		 * last victim to begin with (Linux __alloc_pages_may_oom()).
		 */
		if (!oom_victim_is_dying() && mm_frames_low())
			rc = oom_kill_one(origin, reason, reclaim);
		clear_bit_unlock(0, &oom_scan_active);
	}
	/* Let the victim go first (Linux schedule_timeout_killable(1)). */
	if (rc == 0 && !signal_pending(process_get_current()))
		clock_sleep(1);
	return rc;
}

int oom_handle_alloc_failure(struct process *current, const char *site)
{
    struct ir0_reclaim_result reclaimed = {0};
    unsigned int tries;

    if (!current || current->mode != USER_MODE)
        return -ENOMEM;
    if (cpu_local()->irq_depth != 0U)
        return -ENOMEM;

    /*
     * Linux __alloc_pages_slowpath() tries direct reclaim before the killer;
     * it waits for a pass another task runs. A pass that frees less than a
     * batch has been over all of memory: what it took is in use, a program's
     * code to begin with, and is read back at once. It says little while there
     * is something to reclaim: the pages may be of a task that holds its lock
     * for a moment, so it tries some more (should_reclaim_retry()). Nothing to
     * reclaim, or a pass of this task's own (-EBUSY): the killer, which waits
     * for a victim that is already dying.
     */
    for (tries = 0; tries <= MAX_RECLAIM_RETRIES; tries++)
    {
        if (mm_reclaim_run(MM_RECLAIM_BATCH, GFP_KERNEL, &reclaimed) != 0)
            break;
        if (reclaimed.reclaimed_pages >= MM_RECLAIM_BATCH || !mm_frames_low())
            return 0;
        if (reclaimed.reclaimable_pages == 0 || signal_pending(current))
            break;
        clock_sleep(1);
    }

    return oom_out_of_memory(current, site, &reclaimed);
}

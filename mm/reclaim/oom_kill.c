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
 * after direct reclaim has failed. IR0 has no swap or page cache; reclaimers
 * register on the facade, and the hook kills only when that scan frees nothing.
 */

#include <ir0/oom.h>
#include <ir0/atomic.h>
#include <ir0/clock.h>
#include <ir0/reclaim.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/process.h>
#include <ir0/mm_struct.h>
#include <ir0/pmm.h>
#include <ir0/percpu.h>
#include <ir0/cpu.h>
#include <ir0/ktm/klog.h>
#include <string.h>

static atomic64_t oom_kills;
/* Held while a victim is chosen. */
static unsigned long oom_scan_active;

/* @process has a reference: its mm is counted with mmap_lock, which sleeps. */
static void oom_candidate_project(process_t *process,
				  struct ir0_oom_candidate *out)
{
	mm_struct_t *mm = get_task_mm(process);

	memset(out, 0, sizeof(*out));
	out->pid = process->task.pid;
	out->flags = IR0_OOM_CANDIDATE_USER;
	out->flags |= process_is_alive(process) ? IR0_OOM_CANDIDATE_ALIVE
						: IR0_OOM_CANDIDATE_SKIP;
	out->score_adj = process->oom_score_adj;
	if (!mm)
		return;
	out->flags |= IR0_OOM_CANDIDATE_HAS_MM;
	mmap_write_lock(mm);
	mm_count_user_pages(mm, &out->resident_pages, &out->page_table_pages);
	mmap_write_unlock(mm);
	mm_put(mm);
}

/*
 * Linux oom_evaluate_task(): a victim that has not freed its memory yet is
 * waited for, not joined by a second one.
 */
static int oom_victim_is_dying(void)
{
	uint64_t flags = process_registry_lock();
	process_t *t;

	for (t = process_list; t; t = t->next)
	{
		if (t->mode == USER_MODE && process_is_alive(t) &&
		    ((signal_pending_set(t) & SIGNAL_MASK(SIGKILL)) ||
		     (t->signal && t->signal->group_exit)))
			break;
	}
	process_registry_unlock(flags);
	return t != NULL;
}

uint64_t oom_kill_count(void)
{
    return (uint64_t)atomic64_read(&oom_kills);
}

static int oom_kill_process(struct process *victim, const char *reason)
{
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
    klog_info_fmt("OOM",
                    "[OOM] kill pid=%d comm=%s reason=%s",
                    pid, victim->comm[0] ? victim->comm : "(none)",
                    reason ? reason : "unknown");
    atomic64_add(1, &oom_kills);

    /* The victim frees its memory itself, on its way back to user mode. */
    if (send_signal(pid, SIGKILL) != 0)
    {
        atomic64_sub(1, &oom_kills);
        return -ESRCH;
    }
    return 0;
}

static int oom_kill_one(const process_t *origin, const char *reason)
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
	rc = oom_kill_process(victim, reason);
	put_task_struct(victim);
	return rc;
}

static int oom_out_of_memory(const process_t *origin, const char *reason)
{
	int rc = 0;

	/* One choice at a time; who comes meanwhile tries its access again. */
	if (!test_and_set_bit_lock(0, &oom_scan_active))
	{
		if (!oom_victim_is_dying())
			rc = oom_kill_one(origin, reason);
		clear_bit_unlock(0, &oom_scan_active);
	}
	/* Let the victim go first (Linux schedule_timeout_killable(1)). */
	if (rc == 0 && !signal_pending(process_get_current()))
		clock_sleep(1);
	return rc;
}

int oom_handle_alloc_failure(struct process *current, const char *site)
{
    struct ir0_reclaim_result reclaimed;
    int rc;

    if (!current || current->mode != USER_MODE)
        return -ENOMEM;
    if (cpu_local()->irq_depth != 0U)
        return -ENOMEM;

    /*
     * Linux __alloc_pages_slowpath tries direct reclaim before the killer;
     * it waits for a pass another task runs. Nothing freed, or a pass of
     * this task's own (-EBUSY): the killer, which waits for a victim that
     * is already dying.
     */
    rc = mm_reclaim_run(1, GFP_KERNEL, &reclaimed);
    if (rc == 0 && reclaimed.reclaimed_pages > 0)
        return 0;

    return oom_out_of_memory(current, site);
}

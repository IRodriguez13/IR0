/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: core.h
 * Description: Scheduler core <-> policy contract (sched/ only, not a facade).
 *
 * CONFIG_SCHEDULER names the one policy file that is linked: sched/rr.c
 * ("rr"), sched/prio.c ("prio") or sched/cfs.c ("cfs"); the Makefile
 * registry sched-policy-<name> maps the name to the object. There is no
 * run-time dispatch. A policy implements the policy_*() queue operations
 * below on the queue embedded in struct rq, plus sched_policy_name() from
 * <ir0/sched.h>. The core (sched/core.c) owns the
 * rq lock, on_rq, the idle task, schedule() and the context switch, and
 * calls the policy with the lock held. Policies never call each other and
 * never allocate: the queue links the entity embedded in each task.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/cpu.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/spinlock.h>
#include <linux/sched.h>

/*
 * Each policy file ends its includes with SCHED_POLICY_LINKED("<name>").
 * If the Makefile links sched/<name>.o while CONFIG_SCHEDULER (the C view
 * of the choice) names another policy, compilation of that file fails.
 */
#define SCHED_POLICY_LINKED(name) \
	_Static_assert(__builtin_strcmp(CONFIG_SCHEDULER, name) == 0, \
		       "sched/" name ".c is linked but CONFIG_SCHEDULER selects another policy")

/* sched/rr.c: one FIFO list; @curr is the last task picked. */
struct rr_rq
{
	struct sched_entity *head;
	struct sched_entity *tail;
	struct sched_entity *curr;
};

/* sched/prio.c: one FIFO list per band, each with its own cursor. */
struct prio_band
{
	struct sched_entity *head;
	struct sched_entity *tail;
	struct sched_entity *curr;
};

/*
 * The zero state is the initial state: band 0 preferred with no runs and
 * no relief band yet.
 */
struct prio_rq
{
	struct prio_band band[IR0_SCHED_PRIO_BANDS];
	int preferred_band;
	unsigned int preferred_runs;
	int relief_band;
};

/* sched/cfs.c: one list; the pick scans it for the lowest vruntime. */
/*
 * sched/cfs.c: the queued entities by vruntime, the lowest leftmost (Linux
 * cfs_rq->tasks_timeline); equal ones in the order they were queued.
 * @running is the one the last pick dispatched, the only one charged.
 */
struct cfs_rq
{
	struct rb_root tasks;
	struct sched_entity *running;
};

/*
 * sched/rt.c: the real-time tasks. @highest is the priority of the first, 0
 * with none, and @nr how many there are; both are read without the lock to
 * choose a CPU. @time is what they ran since @period_start.
 */
struct rt_rq
{
	struct rb_root tasks;
	atomic_t highest;
	atomic_t nr;
	uint64_t time;
	uint64_t period_start;
};

/*
 * A CPU's runqueue (Linux struct rq). Each policy queue is a field, as
 * Linux embeds cfs_rq and rt_rq; only the linked policy uses its own.
 * The running task stays queued; @idle runs when the policy has nothing and
 * is never queued (Linux rq->idle).
 * @nr_queued is written under @lock and read without it to compare loads.
 */
struct rq
{
	ir0_spinlock_t lock;
	unsigned int cpu;
	atomic_t nr_queued;
	process_t *idle;
	/*
	 * A task that may no longer run here: off the queue since the switch
	 * away from it, finish_task_switch() queues it on another CPU.
	 */
	process_t *push;
	struct rt_rq rt;
	struct rr_rq rr;
	struct prio_rq prio;
	struct cfs_rq cfs;
};

static inline process_t *se_process(struct sched_entity *se)
{
	return task_to_process((task_t *)((char *)se - offsetof(task_t, se)));
}

static inline int cpu_allowed(const process_t *p, unsigned int cpu)
{
	int only = task_only_cpu(p);

	if (only >= 0 && (unsigned int)only != cpu)
		return 0;
	return (p->cpu_affinity >> cpu) & 1U;
}

/*
 * Linux can_migrate_task(): @p waits in a queue, runs nowhere, and may run
 * on @cpu. Its rq lock is held.
 */
static inline int can_migrate_task(const process_t *p, unsigned int cpu)
{
	return p->state == PROCESS_READY && !atomic_read(&p->task.on_cpu) &&
	       cpu_allowed(p, cpu);
}

static inline int rt_task(const process_t *p)
{
	return p->rt_priority > 0;
}

/*
 * The real-time class. The core asks it first and the linked policy after;
 * a task is in the queue of the class that its rt_priority says.
 */
/* Queue @p after its equals, or before them if @first. */
void rt_enqueue(struct rt_rq *rt, process_t *p, int first);
void rt_dequeue(struct rt_rq *rt, process_t *p);
int rt_nr_runnable(const struct rt_rq *rt);
process_t *rt_pick_next(struct rt_rq *rt);
process_t *rt_pick_migratable(struct rt_rq *rt, unsigned int cpu);
/* They used their share of this period: others that wait go first. */
int rt_throttled(struct rt_rq *rt, uint64_t now);
/* Charge @ticks to the running @curr; 1 when the CPU must pick again. */
int rt_tick(struct rt_rq *rt, process_t *curr, uint64_t ticks);
/*
 * RLIMIT_RTTIME of the running @curr, which used @ticks more. It sends
 * signals: no rq lock may be held.
 */
void rt_watchdog(process_t *curr, uint64_t ticks);
/* The turn of an SCHED_RR task, in ticks. */
uint64_t rr_timeslice(void);
int rt_selftest(void);

/*
 * Policy contract. The core holds the rq lock across each call and keeps
 * task.on_rq: enqueue is called only for a task off every runqueue,
 * dequeue and promote only for a task queued on @rq.
 */
void policy_enqueue(struct rq *rq, process_t *p);
void policy_dequeue(struct rq *rq, process_t *p);
/* Make the queued @p the next candidate. */
void policy_promote(struct rq *rq, process_t *p);
/* Queued tasks that are READY or RUNNING. */
int policy_nr_runnable(struct rq *rq);
/* The queued task to run next, or NULL when none is runnable. */
process_t *policy_pick_next(struct rq *rq);
/* A real-time task runs next: account what the running one used. */
void policy_put_prev(struct rq *rq);
/* A queued task that can_migrate_task() to @cpu, or NULL. */
process_t *policy_pick_migratable(struct rq *rq, unsigned int cpu);
/* Self-check at boot on a private queue; 0 when it holds. */
int policy_selftest(void);

/*
 * Runqueue lock, with IRQs masked: an interrupt wakes tasks. schedule() takes
 * its own CPU's and holds it across switch_to(); the task that resumes there
 * releases the same lock in finish_task_switch() (Linux context_switch(),
 * smp-scheduler-design.md D1). Two are never held at once: a task moves by
 * leaving one queue and then entering the other.
 */
static inline unsigned long rq_lock(struct rq *rq)
{
	return ir0_spin_lock_irqsave(&rq->lock);
}

static inline void rq_unlock(struct rq *rq, unsigned long flags)
{
	ir0_spin_unlock_irqrestore(&rq->lock, flags);
}

/* Trade the lock of @rq for that of @next, with IRQs masked throughout. */
static inline void rq_lock_next(struct rq *rq, struct rq *next)
{
	ir0_spin_unlock_irqrestore(&rq->lock, irq_save());
	(void)ir0_spin_lock_irqsave(&next->lock);
}

/* Free @rq and leave IRQs masked: the caller halts, and that unmasks them. */
static inline void rq_unlock_masked(struct rq *rq)
{
	ir0_spin_unlock_irqrestore(&rq->lock, irq_save());
}

/* Linux raw_spin_rq_unlock_irq(). */
static inline void rq_unlock_irq(struct rq *rq)
{
	ir0_spin_unlock_irqrestore(&rq->lock, irq_save());
	enable_interrupts();
}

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
 * below on the queue embedded in struct rq, plus sched_policy_name() and
 * sched_selftest() from <ir0/sched.h>. The core (sched/core.c) owns the
 * rq lock, on_rq, the idle task, schedule() and the context switch, and
 * calls the policy with the lock held. Policies never call each other and
 * never allocate: the queue links the entity embedded in each task.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/cpu.h>
#include <ir0/process.h>
#include <ir0/sched.h>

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
struct cfs_rq
{
	struct sched_entity *head;
	struct sched_entity *tail;
};

/*
 * A CPU's runqueue (Linux struct rq). Each policy queue is a field, as
 * Linux embeds cfs_rq and rt_rq; only the linked policy uses its own.
 * @idle runs when the policy has nothing; it is never queued (Linux
 * rq->idle). One rq today; SMP makes one per CPU.
 */
struct rq
{
	process_t *idle;
	struct rr_rq rr;
	struct prio_rq prio;
	struct cfs_rq cfs;
};

static inline process_t *se_process(struct sched_entity *se)
{
	return task_to_process((task_t *)((char *)se - offsetof(task_t, se)));
}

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

/*
 * Runqueue lock. On one CPU, masking interrupts serializes runqueue changes
 * against timer-driven scheduling. sched_switch_to() takes it and holds it
 * across switch_to(): the task that resumes on this CPU releases it after
 * finish_task_switch(), with the IRQ state it saved itself (Linux
 * context_switch()). schedule() and a new task's schedule_tail() release it
 * with IRQs on (Linux raw_spin_rq_unlock_irq()): syscalls run with IRQs on
 * (PREEMPT_NONE, smp-scheduler-design.md D10), so schedule() is entered
 * with them on, and a new task enters its thread or its way back to
 * userspace with them on too; the user return masks them itself. A
 * multi-CPU build changes this handover in the core too (D1), not only
 * these helpers.
 */
static inline unsigned long rq_lock(void)
{
	return irq_save();
}

static inline void rq_unlock(unsigned long flags)
{
	irq_restore(flags);
}

static inline void rq_lock_irq(void)
{
	disable_interrupts();
}

static inline void rq_unlock_irq(void)
{
	enable_interrupts();
}

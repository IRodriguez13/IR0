/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: cfs.c
 * Description: UP CFS on one vruntime list; nice sets the weight, idle runs last.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "core.h"
#include <ir0/clock.h>
#include <ir0/process.h>
#include <string.h>

SCHED_POLICY_LINKED("cfs");

/*
 * One singly-linked queue of entities. Pick scans for the lowest vruntime;
 * equal vruntimes keep list order. There is no tree and no second policy.
 */

/* Same predicate as clock_system.c clock_comm_is_idle. Kept local. */
static int cfs_comm_is_idle(const char *comm)
{
	if (!comm)
		return 0;
	return (comm[0] == 'i' && comm[1] == 'd' && comm[2] == 'l' &&
		comm[3] == 'e' && comm[4] == '\0');
}

/*
 * nice 0 weighs 1024. Each +1 nice multiplies by 4/5, each -1 by 5/4,
 * in integer arithmetic. The result is at least 1. Read on every charge.
 */
static uint64_t cfs_weight(int nice)
{
	uint64_t weight = 1024;
	int step;

	if (nice > 19)
		nice = 19;
	else if (nice < -20)
		nice = -20;

	if (nice > 0)
	{
		for (step = 0; step < nice; step++)
			weight = (weight * 4u) / 5u;
	}
	else if (nice < 0)
	{
		for (step = 0; step < -nice; step++)
			weight = (weight * 5u) / 4u;
	}

	if (weight < 1)
		weight = 1;
	return weight;
}

/*
 * Minimum vruntime of queued fair tasks. Idle is not a peer: its vruntime
 * must not pin this value. An empty fair queue yields 0.
 */
static uint64_t cfs_min_vruntime(struct cfs_rq *cfs)
{
	struct sched_entity *walk;
	uint64_t min = 0;
	int seen = 0;

	for (walk = cfs->head; walk; walk = walk->next)
	{
		if (cfs_comm_is_idle(se_process(walk)->comm))
			continue;
		if (!seen || walk->vruntime < min)
		{
			min = walk->vruntime;
			seen = 1;
		}
	}
	return min;
}

static void cfs_unlink(struct cfs_rq *cfs, struct sched_entity *se)
{
	struct sched_entity *prev = NULL;
	struct sched_entity *walk;

	for (walk = cfs->head; walk; prev = walk, walk = walk->next)
	{
		if (walk != se)
			continue;
		if (prev)
			prev->next = se->next;
		else
			cfs->head = se->next;
		if (cfs->tail == se)
			cfs->tail = prev;
		se->next = NULL;
		return;
	}
}

/* Insert @se before @before, or at the tail when @before is NULL. */
static void cfs_insert_before(struct cfs_rq *cfs, struct sched_entity *se,
			      struct sched_entity *before)
{
	struct sched_entity *prev = NULL;
	struct sched_entity *walk;

	if (!before)
	{
		se->next = NULL;
		if (!cfs->head)
			cfs->head = se;
		else
			cfs->tail->next = se;
		cfs->tail = se;
		return;
	}

	for (walk = cfs->head; walk; prev = walk, walk = walk->next)
	{
		if (walk != before)
			continue;
		se->next = before;
		if (prev)
			prev->next = se;
		else
			cfs->head = se;
		return;
	}
}

/* Place @se first among tasks that share its vruntime. */
static void cfs_make_first_equal(struct cfs_rq *cfs, struct sched_entity *se)
{
	struct sched_entity *walk;

	cfs_unlink(cfs, se);
	for (walk = cfs->head; walk; walk = walk->next)
	{
		if (walk->vruntime == se->vruntime)
		{
			cfs_insert_before(cfs, se, walk);
			return;
		}
	}
	cfs_insert_before(cfs, se, NULL);
}

static void cfs_add_vruntime(struct sched_entity *se, uint64_t delta)
{
	process_t *p = se_process(se);

	if (delta == 0)
		return;
	if (p->state == PROCESS_BLOCKED || p->state == PROCESS_ZOMBIE)
		return;
	se->vruntime += (delta * 1024ull) / cfs_weight(p->sched_nice);
}

static void cfs_charge_running(struct cfs_rq *cfs)
{
	struct sched_entity *walk;
	uint64_t now = clock_get_tick_count();

	for (walk = cfs->head; walk; walk = walk->next)
	{
		uint64_t delta = 0;

		if (se_process(walk)->state != PROCESS_RUNNING)
			continue;
		if (now >= walk->last_charge)
			delta = now - walk->last_charge;
		cfs_add_vruntime(walk, delta);
		walk->last_charge = now;
	}
}

static int cfs_is_runnable(const process_t *p)
{
	return p->state == PROCESS_READY || p->state == PROCESS_RUNNING;
}

static process_t *cfs_choose(struct cfs_rq *cfs)
{
	struct sched_entity *walk;
	struct sched_entity *best = NULL;
	struct sched_entity *idle = NULL;

	for (walk = cfs->head; walk; walk = walk->next)
	{
		process_t *p = se_process(walk);

		if (!cfs_is_runnable(p))
			continue;
		if (cfs_comm_is_idle(p->comm))
		{
			if (!idle)
				idle = walk;
			continue;
		}
		if (!best || walk->vruntime < best->vruntime)
			best = walk;
	}
	if (best)
		return se_process(best);
	return idle ? se_process(idle) : NULL;
}

void policy_enqueue(struct rq *rq, process_t *p)
{
	struct sched_entity *se = &p->task.se;

	se->vruntime = cfs_min_vruntime(&rq->cfs);
	se->last_charge = clock_get_tick_count();
	cfs_insert_before(&rq->cfs, se, NULL);
}

void policy_dequeue(struct rq *rq, process_t *p)
{
	cfs_unlink(&rq->cfs, &p->task.se);
}

process_t *policy_pick_next(struct rq *rq)
{
	process_t *next;

	cfs_charge_running(&rq->cfs);
	next = cfs_choose(&rq->cfs);
	/*
	 * A task that waited READY must not be charged for the wait on the
	 * pick that follows this dispatch.
	 */
	if (next && next->state != PROCESS_RUNNING)
		next->task.se.last_charge = clock_get_tick_count();
	return next;
}

int policy_nr_runnable(struct rq *rq)
{
	struct sched_entity *walk;
	int count = 0;

	for (walk = rq->cfs.head; walk; walk = walk->next)
	{
		if (cfs_is_runnable(se_process(walk)))
			count++;
	}
	return count;
}

void policy_promote(struct rq *rq, process_t *p)
{
	struct sched_entity *se = &p->task.se;

	se->vruntime = cfs_min_vruntime(&rq->cfs);
	/*
	 * The sleep is not CPU time. The next charge starts when this task
	 * is dispatched, not at the tick where it last ran.
	 */
	se->last_charge = clock_get_tick_count();
	cfs_make_first_equal(&rq->cfs, se);
}

const char *sched_policy_name(void)
{
	return "cfs";
}

/*
 * Boot selftest on a private rq with stack tasks, never switched. Charge
 * one READY task by an explicit delta; the next pick must be the other.
 * Promote the heavy task and the following pick must return it. Then the
 * queue is empty.
 */
int sched_selftest(void)
{
	struct rq rq;
	process_t light;
	process_t heavy;
	int rc = 0;

	memset(&rq, 0, sizeof(rq));
	memset(&light, 0, sizeof(light));
	memset(&heavy, 0, sizeof(heavy));
	light.state = PROCESS_READY;
	heavy.state = PROCESS_READY;

	policy_enqueue(&rq, &light);
	policy_enqueue(&rq, &heavy);
	cfs_add_vruntime(&heavy.task.se, 100000ull);

	if (policy_pick_next(&rq) != &light)
		rc = -1;
	policy_promote(&rq, &heavy);
	if (policy_pick_next(&rq) != &heavy)
		rc = -1;

	policy_dequeue(&rq, &light);
	policy_dequeue(&rq, &heavy);
	if (rq.cfs.head || rq.cfs.tail || policy_nr_runnable(&rq) != 0)
		rc = -1;
	return rc;
}

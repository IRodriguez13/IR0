/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: cfs.c
 * Description: CFS on a vruntime red-black tree; nice sets the weight.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "core.h"
#include <ir0/clock.h>
#include <ir0/process.h>
#include <string.h>

/* The boot selftest of the tree (policy_selftest()). */
#define CFS_TEST_TASKS 12
#define CFS_TEST_ROUNDS 3000

SCHED_POLICY_LINKED("cfs");

/*
 * The queued entities in a red-black tree by vruntime, so a pick, a queue
 * and a charge cost O(log n) (Linux CFS). The running task stays queued.
 * Equal vruntimes keep the order they came in; a promoted task goes first
 * among them. The idle task is not queued: it runs when nothing here is
 * runnable.
 */

/*
 * nice 0 weighs 1024. Each +1 nice multiplies by 4/5, each -1 by 5/4,
 * in integer arithmetic. The result is at least 1. Read on every charge.
 * SCHED_IDLE weighs 3 whatever its nice (Linux WEIGHT_IDLEPRIO).
 */
static uint64_t cfs_weight(const process_t *p)
{
	uint64_t weight = 1024;
	int nice = p->sched_nice;
	int step;

	if (p->sched_policy == SCHED_IDLE)
		return 3;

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

static struct sched_entity *cfs_se(const struct rb_node *node)
{
	return node ? rb_entry(node, struct sched_entity, run_node) : NULL;
}

/* Queue @se after the entities of equal vruntime, or before them when @first. */
static void cfs_insert(struct cfs_rq *cfs, struct sched_entity *se, int first)
{
	struct rb_node **link = &cfs->tasks.rb_node;
	struct rb_node *parent = NULL;

	while (*link)
	{
		const struct sched_entity *at = cfs_se(*link);

		parent = *link;
		if (se->vruntime < at->vruntime || (first && se->vruntime == at->vruntime))
			link = &parent->rb_left;
		else
			link = &parent->rb_right;
	}
	rb_link_node(&se->run_node, parent, link);
	rb_insert(&se->run_node, &cfs->tasks);
}

static void cfs_unlink(struct cfs_rq *cfs, struct sched_entity *se)
{
	rb_erase(&se->run_node, &cfs->tasks);
	if (cfs->running == se)
		cfs->running = NULL;
}

/* Minimum vruntime of the queued tasks; an empty queue yields 0. */
static uint64_t cfs_min_vruntime(const struct cfs_rq *cfs)
{
	const struct sched_entity *first = cfs_se(rb_first(&cfs->tasks));

	return first ? first->vruntime : 0;
}

static void cfs_add_vruntime(struct sched_entity *se, uint64_t delta)
{
	process_t *p = se_process(se);

	if (delta == 0)
		return;
	if (p->state == PROCESS_BLOCKED || p->state == PROCESS_ZOMBIE)
		return;
	se->vruntime += (delta * 1024ull) / cfs_weight(p);
}

/* Charge @delta ticks to queued @se, after the entities it now equals. */
static void cfs_charge(struct cfs_rq *cfs, struct sched_entity *se, uint64_t delta)
{
	if (delta == 0)
		return;
	rb_erase(&se->run_node, &cfs->tasks);
	cfs_add_vruntime(se, delta);
	cfs_insert(cfs, se, 0);
}

/* Charge the task that ran since the last pick. */
static void cfs_charge_running(struct cfs_rq *cfs)
{
	struct sched_entity *se = cfs->running;
	uint64_t now = clock_get_tick_count();
	uint64_t delta = 0;

	if (!se || se_process(se)->state != PROCESS_RUNNING)
		return;
	if (now >= se->last_charge)
		delta = now - se->last_charge;
	se->last_charge = now;
	cfs_charge(cfs, se, delta);
}

static int cfs_is_runnable(const process_t *p)
{
	return p->state == PROCESS_READY || p->state == PROCESS_RUNNING;
}

/* The leftmost runnable: a queued task that is not is one going to sleep. */
static process_t *cfs_choose(struct cfs_rq *cfs)
{
	struct rb_node *node;

	for (node = rb_first(&cfs->tasks); node; node = rb_next(node))
	{
		if (cfs_is_runnable(se_process(cfs_se(node))))
			return se_process(cfs_se(node));
	}
	return NULL;
}

void policy_enqueue(struct rq *rq, process_t *p)
{
	struct sched_entity *se = &p->task.se;

	se->vruntime = cfs_min_vruntime(&rq->cfs);
	se->last_charge = clock_get_tick_count();
	cfs_insert(&rq->cfs, se, 0);
}

void policy_dequeue(struct rq *rq, process_t *p)
{
	cfs_unlink(&rq->cfs, &p->task.se);
}

void policy_put_prev(struct rq *rq)
{
	cfs_charge_running(&rq->cfs);
	rq->cfs.running = NULL;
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
	rq->cfs.running = next ? &next->task.se : NULL;
	return next;
}

/* The task furthest from running here, the most vruntime first (Linux detach_tasks()). */
process_t *policy_pick_migratable(struct rq *rq, unsigned int cpu)
{
	struct rb_node *node;

	for (node = rb_last(&rq->cfs.tasks); node; node = rb_prev(node))
	{
		if (can_migrate_task(se_process(cfs_se(node)), cpu))
			return se_process(cfs_se(node));
	}
	return NULL;
}

int policy_nr_runnable(struct rq *rq)
{
	struct rb_node *node;
	int count = 0;

	for (node = rb_first(&rq->cfs.tasks); node; node = rb_next(node))
	{
		if (cfs_is_runnable(se_process(cfs_se(node))))
			count++;
	}
	return count;
}

void policy_promote(struct rq *rq, process_t *p)
{
	struct sched_entity *se = &p->task.se;

	if (!p->task.on_rq)
		return;
	rb_erase(&se->run_node, &rq->cfs.tasks);
	se->vruntime = cfs_min_vruntime(&rq->cfs);
	/*
	 * The sleep is not CPU time. The next charge starts when this task
	 * is dispatched, not at the tick where it last ran.
	 */
	se->last_charge = clock_get_tick_count();
	cfs_insert(&rq->cfs, se, 1);
}

const char *sched_policy_name(void)
{
	return "cfs";
}
/* The selftest's reference: the queue as an array scan by (vruntime, order). */
struct cfs_test_slot
{
	int queued;
	long order;
};

static process_t cfs_test_task[CFS_TEST_TASKS];
static struct cfs_test_slot cfs_test_slot[CFS_TEST_TASKS];

static int cfs_test_before(int a, int b)
{
	uint64_t va = cfs_test_task[a].task.se.vruntime;
	uint64_t vb = cfs_test_task[b].task.se.vruntime;

	if (va != vb)
		return va < vb;
	return cfs_test_slot[a].order < cfs_test_slot[b].order;
}

static int cfs_test_first(void)
{
	int best = -1;
	int i;

	for (i = 0; i < CFS_TEST_TASKS; i++)
	{
		if (cfs_test_slot[i].queued && (best < 0 || cfs_test_before(i, best)))
			best = i;
	}
	return best;
}

/*
 * Random queue, dequeue, promote and charge on a private rq against the
 * array reference: every pick must be its first, and the leftmost its
 * minimum. Nothing runs, so no charge comes from the clock.
 */
static int cfs_test_tree(void)
{
	struct rq rq;
	uint32_t seed = 12345u;
	long seq = 0;
	int round;
	int i;

	memset(&rq, 0, sizeof(rq));
	memset(cfs_test_task, 0, sizeof(cfs_test_task));
	memset(cfs_test_slot, 0, sizeof(cfs_test_slot));
	for (i = 0; i < CFS_TEST_TASKS; i++)
	{
		cfs_test_task[i].state = PROCESS_READY;
		cfs_test_task[i].sched_nice = (int)(i % 11) - 5;
	}
	for (round = 0; round < CFS_TEST_ROUNDS; round++)
	{
		process_t *p;
		int want;
		int op;

		seed = seed * 1103515245u + 12345u;
		i = (int)((seed >> 16) % CFS_TEST_TASKS);
		op = (int)((seed >> 8) % 5);
		p = &cfs_test_task[i];
		if (!cfs_test_slot[i].queued)
		{
			policy_enqueue(&rq, p);
			p->task.on_rq = 1;
			cfs_test_slot[i].queued = 1;
			cfs_test_slot[i].order = ++seq;
		}
		else if (op == 0)
		{
			policy_dequeue(&rq, p);
			p->task.on_rq = 0;
			cfs_test_slot[i].queued = 0;
		}
		else if (op == 1)
		{
			policy_promote(&rq, p);
			cfs_test_slot[i].order = -(++seq);
		}
		else
		{
			cfs_charge(&rq.cfs, &p->task.se, (seed >> 4) % 7);
			if ((seed >> 4) % 7)
				cfs_test_slot[i].order = ++seq;
		}
		want = cfs_test_first();
		if (policy_pick_next(&rq) != (want < 0 ? NULL : &cfs_test_task[want]))
			return -1;
		if (cfs_min_vruntime(&rq.cfs) !=
		    (want < 0 ? 0 : cfs_test_task[want].task.se.vruntime))
			return -1;
	}
	for (i = 0; i < CFS_TEST_TASKS; i++)
	{
		if (cfs_test_slot[i].queued)
			policy_dequeue(&rq, &cfs_test_task[i]);
	}
	return rq.cfs.tasks.rb_node ? -1 : 0;
}

/*
 * Boot selftest on a private rq with stack tasks, never switched. Charge
 * one READY task by an explicit delta; the next pick must be the other.
 * Promote the heavy task and the following pick must return it. Then the
 * queue is empty. Then the tree against its array reference.
 */
int policy_selftest(void)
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
	light.task.on_rq = 1;
	policy_enqueue(&rq, &heavy);
	heavy.task.on_rq = 1;
	cfs_add_vruntime(&heavy.task.se, 100000ull);

	if (policy_pick_next(&rq) != &light)
		rc = -1;
	policy_promote(&rq, &heavy);
	if (policy_pick_next(&rq) != &heavy)
		rc = -1;

	policy_dequeue(&rq, &light);
	policy_dequeue(&rq, &heavy);
	if (rq.cfs.tasks.rb_node || policy_nr_runnable(&rq) != 0)
		rc = -1;
	if (cfs_test_tree() != 0)
		rc = -1;
	return rc;
}

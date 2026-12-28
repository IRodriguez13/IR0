/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: rr.c
 * Description: IR0 Kernel - Round-Robin Scheduler
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "core.h"
#include <ir0/process.h>
#include <string.h>

SCHED_POLICY_LINKED("rr");

/*
 * The ready list is singly linked (head -> ... -> tail, next = NULL).
 * Advance wraps with `next ? next : head`; it is not a circular queue.
 */

/*
 * Bound a pick walk if the list is dirty with zombies/blocked tasks.
 * Prevents livelock; not a statement about maximum process count.
 */
#define RR_MAX_PICK_ATTEMPTS 100

static int rr_runnable(const process_t *p)
{
	return p->state != PROCESS_ZOMBIE && p->state != PROCESS_BLOCKED;
}

/* Append @p at the tail: FIFO order. O(1), no allocation. */
void policy_enqueue(struct rq *rq, process_t *p)
{
	struct sched_entity *se = &p->task.se;

	se->next = NULL;
	if (!rq->rr.head)
		rq->rr.head = se;
	else
		rq->rr.tail->next = se;
	rq->rr.tail = se;
}

void policy_dequeue(struct rq *rq, process_t *p)
{
	struct sched_entity *se = &p->task.se;
	struct sched_entity *prev = NULL;
	struct sched_entity *walk;

	for (walk = rq->rr.head; walk; prev = walk, walk = walk->next)
	{
		if (walk != se)
			continue;
		if (prev)
			prev->next = se->next;
		else
			rq->rr.head = se->next;
		if (rq->rr.tail == se)
			rq->rr.tail = prev;
		/*
		 * The pick advances before selecting: step the cursor back so
		 * the task after the removed one is the next candidate (NULL
		 * picks the head).
		 */
		if (rq->rr.curr == se)
			rq->rr.curr = prev;
		se->next = NULL;
		return;
	}
}

/* Turns are counted, not time: a task that is preempted used its own. */
void policy_put_prev(struct rq *rq)
{
	(void)rq;
}

process_t *policy_pick_next(struct rq *rq)
{
	struct rr_rq *rr = &rq->rr;
	process_t *next = NULL;
	int attempts = 0;

	if (!rr->head)
		return NULL;

	if (!rr->curr)
		rr->curr = rr->head;
	else
		rr->curr = rr->curr->next ? rr->curr->next : rr->head;

	while (attempts < RR_MAX_PICK_ATTEMPTS)
	{
		next = se_process(rr->curr);
		if (rr_runnable(next))
			return next;
		rr->curr = rr->curr->next ? rr->curr->next : rr->head;
		attempts++;
	}
	return NULL;
}

process_t *policy_pick_migratable(struct rq *rq, unsigned int cpu)
{
	struct sched_entity *walk;

	for (walk = rq->rr.head; walk; walk = walk->next)
	{
		if (can_migrate_task(se_process(walk), cpu))
			return se_process(walk);
	}
	return NULL;
}

int policy_nr_runnable(struct rq *rq)
{
	struct sched_entity *walk;
	int count = 0;

	for (walk = rq->rr.head; walk; walk = walk->next)
	{
		process_t *p = se_process(walk);

		if (p->state == PROCESS_READY || p->state == PROCESS_RUNNING)
			count++;
	}
	return count;
}

void policy_promote(struct rq *rq, process_t *p)
{
	struct sched_entity *se = &p->task.se;
	struct sched_entity *prev = NULL;
	struct sched_entity *walk;

	for (walk = rq->rr.head; walk; prev = walk, walk = walk->next)
	{
		if (walk == se)
		{
			/*
			 * The pick advances the cursor before selecting: point
			 * at the predecessor so @p is the next candidate.
			 */
			rq->rr.curr = prev ? prev : rq->rr.tail;
			return;
		}
	}
}

const char *sched_policy_name(void)
{
	return "round_robin";
}

/*
 * Boot selftest on a private rq with stack tasks, never switched: the
 * pick rotates in FIFO order, skips a blocked task and starts from a
 * promoted one.
 */
int policy_selftest(void)
{
	struct rq rq;
	process_t a;
	process_t b;
	process_t c;
	int rc = 0;

	memset(&rq, 0, sizeof(rq));
	memset(&a, 0, sizeof(a));
	memset(&b, 0, sizeof(b));
	memset(&c, 0, sizeof(c));
	a.state = PROCESS_READY;
	b.state = PROCESS_READY;
	c.state = PROCESS_BLOCKED;

	policy_enqueue(&rq, &a);
	policy_enqueue(&rq, &b);
	policy_enqueue(&rq, &c);
	if (policy_nr_runnable(&rq) != 2)
		rc = -1;
	if (policy_pick_next(&rq) != &a || policy_pick_next(&rq) != &b ||
	    policy_pick_next(&rq) != &a)
		rc = -1;
	policy_promote(&rq, &b);
	if (policy_pick_next(&rq) != &b)
		rc = -1;
	policy_dequeue(&rq, &a);
	policy_dequeue(&rq, &b);
	policy_dequeue(&rq, &c);
	if (rq.rr.head || rq.rr.tail || policy_nr_runnable(&rq) != 0)
		rc = -1;
	return rc;
}

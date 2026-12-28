/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: prio.c
 * Description: Fixed priority-band runqueues (RR within band); not CFS.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "core.h"
#include <ir0/process.h>
#include <string.h>

SCHED_POLICY_LINKED("prio");

/*
 * nice(2) is a proportional CPU-share hint, not a real-time scheduling
 * class.  Always selecting the highest non-empty band lets a process which
 * lowers its nice value by one starve every ordinary task (a display
 * server that does so at startup left every client runnable forever).
 * Keep the responsive priority preference, but periodically service one
 * lower runnable band and rotate that relief across all lower bands.
 */
/* One preferred dispatch followed by one rotating lower-band dispatch gives
 * nice -1 a modest bias while keeping interactive peers responsive on UP. */
#define PRIO_PREFERRED_RUNS 1

static int prio_clamp(int prio)
{
	if (prio < 0)
		return 0;
	if (prio > IR0_SCHED_PRIO_MAX)
		return IR0_SCHED_PRIO_MAX;
	return prio;
}

static int prio_band_of(const process_t *p)
{
	return prio_clamp(p->sched_prio);
}

static int prio_runnable(const process_t *p)
{
	return p->state != PROCESS_ZOMBIE && p->state != PROCESS_BLOCKED;
}

void policy_enqueue(struct rq *rq, process_t *p)
{
	struct prio_band *band = &rq->prio.band[prio_band_of(p)];
	struct sched_entity *se = &p->task.se;

	se->next = NULL;
	if (!band->head)
		band->head = se;
	else
		band->tail->next = se;
	band->tail = se;
}

/*
 * Search every band: sched_prio may have changed since the enqueue (the
 * setpriority path dequeues and enqueues again, but stay robust).
 */
void policy_dequeue(struct rq *rq, process_t *p)
{
	struct sched_entity *se = &p->task.se;
	int b;

	for (b = 0; b < IR0_SCHED_PRIO_BANDS; b++)
	{
		struct prio_band *band = &rq->prio.band[b];
		struct sched_entity *prev = NULL;
		struct sched_entity *walk;

		for (walk = band->head; walk; prev = walk, walk = walk->next)
		{
			if (walk != se)
				continue;
			if (prev)
				prev->next = se->next;
			else
				band->head = se->next;
			if (band->tail == se)
				band->tail = prev;
			/*
			 * The pick advances before selecting: step the cursor
			 * back so the next task is not skipped.
			 */
			if (band->curr == se)
				band->curr = prev;
			se->next = NULL;
			return;
		}
	}
}

static process_t *prio_pick_from_band(struct prio_band *band)
{
	struct sched_entity *start;
	struct sched_entity *walk;
	int attempts = 0;

	if (!band->head)
		return NULL;

	if (!band->curr)
		band->curr = band->head;
	else if (band->curr->next)
		band->curr = band->curr->next;
	else
		band->curr = band->head;

	start = band->curr;
	walk = start;
	do
	{
		process_t *cand = se_process(walk);

		if (prio_runnable(cand))
		{
			band->curr = walk;
			return cand;
		}
		walk = walk->next ? walk->next : band->head;
		attempts++;
	} while (walk != start && attempts < 64);
	return NULL;
}

/* True when the band has a task pick would return. Does not move the cursor. */
static int prio_band_has_runnable(const struct prio_band *band)
{
	struct sched_entity *walk;

	for (walk = band->head; walk; walk = walk->next)
	{
		if (prio_runnable(se_process(walk)))
			return 1;
	}
	return 0;
}

/* Turns are counted, not time: a task that is preempted used its own. */
void policy_put_prev(struct rq *rq)
{
	(void)rq;
}

process_t *policy_pick_next(struct rq *rq)
{
	struct prio_rq *pq = &rq->prio;
	process_t *next;
	int highest;
	int b;

	for (highest = IR0_SCHED_PRIO_MAX; highest >= 0; highest--)
		if (prio_band_has_runnable(&pq->band[highest]))
			break;
	if (highest < 0)
		return NULL;

	/* A preferred task commonly blocks for a few ticks on a full pipe/socket.
	 * Do not reset its budget merely because a lower band ran while it slept:
	 * doing so lets wake/sleep loops evade the starvation bound forever. */
	if (pq->preferred_band < highest)
	{
		pq->preferred_band = highest;
		pq->preferred_runs = 0;
		pq->relief_band = highest - 1;
	}

	/*
	 * Relief must not commit the preferred band's RR cursor. pick_from_band()
	 * advances before it selects, so probing the preferred band and then
	 * returning a lower one skipped that task on every later turn. A woken
	 * sleeper sharing the preferred band with a spinner never ran again.
	 */
	if (pq->preferred_runs >= PRIO_PREFERRED_RUNS && highest > 0)
	{
		if (pq->relief_band < 0 || pq->relief_band >= highest)
			pq->relief_band = highest - 1;
		for (b = 0; b < highest; b++)
		{
			int candidate = pq->relief_band;

			pq->relief_band--;
			if (pq->relief_band < 0)
				pq->relief_band = highest - 1;
			next = prio_pick_from_band(&pq->band[candidate]);
			if (next)
			{
				pq->preferred_runs = 0;
				return next;
			}
		}
	}

	pq->preferred_runs++;
	return prio_pick_from_band(&pq->band[highest]);
}

process_t *policy_pick_migratable(struct rq *rq, unsigned int cpu)
{
	struct sched_entity *walk;
	int b;

	for (b = IR0_SCHED_PRIO_MAX; b >= 0; b--)
	{
		for (walk = rq->prio.band[b].head; walk; walk = walk->next)
		{
			if (can_migrate_task(se_process(walk), cpu))
				return se_process(walk);
		}
	}
	return NULL;
}

int policy_nr_runnable(struct rq *rq)
{
	struct sched_entity *walk;
	int count = 0;
	int b;

	for (b = 0; b < IR0_SCHED_PRIO_BANDS; b++)
	{
		for (walk = rq->prio.band[b].head; walk; walk = walk->next)
		{
			process_t *p = se_process(walk);

			if (p->state == PROCESS_READY || p->state == PROCESS_RUNNING)
				count++;
		}
	}
	return count;
}

void policy_promote(struct rq *rq, process_t *p)
{
	struct prio_band *band = &rq->prio.band[prio_band_of(p)];
	struct sched_entity *se = &p->task.se;
	struct sched_entity *prev = NULL;
	struct sched_entity *walk;

	for (walk = band->head; walk; prev = walk, walk = walk->next)
	{
		if (walk == se)
		{
			/* prio_pick_from_band() advances before selecting. */
			band->curr = prev ? prev : band->tail;
			return;
		}
	}
}

/*
 * Boot selftest on a private rq with stack tasks, never switched: the
 * higher band is picked first when both are READY, and the lower band
 * still runs within a few picks.
 */
int policy_selftest(void)
{
	struct rq rq;
	process_t lo;
	process_t hi;
	int saw_lo = 0;
	int rc = 0;
	int i;

	memset(&rq, 0, sizeof(rq));
	memset(&lo, 0, sizeof(lo));
	memset(&hi, 0, sizeof(hi));
	lo.state = PROCESS_READY;
	hi.state = PROCESS_READY;
	lo.sched_prio = 1;
	hi.sched_prio = 6;

	policy_enqueue(&rq, &lo);
	policy_enqueue(&rq, &hi);
	if (policy_pick_next(&rq) != &hi)
		rc = -1;
	for (i = 0; i < PRIO_PREFERRED_RUNS + 2; i++)
	{
		if (policy_pick_next(&rq) == &lo)
			saw_lo = 1;
	}
	if (!saw_lo)
		rc = -1;
	policy_dequeue(&rq, &lo);
	policy_dequeue(&rq, &hi);
	if (policy_nr_runnable(&rq) != 0)
		rc = -1;
	return rc;
}

const char *sched_policy_name(void)
{
	return "priority";
}

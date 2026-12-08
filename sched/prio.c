/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: backend.c
 * Description: Fixed priority-band runqueues (RR within band); not CFS.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "core.h"
#include <ir0/process.h>
#include <ir0/kmem.h>
#include <ir0/problems.h>
#include <string.h>

SCHED_POLICY_LINKED("prio");

typedef struct prio_task
{
	process_t *process;
	struct prio_task *next;
} prio_task_t;

typedef struct prio_band
{
	prio_task_t *head;
	prio_task_t *tail;
	prio_task_t *curr; /* last selected in this band (RR cursor) */
} prio_band_t;

static prio_band_t prio_bands[IR0_SCHED_PRIO_BANDS];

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
static int prio_preferred_band = -1;
static unsigned prio_preferred_runs;
static int prio_relief_band = -1;

static int prio_clamp(int prio)
{
	if (prio < 0)
		return 0;
	if (prio > IR0_SCHED_PRIO_MAX)
		return IR0_SCHED_PRIO_MAX;
	return prio;
}

static int prio_band_of(process_t *proc)
{
	if (!proc)
		return IR0_SCHED_PRIO_DEFAULT;
	return prio_clamp(proc->sched_prio);
}

static int prio_already_queued(process_t *proc)
{
	int b;
	prio_task_t *scan;

	for (b = 0; b < IR0_SCHED_PRIO_BANDS; b++)
	{
		for (scan = prio_bands[b].head; scan; scan = scan->next)
		{
			if (scan->process == proc)
				return 1;
		}
	}
	return 0;
}

void sched_add(process_t *proc)
{
	prio_task_t *node;
	prio_band_t *band;
	unsigned long irq_flags;
	int b;

	if (!proc)
		return;

	node = kmalloc(sizeof(prio_task_t));
	if (!node)
	{
		BUG_ON(1);
		return;
	}

	node->process = proc;
	node->next = NULL;
	b = prio_band_of(proc);

	irq_flags = rq_lock();

	if (prio_already_queued(proc))
	{
		process_set_sched_state(proc, PROCESS_READY);
		rq_unlock(irq_flags);
		kfree(node);
		return;
	}

	band = &prio_bands[b];
	if (!band->head)
		band->head = band->tail = node;
	else
	{
		band->tail->next = node;
		band->tail = node;
	}
	proc->task.on_rq = 1;

	process_set_sched_state(proc, PROCESS_READY);
	rq_unlock(irq_flags);
}

void sched_remove(process_t *proc)
{
	prio_task_t *cur;
	prio_task_t *prev;
	unsigned long irq_flags;
	int b;

	if (!proc)
		return;

	irq_flags = rq_lock();

	for (b = 0; b < IR0_SCHED_PRIO_BANDS; b++)
	{
		prev = NULL;
		cur = prio_bands[b].head;
		while (cur)
		{
			if (cur->process == proc)
			{
				if (prev)
					prev->next = cur->next;
				else
					prio_bands[b].head = cur->next;

				if (cur == prio_bands[b].tail)
					prio_bands[b].tail = prev;

				if (prio_bands[b].curr == cur)
					prio_bands[b].curr = cur->next;

				proc->task.on_rq = 0;
				kfree(cur);
				rq_unlock(irq_flags);
				return;
			}
			prev = cur;
			cur = cur->next;
		}
	}

	rq_unlock(irq_flags);
}

static process_t *priority_pick_from_band(int b)
{
	int attempts;
	prio_task_t *start;
	prio_task_t *walk;
	process_t *cand;

	if (b < 0 || b >= IR0_SCHED_PRIO_BANDS || !prio_bands[b].head)
		return NULL;

	if (!prio_bands[b].curr)
		prio_bands[b].curr = prio_bands[b].head;
	else if (prio_bands[b].curr->next)
		prio_bands[b].curr = prio_bands[b].curr->next;
	else
		prio_bands[b].curr = prio_bands[b].head;

	start = prio_bands[b].curr;
	walk = start;
	attempts = 0;
	do
	{
		cand = walk ? walk->process : NULL;
		if (cand && cand->state != PROCESS_ZOMBIE &&
		    cand->state != PROCESS_BLOCKED)
		{
			prio_bands[b].curr = walk;
			return cand;
		}
		walk = walk->next ? walk->next : prio_bands[b].head;
		attempts++;
	} while (walk && walk != start && attempts < 64);
	return NULL;
}

/* True when the band has a task pick would return. Does not move the cursor. */
static int priority_band_has_runnable(int b)
{
	prio_task_t *walk;

	if (b < 0 || b >= IR0_SCHED_PRIO_BANDS || !prio_bands[b].head)
		return 0;

	for (walk = prio_bands[b].head; walk; walk = walk->next)
	{
		process_t *cand = walk->process;

		if (cand && cand->state != PROCESS_ZOMBIE &&
		    cand->state != PROCESS_BLOCKED)
			return 1;
	}
	return 0;
}

static process_t *priority_pick_next(void)
{
	process_t *next;
	int highest;
	int b;

	for (highest = IR0_SCHED_PRIO_MAX; highest >= 0; highest--)
		if (priority_band_has_runnable(highest))
			break;
	if (highest < 0)
		return NULL;

	/* A preferred task commonly blocks for a few ticks on a full pipe/socket.
	 * Do not reset its budget merely because a lower band ran while it slept:
	 * doing so lets wake/sleep loops evade the starvation bound forever. */
	if (prio_preferred_band < highest)
	{
		prio_preferred_band = highest;
		prio_preferred_runs = 0;
		prio_relief_band = highest - 1;
	}

	/*
	 * Relief must not commit the preferred band's RR cursor. pick_from_band()
	 * advances before it selects, so probing the preferred band and then
	 * returning a lower one skipped that task on every later turn. A woken
	 * sleeper sharing the preferred band with a spinner never ran again.
	 */
	if (prio_preferred_runs >= PRIO_PREFERRED_RUNS && highest > 0)
	{
		if (prio_relief_band < 0 || prio_relief_band >= highest)
			prio_relief_band = highest - 1;
		for (b = 0; b < highest; b++)
		{
			int candidate = prio_relief_band;

			prio_relief_band--;
			if (prio_relief_band < 0)
				prio_relief_band = highest - 1;
			if ((next = priority_pick_from_band(candidate)) != NULL)
			{
				prio_preferred_runs = 0;
				return next;
			}
		}
	}

	prio_preferred_runs++;
	return priority_pick_from_band(highest);
}

process_t *sched_pick_next(void)
{
	process_t *next;
	unsigned long irq_flags = rq_lock();

	next = priority_pick_next();
	rq_unlock(irq_flags);
	return next;
}

int sched_count_runnable(void)
{
	int b;
	int count = 0;
	prio_task_t *walk;
	unsigned long irq_flags = rq_lock();

	for (b = 0; b < IR0_SCHED_PRIO_BANDS; b++)
	{
		for (walk = prio_bands[b].head; walk; walk = walk->next)
		{
			if (walk->process &&
			    (walk->process->state == PROCESS_READY ||
			     walk->process->state == PROCESS_RUNNING))
				count++;
		}
	}

	rq_unlock(irq_flags);
	return count;
}

void sched_promote(process_t *proc)
{
	int b;
	prio_task_t *walk;
	prio_task_t *prev = NULL;
	unsigned long irq_flags;

	if (!proc)
		return;

	irq_flags = rq_lock();
	b = prio_band_of(proc);
	for (walk = prio_bands[b].head; walk; walk = walk->next)
	{
		if (walk->process == proc)
		{
			/* priority_pick_from_band() advances before selecting. */
			prio_bands[b].curr = prev ? prev : prio_bands[b].tail;
			process_set_sched_state(proc, PROCESS_READY);
			break;
		}
		prev = walk;
	}
	rq_unlock(irq_flags);
}

/*
 * Boot selftest: higher band must be picked before a lower band when both READY.
 * Uses stack-backed process_t stubs (never scheduled for real).
 */
int sched_selftest(void)
{
	process_t lo;
	process_t hi;
	process_t *pick;
	int saw_lo = 0;
	int i;
	unsigned long irq_flags;

	memset(&lo, 0, sizeof(lo));
	memset(&hi, 0, sizeof(hi));
	lo.state = PROCESS_READY;
	hi.state = PROCESS_READY;
	lo.sched_prio = 1;
	hi.sched_prio = 6;
	lo.task.pid = 9001;
	hi.task.pid = 9002;

	sched_add(&lo);
	sched_add(&hi);

	irq_flags = rq_lock();
	pick = priority_pick_next();
	if (pick != &hi)
	{
		rq_unlock(irq_flags);
		sched_remove(&lo);
		sched_remove(&hi);
		return -1;
	}
	for (i = 0; i < PRIO_PREFERRED_RUNS + 2; i++)
	{
		pick = priority_pick_next();
		if (pick == &lo)
			saw_lo = 1;
	}
	rq_unlock(irq_flags);

	sched_remove(&lo);
	sched_remove(&hi);

	if (!saw_lo)
		return -1;
	if (sched_count_runnable() != 0)
		return -1;
	return 0;
}

const char *sched_policy_name(void)
{
	return "priority";
}

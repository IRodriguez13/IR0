/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: rt.c
 * Description: The real-time class, SCHED_FIFO and SCHED_RR, above whichever
 *              fair policy is linked (Linux kernel/sched/rt.c).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "core.h"
#include <ir0/clock.h>

/*
 * Of each second, the most a CPU gives real-time tasks while others wait
 * (Linux sched_rt_period_us and sched_rt_runtime_us): one that never sleeps
 * would otherwise take the machine from who could stop it.
 */
#define RT_PERIOD_TICKS ((uint64_t)CONFIG_TICK_RATE_HZ)
#define RT_RUNTIME_TICKS (RT_PERIOD_TICKS * 95 / 100)

/*
 * The queued tasks in a red-black tree, the highest priority leftmost and
 * equal ones in the order they were queued. The running task keeps its place:
 * one preempted goes on before its equals.
 */

static process_t *rt_process(const struct rb_node *node)
{
	return node ? se_process(rb_entry(node, struct sched_entity, run_node)) : NULL;
}

void rt_enqueue(struct rt_rq *rt, process_t *p, int first)
{
	struct rb_node **link = &rt->tasks.rb_node;
	struct rb_node *parent = NULL;

	while (*link)
	{
		parent = *link;
		if (p->rt_priority > rt_process(parent)->rt_priority ||
		    (first && p->rt_priority == rt_process(parent)->rt_priority))
			link = &parent->rb_left;
		else
			link = &parent->rb_right;
	}
	rb_link_node(&p->task.se.run_node, parent, link);
	rb_insert(&p->task.se.run_node, &rt->tasks);
	atomic_set(&rt->highest, rt_process(rb_first(&rt->tasks))->rt_priority);
}

void rt_dequeue(struct rt_rq *rt, process_t *p)
{
	const process_t *first;

	rb_erase(&p->task.se.run_node, &rt->tasks);
	first = rt_process(rb_first(&rt->tasks));
	atomic_set(&rt->highest, first ? first->rt_priority : 0);
}

int rt_nr_runnable(const struct rt_rq *rt)
{
	const struct rb_node *node;
	int count = 0;

	for (node = rb_first(&rt->tasks); node; node = rb_next(node))
	{
		if (rt_process(node)->state != PROCESS_BLOCKED)
			count++;
	}
	return count;
}

process_t *rt_pick_next(struct rt_rq *rt)
{
	const struct rb_node *node;

	for (node = rb_first(&rt->tasks); node; node = rb_next(node))
	{
		process_t *p = rt_process(node);

		if (p->state == PROCESS_READY || p->state == PROCESS_RUNNING)
			return p;
	}
	return NULL;
}

process_t *rt_pick_migratable(struct rt_rq *rt, unsigned int cpu)
{
	const struct rb_node *node;

	for (node = rb_first(&rt->tasks); node; node = rb_next(node))
	{
		if (can_migrate_task(rt_process(node), cpu))
			return rt_process(node);
	}
	return NULL;
}

int rt_throttled(struct rt_rq *rt, uint64_t now)
{
	if (now - rt->period_start >= RT_PERIOD_TICKS)
	{
		rt->period_start = now;
		rt->time = 0;
	}
	return rt->time >= RT_RUNTIME_TICKS;
}

int rt_tick(struct rt_rq *rt, process_t *curr, uint64_t ticks)
{
	int throttled = rt_throttled(rt, clock_get_tick_count());

	rt->time += ticks;
	if (curr->sched_policy == SCHED_RR)
	{
		curr->rt_slice += (uint32_t)ticks;
		if (curr->rt_slice >= RT_SLICE_TICKS)
		{
			curr->rt_slice = 0;
			rt_dequeue(rt, curr);
			rt_enqueue(rt, curr, 0);
			return 1;
		}
	}
	return throttled || rt->time >= RT_RUNTIME_TICKS;
}

/* Boot selftest on a private queue; nothing here runs. */
int rt_selftest(void)
{
	static process_t task[3];
	static struct rt_rq rt;
	int rc = 0;
	int i;

	for (i = 0; i < 3; i++)
	{
		task[i].state = PROCESS_READY;
		task[i].sched_policy = SCHED_RR;
		task[i].rt_priority = i == 2 ? 20 : 10;
		rt_enqueue(&rt, &task[i], 0);
	}
	if (rt_pick_next(&rt) != &task[2] || atomic_read(&rt.highest) != 20)
		rc = -1;
	task[2].state = PROCESS_BLOCKED;
	if (rt_pick_next(&rt) != &task[0] || rt_nr_runnable(&rt) != 2)
		rc = -1;
	rt_dequeue(&rt, &task[2]);
	if (!rt_tick(&rt, &task[0], RT_SLICE_TICKS) || rt_pick_next(&rt) != &task[1])
		rc = -1;
	if (rt_throttled(&rt, rt.period_start) ||
	    !rt_tick(&rt, &task[1], RT_RUNTIME_TICKS) ||
	    !rt_throttled(&rt, rt.period_start) ||
	    rt_throttled(&rt, rt.period_start + RT_PERIOD_TICKS))
		rc = -1;
	rt_dequeue(&rt, &task[0]);
	rt_dequeue(&rt, &task[1]);
	if (rt.tasks.rb_node || atomic_read(&rt.highest) != 0)
		rc = -1;
	return rc;
}

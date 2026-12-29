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
#include <ir0/errno.h>
#include <ir0/mutex.h>
#include <ir0/signals.h>
#include <ir0/timekeeping.h>
#include <linux/resource.h>

#define TICK_USEC (USEC_PER_SEC / CONFIG_TICK_RATE_HZ)
#define RT_PERIOD_US 1000000
#define RT_RUNTIME_US 950000
/* The turn of an SCHED_RR task (Linux RR_TIMESLICE). */
#define RR_TIMESLICE_MS 100

/*
 * /proc/sys/kernel/sched_*. Of each period, the most a CPU gives real-time
 * tasks while others wait, -1 for no limit: one that never sleeps would
 * otherwise take the machine from who could stop it. The tick reads them
 * without the lock, which is for who changes them.
 */
static struct mutex sysctl_lock = MUTEX_INIT;
static atomic_t sysctl[SCHED_SYSCTLS] = {
	[SCHED_RT_PERIOD_US] = ATOMIC_INIT(RT_PERIOD_US),
	[SCHED_RT_RUNTIME_US] = ATOMIC_INIT(RT_RUNTIME_US),
	[SCHED_RR_TIMESLICE_MS] = ATOMIC_INIT(RR_TIMESLICE_MS),
};

int sched_sysctl_get(enum sched_sysctl which)
{
	return atomic_read(&sysctl[which]);
}

/* Linux sched_rt_handler() and sched_rr_handler(). */
int sched_sysctl_set(enum sched_sysctl which, int value)
{
	int err = 0;

	mutex_lock(&sysctl_lock);
	if (which == SCHED_RT_PERIOD_US)
		err = value < 1 || value < sched_sysctl_get(SCHED_RT_RUNTIME_US);
	else if (which == SCHED_RT_RUNTIME_US)
		err = value < -1 || value > sched_sysctl_get(SCHED_RT_PERIOD_US);
	else if (value <= 0)
		value = RR_TIMESLICE_MS;
	if (!err)
		atomic_set(&sysctl[which], value);
	mutex_unlock(&sysctl_lock);
	return err ? -EINVAL : 0;
}

uint64_t rr_timeslice(void)
{
	uint64_t ms = (uint64_t)sched_sysctl_get(SCHED_RR_TIMESLICE_MS);

	return (ms * CONFIG_TICK_RATE_HZ + 999) / 1000;
}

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
	atomic_add(1, &rt->nr);
}

void rt_dequeue(struct rt_rq *rt, process_t *p)
{
	const process_t *first;

	rb_erase(&p->task.se.run_node, &rt->tasks);
	first = rt_process(rb_first(&rt->tasks));
	atomic_set(&rt->highest, first ? first->rt_priority : 0);
	atomic_add(-1, &rt->nr);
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

/* Linux sched_rt_runtime_exceeded(): the whole period is no limit either. */
static int rt_runtime_exceeded(const struct rt_rq *rt)
{
	int runtime = sched_sysctl_get(SCHED_RT_RUNTIME_US);

	return runtime >= 0 && runtime < sched_sysctl_get(SCHED_RT_PERIOD_US) &&
	       rt->time * TICK_USEC >= (uint64_t)runtime;
}

int rt_throttled(struct rt_rq *rt, uint64_t now)
{
	if ((now - rt->period_start) * TICK_USEC >=
	    (uint64_t)sched_sysctl_get(SCHED_RT_PERIOD_US))
	{
		rt->period_start = now;
		rt->time = 0;
	}
	return rt_runtime_exceeded(rt);
}

int rt_tick(struct rt_rq *rt, process_t *curr, uint64_t ticks)
{
	int throttled = rt_throttled(rt, clock_get_tick_count());

	rt->time += ticks;
	if (curr->sched_policy == SCHED_RR)
	{
		curr->rt_slice += (uint32_t)ticks;
		if (curr->rt_slice >= rr_timeslice())
		{
			curr->rt_slice = 0;
			rt_dequeue(rt, curr);
			rt_enqueue(rt, curr, 0);
			return 1;
		}
	}
	return throttled || rt_runtime_exceeded(rt);
}

/*
 * Linux watchdog() and the real-time part of check_thread_timers(): past the
 * soft limit SIGXCPU, and the limit grows by a second; past the hard one
 * SIGKILL. The first tick may have been of another task, so it is not counted.
 */
void rt_watchdog(process_t *curr, uint64_t ticks)
{
	uint64_t soft = curr->rlimits[IR0_RLIMIT_RTTIME].rlim_cur;
	uint64_t hard = curr->rlimits[IR0_RLIMIT_RTTIME].rlim_max;
	uint64_t flags;
	uint64_t used;

	if (soft == RLIM_INFINITY || !ticks)
		return;
	curr->rt_timeout += (uint32_t)ticks;
	used = (uint64_t)(curr->rt_timeout - 1) * TICK_USEC;
	if (used < soft && used < hard)
		return;
	flags = process_registry_lock();
	if (used >= hard)
	{
		(void)send_signal_locked(SIGKILL, NULL, curr, 1);
	}
	else
	{
		process_set_rlimit(curr, IR0_RLIMIT_RTTIME, soft + USEC_PER_SEC, hard);
		(void)send_signal_locked(SIGXCPU, NULL, curr, 1);
	}
	process_registry_unlock(flags);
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
	if (!rt_tick(&rt, &task[0], rr_timeslice()) || rt_pick_next(&rt) != &task[1])
		rc = -1;
	if (rt_throttled(&rt, rt.period_start) ||
	    !rt_tick(&rt, &task[1], RT_RUNTIME_US / TICK_USEC) ||
	    !rt_throttled(&rt, rt.period_start) ||
	    rt_throttled(&rt, rt.period_start + RT_PERIOD_US / TICK_USEC))
		rc = -1;
	rt_dequeue(&rt, &task[0]);
	rt_dequeue(&rt, &task[1]);
	if (rt.tasks.rb_node || atomic_read(&rt.highest) != 0 ||
	    atomic_read(&rt.nr) != 0)
		rc = -1;
	return rc;
}

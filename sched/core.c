/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: core.c
 * Description: Scheduler core: pick the next task, switch to it, reschedule.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "core.h"
#include <ir0/atomic.h>
#include <ir0/clock.h>
#include <ir0/context.h>
#include <ir0/oops.h>
#include <ir0/percpu.h>
#include <ir0/process.h>

/*
 * Linux prepare_task_switch(): with the rq lock held, before switch_to().
 * @next runs on this CPU from now on. The CPU records @prev so that the
 * resumed side can check the "last" that switch_to() hands it.
 */
static void prepare_task_switch(task_t *prev, task_t *next)
{
	struct ir0_cpu_local *cpu = cpu_local();

	if (cpu->switch_pending)
		panic("prepare_task_switch: the previous switch was never finished");
	cpu->switch_pending = 1;
	cpu->switch_prev = prev;
	atomic_set(&next->on_cpu, 1);
}

/*
 * Linux finish_task_switch(): the first code after a switch, on the resumed
 * task's stack, on the CPU that took the rq lock. @prev is "last", the task
 * that ran here before; its registers are saved, so its on_cpu clears with a
 * release store and from then on it may run elsewhere or be freed. The
 * caller releases the rq lock afterwards: on one CPU the lock is the IRQ
 * mask, which the resumed task restores to its own saved state, and which a
 * new task keeps until it enters its thread or returns to userspace.
 */
static void finish_task_switch(task_t *prev)
{
	struct ir0_cpu_local *cpu = cpu_local();

	if (!cpu->switch_pending || cpu->switch_prev != prev)
		panic("finish_task_switch: last is not the task that switched out");
	cpu->switch_pending = 0;
	cpu->switch_prev = NULL;
	if (prev)
		atomic_set_release(&prev->on_cpu, 0);
	/* Free the tasks that released themselves and are off every CPU. */
	process_free_released();
}

void schedule_tail(task_t *prev)
{
	finish_task_switch(prev);
}

void sched_switch_to(process_t *next)
{
	struct ir0_cpu_local *cpu;
	process_t *prev;
	task_t *last;
	unsigned long irq_flags;

	if (!next)
		return;

	irq_flags = rq_lock();
	cpu = cpu_local();
	prev = process_get_current();

	if (cpu->sched_has_running_context && prev == next)
	{
		rq_unlock(irq_flags);
		return;
	}

	if (prev && prev != next)
	{
		/* Linux nivcsw: switched away while still runnable. */
		if (prev->state == PROCESS_RUNNING)
			prev->nivcsw++;
		else
			prev->nvcsw++;
	}
	if (prev && prev->state == PROCESS_RUNNING)
		process_set_sched_state(prev, PROCESS_READY);

	process_set_sched_state(next, PROCESS_RUNNING);
	process_set_current(next);
	cpu_local_note_context_switch();

	if (!cpu->sched_has_running_context)
	{
		cpu->sched_has_running_context = 1;
		prepare_task_switch(NULL, &next->task);
		switch_to(NULL, &next->task);
		panic("Returned from first context switch");
	}

	if (prev)
	{
		clock_note_context_switch();
		prepare_task_switch(&prev->task, &next->task);
		last = switch_to(&prev->task, &next->task);
		/*
		 * This task runs again, maybe after many other switches: prev,
		 * next and cpu describe the switch that left it, not the one
		 * that resumed it. Only "last" and irq_flags are valid here.
		 */
		finish_task_switch(last);
	}

	rq_unlock(irq_flags);
}

void schedule(void)
{
	process_t *next = sched_pick_next();

	if (next)
		sched_switch_to(next);
}

int sched_take_resched(void)
{
	if (!process_get_current() || process_get_current()->state == PROCESS_BLOCKED)
		return 0;
	if (sched_count_runnable() <= 1)
		return 0;
	if (!clock_take_sched_resched_pending())
		return 0;
	return 1;
}

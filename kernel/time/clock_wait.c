/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: clock_wait.c
 * Description: Per-process monotonic timer waits — clockevent wake path for blocking syscalls
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/clock_wait.h>
#include <ir0/clock.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/time.h>
#include <ir0/timekeeping.h>

/* Seconds beyond this saturate: the deadline is then never reached. */
#define CLOCK_DEADLINE_MAX_SEC (1ULL << 40)

/* The sleep timer fired: the task re-checks its deadline (Linux process_timeout()). */
static void clock_wait_timeout(struct timer_list *timer)
{
	process_t *proc = from_timer(proc, timer, sleep_timer);

	wake_up_process(proc);
}

/* A task's sleep timer, set up once with the task (Linux: on its stack). */
void ir0_clock_wait_init(process_t *proc)
{
	timer_setup(&proc->sleep_timer, clock_wait_timeout);
}

void ir0_clock_wait_arm(process_t *proc, uint64_t deadline_ns)
{
	if (!proc)
		return;
	mod_timer(&proc->sleep_timer, deadline_ns);
}

void ir0_clock_wait_disarm(process_t *proc)
{
	if (proc)
		(void)del_timer_sync(&proc->sleep_timer);
}

int ir0_clock_wait_armed(const process_t *proc)
{
	return timer_pending(&proc->sleep_timer);
}

int ir0_clock_deadline_ns(const struct timespec *ts, int absolute,
			  int realtime, uint64_t *deadline_ns)
{
	uint64_t now = ktime_get_ns();
	uint64_t req;
	uint64_t base;

	if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= (long)NSEC_PER_SEC)
		return -EINVAL;
	if ((uint64_t)ts->tv_sec >= CLOCK_DEADLINE_MAX_SEC)
	{
		*deadline_ns = IR0_CLOCK_WAIT_DISARMED - 1;
		return 0;
	}
	req = (uint64_t)ts->tv_sec * NSEC_PER_SEC + (uint64_t)ts->tv_nsec;
	if (absolute)
	{
		base = realtime ? ktime_get_real_ns() : now;
		req = req > base ? req - base : 0;
	}
	*deadline_ns = now + req;
	return 0;
}

int ir0_clock_wait_block_until(uint64_t deadline_ns)
{
	process_t *proc;
	int ret = 0;

	proc = process_get_current();
	if (!proc)
		return -ESRCH;

	ir0_clock_wait_arm(proc, deadline_ns);
	for (;;)
	{
		/*
		 * prepare_to_wait: BLOCKED before the tests, so a signal or the
		 * deadline firing in between sets READY instead of being lost.
		 * Only the deadline or a signal ends the sleep; any other wake
		 * goes back to sleep.
		 */
		set_current_state(PROCESS_BLOCKED);
		if (ktime_get_ns() >= deadline_ns)
			break;
		if (signal_pending(proc))
		{
			ret = -EINTR;
			break;
		}
		if (!ir0_clock_wait_armed(proc))
			ir0_clock_wait_arm(proc, deadline_ns);

		/* The sleep timer wakes us. */
		schedule();
	}

	__set_current_state(PROCESS_RUNNING);
	ir0_clock_wait_disarm(proc);
	return ret;
}

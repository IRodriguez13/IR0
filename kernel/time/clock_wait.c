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

void ir0_clock_wait_arm(process_t *proc, uint64_t deadline_ms)
{
	if (!proc)
		return;
	if (!timer_pending(&proc->sleep_timer))
		timer_setup(&proc->sleep_timer, clock_wait_timeout);
	/* A deadline past the ns range (an infinite wait) saturates. */
	mod_timer(&proc->sleep_timer, deadline_ms < UINT64_MAX / NSEC_PER_MSEC ?
				      deadline_ms * NSEC_PER_MSEC : UINT64_MAX);
}

void ir0_clock_wait_disarm(process_t *proc)
{
	if (proc)
		(void)del_timer(&proc->sleep_timer);
}

int ir0_clock_wait_armed(const process_t *proc)
{
	return timer_pending(&proc->sleep_timer);
}

int ir0_clock_deadline_ms(const struct timespec *ts, int absolute,
			  int realtime, uint64_t *deadline_ms)
{
	uint64_t now = clock_get_uptime_milliseconds();
	uint64_t base;
	uint64_t ms;

	if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= (long)NSEC_PER_SEC)
		return -EINVAL;
	if ((uint64_t)ts->tv_sec >= CLOCK_DEADLINE_MAX_SEC)
	{
		*deadline_ms = IR0_CLOCK_WAIT_DISARMED - 1;
		return 0;
	}
	ms = (uint64_t)ts->tv_sec * 1000ULL +
	     ((uint64_t)ts->tv_nsec + NSEC_PER_MSEC - 1) / NSEC_PER_MSEC;
	if (!absolute)
	{
		*deadline_ms = now + ms;
		return 0;
	}
	base = realtime ? ktime_get_real_ns() / NSEC_PER_MSEC : now;
	*deadline_ms = ms > base ? now + (ms - base) : now;
	return 0;
}

int ir0_clock_wait_block_until(uint64_t deadline_ms)
{
	process_t *proc;
	int ret = 0;

	proc = process_get_current();
	if (!proc)
		return -ESRCH;

	ir0_clock_wait_arm(proc, deadline_ms);
	for (;;)
	{
		/*
		 * prepare_to_wait: BLOCKED before the tests, so a signal or the
		 * deadline firing in between sets READY instead of being lost.
		 * Only the deadline or a signal ends the sleep; any other wake
		 * goes back to sleep.
		 */
		set_current_state(PROCESS_BLOCKED);
		if (clock_get_uptime_milliseconds() >= deadline_ms)
			break;
		if (signal_pending(proc))
		{
			ret = -EINTR;
			break;
		}
		if (!ir0_clock_wait_armed(proc))
			ir0_clock_wait_arm(proc, deadline_ms);

		/* The sleep timer wakes us. */
		schedule();
	}

	__set_current_state(PROCESS_RUNNING);
	ir0_clock_wait_disarm(proc);
	return ret;
}

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: timer.c
 * Description: Kernel timers: one queue ordered by expiry
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/timer.h>
#include <ir0/atomic.h>
#include <ir0/clock.h>
#include <ir0/spinlock.h>

/*
 * Pending timers, earliest first, so the tick looks at the head only:
 * O(1) per tick whatever the number of sleepers. Arming walks the queue
 * (Linux spreads timers over a wheel; a list is enough for the timers a
 * desktop keeps armed). Callbacks run with the lock dropped, so they may
 * arm timers and wake tasks.
 */
static struct timer_list *timer_queue;
/*
 * The timer whose callback runs now, on the timekeeping CPU, and how many
 * have ended; both change under timer_lock.
 */
static struct timer_list *running_timer;
static atomic_t callbacks_done;
static ir0_spinlock_t timer_lock = IR0_SPINLOCK_INIT(IR0_LOCK_TIMER);

static void timer_unlink(struct timer_list *timer)
{
	*timer->pprev = timer->next;
	if (timer->next)
		timer->next->pprev = timer->pprev;
	timer->next = NULL;
	timer->pprev = NULL;
}

void timer_setup(struct timer_list *timer,
		 void (*function)(struct timer_list *timer))
{
	timer->next = NULL;
	timer->pprev = NULL;
	timer->expires = 0;
	timer->function = function;
}

int timer_pending(const struct timer_list *timer)
{
	return timer->pprev != NULL;
}

void mod_timer(struct timer_list *timer, uint64_t expires)
{
	struct timer_list **link;
	unsigned long flags = ir0_spin_lock_irqsave(&timer_lock);

	if (timer->pprev)
		timer_unlink(timer);
	timer->expires = expires;
	for (link = &timer_queue; *link && (*link)->expires <= expires;
	     link = &(*link)->next)
		;
	timer->next = *link;
	timer->pprev = link;
	if (*link)
		(*link)->pprev = &timer->next;
	*link = timer;
	ir0_spin_unlock_irqrestore(&timer_lock, flags);
	/* The first timer now: the local timer may have to fire sooner. */
	if (link == &timer_queue)
		tick_timer_queued(expires);
}

uint64_t timer_next_expiry(void)
{
	unsigned long flags = ir0_spin_lock_irqsave(&timer_lock);
	uint64_t next = timer_queue ? timer_queue->expires : UINT64_MAX;

	ir0_spin_unlock_irqrestore(&timer_lock, flags);
	return next;
}

int del_timer(struct timer_list *timer)
{
	unsigned long flags = ir0_spin_lock_irqsave(&timer_lock);
	int pending = timer->pprev != NULL;

	if (pending)
		timer_unlink(timer);
	ir0_spin_unlock_irqrestore(&timer_lock, flags);
	return pending;
}

/* Wait for the callback of @timer to end, if it runs on another CPU. */
static void timer_wait_callback(const struct timer_list *timer)
{
	unsigned long flags = ir0_spin_lock_irqsave(&timer_lock);
	int running = running_timer == timer;
	int seen = atomic_read(&callbacks_done);

	ir0_spin_unlock_irqrestore(&timer_lock, flags);
	if (running)
		(void)atomic_cond_read_acquire(&callbacks_done, VAL != seen);
}

int del_timer_sync(struct timer_list *timer)
{
	int pending = 0;

	/* A periodic callback may arm itself again while this waits for it. */
	do
	{
		pending |= del_timer(timer);
		timer_wait_callback(timer);
	} while (timer_pending(timer));
	return pending;
}

void run_timers(uint64_t now)
{
	struct timer_list *timer;
	unsigned long flags = ir0_spin_lock_irqsave(&timer_lock);

	while ((timer = timer_queue) && timer->expires <= now)
	{
		void (*function)(struct timer_list *) = timer->function;

		timer_unlink(timer);
		running_timer = timer;
		ir0_spin_unlock_irqrestore(&timer_lock, flags);
		function(timer);
		flags = ir0_spin_lock_irqsave(&timer_lock);
		running_timer = NULL;
		atomic_add(1, &callbacks_done);
	}
	ir0_spin_unlock_irqrestore(&timer_lock, flags);
}

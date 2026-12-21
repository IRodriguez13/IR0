/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: timer.h
 * Description: Kernel timers (Linux timer_list)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * A callback run from the tick once CLOCK_MONOTONIC reaches @expires (ns).
 * Embed it in the object it acts on and get back to that object with
 * from_timer(). A zeroed timer_list is a valid idle timer.
 */
struct timer_list
{
	struct timer_list *next;
	struct timer_list **pprev;	/* NULL when not pending */
	uint64_t expires;
	void (*function)(struct timer_list *timer);
};

#define from_timer(var, timer, field) \
	((__typeof__(var))((char *)(timer) - offsetof(__typeof__(*(var)), field)))

/* Set the callback of an idle timer. */
void timer_setup(struct timer_list *timer,
		 void (*function)(struct timer_list *timer));

/* Arm @timer for @expires ns of CLOCK_MONOTONIC, re-arming it if pending. */
void mod_timer(struct timer_list *timer, uint64_t expires);

/* Disarm @timer; 1 if it was pending. The callback may still be running. */
int del_timer(struct timer_list *timer);
/*
 * del_timer(), and the callback is over when it returns (Linux): for a timer
 * about to be freed. Not from its callback, nor with a lock that it takes.
 */
int del_timer_sync(struct timer_list *timer);

int timer_pending(const struct timer_list *timer);

/* When the first pending timer expires (ns), UINT64_MAX with none. */
uint64_t timer_next_expiry(void);

/* Run the callbacks of every timer due by @now ns; the tick calls it. */
void run_timers(uint64_t now);

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: clock_wait.h
 * Description: Unified monotonic timer waits (nanosleep, poll timeout, clockevent wake)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

struct process;
struct timespec;

#define IR0_CLOCK_WAIT_DISARMED UINT64_MAX

/*
 * Arm @proc's sleep timer: it makes @proc READY once the monotonic clock
 * reaches @deadline_ns. Disarm it when the wait ends; armed tells whether
 * it is still pending (a fired timer re-arms for the next sleep).
 */
void ir0_clock_wait_init(struct process *proc);
void ir0_clock_wait_arm(struct process *proc, uint64_t deadline_ns);
void ir0_clock_wait_disarm(struct process *proc);
int ir0_clock_wait_armed(const struct process *proc);

/*
 * Block current task until @deadline_ns (monotonic ns) or a signal.
 * Returns 0 at the deadline, -EINTR when signal_pending(), -ESRCH without
 * a current process.
 */
int ir0_clock_wait_block_until(uint64_t deadline_ns);

/*
 * ir0_clock_deadline_ns - Monotonic deadline in ns for @ts: an interval
 * from now, or with @absolute a time on CLOCK_REALTIME (@realtime) or
 * CLOCK_MONOTONIC. A time already past is now. Returns 0, or -EINVAL for
 * a malformed timespec.
 */
int ir0_clock_deadline_ns(const struct timespec *ts, int absolute,
			  int realtime, uint64_t *deadline_ns);

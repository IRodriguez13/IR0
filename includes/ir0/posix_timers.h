/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: posix_timers.h
 * Description: What the rest of the kernel asks of the POSIX timers.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/signals.h>

struct signal_struct;

/*
 * A thread took the SI_TIMER signal @info: it reports the overruns of its
 * timer since it was queued, and the timer may queue again (Linux
 * posixtimer_deliver_signal()).
 */
void posix_timer_signal_taken(process_t *p, siginfo_t *info);

/* Delete every timer of @sig's process: execve(2) and the group's end. */
void posix_timers_exit(struct signal_struct *sig);
void itimer_signal_init(struct signal_struct *sig);
/* SIGALRM was dequeued: a periodic ITIMER_REAL runs again (Linux). */
void itimer_real_signal_taken(process_t *p);

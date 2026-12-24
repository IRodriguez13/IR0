/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: time_syscalls.h
 * Description: IR0 kernel header — time syscalls
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/types.h>
#include <ir0/time.h>

int64_t sys_gettimeofday(struct timeval *tv, void *tz);
int64_t sys_time(int64_t *tloc);
int64_t sys_clock_gettime(int clock_id, struct timespec *tp);
int64_t sys_clock_getres(int clock_id, struct timespec *res);
int64_t sys_clock_settime(int clock_id, const struct timespec *tp);
int64_t sys_settimeofday(const struct timeval *tv, const void *tz);
int64_t sys_clock_nanosleep(int clock_id, int flags,
			    const struct timespec *req, struct timespec *rem);
int64_t sys_nanosleep(const struct timespec *req, struct timespec *rem);
int64_t sys_getitimer(int which, struct itimerval *curr_value);
int64_t sys_setitimer(int which, const struct itimerval *new_value,
		      struct itimerval *old_value);
int64_t sys_alarm(unsigned int seconds);
struct tms;
struct rusage;
int64_t sys_times(struct tms *buf);
int64_t sys_getrusage(int who, struct rusage *ru);

/* POSIX timers (posix_timers.c). */
int64_t sys_timer_create(int clockid, const void *sevp, int *timer_id);
int64_t sys_timer_settime(int timer_id, int flags,
			  const struct itimerspec *new_value,
			  struct itimerspec *old_value);
int64_t sys_timer_gettime(int timer_id, struct itimerspec *curr_value);
int64_t sys_timer_getoverrun(int timer_id);
int64_t sys_timer_delete(int timer_id);

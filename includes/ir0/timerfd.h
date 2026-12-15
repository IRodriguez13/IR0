/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: timerfd.h
 * Description: timerfd (Linux fs/timerfd.c): create, settime, gettime, read, poll.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <ir0/types.h>
#include <ir0/time.h>

#define IR0_TFD_CLOEXEC  0x80000u
#define IR0_TFD_NONBLOCK 0x800u
#define IR0_TFD_TIMER_ABSTIME       1u
#define IR0_TFD_TIMER_CANCEL_ON_SET 2u

int64_t sys_timerfd_create(int clockid, int flags);
int64_t sys_timerfd_settime(int fd, int flags, const struct itimerspec *new_value,
			    struct itimerspec *old_value);
int64_t sys_timerfd_gettime(int fd, struct itimerspec *curr_value);
/* One read: the expiration count, or -EAGAIN when none is pending. */

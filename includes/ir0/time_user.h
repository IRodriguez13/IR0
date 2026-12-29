/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The time structures between the kernel and user memory, 0 or -EFAULT.
 * Every system call that takes one goes through here: the layout is that of
 * the call's ABI, with seconds of 64 bits or, in the older calls of a 32-bit
 * ABI, of 32 (in_time32_syscall()).
 */

#pragma once

#include <ir0/time.h>

int get_timespec64(struct timespec *ts, const void *uts);
int put_timespec64(const struct timespec *ts, void *uts);
int get_itimerspec64(struct itimerspec *it, const void *uit);
int put_itimerspec64(const struct itimerspec *it, void *uit);

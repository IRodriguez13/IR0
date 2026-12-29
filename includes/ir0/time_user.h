/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The time structures between the kernel and user memory, 0 or -EFAULT.
 * Every system call that takes one goes through here: the layout is that of
 * the call's ABI, with seconds of 64 bits or, in the older calls of a 32-bit
 * ABI, of 32 (in_time32_syscall()).
 */

#pragma once

#include <ir0/compat.h>
#include <ir0/time.h>

int get_timespec64(struct timespec *ts, const void *uts);
int put_timespec64(const struct timespec *ts, void *uts);
/* The same with the layout of another call, which @time32 tells. */
int put_timespec(const struct timespec *ts, void *uts, int time32);
int get_itimerspec64(struct itimerspec *it, const void *uit);
int put_itimerspec64(const struct itimerspec *it, void *uit);
/* The access and the modification time of utimensat(2). */
int get_utimens64(struct timespec times[2], const void *utimes);

/* The structures of longs, which no call has with seconds of 64 bits. */
static inline int get_timeval(struct timeval *tv, const void *utv)
{
	return copy_longs_from_user(tv, utv, sizeof(*tv) / sizeof(long));
}

static inline int put_timeval(const struct timeval *tv, void *utv)
{
	return copy_longs_to_user(utv, tv, sizeof(*tv) / sizeof(long));
}

static inline int get_itimerval(struct itimerval *it, const void *uit)
{
	return copy_longs_from_user(it, uit, sizeof(*it) / sizeof(long));
}

static inline int put_itimerval(const struct itimerval *it, void *uit)
{
	return copy_longs_to_user(uit, it, sizeof(*it) / sizeof(long));
}

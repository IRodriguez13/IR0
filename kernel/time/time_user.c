/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: time_user.c
 * Description: The time structures in user memory (Linux kernel/time/time.c).
 */

#include <ir0/time_user.h>
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>

/* struct old_timespec32, whose seconds end in 2038. */
struct old_timespec32
{
	int32_t tv_sec;
	int32_t tv_nsec;
};

static size_t timespec_user_bytes(void)
{
	return in_time32_syscall() ? sizeof(struct old_timespec32)
				   : sizeof(struct timespec);
}

int get_timespec64(struct timespec *ts, const void *uts)
{
	struct old_timespec32 ts32;

	if (in_time32_syscall())
	{
		if (copy_from_user(&ts32, uts, sizeof(ts32)) != 0)
			return -EFAULT;
		ts->tv_sec = ts32.tv_sec;
		ts->tv_nsec = ts32.tv_nsec;
		return 0;
	}
	if (copy_from_user(ts, uts, sizeof(*ts)) != 0)
		return -EFAULT;
	/* A long is 32 bits there, and what pads it is whatever it was. */
	if (in_compat_syscall())
		ts->tv_nsec &= 0xffffffffL;
	return 0;
}

int put_timespec(const struct timespec *ts, void *uts, int time32)
{
	struct old_timespec32 ts32;

	if (!time32)
		return copy_to_user(uts, ts, sizeof(*ts)) != 0 ? -EFAULT : 0;
	ts32.tv_sec = (int32_t)ts->tv_sec;
	ts32.tv_nsec = (int32_t)ts->tv_nsec;
	return copy_to_user(uts, &ts32, sizeof(ts32)) != 0 ? -EFAULT : 0;
}

int put_timespec64(const struct timespec *ts, void *uts)
{
	return put_timespec(ts, uts, in_time32_syscall());
}

int get_itimerspec64(struct itimerspec *it, const void *uit)
{
	if (get_timespec64(&it->it_interval, uit) != 0)
		return -EFAULT;
	return get_timespec64(&it->it_value,
			      (const char *)uit + timespec_user_bytes());
}

int put_itimerspec64(const struct itimerspec *it, void *uit)
{
	if (put_timespec64(&it->it_interval, uit) != 0)
		return -EFAULT;
	return put_timespec64(&it->it_value,
			      (char *)uit + timespec_user_bytes());
}

int get_utimens64(struct timespec times[2], const void *utimes)
{
	if (get_timespec64(&times[0], utimes) != 0)
		return -EFAULT;
	return get_timespec64(&times[1],
			      (const char *)utimes + timespec_user_bytes());
}

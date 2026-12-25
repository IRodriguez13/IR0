/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The x86-64 vDSO (vdso(7)): clock_gettime(), gettimeofday() and time()
 * without entering the kernel while the TSC is the clock.
 */

#include <asm/vdso/gettimeofday.h>
#include "../../../lib/vdso/gettimeofday.c"

#define VDSO_EXPORT __attribute__((visibility("default")))

VDSO_EXPORT int __vdso_clock_gettime(__kernel_clockid_t clock, struct timespec *ts)
{
	return __cvdso_clock_gettime(clock, ts);
}

VDSO_EXPORT int __vdso_gettimeofday(struct timeval *tv, struct timezone *tz)
{
	return __cvdso_gettimeofday(tv, tz);
}

VDSO_EXPORT long __vdso_time(long *t)
{
	return __cvdso_time(t);
}

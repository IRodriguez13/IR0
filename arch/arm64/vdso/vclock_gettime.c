/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The arm64 vDSO (vdso(7)): clock_gettime() and gettimeofday() without
 * entering the kernel while the system counter is the clock.
 */

#include <asm/vdso/gettimeofday.h>
#include "../../../lib/vdso/gettimeofday.c"

#define VDSO_EXPORT __attribute__((visibility("default")))

VDSO_EXPORT int __kernel_clock_gettime(__kernel_clockid_t clock, struct timespec *ts)
{
	return __cvdso_clock_gettime(clock, ts);
}

VDSO_EXPORT int __kernel_gettimeofday(struct timeval *tv, struct timezone *tz)
{
	return __cvdso_gettimeofday(tv, tz);
}

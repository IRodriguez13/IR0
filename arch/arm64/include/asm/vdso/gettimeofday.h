/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * What the generic vDSO clock code needs from arm64 (Linux
 * asm/vdso/gettimeofday.h): the system counter and the system call
 * fallbacks.
 */

#pragma once

#include <stdint.h>
#include <asm/vdso_contract.h>
#include <asm/unistd_64.h>
#include <linux/time.h>

/* Loads after it are not done before the loads ahead of it. */
static inline void vdso_read_barrier(void)
{
	__asm__ volatile("dmb ishld" ::: "memory");
}

/*
 * The physical count, as the kernel reads it (arch_counter_set_user_access()
 * lets EL0 read it); isb: not read ahead of the loads before it.
 */
static inline uint64_t __arch_get_hw_counter(uint32_t mode)
{
	uint64_t cnt;

	(void)mode;
	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(cnt) :: "memory");
	return cnt;
}

static inline long clock_gettime_fallback(__kernel_clockid_t clock, struct timespec *ts)
{
	register long x0 __asm__("x0") = clock;
	register long x1 __asm__("x1") = (long)ts;
	register long x8 __asm__("x8") = __NR_clock_gettime;

	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
	return x0;
}

static inline long gettimeofday_fallback(struct timeval *tv, struct timezone *tz)
{
	register long x0 __asm__("x0") = (long)tv;
	register long x1 __asm__("x1") = (long)tz;
	register long x8 __asm__("x8") = __NR_gettimeofday;

	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
	return x0;
}

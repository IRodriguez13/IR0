/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * What the generic vDSO clock code needs from x86-64 (Linux
 * asm/vdso/gettimeofday.h): the TSC and the system call fallbacks.
 */

#pragma once

#include <stdint.h>
#include <asm/vdso_contract.h>
#include <asm/unistd_64.h>
#include <linux/time.h>

/* Loads are not reordered with loads on x86: the compiler must not either. */
static inline void vdso_read_barrier(void)
{
	__asm__ volatile("" ::: "memory");
}

/* The TSC, not read ahead of the loads before it (Linux rdtsc_ordered()). */
static inline uint64_t __arch_get_hw_counter(uint32_t mode)
{
	uint32_t lo, hi;

	(void)mode;
	__asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
	return ((uint64_t)hi << 32) | lo;
}

static inline long clock_gettime_fallback(__kernel_clockid_t clock, struct timespec *ts)
{
	long ret;

	__asm__ volatile("syscall"
			 : "=a"(ret)
			 : "0"((long)__NR_clock_gettime), "D"((long)clock), "S"(ts)
			 : "rcx", "r11", "memory");
	return ret;
}

static inline long gettimeofday_fallback(struct timeval *tv, struct timezone *tz)
{
	long ret;

	__asm__ volatile("syscall"
			 : "=a"(ret)
			 : "0"((long)__NR_gettimeofday), "D"(tv), "S"(tz)
			 : "rcx", "r11", "memory");
	return ret;
}

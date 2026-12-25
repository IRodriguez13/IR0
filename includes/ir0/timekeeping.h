/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: timekeeping.h
 * Description: Clocksources and nanosecond timekeeping (Linux ktime_get_*)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>
#include <config.h>

#define NSEC_PER_USEC	1000ULL
#define NSEC_PER_MSEC	1000000ULL
#define NSEC_PER_SEC	1000000000ULL
#define USEC_PER_SEC	1000000ULL

/* Length of one scheduler tick (Linux TICK_NSEC). */
#define TICK_NSEC	(NSEC_PER_SEC / CONFIG_TICK_RATE_HZ)

/*
 * A free-running counter every CPU reads at the same rate (x86 TSC, arm64
 * system counter). @read returns the counter; the clock core fills @mult
 * when the source is registered (ns = cycles * mult >> 32).
 */
struct clocksource
{
	const char *name;
	uint64_t (*read)(void);
	uint64_t mult;
	/* How the vDSO reads the same counter; VDSO_CLOCKMODE_NONE: it cannot. */
	unsigned int vdso_clock_mode;
};

/*
 * Make @cs, counting at @hz, the timekeeping source (Linux
 * clocksource_register_hz()). Time continues from the previous source.
 * Until a source is registered, time advances one tick at a time.
 */
void clocksource_register_hz(struct clocksource *cs, uint64_t hz);

struct vdso_data;

/*
 * From now on keep @vd, the page mapped as [vvar], a copy of the clock the
 * vDSO reads (Linux update_vsyscall()).
 */
void timekeeping_set_vdso_data(struct vdso_data *vd);

/* Name of the timekeeping source: the counter's, or "jiffies". */
const char *clocksource_name(void);

/*
 * Set up the platform's time hardware: register its clocksource and start
 * the periodic tick at CONFIG_TICK_RATE_HZ (Linux time_init()). The
 * architecture implements it; the clock core calls it once.
 */
void time_init(void);

/* CLOCK_MONOTONIC (and BOOTTIME): ns since boot, read from the counter. */
uint64_t ktime_get_ns(void);

/* CLOCK_REALTIME: ns since the Unix epoch; boot-relative with no RTC. */
uint64_t ktime_get_real_ns(void);

/* The _COARSE clocks: the time at the last tick, without reading the counter. */
uint64_t ktime_get_coarse_ns(void);
uint64_t ktime_get_coarse_real_ns(void);

/* Resolution of ktime_get_ns(): 1 ns with a clocksource, else one tick. */
uint64_t ktime_get_resolution_ns(void);

/* Step CLOCK_REALTIME to @ns since the epoch (RTC at boot, clock_settime). */
void timekeeping_set_real_ns(uint64_t ns);

/* Advance the coarse clocks; run by the timekeeping CPU on each tick. */
void timekeeping_tick(void);

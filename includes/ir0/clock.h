/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: clock.h
 * Description: Kernel clock/timer facade (portable API)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>
#include <ir0/types.h>

/*
 * The clock core: jiffies (the tick count), per-CPU time accounting and the
 * millisecond view of the timekeeping clocks (<ir0/timekeeping.h>) that
 * most of the kernel uses.
 */

/* Snapshot for /proc/timer_list. */
typedef struct
{
	const char *clocksource;
	uint32_t tick_hz;
	uint64_t tick_count;
	uint64_t uptime_ns;
} clock_stats_t;

/*
 * Set up the time hardware and the tick, once, before interrupts come on
 * (Linux time_init() in start_kernel()). The wall clock starts at 0.
 */
int clock_system_init(void);

/* Set the wall clock from the RTC, once its driver is up (Linux hctosys). */
void clock_set_realtime_from_rtc(void);

/* Non-zero once clock_system_init() has run and ticks are counted. */
int clock_is_ready(void);

/* CLOCK_MONOTONIC in milliseconds. */
uint64_t clock_get_uptime_milliseconds(void);

/* Ticks since boot (Linux jiffies_64). */
uint64_t clock_get_tick_count(void);

/* CLOCK_REALTIME in seconds; boot-relative when there is no RTC. */
time_t clock_get_current_time(void);

/* Time the CPUs spent idle, in milliseconds (/proc/uptime). */
uint64_t clock_get_idle_milliseconds(void);

/*
 * CPU time of @cpu since boot in scheduler ticks (jiffies_to_clock_t()
 * gives the USER_HZ figure /proc/stat prints; Linux kcpustat_cpu()).
 * user + system + idle <= clock_get_tick_count().
 */
void clock_get_cpu_accounting(unsigned int cpu, uint64_t *user,
			      uint64_t *system, uint64_t *idle);

/* The tick rate, CONFIG_TICK_RATE_HZ. */
uint32_t clock_get_timer_frequency(void);

/* Linux USER_HZ: the unit of every clock_t in the ABI (/proc, times(2)). */
#define USER_HZ 100

/* Scheduler ticks (CONFIG_TICK_RATE_HZ) to clock_t, microseconds, ns. */
uint64_t jiffies_to_clock_t(uint64_t ticks);
uint64_t jiffies_to_usecs(uint64_t ticks);
uint64_t jiffies_to_nsecs(uint64_t ticks);
/* ns of a clock to clock_t (Linux nsec_to_clock_t()). */
uint64_t nsec_to_clock_t(uint64_t ns);

/*
 * Sleep at least @milliseconds; 0, or -EINTR when a signal ended it.
 * Before the scheduler of this CPU runs (boot) it is a bounded udelay().
 */
int clock_sleep(uint32_t milliseconds);

void clock_get_stats(clock_stats_t *stats);

/*
 * The periodic tick, from the local timer interrupt of every CPU (Linux
 * tick_handle_periodic()). The handler publishes the interrupted frame
 * (cpu_local_set_irq_frame()) so the tick knows user from kernel time.
 */
void tick_handle_periodic(void);

/*
 * clockevent_program - Set this CPU's local timer to interrupt at
 * @expires_ns of ktime, or one tick from now for 0 (Linux
 * clockevent_device set_next_event, one-shot). Each architecture
 * implements it; the tick calls it with interrupts off.
 */
void clockevent_program(uint64_t expires_ns);

/*
 * A timer was queued first, to expire at @expires_ns: the timekeeping CPU
 * sets its local timer sooner when that comes before its next event
 * (Linux hrtimer_reprogram()); another CPU interrupts it to do so. From
 * mod_timer(), and from the reschedule interrupt with the first expiry.
 */
void tick_timer_queued(uint64_t expires_ns);

/* CLOCK_REALTIME at boot, in seconds (/proc/stat btime). */
uint64_t clock_get_boot_time(void);

/* /proc/stat intr and ctxt: the sums over every online CPU. */
uint64_t clock_get_irq_count(void);
uint64_t clock_get_context_switch_count(void);

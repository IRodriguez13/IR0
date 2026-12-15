/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: clock.c
 * Description: Clock core — the periodic tick, jiffies, CPU time accounting
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <stdint.h>
#include <config.h>
#include <ir0/atomic.h>
#include <ir0/clock.h>
#include <ir0/clock_wait.h>
#include <ir0/delay.h>
#include <ir0/ktm/klog.h>
#include <ir0/loadavg.h>
#include <ir0/percpu.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/rtc.h>
#include <ir0/sched.h>
#include <ir0/syscall_frame.h>
#include <ir0/timekeeping.h>

/* Ticks per scheduler quantum (~10 ms). */
#define CLOCK_QUANTUM_TICKS \
	(CONFIG_TICK_RATE_HZ >= 100 ? CONFIG_TICK_RATE_HZ / 100 : 1)

static int clock_ready;

/* Linux jiffies_64: written by the timekeeping CPU's tick only. */
static atomic64_t jiffies_64;
static unsigned int quantum_ticks;

/* Boot CPU tick split (Linux kcpustat), in ticks. */
static uint64_t clock_cpu_user;
static uint64_t clock_cpu_system;
static uint64_t clock_cpu_idle;

/* Wall clock from the RTC, if the platform has one (Linux rtc_hctosys). */
static void clock_set_realtime_from_rtc(void)
{
	rtc_time_t rt;

	if (rtc_init() != 0 || rtc_read_time(&rt) != 0 ||
	    rt.month == 0 || rt.day == 0)
	{
		klog_notice("CLOCK", "CLOCK_REALTIME boot-relative (no usable RTC)");
		return;
	}
	timekeeping_set_real_ns((uint64_t)rtc_fields_to_unix(&rt) *
				NSEC_PER_SEC);
	klog_notice("CLOCK", "CLOCK_REALTIME from the RTC (UTC)");
}

int clock_system_init(void)
{
	time_init();
	clock_set_realtime_from_rtc();
	clock_ready = 1;
	klog_notice_fmt("CLOCK", "tick %u Hz, clocksource %s",
			(unsigned)CONFIG_TICK_RATE_HZ, clocksource_name());
	return 0;
}

int clock_is_ready(void)
{
	return clock_ready;
}

uint64_t clock_get_uptime_milliseconds(void)
{
	return ktime_get_ns() / NSEC_PER_MSEC;
}

uint64_t clock_get_tick_count(void)
{
	return (uint64_t)atomic64_read(&jiffies_64);
}

time_t clock_get_current_time(void)
{
	return (time_t)(ktime_get_real_ns() / NSEC_PER_SEC);
}

uint64_t clock_get_boot_time(void)
{
	return (ktime_get_real_ns() - ktime_get_ns()) / NSEC_PER_SEC;
}

uint64_t clock_get_idle_milliseconds(void)
{
	uint64_t idle;

	clock_get_cpu_accounting(0, NULL, NULL, &idle);
	return jiffies_to_usecs(idle) / 1000;
}

/*
 * Linux kcpustat_cpu(cpu): the boot CPU's ticks split by the tick handler;
 * an AP runs only its idle loop until user tasks are unpinned (S4), so
 * every local timer tick it took is idle time.
 */
void clock_get_cpu_accounting(unsigned int cpu, uint64_t *user,
			      uint64_t *system, uint64_t *idle)
{
	const struct ir0_cpu_local *area = cpu_local_by_id(cpu);
	int boot = cpu == 0;

	if (user)
		*user = boot ? clock_cpu_user : 0;
	if (system)
		*system = boot ? clock_cpu_system : 0;
	if (idle)
		*idle = boot ? clock_cpu_idle :
			(area ? area->local_timer_ticks : 0);
}

uint32_t clock_get_timer_frequency(void)
{
	return CONFIG_TICK_RATE_HZ;
}

/*
 * clock_sleep - Sleep at least @milliseconds (Linux msleep_interruptible).
 *
 * A task sleeps in the clock wait until the timer wakes it; a pending
 * signal ends the sleep early with -EINTR. Before the first task exists
 * there is nothing to sleep in, so it is a bounded udelay().
 */
int clock_sleep(uint32_t milliseconds)
{
	if (!process_get_current())
	{
		udelay((unsigned long)milliseconds * 1000UL);
		return 0;
	}
	return ir0_clock_wait_block_until(clock_get_uptime_milliseconds() +
					  milliseconds);
}

void clock_get_stats(clock_stats_t *stats)
{
	stats->clocksource = clocksource_name();
	stats->tick_hz = CONFIG_TICK_RATE_HZ;
	stats->tick_count = clock_get_tick_count();
	stats->uptime_ns = ktime_get_ns();
}

/*
 * Linux account_process_tick(): charge this tick to whoever runs now, by the
 * mode the interrupt came from. A tick that lands in a syscall or any other
 * kernel code run for @p is system time; one that interrupts userspace is
 * user time. Do not infer busy from other READY tasks: that made /proc/stat
 * idle read 0% on a quiet desktop while the idle task was actually running.
 */
static void account_process_tick(process_t *p, int user_tick)
{
	if (!p || is_idle_task(p))
	{
		clock_cpu_idle++;
		return;
	}
	if (user_tick)
	{
		p->utime++;
		clock_cpu_user++;
	}
	else
	{
		p->stime++;
		clock_cpu_system++;
	}
	process_itimer_cpu_tick(p, user_tick);
}

/* The tick of the timekeeping CPU (Linux tick_periodic()). */
void clock_tick(void)
{
	uint64_t now_ms;

	if (!clock_ready)
		return;
	atomic64_add(1, &jiffies_64);
	timekeeping_tick();
	account_process_tick(process_get_current(),
			     exception_frame_is_user(cpu_local_irq_frame()));
	calc_global_load_tick();

	now_ms = clock_get_uptime_milliseconds();
	/* POSIX ITIMER_REAL → SIGALRM (setitimer(2), alarm(2)). */
	process_itimer_tick(now_ms);
	/* Timed waits (nanosleep, poll timeout) and poll fd timeouts. */
	ir0_clock_wait_fire_due(now_ms);
	(void)poll_wake_check_nosched();

	/* The quantum ran out: preempt on the way out of the interrupt. */
	if (++quantum_ticks >= CLOCK_QUANTUM_TICKS)
	{
		quantum_ticks = 0;
		resched_curr();
	}
}

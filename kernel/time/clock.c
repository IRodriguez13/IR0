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
#include <ir0/klog_event.h>
#include <ir0/ktm/klog.h>
#include <ir0/loadavg.h>
#include <ir0/percpu.h>
#include <ir0/cpu.h>
#include <ir0/process.h>
#include <ir0/rtc.h>
#include <ir0/sched.h>
#include <ir0/smp.h>
#include <ir0/syscall_frame.h>
#include <ir0/timekeeping.h>
#include <ir0/timer.h>

/* Ticks per scheduler quantum (~10 ms). */
#define CLOCK_QUANTUM_TICKS \
	(CONFIG_TICK_RATE_HZ >= 100 ? CONFIG_TICK_RATE_HZ / 100 : 1)

static int clock_ready;

/* Linux jiffies_64: written by the timekeeping CPU's tick only. */
static atomic64_t jiffies_64;

/* The CPU whose tick keeps time (Linux tick_do_timer_cpu). */
static const unsigned int tick_do_timer_cpu = 0;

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

/* /proc/uptime: the idle time of every online CPU, summed as Linux does. */
uint64_t clock_get_idle_milliseconds(void)
{
	uint64_t online = cpu_online_mask();
	uint64_t idle = 0;
	unsigned int cpu;

	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		uint64_t i;

		if (!(online & ((uint64_t)1 << cpu)))
			continue;
		clock_get_cpu_accounting(cpu, NULL, NULL, &i);
		idle += i;
	}
	return jiffies_to_usecs(idle) / 1000;
}

/* Linux kcpustat_cpu(cpu): the ticks @cpu charged to each mode. */
void clock_get_cpu_accounting(unsigned int cpu, uint64_t *user,
			      uint64_t *system, uint64_t *idle)
{
	const struct ir0_cpu_local *area = cpu_local_by_id(cpu);

	if (user)
		*user = area ? area->cpustat[CPUTIME_USER] : 0;
	if (system)
		*system = area ? area->cpustat[CPUTIME_SYSTEM] : 0;
	if (idle)
		*idle = area ? area->cpustat[CPUTIME_IDLE] : 0;
}

uint32_t clock_get_timer_frequency(void)
{
	return CONFIG_TICK_RATE_HZ;
}

/*
 * clock_sleep - Sleep at least @milliseconds (Linux msleep_interruptible).
 *
 * A task sleeps in the clock wait until the timer wakes it; a pending
 * signal ends the sleep early with -EINTR. Until the scheduler of this CPU
 * runs its first task there is nothing to switch to, whatever current says
 * (boot gives the boot stack a task to act for): it is a bounded udelay().
 */
int clock_sleep(uint32_t milliseconds)
{
	if (!cpu_local()->sched_has_running_context)
	{
		udelay((unsigned long)milliseconds * 1000UL);
		return 0;
	}
	return ir0_clock_wait_block_until(ktime_get_ns() + NSEC_PER_MSEC *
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
 * Linux account_process_tick(): charge @ticks to whoever runs now, by the
 * mode the interrupt came from. A tick that lands in a syscall or any other
 * kernel code run for @p is system time; one that interrupts userspace is
 * user time. Do not infer busy from other READY tasks: that made /proc/stat
 * idle read 0% on a quiet desktop while the idle task was actually running.
 */
static void account_process_tick(struct ir0_cpu_local *cpu, process_t *p,
				 int user_tick, uint64_t ticks)
{
	if (!p || is_idle_task(p))
	{
		cpu->cpustat[CPUTIME_IDLE] += ticks;
		return;
	}
	if (user_tick)
	{
		p->used.utime += ticks;
		cpu->cpustat[CPUTIME_USER] += ticks;
	}
	else
	{
		p->used.stime += ticks;
		cpu->cpustat[CPUTIME_SYSTEM] += ticks;
	}
	process_itimer_cpu_tick(p, user_tick, ticks);
}

/*
 * The periods since this CPU's last tick. An interrupt that came late, with
 * interrupts off or the virtual CPU not running, stands for all it missed
 * (Linux tick_do_update_jiffies64()); one a little early for none.
 */
static uint64_t tick_elapsed(struct ir0_cpu_local *cpu)
{
	uint64_t now = ktime_get_ns();
	uint64_t ticks;

	if (cpu->tick_counted_ns == 0)
	{
		cpu->tick_counted_ns = now;
		return 1;
	}
	if (now < cpu->tick_counted_ns)
		return 0;
	ticks = (now - cpu->tick_counted_ns) / TICK_NSEC;
	cpu->tick_counted_ns += ticks * TICK_NSEC;
	return ticks;
}

/*
 * This CPU's next event: its next tick, or, on the timekeeping CPU, the
 * first timer due sooner (Linux tick_sched as an hrtimer). The local timer
 * is one-shot: each interrupt sets the next one.
 */
static void tick_program(struct ir0_cpu_local *cpu)
{
	uint64_t next = cpu->tick_counted_ns + TICK_NSEC;

	if (cpu_id() == tick_do_timer_cpu)
	{
		uint64_t first = timer_next_expiry();

		if (first < next)
			next = first;
	}
	atomic64_set(&cpu->next_event_ns, (int64_t)next);
	clockevent_program(next);
}

void tick_timer_queued(uint64_t expires_ns)
{
	struct ir0_cpu_local *cpu;
	unsigned long flags;

	if (!clock_ready)
		return;
	flags = irq_save();
	cpu = cpu_local();
	if (cpu_id() == tick_do_timer_cpu)
	{
		if (expires_ns < (uint64_t)atomic64_read(&cpu->next_event_ns))
			tick_program(cpu);
	}
	else if (expires_ns < (uint64_t)atomic64_read(
			 &cpu_local_by_id(tick_do_timer_cpu)->next_event_ns))
	{
		/*
		 * Racing its tick_program() this may miss: then the timer is
		 * at most one tick late, as before.
		 */
		smp_send_reschedule(tick_do_timer_cpu);
	}
	irq_restore(flags);
}

/*
 * Linux tick_handle_periodic(): the periodic local timer interrupt of
 * every CPU. The timekeeping CPU advances time, the load average and the
 * timer queue (tick_periodic()); each CPU then charges the tick to the
 * task it runs and ends its quantum (update_process_times()).
 */
void tick_handle_periodic(void)
{
	struct ir0_cpu_local *cpu = cpu_local();
	process_t *curr;
	uint64_t ticks;

	cpu->local_timer_ticks++;
	if (!clock_ready)
	{
		clockevent_program(0);
		return;
	}
	if (cpu_id() == tick_do_timer_cpu)
	{
		timekeeping_tick();
		ticks = tick_elapsed(cpu);
		atomic64_add((int64_t)ticks, &jiffies_64);
		calc_global_load_tick((unsigned long)ticks);
		/* Sleeps, ITIMER_REAL and every other kernel timer now due. */
		run_timers(ktime_get_ns());
		printk_tick();
	}
	else
		ticks = tick_elapsed(cpu);
	curr = process_get_current();
	account_process_tick(cpu, curr,
			     exception_frame_is_user(cpu_local_irq_frame()),
			     ticks);

	/*
	 * The quantum ran out: preempt on the way out of the interrupt. An
	 * interrupt for a timer between ticks counts no tick.
	 */
	if (curr && !is_idle_task(curr) && ticks &&
	    (cpu->quantum_ticks += (unsigned int)ticks) >= CLOCK_QUANTUM_TICKS)
	{
		cpu->quantum_ticks = 0;
		resched_curr();
	}
	tick_program(cpu);
}

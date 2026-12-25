/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: timer.c
 * Description: ARM64 generic timer: system counter clocksource and the tick
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <stdint.h>
#include <config.h>
#include <ir0/ktm/klog.h>
#include <ir0/clock.h>
#include <ir0/delay.h>
#include <ir0/cpu.h>
#include <ir0/smp.h>
#include <ir0/irq.h>
#include <ir0/timekeeping.h>
#include <asm/vdso_contract.h>
#include "irq_backend.h"
#include "timer.h"

#define CNTP_CTL_ENABLE		1UL
/* CNTKCTL_EL1: EL0 reads CNTPCT_EL0 / CNTVCT_EL0, uses the EL0 timers. */
#define CNTKCTL_EL0PCTEN	(1UL << 0)
#define CNTKCTL_EL0VCTEN	(1UL << 1)
#define CNTKCTL_EL0VTEN		(1UL << 8)
#define CNTKCTL_EL0PTEN		(1UL << 9)

static uint64_t g_cntfrq;
static volatile int g_timer_irq_seen;

int arm64_timer_irq_seen(void)
{
	return g_timer_irq_seen;
}

uint64_t timer_read(void)
{
	uint64_t pct;

	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(pct) :: "memory");
	return pct;
}

static uint64_t cntfrq(void)
{
	if (g_cntfrq == 0)
		__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(g_cntfrq));
	return g_cntfrq;
}

static void cntp_write(uint64_t cval, uint64_t ctl)
{
	__asm__ volatile("msr cntp_cval_el0, %0" :: "r"(cval) : "memory");
	__asm__ volatile("msr cntp_ctl_el0, %0" :: "r"(ctl) : "memory");
	__asm__ volatile("isb" ::: "memory");
}

/*
 * The next tick of this CPU, one period after the last compare value: an
 * absolute deadline, so the time the handler takes does not stretch the
 * period (re-arming TVAL from the handler drifted by that much each tick).
 * After a missed deadline, the period restarts from now.
 */
void arch_timer_periodic_arm(void)
{
	uint64_t period = cntfrq() / CONFIG_TICK_RATE_HZ;
	uint64_t now = timer_read();
	uint64_t cval;

	if (period == 0)
		return;
	__asm__ volatile("mrs %0, cntp_cval_el0" : "=r"(cval));
	cval += period;
	if ((int64_t)(cval - now) <= 0 || cval - now > period)
		cval = now + period;
	cntp_write(cval, CNTP_CTL_ENABLE);
}

void arch_timer_oneshot_arm(uint32_t ticks)
{
	cntp_write(timer_read() + (ticks ? ticks : 1000U), CNTP_CTL_ENABLE);
}

void arch_timer_oneshot_disarm(void)
{
	__asm__ volatile("msr cntp_ctl_el0, %0" :: "r"(0UL) : "memory");
	__asm__ volatile("isb" ::: "memory");
}

/*
 * One-shot on the EL1 physical timer (Linux arch_timer_set_next_event()):
 * the compare value for the time left to @expires_ns, or a tick for 0.
 * The tick bounds the wait, so a second is the most it is asked for.
 */
void clockevent_program(uint64_t expires_ns)
{
	uint64_t freq = cntfrq();
	uint64_t ticks;

	if (freq == 0)
		return;
	ticks = freq / CONFIG_TICK_RATE_HZ;
	if (expires_ns)
	{
		uint64_t now = ktime_get_ns();
		uint64_t left = expires_ns > now ? expires_ns - now : 0;

		if (left > NSEC_PER_SEC)
			left = NSEC_PER_SEC;
		ticks = left * freq / NSEC_PER_SEC;
		if (ticks == 0)
			ticks = 1;
	}
	cntp_write(timer_read() + ticks, CNTP_CTL_ENABLE);
}

static void arch_timer_irq(uint32_t irq, void *data)
{
	(void)irq;
	(void)data;
	/*
	 * The PPI is per CPU. The boot CPU keeps time and drives the
	 * scheduler (Linux tick_do_timer_cpu); an AP only counts its tick
	 * until it runs tasks (S4). The line stays asserted until the compare
	 * value moves into the future or the timer is disabled.
	 */
	if (cpu_id() != 0)
	{
		/* The tick sets the next event (clockevent_program()). */
		tick_handle_periodic();
		return;
	}
	if (!g_timer_irq_seen)
	{
		g_timer_irq_seen = 1;
		klog_smoke("ARM64_TIMER_IRQ_OK");
	}
	if (!clock_is_ready())
	{
		arch_timer_oneshot_disarm();
		return;
	}
	tick_handle_periodic();
}

void arch_counter_set_user_access(void)
{
	uint64_t ctl;

	__asm__ volatile("mrs %0, cntkctl_el1" : "=r"(ctl));
	ctl &= ~(CNTKCTL_EL0VCTEN | CNTKCTL_EL0VTEN | CNTKCTL_EL0PTEN);
	ctl |= CNTKCTL_EL0PCTEN;
	__asm__ volatile("msr cntkctl_el1, %0; isb" :: "r"(ctl) : "memory");
}

/* Platform setup: take the timer PPI; the tick starts at IRQ unmask. */
void timer_init(void)
{
	arch_counter_set_user_access();
	(void)cntfrq();
	(void)irq_request(ARM64_IRQ_PHYS_TIMER, arch_timer_irq, NULL,
			  "arch_timer");
}

static struct clocksource arch_counter = {
	.name = "arch_sys_counter",
	.read = timer_read,
	.vdso_clock_mode = VDSO_CLOCKMODE_ARCHTIMER,
};

void time_init(void)
{
	if (cntfrq() != 0)
		clocksource_register_hz(&arch_counter, cntfrq());
}

/* Generic-timer delay: CNTPCT_EL0 runs at CNTFRQ_EL0 on every core. */
void udelay(unsigned long us)
{
	uint64_t ticks = ((uint64_t)us * cntfrq() + 999999U) / 1000000U;
	uint64_t start = timer_read();

	while (timer_read() - start < ticks)
		__asm__ volatile("yield" ::: "memory");
}

/** Returns 0 if CNTFRQ looks sane for smoke tag ARM64_TIMER_OK. */
int arch_timer_smoke_ok(void)
{
	return cntfrq() != 0 ? 0 : -1;
}

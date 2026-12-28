/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - WebAssembly: time
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: time.c
 * Description: The clocks of the host, and a timer that its own worker keeps.
 */

#include "wasm.h"

#include <config.h>
#include <ir0/cpu.h>
#include <ir0/delay.h>
#include <ir0/early_clock.h>
#include <ir0/errno.h>
#include <ir0/rtc.h>
#include <ir0/timekeeping.h>
#include <stdint.h>

/*
 * Who waits for the time without sleeping reads the clock: with interrupts
 * on, the tick that has come in the meantime is taken here.
 */
uint64_t timer_read(void)
{
	wasm_irq_poll();
	return host_clock_ns();
}

static struct clocksource host_clocksource = {
	.name = "host",
	.read = timer_read,
};

/* The tick in @delay_ns, instead of the one that was to come. */
static void timer_set(uint64_t delay_ns)
{
	struct wasm_cpu_shared *s = &this_wasm_cpu()->shared;

	__atomic_store_n(&s->deadline_ns, (int64_t)(host_clock_ns() + delay_ns),
			 __ATOMIC_SEQ_CST);
	__atomic_fetch_add(&s->timer_change, 1, __ATOMIC_SEQ_CST);
	host_timer_kick(&s->timer_change);
}

void time_init(void)
{
	clocksource_register_hz(&host_clocksource, NSEC_PER_SEC);
	timer_set(TICK_NSEC);
}

void cpu_local_timer_init(void)
{
	timer_set(TICK_NSEC);
}

/* One-shot: the time left to @expires_ns, or a tick. */
void clockevent_program(uint64_t expires_ns)
{
	uint64_t delay = TICK_NSEC;

	if (expires_ns)
	{
		uint64_t now = ktime_get_ns();

		delay = expires_ns > now ? expires_ns - now : 1;
	}
	timer_set(delay);
}

void udelay(unsigned long us)
{
	uint64_t end = host_clock_ns() + (uint64_t)us * NSEC_PER_USEC;

	while (host_clock_ns() < end)
		;
}

int early_clock_available(void)
{
	return 1;
}

uint64_t early_clock_read(void)
{
	return host_clock_ns();
}

int rtc_init(void)
{
	return 0;
}

int rtc_read_time(rtc_time_t *time)
{
	rtc_unix_to_fields((time_t)(host_realtime_ns() / NSEC_PER_SEC), time);
	return 0;
}

/* The host's clock is not the guest's to set. */
int rtc_set_time(const rtc_time_t *time)
{
	(void)time;
	return -EINVAL;
}

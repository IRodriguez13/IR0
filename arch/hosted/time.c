/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: time
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: time.c
 * Description: The clocks of the host are the clocksource and the tick.
 */

#include "host.h"

#include <config.h>
#include <ir0/cpu.h>
#include <ir0/delay.h>
#include <ir0/early_clock.h>
#include <ir0/ktm/klog.h>
#include <ir0/oops.h>
#include <ir0/errno.h>
#include <ir0/rtc.h>
#include <ir0/timekeeping.h>
#include <stdint.h>

uint64_t timer_read(void)
{
	return host_clock_ns();
}

static struct clocksource host_clocksource = {
	.name = "host",
	.read = timer_read,
};

void time_init(void)
{
	clocksource_register_hz(&host_clocksource, NSEC_PER_SEC);
	if (host_timer_start(TICK_NSEC) != 0)
		panic("hosted: the host gives no timer");
}

/* One-shot on the host timer: the time left to @expires_ns, or a tick. */
void clockevent_program(uint64_t expires_ns)
{
	uint64_t delay = TICK_NSEC;

	if (expires_ns)
	{
		uint64_t now = ktime_get_ns();

		delay = expires_ns > now ? expires_ns - now : 1;
	}
	(void)host_timer_set(delay);
}

void udelay(unsigned long us)
{
	host_delay_ns((uint64_t)us * NSEC_PER_USEC);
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

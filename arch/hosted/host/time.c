/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: clocks of the host
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: time.c
 * Description: The clocks and the delay. The timer is a signal: signal.c.
 */

#include "../host.h"

#include <errno.h>
#include <time.h>

#define NSEC_PER_SEC 1000000000ULL

static uint64_t clock_ns(clockid_t id)
{
	struct timespec ts;

	clock_gettime(id, &ts);
	return (uint64_t)ts.tv_sec * NSEC_PER_SEC + (uint64_t)ts.tv_nsec;
}

uint64_t host_clock_ns(void)
{
	return clock_ns(CLOCK_MONOTONIC);
}

uint64_t host_realtime_ns(void)
{
	return clock_ns(CLOCK_REALTIME);
}

void host_delay_ns(uint64_t ns)
{
	uint64_t end = host_clock_ns() + ns;
	struct timespec ts;

	ts.tv_sec = (time_t)(end / NSEC_PER_SEC);
	ts.tv_nsec = (long)(end % NSEC_PER_SEC);
	/* The timer interrupts it: the end is absolute. */
	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) ==
	       EINTR)
		;
}

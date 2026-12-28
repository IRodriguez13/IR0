/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: serial_input.c
 * Description: A line typed on the serial port (8250 COM1, PL011) reaches
 *              /dev/console readers through the console line discipline,
 *              as a typed key does: ICRNL turns the CR into NL and the
 *              line completes. tests/smoke/smoke_serial_input.py types it after
 *              the ready tag. Built with the conformance runner
 *              (make ir0-selftest-serial-input-{x86,arm64}).
 */

#include "conf.h"

#include <poll.h>
#include <time.h>

#define SERIAL_LINE "serialok\n"

int serial_line_reaches_console(void)
{
	struct pollfd pfd = { 0, POLLIN, 0 };
	struct timespec ts = { 20, 0 };
	char buf[32];
	long t0;
	long n;

	rt_puts("IR0_SERIAL_INPUT_READY\n");
	t0 = rt_now_ms();
	EXPECT(S5(SYS_ppoll, &pfd, 1, &ts, 0, 0), 1);
	/* The harness types the line at once: the poll wakes on it. */
	rt_diag("woke_after_ms", rt_now_ms() - t0);
	CHECK(rt_now_ms() - t0 < 5000);
	n = S3(SYS_read, 0, buf, sizeof(buf));
	EXPECT(n, (long)(sizeof(SERIAL_LINE) - 1));
	CHECK(rt_memeq(buf, SERIAL_LINE, sizeof(SERIAL_LINE) - 1));
	return CONF_PASS;
}

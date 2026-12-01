/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: tty_drivers_pc.c
 * Description: tty drivers of the PC platform.
 */

#include "tty_drivers.h"

#include <stddef.h>

struct tty_driver *const tty_drivers[] = {
	&console_tty_driver,
	&serial8250_tty_driver,
	&pty_tty_driver,
	NULL,
};

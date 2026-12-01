/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: console_tty.c
 * Description: The console tty driver: the VT (and its serial mirror)
 * behind /dev/console, /dev/tty and unredirected stdio.
 */

#include <ir0/console_backend.h>
#include "tty_drivers.h"

static int console_tty_write(struct tty_driver *drv, int index,
			     const char *buf, size_t len, uint8_t attr)
{
	(void)drv;
	(void)index;
	console_backend_write(buf, len, attr);
	return (int)len;
}

static const struct tty_operations console_tty_ops = {
	.write = console_tty_write,
};

struct tty_driver console_tty_driver = {
	.name = "tty",
	.type = TTY_DRIVER_TYPE_CONSOLE,
	.flags = TTY_DRIVER_COLOR,
	.num = 1,
	.ops = &console_tty_ops,
};

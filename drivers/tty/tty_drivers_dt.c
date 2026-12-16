/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: tty_drivers_dt.c
 * Description: tty drivers of the device-tree platform (ARM64).
 */

#include "tty_internal.h"

#include <stddef.h>

struct tty_driver *const tty_drivers[] = {
	&pl011_tty_driver,
	NULL,
};

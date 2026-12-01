/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: tty_drivers.h
 * Description: tty driver table, defined per platform.
 */

#pragma once

#include <ir0/tty.h>

/* NULL-terminated (tty_drivers_<platform>.c). */
extern struct tty_driver *const tty_drivers[];

extern struct tty_driver console_tty_driver;
extern struct tty_driver pty_tty_driver;
extern struct tty_driver serial8250_tty_driver;
extern struct tty_driver pl011_tty_driver;

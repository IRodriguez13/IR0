/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: printk_console.h
 * Description: printk console registry — the sinks klog writes to.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

/* Every rendered klog record and smoke tag. */
#define CON_RECORDS 0x1u
/* Only records worth showing on a screen (NOTICE and up, boot components). */
#define CON_MIRROR  0x2u
/* Raw panic-dump text (klog_print, klog_hex32, klog_hex64). */
#define CON_DUMP    0x4u
/* /dev/console is its terminal (Linux CON_CONSDEV). */
#define CON_CONSDEV 0x8u
/* Every registered console, in registration order. */
#define for_each_console(con) for ((con) = console_first(); (con); (con) = (con)->next)

struct console
{
	const char *name;
	void (*write)(const char *str);
	unsigned int flags;
	/*
	 * The terminal it shows on, as /dev names it, with its number in
	 * *@devt; NULL, or a NULL op, for none (Linux console->device()).
	 */
	const char *(*device)(uint32_t *devt);
	struct console *next;
};

/*
 * Append @con to the registry; consoles receive text in registration order.
 * The serial console is registered statically with CON_RECORDS | CON_DUMP.
 * Boot-time only: the list is not locked.
 */
void register_console(struct console *con);

/* The first registered console, the serial one (for_each_console()). */
struct console *console_first(void);

/*
 * What is written to a console between these stays together; the log holds it
 * for a whole record. Interrupts are off meanwhile: for a few bytes, of any
 * context. After a panic took the console it locks nothing and returns 0, for
 * console_unlock().
 */
int console_lock(unsigned long *flags);
void console_unlock(int locked, unsigned long flags);

/* Write @str to every registered console whose flags include @flag. */
void console_write(unsigned int flag, const char *str);

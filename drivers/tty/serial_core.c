/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: serial_core.c
 * Description: The serial port as a terminal, /dev/ttyS0 or /dev/ttyAMA0
 *              (Linux drivers/tty/serial/serial_core.c): the first port
 *              registered, with the line discipline, termios and job
 *              control of every terminal. While nobody has it open, what
 *              the port receives types into the console instead.
 */

#include "tty_internal.h"
#include <ir0/atomic.h>
#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <string.h>

#define SERIAL_NAME_SIZE	16	/* "ttyAMA0" */
#define SERIAL_DEVICE_ID	0x1a0U

static atomic_t serial_opens;
static char serial_name[SERIAL_NAME_SIZE];

/* Bytes as the line discipline made them, straight to the port. */
static size_t serial_tty_write(struct tty_struct *tty, const char *buf, size_t len)
{
	(void)tty;
	tty_serial_write(buf, len);
	return len;
}

static int serial_tty_open(struct tty_struct *tty)
{
	(void)tty;
	atomic_add(1, &serial_opens);
	return 0;
}

static void serial_tty_close(struct tty_struct *tty)
{
	(void)tty;
	atomic_sub(1, &serial_opens);
}

static const struct tty_operations serial_tty_ops = {
	.write = serial_tty_write,
	.open = serial_tty_open,
	.close = serial_tty_close,
};

static struct tty_struct serial_tty = {
	.lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_OUTER),
	.write_lock = MUTEX_INIT,
	.ops = &serial_tty_ops,
	.termios = TTY_TERMIOS_INIT,
	.wait = WAIT_QUEUE_HEAD_INIT,
};

static devfs_node_t serial_node = {
	.entry = { .mode = 0620, .device_id = SERIAL_DEVICE_ID, .driver_data = &serial_tty },
	.file_ops = &tty_fops,
};

void tty_serial_receive(const char *buf, size_t len)
{
	struct tty_struct *tty = &console_tty;

	if (serial_name[0] && atomic_read(&serial_opens) > 0)
		tty = &serial_tty;
	(void)tty_receive_buf(tty, buf, len);
}

const char *tty_serial_device(uint32_t *devt)
{
	if (!serial_name[0])
		return NULL;
	*devt = serial_tty.dev;
	return serial_name;
}

int serial_tty_init(void)
{
	const struct tty_driver *drv = tty_serial_driver();

	if (!drv)
		return 0;
	if (snprintf(serial_name, sizeof(serial_name), "%s0", drv->name) >=
	    (int)sizeof(serial_name))
		return -ENAMETOOLONG;
	serial_tty.dev = IR0_MKDEV(drv->major, drv->minor_start);
	tty_register(&serial_tty);
	serial_node.entry.name = serial_name;
	serial_node.entry.rdev = serial_tty.dev;
	if (devfs_register_node(&serial_node) != 0)
		return -1;
	return device_create(&tty_class, NULL, serial_tty.dev, &serial_tty, serial_name) ? 0 :
		-ENOMEM;
}

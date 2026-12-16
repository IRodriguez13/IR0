/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: console.c
 * Description: The console terminal: the keyboard and the serial ports
 *              type into it, the screen shows it and the serial port
 *              copies it. Its nodes, and /dev/tty.
 */

#include "tty_internal.h"
#include <ir0/atomic.h>
#include <ir0/console_backend.h>
#include <ir0/copy_user.h>
#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/kbd.h>
#include <ir0/klog.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/video_console.h>

#define CONSOLE_COLOR	0x07U	/* until an escape sequence changes it */
#define CONSOLE_ROWS	25U
#define CONSOLE_COLUMNS	80U
#define CONSOLE_CELL_W	8U
#define CONSOLE_CELL_H	16U
#define SERIAL_BOUNCE	64

static atomic_t userspace_attached;

/* While a program owns the screen (KD_GRAPHICS) only the serial side goes. */
static size_t con_write(struct tty_struct *tty, const char *buf, size_t len)
{
	(void)tty;
	if (vt_is_graphics())
		console_backend_write_serial(buf, len);
	else
		console_backend_write(buf, len, CONSOLE_COLOR);
	return len;
}

static void console_get_winsize(struct tty_struct *tty, struct ir0_winsize *ws)
{
	struct console_geometry geo;
	int rows = console_get_height();
	int columns = console_get_width();
	unsigned int scale;

	(void)tty;
	console_get_geometry(&geo);
	scale = geo.scale ? geo.scale : 1U;
	ws->ws_row = (uint16_t)(rows > 0 ? (unsigned int)rows : CONSOLE_ROWS);
	ws->ws_col = (uint16_t)(columns > 0 ? (unsigned int)columns
					    : CONSOLE_COLUMNS);
	ws->ws_xpixel = (uint16_t)(ws->ws_col *
				   (geo.cell_width ? geo.cell_width
						   : CONSOLE_CELL_W * scale));
	ws->ws_ypixel = (uint16_t)(ws->ws_row *
				   (geo.cell_height ? geo.cell_height
						    : CONSOLE_CELL_H * scale));
}

/*
 * A prompt or a session can end with a modifier held, and its release go
 * to nobody: the next one starts with none.
 */
static void console_input_flushed(struct tty_struct *tty)
{
	static atomic_t tagged;

	(void)tty;
	kbd_reset();
	if (atomic_cmpxchg(&tagged, 0, 1) == 0)
		klog_notice_fmt("TTY", "KBD_STATE_RESYNC (session flush)");
}

/* The next session finds a usable terminal (Linux TTY_DRIVER_RESET_TERMIOS). */
static void console_session_ended(struct tty_struct *tty)
{
	static const struct ir0_termios std = TTY_TERMIOS_INIT;
	unsigned long flags;

	tty_flush_input(tty);
	flags = ir0_spin_lock_irqsave(&tty->lock);
	n_tty_set_termios(tty, &std);
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
}

static const struct tty_operations console_tty_ops = {
	.write = con_write,
	.get_winsize = console_get_winsize,
	.input_flushed = console_input_flushed,
	.session_ended = console_session_ended,
	.ioctl = vt_ioctl,
};

struct tty_struct console_tty = {
	.lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_OUTER),
	.write_lock = MUTEX_INIT,
	.ops = &console_tty_ops,
	.dev = IR0_MKDEV(4, 1),
	.termios = TTY_TERMIOS_INIT,
};

static devfs_node_t dev_console = {
	.entry = { .name = "console", .mode = 0620, .device_id = 3,
		   .rdev = IR0_MKDEV(5, 1), .driver_data = &console_tty },
	.file_ops = &tty_fops,
};

/* Virtual consoles (console_ioctl(2): VT_OPENQRY answers tty1). */
static devfs_node_t dev_tty0 = {
	.entry = { .name = "tty0", .mode = 0620, .device_id = 46,
		   .rdev = IR0_MKDEV(4, 0), .driver_data = &console_tty },
	.file_ops = &tty_fops,
};

static devfs_node_t dev_tty1 = {
	.entry = { .name = "tty1", .mode = 0620, .device_id = 47,
		   .rdev = IR0_MKDEV(4, 1), .driver_data = &console_tty },
	.file_ops = &tty_fops,
};

/* The controlling terminal of whoever opens it. */
static devfs_node_t dev_tty = {
	.entry = { .name = "tty", .mode = 0666, .device_id = 4,
		   .rdev = IR0_MKDEV(5, 0) },
	.file_ops = &tty_fops,
};

/*
 * The bare serial port, for test markers that must not show on the console
 * terminal. Bytes go out as they are; nothing comes in.
 */
static int64_t serial_write(struct file *f, const void *buf, size_t count)
{
	char kbuf[SERIAL_BOUNCE];
	size_t done = 0;
	size_t n;

	(void)f;
	while (done < count)
	{
		n = count - done < sizeof(kbuf) ? count - done : sizeof(kbuf);
		if (copy_from_user(kbuf, (const char *)buf + done, n) != 0)
			return done ? (int64_t)done : -EFAULT;
		tty_serial_write(kbuf, n);
		done += n;
		if (signal_pending(process_get_current()))
			break;
		cond_resched();
	}
	return (int64_t)done;
}

static int64_t serial_read(struct file *f, void *buf, size_t count)
{
	(void)f;
	(void)buf;
	(void)count;
	return 0;
}

static const struct file_operations serial_fops = {
	.type = FILE_DEVFS,
	.unlocked = true,
	.name = "serial",
	.read = serial_read,
	.write = serial_write,
};

static devfs_node_t dev_serial = {
	.entry = { .name = "serial", .mode = 0220, .device_id = 42 },
	.file_ops = &serial_fops,
};

int tty_init(void)
{
	devfs_node_t *const nodes[] = {
		&dev_console, &dev_tty, &dev_tty0, &dev_tty1, &dev_serial,
	};
	size_t i;
	int ret;

	tty_register(&console_tty);
	for (i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++)
	{
		ret = devfs_register_node(nodes[i]);
		if (ret != 0)
			return ret;
	}
	return pty_init();
}

struct file *console_file_open(void)
{
	struct file *f = file_alloc(&tty_fops, &console_tty, O_RDWR,
				    "/dev/console");

	if (f)
		f->dev_node = &dev_console;
	return f;
}

void ir0_console_on_userspace_attach(void)
{
	if (atomic_cmpxchg(&userspace_attached, 0, 1) == 0)
		console_backend_userspace_handoff();
}

int ir0_console_in_userspace(void)
{
	return atomic_read(&userspace_attached);
}

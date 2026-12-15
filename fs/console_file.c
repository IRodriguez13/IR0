/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: console_file.c
 * Description: The boot console as an open file.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "console_file.h"
#include <ir0/console.h>
#include <ir0/copy_user.h>
#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/paging.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <config.h>

#define CONSOLE_COLOR 0x0F
#define CONSOLE_COLOR_ERR 0x0C
/* Bytes written between two looks at pending signals. */
#define CONSOLE_WRITE_STEP 64

static int64_t console_file_read(struct file *f, void *buf, size_t count)
{
	(void)f;
	return count ? syscalls_read_stdio_stdin(buf, count) : 0;
}

static int64_t console_file_write(struct file *f, const void *buf, size_t count)
{
	char kbuf[256];
	size_t done = 0;

	if (count > PAGE_SIZE_4KB)
		count = PAGE_SIZE_4KB;
	while (done < count)
	{
		size_t n = count - done;
		size_t off;

		if (n > sizeof(kbuf))
			n = sizeof(kbuf);
		if (copy_from_user(kbuf, (const char *)buf + done, n) != 0)
			return done ? (int64_t)done : -EFAULT;
		/*
		 * The active graphical VT owns the framebuffer, stdio
		 * included. Diagnostics stay available on the serial console.
		 */
		if (dev_console_is_graphics())
		{
			(void)ir0_console_write_serial(kbuf, n);
			done += n;
			continue;
		}
		/* A binary dump can take minutes: Ctrl+C must end it. */
		for (off = 0; off < n; off += CONSOLE_WRITE_STEP)
		{
			size_t step = n - off;

			if (step > CONSOLE_WRITE_STEP)
				step = CONSOLE_WRITE_STEP;
			if (signal_pending(process_get_current()))
				return done + off ? (int64_t)(done + off)
						  : -ERESTARTSYS;
			(void)ir0_console_write(kbuf + off, step,
						(uint8_t)(uintptr_t)f->private_data);
		}
		done += n;
	}
	return (int64_t)done;
}

static unsigned int console_file_poll(struct file *f)
{
	(void)f;
	return (ir0_console_input_ready() ? POLL_READABLE : 0) | POLL_WRITABLE;
}

static int64_t console_file_ioctl(struct file *f, uint32_t request, void *arg)
{
	struct ir0_termios termios;
	pid_t pg;
	int avail;
	int ret;

	(void)f;
	switch (request)
	{
	case IR0_CONSOLE_TIOCGWINSZ:
		return ir0_console_ioctl_winsize(arg);
	case IR0_CONSOLE_TIOCSWINSZ:
		return ir0_console_ioctl_winsize_set(arg);
	case IR0_TIOCSCTTY:
		return ir0_console_ioctl_set_ctty();
	case IR0_TIOCSTI:
		return ir0_console_ioctl_sti(arg);
	case IR0_TIOCSPGRP:
		if (copy_from_user(&pg, arg, sizeof(pg)) != 0)
			return -EFAULT;
		return ir0_console_set_fg_pgid((int32_t)pg);
	case IR0_TIOCGPGRP:
		pg = (pid_t)ir0_console_get_fg_pgid();
		return copy_to_user(arg, &pg, sizeof(pg)) != 0 ? -EFAULT : 0;
	case IR0_CONSOLE_TCFLSH:
		ir0_console_flush_input_session();
		return 0;
	case IR0_CONSOLE_FIONREAD:
		avail = tty_input_bytes_available();
		return copy_to_user(arg, &avail, sizeof(avail)) != 0 ? -EFAULT
								     : 0;
	case IR0_CONSOLE_TCGETS:
		ret = tty_ioctl_termios_kernel(IR0_CONSOLE_TCGETS, &termios);
		if (ret != 0)
			return ret;
		return copy_to_user(arg, &termios, sizeof(termios)) != 0
			? -EFAULT : 0;
	case IR0_CONSOLE_TCSETS:
	case IR0_CONSOLE_TCSETSW:
	case IR0_CONSOLE_TCSETSF:
		if (copy_from_user(&termios, arg, sizeof(termios)) != 0)
			return -EFAULT;
		return tty_ioctl_termios_kernel(request, &termios);
	default:
		return -ENOTTY;
	}
}

static const struct file_operations console_fops = {
	.type = FILE_CONSOLE,
	.name = "console",
	.read = console_file_read,
	.write = console_file_write,
	.poll = console_file_poll,
	.ioctl = console_file_ioctl,
};

struct file *console_file_open(int stderr_color)
{
	uintptr_t color = stderr_color ? CONSOLE_COLOR_ERR : CONSOLE_COLOR;

	return file_alloc(&console_fops, (void *)color, O_RDWR, "/dev/console");
}

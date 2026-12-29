/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: tty_io.c
 * Description: Terminals as open files (Linux drivers/tty/tty_io.c and
 *              tty_ioctl.c), and the serial ports under the console.
 */

#include "tty_internal.h"
#include <ir0/capability.h>
#include <ir0/clock.h>
#include <ir0/copy_user.h>
#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/klog.h>
#include <ir0/open_flags.h>
#include <ir0/paging.h>
#include <ir0/poll.h>
#include <ir0/printk_console.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/timekeeping.h>
#include <ir0/vt.h>
#include <string.h>

#define TTY_BOUNCE 256
/* Bytes for the serial port with interrupts off: what its FIFO holds. */
#define SERIAL_BURST 16U
/* VTIME counts tenths of a second. */
#define VTIME_MS 100U
/* Room for a NL as CR NL: with less, a writer would wake in vain. */
#define TTY_MIN_ROOM 2U

struct class tty_class = { .name = "tty" };

static struct tty_driver *tty_drivers_list;

int tty_register_driver(struct tty_driver *drv)
{
	struct tty_driver **link;

	if (!drv || !drv->name || !drv->write)
		return -EINVAL;
	for (link = &tty_drivers_list; *link; link = &(*link)->next)
	{
		if (*link == drv)
			return 0;
	}
	drv->next = NULL;
	*link = drv;
	return 0;
}

int tty_register_drivers(void)
{
	struct tty_driver *const *drv;
	int ret = 0;

	for (drv = tty_drivers; *drv; drv++)
	{
		int rc = tty_register_driver(*drv);

		if (rc != 0 && ret == 0)
			ret = rc;
	}
	return ret;
}

struct tty_driver *tty_serial_driver(void)
{
	return tty_drivers_list;
}

void tty_serial_write(const char *buf, size_t len)
{
	unsigned long flags = 0;
	size_t n;
	int locked;

	if (!tty_drivers_list)
		return;
	for (; len; buf += n, len -= n)
	{
		n = len < SERIAL_BURST ? len : SERIAL_BURST;
		locked = console_lock(&flags);
		tty_drivers_list->write(buf, n);
		console_unlock(locked, flags);
	}
}

size_t tty_receive_buf(struct tty_struct *tty, const char *buf, size_t len)
{
	unsigned long flags;
	pid_t pgrp;
	size_t i;
	int sig;
	int rc;

	for (i = 0; i < len; i++)
	{
		flags = ir0_spin_lock_irqsave(&tty->lock);
		rc = n_tty_receive_char(tty, buf[i], &sig);
		pgrp = tty->pgrp;
		ir0_spin_unlock_irqrestore(&tty->lock, flags);
		if (rc != 0)
			break;
		/* Linux __isig(): nobody when there is no foreground group. */
		if (sig && pgrp > 0)
			(void)send_signal_pgrp(pgrp, sig);
	}
	if (i)
		wake_up(&tty->wait);
	return i;
}

size_t tty_kernel_write(struct tty_struct *tty, const char *buf, size_t len)
{
	unsigned long flags;
	size_t done = 0;
	size_t n;

	while (done < len)
	{
		flags = ir0_spin_lock_irqsave(&tty->lock);
		n = n_tty_output(tty, buf + done, len - done);
		ir0_spin_unlock_irqrestore(&tty->lock, flags);
		if (n == 0)
			break;
		done += n;
	}
	return done;
}

void tty_flush_input(struct tty_struct *tty)
{
	unsigned long flags = ir0_spin_lock_irqsave(&tty->lock);

	n_tty_flush_input(tty);
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
	if (tty->ops->input_flushed)
		tty->ops->input_flushed(tty);
	/* A pty master may have waited for this room. */
	wake_up(&tty->wait);
}

static int tty_open(struct file *f)
{
	struct tty_struct *tty = f->dev_node->entry.driver_data;
	int ret;

	/*
	 * /dev/tty0 is the foreground console and /dev/tty whatever terminal
	 * the session has now (Linux tty_lookup_driver()).
	 */
	if (!tty && f->dev_node->entry.rdev == IR0_MKDEV(4, 0))
		tty = vc_tty(vt_foreground());
	else if (!tty)
		tty = tty_of_session(process_get_current()->sid);
	if (!tty)
		return -ENXIO;
	ret = tty->ops->open ? tty->ops->open(tty) : 0;
	if (ret != 0)
		return ret;
	f->private_data = tty;
	tty_open_session(f, tty);
	return 0;
}

static void tty_release(struct file *f)
{
	struct tty_struct *tty = f->private_data;

	if (tty->ops->close)
		tty->ops->close(tty);
}

struct tty_wait
{
	struct tty_struct *tty;
	size_t min;
};

static int tty_input_ready(void *arg, poll_table *pt)
{
	struct tty_wait *w = arg;
	unsigned long flags;
	int ready;

	poll_wait(NULL, &w->tty->wait, pt);
	flags = ir0_spin_lock_irqsave(&w->tty->lock);
	ready = w->tty->hung_up || n_tty_input_available(w->tty, w->min);
	ir0_spin_unlock_irqrestore(&w->tty->lock, flags);
	return ready;
}

/*
 * Linux n_tty_read(). A line when ICANON; without it VMIN and VTIME say
 * when to stop (termios(3)): VTIME runs from the start when VMIN is 0, and
 * from each byte otherwise.
 */
static int64_t tty_read(struct file *f, void *buf, size_t count)
{
	struct tty_struct *tty = f->private_data;
	struct tty_wait wait = { .tty = tty, .min = 1 };
	char kbuf[TTY_BOUNCE];
	uint64_t expire = (uint64_t)-1;
	uint64_t between = 0;
	unsigned long flags;
	size_t minimum = 1;
	size_t done = 0;
	int canon;
	int hung;
	int end;
	int64_t n;

	if (count == 0)
		return 0;
	flags = ir0_spin_lock_irqsave(&tty->lock);
	if (!(tty->termios.c_lflag & IR0_LFLAG_ICANON))
	{
		minimum = tty->termios.c_cc[IR0_CC_VMIN];
		between = tty->termios.c_cc[IR0_CC_VTIME] * VTIME_MS;
	}
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
	if (minimum == 0)
	{
		minimum = 1;
		expire = ktime_get_ns() + between * NSEC_PER_MSEC;
		between = 0;
	}
	if (minimum > count)
		minimum = count;

	for (;;)
	{
		n = count - done < sizeof(kbuf) ? count - done : sizeof(kbuf);
		flags = ir0_spin_lock_irqsave(&tty->lock);
		canon = (tty->termios.c_lflag & IR0_LFLAG_ICANON) != 0;
		hung = tty->hung_up;
		n = hung ? -EAGAIN : n_tty_copy_input(tty, kbuf, (size_t)n, &end);
		ir0_spin_unlock_irqrestore(&tty->lock, flags);
		if (n >= 0)
		{
			/* The other side may have waited for this room. */
			if (tty->ops->write_room)
				wake_up(&tty->wait);
			if (copy_to_user((char *)buf + done, kbuf,
					 (size_t)n) != 0)
				return done ? (int64_t)done : -EFAULT;
			done += (size_t)n;
			if (end || done == count)
				return (int64_t)done;
			if (between)
				expire = ktime_get_ns() +
					 between * NSEC_PER_MSEC;
			/* Take what else there is before any wait. */
			if (canon || n == (int64_t)sizeof(kbuf))
				continue;
		}
		if (done >= minimum || hung ||
		    (expire != (uint64_t)-1 &&
		     ktime_get_ns() >= expire))
			return (int64_t)done;
		if (file_nonblock(f))
			return done ? (int64_t)done : -EAGAIN;
		if (poll_wait_until(tty_input_ready, &wait, expire) < 0)
			return done ? (int64_t)done : -ERESTARTSYS;
	}
}

static int tty_write_lock(struct tty_struct *tty, int nonblock)
{
	if (mutex_trylock(&tty->write_lock))
		return 0;
	if (nonblock)
		return -EAGAIN;
	return mutex_lock_interruptible(&tty->write_lock) ? -ERESTARTSYS : 0;
}

static int64_t tty_write(struct file *f, const void *buf, size_t count)
{
	struct tty_struct *tty = f->private_data;
	char kbuf[TTY_BOUNCE];
	unsigned long flags;
	size_t done = 0;
	size_t off;
	size_t n;
	int64_t ret = tty_write_lock(tty, file_nonblock(f));
	int hung;

	if (ret != 0)
		return ret;
	while (ret == 0 && done < count)
	{
		n = count - done < sizeof(kbuf) ? count - done : sizeof(kbuf);
		if (copy_from_user(kbuf, (const char *)buf + done, n) != 0)
		{
			ret = -EFAULT;
			break;
		}
		for (off = 0; ret == 0 && off < n;)
		{
			size_t took;

			/* A binary dump can take minutes: Ctrl+C ends it. */
			if (signal_pending(process_get_current()))
			{
				ret = -ERESTARTSYS;
				break;
			}
			flags = ir0_spin_lock_irqsave(&tty->lock);
			hung = tty->hung_up;
			took = hung ? 0 : n_tty_output(tty, kbuf + off, n - off);
			ir0_spin_unlock_irqrestore(&tty->lock, flags);
			off += took;
			if (took && tty->ops->write_room)
				wake_up(&tty->wait);
			if (hung)
				ret = -EIO;
			else if (took)
				cond_resched();
			else if (file_nonblock(f))
				ret = -EAGAIN;
			else
				ret = file_wait_event(f, POLLOUT, 0);
		}
		done += off;
	}
	mutex_unlock(&tty->write_lock);
	return done ? (int64_t)done : ret;
}

static unsigned int tty_poll(struct file *f, poll_table *pt)
{
	struct tty_struct *tty = f->private_data;
	const struct ir0_termios *t = &tty->termios;
	unsigned int mask = 0;
	unsigned long flags;
	size_t min = 1;

	poll_wait(f, &tty->wait, pt);
	flags = ir0_spin_lock_irqsave(&tty->lock);
	if (!t->c_cc[IR0_CC_VTIME] && t->c_cc[IR0_CC_VMIN])
		min = t->c_cc[IR0_CC_VMIN];
	if (tty->hung_up)
		mask = POLL_READABLE | POLL_WRITABLE | POLLERR | POLLHUP;
	if (n_tty_input_available(tty, min))
		mask |= POLL_READABLE;
	if (!tty->ops->write_room || tty->ops->write_room(tty) >= TTY_MIN_ROOM)
		mask |= POLL_WRITABLE;
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
	return mask;
}

static int64_t tty_get_winsize(struct tty_struct *tty, void *arg)
{
	struct ir0_winsize ws;
	unsigned long flags = ir0_spin_lock_irqsave(&tty->lock);

	ws = tty->winsize;
	if (!ws.ws_row && !ws.ws_col && tty->ops->get_winsize)
		tty->ops->get_winsize(tty, &ws);
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
	return copy_to_user(arg, &ws, sizeof(ws)) ? -EFAULT : 0;
}

/* Linux tty_do_resize(): the foreground group hears of a new size. */
static int64_t tty_set_winsize(struct tty_struct *tty, const void *arg)
{
	struct ir0_winsize ws;
	unsigned long flags;
	pid_t pgrp = 0;

	if (copy_from_user(&ws, arg, sizeof(ws)) != 0)
		return -EFAULT;
	flags = ir0_spin_lock_irqsave(&tty->lock);
	if (memcmp(&ws, &tty->winsize, sizeof(ws)) != 0)
	{
		tty->winsize = ws;
		pgrp = tty->pgrp;
	}
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
	if (pgrp > 0)
	{
		klog_smoke("PTY_WINCH_SENT");
		(void)send_signal_pgrp(pgrp, SIGWINCH);
	}
	return 0;
}

static int64_t tty_get_termios(struct tty_struct *tty, void *arg)
{
	struct ir0_termios termios;
	unsigned long flags = ir0_spin_lock_irqsave(&tty->lock);

	termios = tty->termios;
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
	return copy_to_user(arg, &termios, sizeof(termios)) ? -EFAULT : 0;
}

static int64_t tty_set_termios(struct tty_struct *tty, const void *arg,
			       int flush)
{
	struct ir0_termios termios;
	unsigned long flags;

	if (copy_from_user(&termios, arg, sizeof(termios)) != 0)
		return -EFAULT;
	if (flush)
		tty_flush_input(tty);
	flags = ir0_spin_lock_irqsave(&tty->lock);
	n_tty_set_termios(tty, &termios);
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
	/* What counts as input may have changed. */
	wake_up(&tty->wait);
	return 0;
}

static int64_t tty_flush(struct tty_struct *tty, unsigned long queue)
{
	unsigned long flags;

	if (queue > IR0_TCIOFLUSH)
		return -EINVAL;
	if (queue != IR0_TCOFLUSH)
		tty_flush_input(tty);
	if (queue != IR0_TCIFLUSH && tty->ops->flush_output)
	{
		flags = ir0_spin_lock_irqsave(&tty->lock);
		tty->ops->flush_output(tty);
		ir0_spin_unlock_irqrestore(&tty->lock, flags);
		wake_up(&tty->wait);
	}
	return 0;
}

/* Linux tiocsti(): one's own terminal, or CAP_SYS_ADMIN. */
static int64_t tty_insert_char(struct tty_struct *tty, const void *arg)
{
	char c;

	if (tty_of_session(process_get_current()->sid) != tty &&
	    !capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (copy_from_user(&c, arg, 1) != 0)
		return -EFAULT;
	(void)tty_receive_buf(tty, &c, 1);
	return 0;
}

static int64_t tty_input_bytes(struct tty_struct *tty, void *arg)
{
	unsigned long flags = ir0_spin_lock_irqsave(&tty->lock);
	int n = (int)n_tty_readable(tty);

	ir0_spin_unlock_irqrestore(&tty->lock, flags);
	return copy_to_user(arg, &n, sizeof(n)) ? -EFAULT : 0;
}

int64_t tty_ioctl_common(struct tty_struct *tty, uint32_t request, void *arg)
{
	switch (request)
	{
	case IR0_CONSOLE_TCGETS:
		return tty_get_termios(tty, arg);
	case IR0_CONSOLE_TCSETS:
	case IR0_CONSOLE_TCSETSW:
	case IR0_CONSOLE_TCSETSF:
		return tty_set_termios(tty, arg, request == IR0_CONSOLE_TCSETSF);
	case IR0_CONSOLE_TCFLSH:
		return tty_flush(tty, (unsigned long)(uintptr_t)arg);
	case IR0_CONSOLE_FIONREAD:
		return tty_input_bytes(tty, arg);
	case IR0_CONSOLE_TIOCGWINSZ:
		return tty_get_winsize(tty, arg);
	case IR0_CONSOLE_TIOCSWINSZ:
		return tty_set_winsize(tty, arg);
	case IR0_TIOCSTI:
		return tty_insert_char(tty, arg);
	default:
		return tty_session_ioctl(tty, request, arg);
	}
}

static int64_t tty_ioctl(struct file *f, uint32_t request, void *arg)
{
	struct tty_struct *tty = f->private_data;
	int64_t ret;

	if (tty->hung_up)
		return request == IR0_TIOCSPGRP ? -ENOTTY : -EIO;
	ret = tty_ioctl_common(tty, request, arg);
	if (ret == -ENOTTY && tty->ops->ioctl)
		ret = tty->ops->ioctl(tty, request, arg);
	return ret;
}

const struct file_operations tty_fops = {
	.type = FILE_DEVFS,
	.name = "tty",
	.open = tty_open,
	.read = tty_read,
	.write = tty_write,
	.poll = tty_poll,
	.ioctl = tty_ioctl,
	.release = tty_release,
};

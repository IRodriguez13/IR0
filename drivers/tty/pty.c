/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: pty.c
 * Description: Pseudo-terminals (Linux drivers/tty/pty.c). An open of
 *              /dev/ptmx is a master; its slave is a terminal,
 *              /dev/pts/<n>, that exists while the master does. What the
 *              master writes is typed into the slave, and what the slave
 *              shows is what the master reads.
 */

#include "tty_internal.h"
#include <ir0/copy_user.h>
#include <ir0/cred.h>
#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/paging.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <string.h>

#define PTY_COUNT	8
#define PTY_OUT_SIZE	4096U	/* a power of two */
#define PTY_BOUNCE	256
#define PTY_SLAVE_MAJOR	136	/* UNIX98_PTY_SLAVE_MAJOR */
/* Internal handles of /dev/pts/0..7. */
#define PTS0_DEVICE_ID	48U
#define PTS_PTMX_DEVICE_ID 0x130U
/* Linux <asm-generic/termbits.h>: the status byte of a packet-mode read. */
#define TIOCPKT_DATA		0x00
#define TIOCPKT_FLUSHREAD	0x01
#define TIOCPKT_FLUSHWRITE	0x02

struct pty_pair
{
	struct tty_struct tty;	/* the slave; its lock guards the rest */
	int master_open;
	int locked;		/* TIOCSPTLCK: the slave does not open yet */
	int slaves;		/* open files of the slave */
	int slave_closed;	/* it was open and no longer is */
	int packet;		/* TIOCPKT: master reads start with a status */
	uint8_t pkt_status;	/* TIOCPKT_FLUSH* not read yet */
	size_t out_head;	/* grow without wrapping */
	size_t out_tail;
	char out[PTY_OUT_SIZE];	/* from the slave, for the master */
};

static struct pty_pair pty_pairs[PTY_COUNT];
static devfs_node_t pts_nodes[PTY_COUNT];
static char pts_names[PTY_COUNT][8];

static struct pty_pair *pty_of(struct tty_struct *tty)
{
	return (struct pty_pair *)((char *)tty - offsetof(struct pty_pair, tty));
}

static int pty_index(const struct pty_pair *p)
{
	return (int)(p - pty_pairs);
}

/* The slave side: a terminal. */

static size_t pty_room(struct tty_struct *tty)
{
	struct pty_pair *p = pty_of(tty);

	return PTY_OUT_SIZE - (p->out_head - p->out_tail);
}

static size_t pty_write(struct tty_struct *tty, const char *buf, size_t len)
{
	struct pty_pair *p = pty_of(tty);
	size_t room = pty_room(tty);
	size_t i;

	if (len > room)
		len = room;
	for (i = 0; i < len; i++)
		p->out[p->out_head++ & (PTY_OUT_SIZE - 1U)] = buf[i];
	return len;
}

static void pty_flush_output(struct tty_struct *tty)
{
	struct pty_pair *p = pty_of(tty);

	p->out_tail = p->out_head;
	if (p->packet)
		p->pkt_status |= TIOCPKT_FLUSHWRITE;
}

static int pts_open(struct tty_struct *tty)
{
	struct pty_pair *p = pty_of(tty);
	unsigned long flags = ir0_spin_lock_irqsave(&tty->lock);
	int ret = 0;

	if (!p->master_open || p->locked || tty->hung_up)
	{
		ret = -EIO;
	}
	else
	{
		p->slaves++;
		p->slave_closed = 0;
	}
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
	return ret;
}

static void pts_close(struct tty_struct *tty)
{
	struct pty_pair *p = pty_of(tty);
	unsigned long flags = ir0_spin_lock_irqsave(&tty->lock);

	if (--p->slaves == 0)
		p->slave_closed = 1;
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
	wake_up(&p->tty.wait);
}

/* The slave dropped its input: a packet-mode master hears of it (Linux). */
static void pty_input_flushed(struct tty_struct *tty)
{
	struct pty_pair *p = pty_of(tty);
	unsigned long flags = ir0_spin_lock_irqsave(&tty->lock);

	if (p->packet)
		p->pkt_status |= TIOCPKT_FLUSHREAD;
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
	wake_up(&p->tty.wait);
}

static const struct tty_operations pts_ops = {
	.write = pty_write,
	.write_room = pty_room,
	.flush_output = pty_flush_output,
	.input_flushed = pty_input_flushed,
	.open = pts_open,
	.close = pts_close,
};

/* The master side: a file of its own. */

/* Take @p for a new master, if nobody has either side of it. */
static int pty_claim(struct pty_pair *p)
{
	static const struct ir0_termios std = TTY_TERMIOS_INIT;
	struct tty_struct *tty = &p->tty;
	unsigned long flags = ir0_spin_lock_irqsave(&tty->lock);
	int ok = !p->master_open && !p->slaves;

	if (ok)
	{
		p->master_open = 1;
		p->locked = 1;
		p->slave_closed = 0;
		p->packet = 0;
		p->pkt_status = 0;
		p->out_tail = p->out_head;
		tty->hung_up = 0;
		tty->termios = std;
		/* Linux tty_std_termios: with ECHO clear, not even the NL. */
		tty->termios.c_lflag &= ~IR0_LFLAG_ECHONL;
		memset(&tty->winsize, 0, sizeof(tty->winsize));
		tty->session = 0;
		tty->pgrp = 0;
		n_tty_flush_input(tty);
	}
	ir0_spin_unlock_irqrestore(&tty->lock, flags);
	return ok;
}

static void pty_unclaim(struct pty_pair *p)
{
	unsigned long flags = ir0_spin_lock_irqsave(&p->tty.lock);

	p->master_open = 0;
	ir0_spin_unlock_irqrestore(&p->tty.lock, flags);
}

static int ptmx_open(struct file *f)
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	devfs_node_t *node;
	int i;

	for (i = 0; i < PTY_COUNT && !pty_claim(&pty_pairs[i]); i++)
		;
	if (i == PTY_COUNT)
		return -ENOSPC;
	node = &pts_nodes[i];
	node->entry.uid = cred->euid;
	node->entry.gid = cred->egid;
	if (devfs_register_node(node) != 0)
	{
		pty_unclaim(&pty_pairs[i]);
		return -ENOMEM;
	}
	f->private_data = &pty_pairs[i];
	return 0;
}

static void ptmx_release(struct file *f)
{
	struct pty_pair *p = f->private_data;

	tty_hangup(&p->tty);
	devfs_unregister_node(&pts_nodes[pty_index(p)]);
	pty_unclaim(p);
}

/*
 * 0 when there is nothing, -EIO when there never will be more. In packet
 * mode (Linux n_tty_read()) a read is a status byte alone, or
 * TIOCPKT_DATA and the data; @count is then at least 2.
 */
static int64_t pty_fetch(struct pty_pair *p, char *buf, size_t count)
{
	unsigned long flags = ir0_spin_lock_irqsave(&p->tty.lock);
	size_t n = 0;
	int closed = p->slave_closed;

	if (p->packet && p->pkt_status)
	{
		buf[0] = (char)p->pkt_status;
		p->pkt_status = 0;
		ir0_spin_unlock_irqrestore(&p->tty.lock, flags);
		return 1;
	}
	if (p->packet && p->out_tail != p->out_head)
		buf[n++] = TIOCPKT_DATA;
	while (n < count && p->out_tail != p->out_head)
		buf[n++] = p->out[p->out_tail++ & (PTY_OUT_SIZE - 1U)];
	ir0_spin_unlock_irqrestore(&p->tty.lock, flags);
	return n || !closed ? (int64_t)n : -EIO;
}

static int64_t ptmx_read(struct file *f, void *buf, size_t count)
{
	struct pty_pair *p = f->private_data;
	char kbuf[PTY_BOUNCE];
	size_t done = 0;
	int64_t n;

	if (p->packet && count < 2)
		return count ? -EINVAL : 0;
	while (done < count)
	{
		n = pty_fetch(p, kbuf, count - done < sizeof(kbuf)
					       ? count - done : sizeof(kbuf));
		if (n > 0)
		{
			wake_up(&p->tty.wait);
			if (copy_to_user((char *)buf + done, kbuf,
					 (size_t)n) != 0)
				return done ? (int64_t)done : -EFAULT;
			done += (size_t)n;
			if (p->packet)
				break;
			continue;
		}
		if (done)
			break;
		if (n < 0)
			return n;
		if (file_nonblock(f))
			return -EAGAIN;
		n = file_wait_event(f, POLLIN, 0);
		if (n < 0)
			return n;
	}
	return (int64_t)done;
}

static int64_t ptmx_write(struct file *f, const void *buf, size_t count)
{
	struct pty_pair *p = f->private_data;
	char kbuf[PTY_BOUNCE];
	size_t done = 0;
	int64_t ret;
	size_t took;
	size_t n;

	while (done < count)
	{
		n = count - done < sizeof(kbuf) ? count - done : sizeof(kbuf);
		if (copy_from_user(kbuf, (const char *)buf + done, n) != 0)
			return done ? (int64_t)done : -EFAULT;
		took = tty_receive_buf(&p->tty, kbuf, n);
		done += took;
		if (took == n)
		{
			cond_resched();
			continue;
		}
		if (file_nonblock(f))
			return done ? (int64_t)done : -EAGAIN;
		ret = file_wait_event(f, POLLOUT, 0);
		if (ret < 0)
			return done ? (int64_t)done : ret;
	}
	return (int64_t)done;
}

static unsigned int ptmx_poll(struct file *f, poll_table *pt)
{
	struct pty_pair *p = f->private_data;
	unsigned long flags;
	unsigned int mask = 0;

	poll_wait(f, &p->tty.wait, pt);
	flags = ir0_spin_lock_irqsave(&p->tty.lock);
	if (p->out_head != p->out_tail || (p->packet && p->pkt_status))
		mask |= POLL_READABLE;
	if (n_tty_has_room(&p->tty))
		mask |= POLL_WRITABLE;
	if (p->slave_closed)
		mask |= POLLHUP;
	ir0_spin_unlock_irqrestore(&p->tty.lock, flags);
	return mask;
}

static int64_t ptmx_put(void *arg, int value)
{
	return copy_to_user(arg, &value, sizeof(value)) ? -EFAULT : 0;
}

static int64_t ptmx_set_lock(struct pty_pair *p, const void *arg)
{
	unsigned long flags;
	int lock;

	if (copy_from_user(&lock, arg, sizeof(lock)) != 0)
		return -EFAULT;
	flags = ir0_spin_lock_irqsave(&p->tty.lock);
	p->locked = lock != 0;
	ir0_spin_unlock_irqrestore(&p->tty.lock, flags);
	return 0;
}

static int64_t ptmx_set_packet(struct pty_pair *p, const void *arg)
{
	unsigned long flags;
	int on;

	if (copy_from_user(&on, arg, sizeof(on)) != 0)
		return -EFAULT;
	flags = ir0_spin_lock_irqsave(&p->tty.lock);
	if (on && !p->packet)
		p->pkt_status = 0;
	p->packet = on != 0;
	ir0_spin_unlock_irqrestore(&p->tty.lock, flags);
	return 0;
}

/* Linux ptm_open_peer(): the slave of @p, opened for the caller. */
static int64_t ptmx_open_peer(struct pty_pair *p, int flags)
{
	char path[32];

	snprintf(path, sizeof(path), "/dev/%s", pts_names[pty_index(p)]);
	return file_open_fd(path, flags);
}

static int64_t ptmx_ioctl(struct file *f, uint32_t request, void *arg)
{
	struct pty_pair *p = f->private_data;
	unsigned long queue = (unsigned long)(uintptr_t)arg;

	switch (request)
	{
	case IR0_TIOCGPTN:
		return ptmx_put(arg, pty_index(p));
	case IR0_TIOCSPTLCK:
		return ptmx_set_lock(p, arg);
	case IR0_TIOCPKT:
		return ptmx_set_packet(p, arg);
	case IR0_TIOCGPKT:
		return ptmx_put(arg, p->packet);
	case IR0_TIOCGPTPEER:
		return ptmx_open_peer(p, (int)(uintptr_t)arg);
	case IR0_CONSOLE_FIONREAD:
		return ptmx_put(arg, (int)(p->out_head - p->out_tail));
	case IR0_CONSOLE_TCFLSH:
		/* What the master has to read is the slave's output. */
		if (queue == IR0_TCIFLUSH || queue == IR0_TCOFLUSH)
			queue = queue == IR0_TCIFLUSH ? IR0_TCOFLUSH : IR0_TCIFLUSH;
		return tty_ioctl_common(&p->tty, request,
					(void *)(uintptr_t)queue);
	case IR0_TIOCGPGRP:
		/* The master asks without being in the session. */
		return ptmx_put(arg, p->tty.pgrp);
	case IR0_TIOCGSID:
		return p->tty.session ? ptmx_put(arg, p->tty.session) : -ENOTTY;
	default:
		return tty_ioctl_common(&p->tty, request, arg);
	}
}

static const struct file_operations ptmx_fops = {
	.type = FILE_DEVFS,
	.name = "ptmx",
	.open = ptmx_open,
	.read = ptmx_read,
	.write = ptmx_write,
	.poll = ptmx_poll,
	.ioctl = ptmx_ioctl,
	.release = ptmx_release,
};

static devfs_node_t dev_ptmx = {
	.entry = { .name = "ptmx", .mode = 0666, .device_id = 43,
		   .rdev = IR0_MKDEV(5, 2) },
	.file_ops = &ptmx_fops,
};

/* /dev/pts/ptmx: every devpts has its own (Linux ptmxmode). */
static devfs_node_t pts_ptmx = {
	.entry = { .name = "pts/ptmx", .mode = 0666,
		   .device_id = PTS_PTMX_DEVICE_ID, .rdev = IR0_MKDEV(5, 2) },
	.file_ops = &ptmx_fops,
};

int pty_init(void)
{
	int i;

	for (i = 0; i < PTY_COUNT; i++)
	{
		struct tty_struct *tty = &pty_pairs[i].tty;
		devfs_entry_t *entry = &pts_nodes[i].entry;

		tty->lock = (ir0_spinlock_t)IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_OUTER);
		mutex_init(&tty->write_lock);
		init_waitqueue_head(&tty->wait);
		tty->ops = &pts_ops;
		tty->dev = IR0_MKDEV(PTY_SLAVE_MAJOR, i);
		tty_register(tty);
		snprintf(pts_names[i], sizeof(pts_names[i]), "pts/%d", i);
		entry->name = pts_names[i];
		entry->mode = 0620;
		entry->device_id = PTS0_DEVICE_ID + (uint32_t)i;
		entry->rdev = IR0_MKDEV(PTY_SLAVE_MAJOR, i);
		entry->driver_data = tty;
		pts_nodes[i].file_ops = &tty_fops;
	}
	if (devfs_register_node(&pts_ptmx) != 0)
		return -1;
	if (devfs_register_node(&dev_ptmx) != 0)
		return -1;
	return device_create(&tty_class, NULL, dev_ptmx.entry.rdev, NULL, "ptmx") ? 0 : -ENOMEM;
}

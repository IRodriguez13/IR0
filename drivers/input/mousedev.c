/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: mousedev.c
 * Description: PS/2 mouse emulation, Linux drivers/input/mousedev.c
 *              model: every pointer device (REL_X, REL_Y, BTN_LEFT) gets
 *              /dev/input/mouseN, and all of them feed /dev/input/mice;
 *              both read as standard three-byte PS/2 packets. /dev/mouse
 *              is mice under its IR0 name. Each open has its own packet
 *              queue. mice and each mouseN are devices of the input class
 *              (/sys/class/input), mouseN below its input device.
 */

#include <ir0/input.h>
#include <ir0/wait.h>
#include <ir0/copy_user.h>
#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/io_async.h>
#include <ir0/kmem.h>
#include <ir0/poll.h>
#include <ir0/spinlock.h>
#include <ir0/types.h>
#include <string.h>

/*
 * Internal devfs handles of /dev/input/mice (13, 63), legacy /dev/mouse
 * and /dev/input/mouseN (13, 32 + N).
 */
#define MOUSEDEV_DEVICE_ID	0x121u
#define MOUSEDEV_LEGACY_ID	7u
#define MOUSEDEV_DEVICE_ID_BASE	0x150u	/* after DRM's, before the VTs' */
#define MOUSEDEV_MAJOR		13
#define MOUSEDEV_MINOR_BASE	32
#define MOUSEDEV_MINORS		31
#define MOUSEDEV_MIX		63
#define MOUSEDEV_PACKETS	16u

struct mousedev_packet
{
	int dx;
	int dy;
	unsigned int buttons;
};

struct mousedev_client;

/* mouseN, or mice: what its readers are due. */
struct mousedev
{
	struct input_handle handle;
	struct mousedev_client *clients;
	struct mousedev_packet pending;
	unsigned int buttons;
	int changed;
	/* One for the device while connected, one per client. */
	int refs;
	int exist;
	int minor;		/* N of mouseN; -1 for mice */
	struct device dev;
	/* Readers and pollers of its clients (Linux mousedev->wait). */
	wait_queue_head_t wait;
};

struct mousedev_client
{
	struct mousedev_client *next;
	struct mousedev *mousedev;
	unsigned int head;
	unsigned int tail;
	struct mousedev_packet packets[MOUSEDEV_PACKETS];
	/* The packet being read, byte by byte. */
	uint8_t ps2[3];
	unsigned int bufsiz;
	unsigned int pos;
};

/*
 * Guards mousedev_table, every mousedev's state and client list, and every
 * client queue. Taken inside the input core lock.
 */
static ir0_spinlock_t mousedev_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
static struct mousedev *mousedev_table[MOUSEDEV_MINORS];
static struct mousedev mousedev_mix = {
	.refs = 1, .exist = 1, .minor = -1,
	.wait = WAIT_QUEUE_HEAD_INIT,
};
/*
 * The nodes outlive the devices: an open() that found one just before its
 * device left looks mousedev_table up, and finds nobody or the next device.
 */
static devfs_node_t mousedev_nodes[MOUSEDEV_MINORS];
static char mousedev_names[MOUSEDEV_MINORS][16];
/* Reports queued since the last mousedev_wake(): one bit per minor, and mice. */
static uint32_t mousedev_notify_minors;
static int mousedev_notify_mix;

static int clamp127(int v)
{
	return v > 127 ? 127 : (v < -127 ? -127 : v);
}

static void mousedev_put(struct mousedev *m)
{
	unsigned long flags;
	int free_it;

	flags = ir0_spin_lock_irqsave(&mousedev_lock);
	free_it = --m->refs == 0 && m != &mousedev_mix;
	ir0_spin_unlock_irqrestore(&mousedev_lock, flags);
	if (free_it)
		kfree(m);
}

/* Caller holds mousedev_lock. mousedev_notify_readers() */
static void mousedev_report(struct mousedev *m)
{
	struct mousedev_client *c;

	m->pending.buttons = m->buttons;
	for (c = m->clients; c; c = c->next)
	{
		unsigned int next = (c->head + 1u) % MOUSEDEV_PACKETS;

		/* Full: the newest state replaces the oldest packet. */
		if (next == c->tail)
			c->tail = (c->tail + 1u) % MOUSEDEV_PACKETS;
		c->packets[c->head] = m->pending;
		c->head = next;
	}
	m->pending.dx = 0;
	m->pending.dy = 0;
	m->changed = 0;
}

/* Caller holds mousedev_lock: @m's share of one event. */
static void mousedev_update(struct mousedev *m, unsigned int type, unsigned int code, int value)
{
	static const unsigned int btn_bits[] = {
		[BTN_LEFT - BTN_MOUSE] = 1u << 0,
		[BTN_RIGHT - BTN_MOUSE] = 1u << 1,
		[BTN_MIDDLE - BTN_MOUSE] = 1u << 2,
		[BTN_SIDE - BTN_MOUSE] = 1u << 3,
		[BTN_EXTRA - BTN_MOUSE] = 1u << 4,
	};

	if (type == EV_REL)
	{
		if (code == REL_X)
			m->pending.dx += value;
		else if (code == REL_Y)
			/* PS/2 counts up as positive, evdev down. */
			m->pending.dy -= value;
		m->changed = 1;
	}
	else if (type == EV_KEY && code >= BTN_LEFT && code <= BTN_EXTRA)
	{
		if (value)
			m->buttons |= btn_bits[code - BTN_MOUSE];
		else
			m->buttons &= ~btn_bits[code - BTN_MOUSE];
		m->changed = 1;
	}
}

static void mousedev_event(struct input_handle *handle, unsigned int type,
			   unsigned int code, int value)
{
	struct mousedev *m = handle->private;
	unsigned long flags;

	flags = ir0_spin_lock_irqsave(&mousedev_lock);
	mousedev_update(m, type, code, value);
	mousedev_update(&mousedev_mix, type, code, value);
	if (type == EV_SYN && code == SYN_REPORT)
	{
		if (m->changed)
		{
			mousedev_report(m);
			mousedev_notify_minors |= 1u << m->minor;
		}
		if (mousedev_mix.changed)
		{
			mousedev_report(&mousedev_mix);
			mousedev_notify_mix = 1;
		}
	}
	ir0_spin_unlock_irqrestore(&mousedev_lock, flags);
}

/*
 * Input core deferred(): the core lock is dropped.
 * mousedev_notify_readers(): wake pollers and send SIGIO (kill_fasync),
 * which takes the process registry, an outer lock of the input core's.
 */
static void mousedev_wake(struct input_handler *handler)
{
	unsigned long flags;
	uint32_t minors;
	int mix;
	int minor;

	(void)handler;
	flags = ir0_spin_lock_irqsave(&mousedev_lock);
	minors = mousedev_notify_minors;
	mix = mousedev_notify_mix;
	mousedev_notify_minors = 0;
	mousedev_notify_mix = 0;
	for (minor = 0; minor < MOUSEDEV_MINORS; minor++)
		if ((minors & (1u << minor)) && mousedev_table[minor])
			wake_up(&mousedev_table[minor]->wait);
	if (mix)
		wake_up(&mousedev_mix.wait);
	ir0_spin_unlock_irqrestore(&mousedev_lock, flags);
	if (!minors && !mix)
		return;
	for (minor = 0; minor < MOUSEDEV_MINORS; minor++)
	{
		if (minors & (1u << minor))
			io_async_notify_device(MOUSEDEV_DEVICE_ID_BASE + (uint32_t)minor);
	}
	if (mix)
	{
		io_async_notify_device(MOUSEDEV_DEVICE_ID);
		io_async_notify_device(MOUSEDEV_LEGACY_ID);
	}
}

/* mousedev_ids: a relative pointer with a left button. */
static int mousedev_connect(struct input_handler *handler,
			    struct input_dev *dev)
{
	struct mousedev *m;
	unsigned long flags;
	int minor;

	if (!test_bit(EV_REL, dev->evbit) || !test_bit(REL_X, dev->relbit) ||
	    !test_bit(REL_Y, dev->relbit) || !test_bit(EV_KEY, dev->evbit) ||
	    !test_bit(BTN_LEFT, dev->keybit))
		return -ENODEV;
	m = kmalloc(sizeof(*m));
	if (!m)
		return -ENOMEM;
	memset(m, 0, sizeof(*m));
	m->refs = 1;
	init_waitqueue_head(&m->wait);
	flags = ir0_spin_lock_irqsave(&mousedev_lock);
	for (minor = 0; minor < MOUSEDEV_MINORS; minor++)
	{
		if (!mousedev_table[minor])
		{
			mousedev_table[minor] = m;
			break;
		}
	}
	ir0_spin_unlock_irqrestore(&mousedev_lock, flags);
	if (minor == MOUSEDEV_MINORS)
	{
		kfree(m);
		return -ENFILE;
	}

	/* Nobody uses the entry until it exists. */
	m->minor = minor;
	m->handle.private = m;
	m->handle.name = mousedev_names[minor];
	m->handle.dev = dev;
	m->handle.handler = handler;
	if (input_register_handle(&m->handle) != 0)
		goto fail;
	flags = ir0_spin_lock_irqsave(&mousedev_lock);
	m->exist = 1;
	ir0_spin_unlock_irqrestore(&mousedev_lock, flags);
	if (devfs_register_node(&mousedev_nodes[minor]) == 0)
	{
		/* Linux mousedev_create(): "mouseN", its node input/mouseN. */
		m->dev.class = &input_class;
		m->dev.parent = &dev->dev;
		m->dev.devt = mousedev_nodes[minor].entry.rdev;
		m->dev.devname = mousedev_names[minor];
		m->dev.init_name = mousedev_names[minor] + strlen("input/");
		if (device_register(&m->dev) == 0)
			return 0;
		devfs_unregister_node(&mousedev_nodes[minor]);
	}
	input_unregister_handle(&m->handle);
fail:
	flags = ir0_spin_lock_irqsave(&mousedev_lock);
	m->exist = 0;
	mousedev_table[minor] = NULL;
	ir0_spin_unlock_irqrestore(&mousedev_lock, flags);
	mousedev_put(m);
	return -ENOMEM;
}

static void mousedev_disconnect(struct input_handle *handle)
{
	struct mousedev *m = handle->private;
	unsigned long flags;

	device_unregister(&m->dev);
	devfs_unregister_node(&mousedev_nodes[m->minor]);
	input_unregister_handle(handle);
	flags = ir0_spin_lock_irqsave(&mousedev_lock);
	m->exist = 0;
	mousedev_table[m->minor] = NULL;
	ir0_spin_unlock_irqrestore(&mousedev_lock, flags);
	/* Readers wake to -ENODEV. */
	wake_up(&m->wait);
	mousedev_put(m);
}

static struct input_handler mousedev_handler = {
	.name = "mousedev",
	.event = mousedev_event,
	.connect = mousedev_connect,
	.disconnect = mousedev_disconnect,
	.deferred = mousedev_wake,
};

static devfs_node_t mousedev_node;
static devfs_node_t mousedev_legacy_node;

static int mousedev_open(struct file *f)
{
	struct mousedev_client *c = kmalloc(sizeof(*c));
	struct mousedev *m;
	unsigned long flags;

	if (!c)
		return -ENOMEM;
	memset(c, 0, sizeof(*c));
	flags = ir0_spin_lock_irqsave(&mousedev_lock);
	if (f->dev_node == &mousedev_node || f->dev_node == &mousedev_legacy_node)
		m = &mousedev_mix;
	else
		m = mousedev_table[f->dev_node - mousedev_nodes];
	if (!m || !m->exist)
	{
		ir0_spin_unlock_irqrestore(&mousedev_lock, flags);
		kfree(c);
		return -ENODEV;
	}
	m->refs++;
	c->mousedev = m;
	c->next = m->clients;
	m->clients = c;
	ir0_spin_unlock_irqrestore(&mousedev_lock, flags);
	f->private_data = c;
	return 0;
}

static void mousedev_release(struct file *f)
{
	struct mousedev_client *c = f->private_data;
	struct mousedev *m = c->mousedev;
	struct mousedev_client **pp;
	unsigned long flags;

	flags = ir0_spin_lock_irqsave(&mousedev_lock);
	for (pp = &m->clients; *pp; pp = &(*pp)->next)
	{
		if (*pp == c)
		{
			*pp = c->next;
			break;
		}
	}
	ir0_spin_unlock_irqrestore(&mousedev_lock, flags);
	kfree(c);
	mousedev_put(m);
}

/* Caller holds mousedev_lock. mousedev_packet(), plain PS/2 protocol. */
static void mousedev_next_packet(struct mousedev_client *c)
{
	struct mousedev_packet *p = &c->packets[c->tail];
	int dx = clamp127(p->dx);
	int dy = clamp127(p->dy);

	c->ps2[0] = (uint8_t)(0x08 | ((dx < 0) << 4) | ((dy < 0) << 5) |
			      (p->buttons & 0x07));
	c->ps2[1] = (uint8_t)dx;
	c->ps2[2] = (uint8_t)dy;
	c->bufsiz = 3;
	c->pos = 0;
	c->tail = (c->tail + 1u) % MOUSEDEV_PACKETS;
}

/* What is left of the packet being read, and of one packet at most. */
static int64_t mousedev_read(struct file *f, void *buf, size_t count)
{
	struct mousedev_client *c = f->private_data;
	uint8_t out[sizeof(c->ps2)];
	unsigned long flags;
	size_t n = 0;
	int exist;
	int64_t ret;

	if (count == 0)
		return 0;
	for (;;)
	{
		flags = ir0_spin_lock_irqsave(&mousedev_lock);
		if (c->pos == c->bufsiz && c->head != c->tail)
			mousedev_next_packet(c);
		while (n < count && c->pos < c->bufsiz)
			out[n++] = c->ps2[c->pos++];
		exist = c->mousedev->exist;
		ir0_spin_unlock_irqrestore(&mousedev_lock, flags);
		if (n)
			return copy_to_user(buf, out, n) ? -EFAULT : (int64_t)n;
		/* Linux mousedev_read(): a device gone reads -ENODEV. */
		if (!exist)
			return -ENODEV;
		if (file_nonblock(f))
			return -EAGAIN;
		ret = file_wait_event(f, POLLIN, 0);
		if (ret < 0)
			return ret;
	}
}

/*
 * Linux KDrive probes a psaux-style node by writing PS/2 commands before
 * reading packets. The handlers own the devices; the commands are taken
 * and nothing is forwarded, so no ACK/ID bytes enter the packet stream.
 */
static int64_t mousedev_write(struct file *f, const void *buf, size_t count)
{
	(void)f;
	(void)buf;
	return (int64_t)count;
}

static unsigned int mousedev_poll(struct file *f, poll_table *pt)
{
	struct mousedev_client *c = f->private_data;
	unsigned long flags;
	unsigned int mask;

	poll_wait(f, &c->mousedev->wait, pt);
	flags = ir0_spin_lock_irqsave(&mousedev_lock);
	mask = c->mousedev->exist ? POLL_WRITABLE : POLLHUP | POLLERR;
	if (c->pos < c->bufsiz || c->head != c->tail)
		mask |= POLL_READABLE;
	ir0_spin_unlock_irqrestore(&mousedev_lock, flags);
	return mask;
}

static const struct file_operations mousedev_fops = {
	.type = FILE_DEVFS,
	.name = "mousedev",
	.open = mousedev_open,
	.read = mousedev_read,
	.write = mousedev_write,
	.poll = mousedev_poll,
	.llseek = noop_llseek,
	.release = mousedev_release,
};

static devfs_node_t mousedev_node = {
	.entry = { .name = "input/mice", .mode = 0660,
		   .device_id = MOUSEDEV_DEVICE_ID,
		   .rdev = IR0_MKDEV(MOUSEDEV_MAJOR, MOUSEDEV_MIX) },
	.file_ops = &mousedev_fops,
};

static devfs_node_t mousedev_legacy_node = {
	.entry = { .name = "mouse", .mode = 0660,
		   .device_id = MOUSEDEV_LEGACY_ID },
	.file_ops = &mousedev_fops,
};

int mousedev_init(void)
{
	int ret;
	int i;

	for (i = 0; i < MOUSEDEV_MINORS; i++)
	{
		devfs_node_t *node = &mousedev_nodes[i];

		snprintf(mousedev_names[i], sizeof(mousedev_names[i]), "input/mouse%d", i);
		node->entry.name = mousedev_names[i];
		node->entry.mode = 0660;
		node->entry.device_id = MOUSEDEV_DEVICE_ID_BASE + (uint32_t)i;
		node->entry.rdev = IR0_MKDEV(MOUSEDEV_MAJOR, MOUSEDEV_MINOR_BASE + i);
		node->file_ops = &mousedev_fops;
	}
	ret = devfs_register_node(&mousedev_node);
	if (ret == 0)
		ret = devfs_register_node(&mousedev_legacy_node);
	if (ret)
		return ret;
	/* Linux mousedev_init(): "mice", a virtual device of the input class. */
	mousedev_mix.dev.class = &input_class;
	mousedev_mix.dev.devt = mousedev_node.entry.rdev;
	mousedev_mix.dev.devname = mousedev_node.entry.name;
	mousedev_mix.dev.init_name = "mice";
	ret = device_register(&mousedev_mix.dev);
	if (ret)
		return ret;
	return input_register_handler(&mousedev_handler);
}

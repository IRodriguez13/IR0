/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: keyboard.c
 * Description: Console keyboard input handler, Linux drivers/tty/vt/
 *              keyboard.c model: attaches to every device with keyboard
 *              keys, translates EV_KEY through the keymap and the modifier
 *              and lock state, and hands the bytes, once the input core
 *              lock is dropped, to the console line discipline (cooked)
 *              or its raw queue (!ICANON).
 */

#include <ir0/kbd.h>
#include <ir0/cmdline.h>
#include <ir0/console.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/input.h>
#include <ir0/kmem.h>
#include <ir0/keymap.h>
#include <ir0/ktm/klog.h>
#include <ir0/poll.h>
#include <ir0/spinlock.h>
#include <linux/kd.h>

#define KBD_RING_SIZE 256
#define KBD_FLIP_SIZE 64

/* The raw queue between the receive interrupt and read(2) on any CPU. */
static ir0_spinlock_t kbd_ring_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_INNER);
static char kbd_ring[KBD_RING_SIZE];
static volatile int kbd_head;
static volatile int kbd_tail;

/*
 * The flip buffer (Linux tty_insert_flip_char): kbd_event() stores the
 * translated bytes here under the input core lock, and kbd_push() hands
 * them to the line discipline once that lock is dropped, because VINTR
 * and VQUIT signal (send_signal_pgrp takes process_registry, an outer
 * lock). kbd_lock guards it.
 */
static char kbd_flip[KBD_FLIP_SIZE];
static unsigned int kbd_flip_head;
static unsigned int kbd_flip_tail;
static int kbd_pushing;	/* kbd_push() runs on some CPU */

/* Guards kbd_mods and kbd_mode. Taken inside the input core lock. */
static ir0_spinlock_t kbd_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
static struct keyboard_modifiers kbd_mods;
static int kbd_mode = K_XLATE;

static void kbd_queue(char c)
{
	static int ascii_tag;
	unsigned long flags;
	int full;
	int next;

	ir0_console_keypress(c);
	if (!ir0_console_store_key_in_ring())
		return;
	flags = ir0_spin_lock_irqsave(&kbd_ring_lock);
	next = (kbd_head + 1) % KBD_RING_SIZE;
	full = next == kbd_tail;
	if (!full)
	{
		kbd_ring[kbd_head] = c;
		kbd_head = next;
	}
	ir0_spin_unlock_irqrestore(&kbd_ring_lock, flags);
	if (full)
	{
		/* Overflow: resync the momentary modifiers. */
		kbd_reset();
		return;
	}
	poll_wake_check();
	if (ir0_cmdline_tty_smoke_enabled() && !ascii_tag &&
	    (unsigned char)c >= ' ')
	{
		ascii_tag = 1;
		klog_smoke("KBD_ASCII_OK");
	}
}

/* kbd_lock held. */
static void kbd_flip_put(char c)
{
	unsigned int next = (kbd_flip_head + 1) % KBD_FLIP_SIZE;

	if (next == kbd_flip_tail)
		return;	/* Full: the byte is lost, as with a full flip buffer. */
	kbd_flip[kbd_flip_head] = c;
	kbd_flip_head = next;
}

/* The next byte for kbd_push(), or the end of its turn. */
static int kbd_flip_get(char *c)
{
	unsigned long flags = ir0_spin_lock_irqsave(&kbd_lock);
	int some = kbd_flip_tail != kbd_flip_head;

	if (some)
	{
		*c = kbd_flip[kbd_flip_tail];
		kbd_flip_tail = (kbd_flip_tail + 1) % KBD_FLIP_SIZE;
	}
	else
	{
		kbd_pushing = 0;
	}
	ir0_spin_unlock_irqrestore(&kbd_lock, flags);
	return some;
}

/*
 * Input core deferred(): the core lock is dropped. One CPU pushes at a time,
 * so the bytes arrive in order; it also takes what others add meanwhile.
 */
static void kbd_push(struct input_handler *handler)
{
	unsigned long flags;
	int busy;
	char c;

	(void)handler;
	flags = ir0_spin_lock_irqsave(&kbd_lock);
	busy = kbd_pushing;
	kbd_pushing = 1;
	ir0_spin_unlock_irqrestore(&kbd_lock, flags);
	if (busy)
		return;
	while (kbd_flip_get(&c))
		kbd_queue(c);
}

/*
 * The bytes go to the line discipline from kbd_push(), after kbd_lock and
 * the input core lock are dropped: the discipline may signal and resync
 * the keyboard (kbd_reset) on its own.
 */
static void kbd_event(struct input_handle *handle, unsigned int type,
		      unsigned int code, int value)
{
	uint8_t out[8];
	unsigned long flags;
	size_t n = 0;
	size_t i;
	int raw;

	(void)handle;
	if (type != EV_KEY)
		return;
	flags = ir0_spin_lock_irqsave(&kbd_lock);
	raw = kbd_mode == K_MEDIUMRAW;
	if (raw)
	{
		/* K_MEDIUMRAW: one byte, the keycode with bit 7 on release. */
		if (code < 128)
			out[n++] = (uint8_t)code | (value ? 0 : 0x80);
	}
	else
	{
		n = kbd_translate(&kbd_mods, code, value, out);
	}
	ir0_spin_unlock_irqrestore(&kbd_lock, flags);
	if (n == 0)
		return;
	/*
	 * Legacy /dev/events0 contract: while it has readers translated keys
	 * reach them only, not the console as well.
	 */
	if (!raw && input_events_readers_active())
	{
		static unsigned int suppressed;

		if (++suppressed <= 8)
			klog_notice_fmt("INPUT",
					"[INPUT] ascii suppressed: events0 readers active (n=%u)\n",
					suppressed);
		return;
	}
	flags = ir0_spin_lock_irqsave(&kbd_lock);
	for (i = 0; i < n; i++)
		kbd_flip_put((char)out[i]);
	ir0_spin_unlock_irqrestore(&kbd_lock, flags);
}

/* kbd_match(): a device with any key below BTN_MISC is a keyboard. */
static int kbd_connect(struct input_handler *handler, struct input_dev *dev)
{
	struct input_handle *handle;
	unsigned int i;

	if (!test_bit(EV_KEY, dev->evbit))
		return -ENODEV;
	for (i = KEY_RESERVED; i < BTN_MISC; i++)
	{
		if (test_bit(i, dev->keybit))
			break;
	}
	if (i == BTN_MISC)
		return -ENODEV;
	handle = kmalloc(sizeof(*handle));
	if (!handle)
		return -ENOMEM;
	handle->dev = dev;
	handle->handler = handler;
	handle->name = "kbd";
	if (input_register_handle(handle) != 0)
	{
		kfree(handle);
		return -ENOMEM;
	}
	return 0;
}

static void kbd_disconnect(struct input_handle *handle)
{
	input_unregister_handle(handle);
	kfree(handle);
}

static struct input_handler kbd_handler = {
	.name = "kbd",
	.event = kbd_event,
	.connect = kbd_connect,
	.disconnect = kbd_disconnect,
	.deferred = kbd_push,
};

char kbd_getc(void)
{
	unsigned long flags = ir0_spin_lock_irqsave(&kbd_ring_lock);
	char c = 0;

	if (kbd_head != kbd_tail)
	{
		c = kbd_ring[kbd_tail];
		kbd_tail = (kbd_tail + 1) % KBD_RING_SIZE;
	}
	ir0_spin_unlock_irqrestore(&kbd_ring_lock, flags);
	return c;
}

int kbd_has_data(void)
{
	return kbd_head != kbd_tail;
}

void kbd_flush(void)
{
	unsigned long flags = ir0_spin_lock_irqsave(&kbd_ring_lock);

	kbd_tail = kbd_head;
	ir0_spin_unlock_irqrestore(&kbd_ring_lock, flags);
}

void kbd_reset(void)
{
	unsigned long flags;

	flags = ir0_spin_lock_irqsave(&kbd_lock);
	kbd_mods_release(&kbd_mods);
	ir0_spin_unlock_irqrestore(&kbd_lock, flags);
}

void kbd_receive(char c)
{
	/* Same path as a typed byte. */
	kbd_queue(c);
}

int kbd_set_mode(int mode)
{
	unsigned long flags;

	if (mode != K_XLATE && mode != K_MEDIUMRAW)
		return -EINVAL;
	flags = ir0_spin_lock_irqsave(&kbd_lock);
	kbd_mode = mode;
	kbd_mods_release(&kbd_mods);
	ir0_spin_unlock_irqrestore(&kbd_lock, flags);
	kbd_flush();
	return 0;
}

int kbd_get_mode(void)
{
	return kbd_mode;
}

int kbd_init(void)
{
	return input_register_handler(&kbd_handler);
}

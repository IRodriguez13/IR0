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

#include "../tty_internal.h"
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
#include <ir0/tty.h>
#include <ir0/vt.h>
#include <linux/kd.h>

#define KBD_FLIP_SIZE 64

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

/*
 * Guards kbd_mods, kbd_mode and kbd_want_console. Taken inside the input
 * core lock.
 */
static ir0_spinlock_t kbd_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
static struct keyboard_modifiers kbd_mods;
/* Each console's (Linux kbd_table[].kbdmode); the foreground one's rules. */
static int kbd_mode[VT_NR_CONSOLES] = {
	[0 ... VT_NR_CONSOLES - 1] = K_XLATE,
};
/* A console key (Alt+Fn) asked for this console, or -1. */
static int kbd_want_console = -1;

static void kbd_smoke_ascii(char c)
{
	static int tagged;

	if (tagged || (unsigned char)c < ' ' || !ir0_cmdline_tty_smoke_enabled())
		return;
	tagged = 1;
	klog_smoke("KBD_ASCII_OK");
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

#define KBD_GOT_NONE	0
#define KBD_GOT_BYTE	1
#define KBD_GOT_CONSOLE	2

/*
 * The next byte for kbd_push(), then the console asked for, or the end of
 * its turn.
 */
static int kbd_flip_get(char *c, unsigned int *console)
{
	unsigned long flags = ir0_spin_lock_irqsave(&kbd_lock);
	int got = KBD_GOT_NONE;

	if (kbd_flip_tail != kbd_flip_head)
	{
		*c = kbd_flip[kbd_flip_tail];
		kbd_flip_tail = (kbd_flip_tail + 1) % KBD_FLIP_SIZE;
		got = KBD_GOT_BYTE;
	}
	else if (kbd_want_console >= 0)
	{
		*console = (unsigned int)kbd_want_console;
		kbd_want_console = -1;
		got = KBD_GOT_CONSOLE;
	}
	else
	{
		kbd_pushing = 0;
	}
	ir0_spin_unlock_irqrestore(&kbd_lock, flags);
	return got;
}

/*
 * Input core deferred(): the core lock is dropped. One CPU pushes at a time,
 * so the bytes arrive in order; it also takes what others add meanwhile.
 */
static void kbd_push(struct input_handler *handler)
{
	unsigned int console;
	unsigned long flags;
	int busy;
	int got;
	char c;

	(void)handler;
	flags = ir0_spin_lock_irqsave(&kbd_lock);
	busy = kbd_pushing;
	kbd_pushing = 1;
	ir0_spin_unlock_irqrestore(&kbd_lock, flags);
	if (busy)
		return;
	while ((got = kbd_flip_get(&c, &console)) != KBD_GOT_NONE)
	{
		if (got == KBD_GOT_CONSOLE)
		{
			set_console(console);
			continue;
		}
		(void)tty_receive_buf(vc_tty(vt_foreground()), &c, 1);
		kbd_smoke_ascii(c);
	}
}

/*
 * K_MEDIUMRAW: the keycode with bit 7 on release; one above 127 is three
 * bytes, 0 (or 0x80 on release) then its high and low seven bits with bit 7
 * set, as Linux's kbd_keycode().
 */
static size_t kbd_mediumraw(unsigned int code, int value, uint8_t out[8])
{
	uint8_t up = value ? 0 : 0x80;

	if (code < 128)
	{
		out[0] = (uint8_t)code | up;
		return 1;
	}
	out[0] = up;
	out[1] = (uint8_t)((code >> 7) | 0x80);
	out[2] = (uint8_t)(code | 0x80);
	return 3;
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
	int console;
	int mode;
	int raw;

	(void)handle;
	if (type != EV_KEY)
		return;
	flags = ir0_spin_lock_irqsave(&kbd_lock);
	mode = kbd_mode[vt_foreground()];
	raw = mode == K_MEDIUMRAW || mode == K_RAW;
	if (mode == K_OFF)
	{
		/* K_OFF: the console takes no keys; userspace reads evdev. */
	}
	else if (mode == K_MEDIUMRAW)
	{
		n = kbd_mediumraw(code, value, out);
	}
	else if (mode == K_RAW)
	{
		/*
		 * K_RAW, as Linux's emulate_raw() without a scan code table:
		 * keycodes below 128 are the AT set 1 codes of their keys.
		 */
		if (code < 128)
			out[n++] = (uint8_t)code | (value ? 0 : 0x80);
	}
	else
	{
		/* K_XLATE and K_UNICODE: the keymap is ASCII, the same bytes. */
		n = kbd_translate(&kbd_mods, code, value, out);
		/* Linux k_cons(): switched once the locks are dropped. */
		console = kbd_console(&kbd_mods, code, value);
		if (console >= 0 && (unsigned int)console < VT_NR_CONSOLES)
			kbd_want_console = console;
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

void kbd_reset(void)
{
	unsigned long flags;

	flags = ir0_spin_lock_irqsave(&kbd_lock);
	kbd_mods_release(&kbd_mods);
	ir0_spin_unlock_irqrestore(&kbd_lock, flags);
}

int kbd_set_mode(unsigned int console, int mode)
{
	unsigned long flags;

	if (console >= VT_NR_CONSOLES)
		return -ENXIO;
	if (mode != K_RAW && mode != K_XLATE && mode != K_MEDIUMRAW &&
	    mode != K_UNICODE && mode != K_OFF)
		return -EINVAL;
	flags = ir0_spin_lock_irqsave(&kbd_lock);
	kbd_mode[console] = mode;
	kbd_mods_release(&kbd_mods);
	ir0_spin_unlock_irqrestore(&kbd_lock, flags);
	tty_flush_input(vc_tty(console));
	return 0;
}

int kbd_get_mode(unsigned int console)
{
	return console < VT_NR_CONSOLES ? kbd_mode[console] : K_XLATE;
}

int kbd_init(void)
{
	return input_register_handler(&kbd_handler);
}

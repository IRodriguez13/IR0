/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: input.c
 * Description: The host's keyboard and pointer as Linux input devices.
 *              Events go through the input core; evdev and the console
 *              keyboard handler attach as they do for a PS/2 machine.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "wasm.h"

#include <ir0/errno.h>
#include <ir0/input.h>
#include <linux/input-event-codes.h>
#include <stddef.h>
#include <stdint.h>

static struct input_dev *wasm_kbd;
static struct input_dev *wasm_mouse;

static int wasm_keyboard_register(void)
{
	struct input_dev *dev = input_allocate_device();
	unsigned int key;
	int ret;

	if (!dev)
		return -ENOMEM;
	dev->name = "IR0 wasm keyboard";
	dev->phys = "wasm/input0";
	dev->id.bustype = BUS_HOST;
	dev->id.vendor = 0x0001;
	dev->id.product = 0x0001;
	dev->id.version = 0x0001;
	__set_bit(EV_KEY, dev->evbit);
	__set_bit(EV_REP, dev->evbit);
	for (key = 1; key < KEY_MAX; key++)
		__set_bit(key, dev->keybit);
	ret = input_register_device(dev);
	if (ret)
	{
		input_free_device(dev);
		return ret;
	}
	wasm_kbd = dev;
	return 0;
}

static int wasm_pointer_register(void)
{
	struct input_dev *dev = input_allocate_device();
	int ret;

	if (!dev)
		return -ENOMEM;
	dev->name = "IR0 wasm pointer";
	dev->phys = "wasm/input1";
	dev->id.bustype = BUS_HOST;
	dev->id.vendor = 0x0001;
	dev->id.product = 0x0002;
	dev->id.version = 0x0001;
	__set_bit(EV_KEY, dev->evbit);
	__set_bit(EV_REL, dev->evbit);
	__set_bit(BTN_LEFT, dev->keybit);
	__set_bit(BTN_RIGHT, dev->keybit);
	__set_bit(BTN_MIDDLE, dev->keybit);
	__set_bit(REL_X, dev->relbit);
	__set_bit(REL_Y, dev->relbit);
	__set_bit(REL_WHEEL, dev->relbit);
	__set_bit(INPUT_PROP_POINTER, dev->propbit);
	ret = input_register_device(dev);
	if (ret)
	{
		input_free_device(dev);
		return ret;
	}
	wasm_mouse = dev;
	return 0;
}

int wasm_input_init(void)
{
	int ret = wasm_keyboard_register();

	if (ret)
		return ret;
	return wasm_pointer_register();
}

/*
 * Drain what the host has queued. Called when this CPU takes interrupts,
 * as the serial console is drained: the worker cannot take a message while
 * it waits.
 */
void wasm_input_poll(void)
{
	uint64_t packed;
	unsigned int type, code;
	int value;

	for (;;)
	{
		packed = host_input_read();
		if (packed == ~(uint64_t)0)
			return;
		type = (unsigned int)(packed & 0xffffU);
		code = (unsigned int)((packed >> 16) & 0xffffU);
		value = (int)(int32_t)(packed >> 32);
		if (type == EV_KEY && wasm_kbd && code < BTN_MISC)
		{
			input_report_key(wasm_kbd, code, value);
			input_sync(wasm_kbd);
		}
		else if (wasm_mouse)
		{
			if (type == EV_KEY)
				input_report_key(wasm_mouse, code, value);
			else if (type == EV_REL)
				input_report_rel(wasm_mouse, code, value);
			else if (type == EV_SYN)
			{
				input_sync(wasm_mouse);
				continue;
			}
			input_sync(wasm_mouse);
		}
	}
}

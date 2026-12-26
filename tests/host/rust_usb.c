/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — The USB drivers on the host
 *
 * File: rust_usb.c
 * Description: drivers/usb against an xHCI made here, whose registers are
 *              plain memory and which runs the rings that the driver gives
 *              it. It has a keyboard, a mouse and a tablet, and does what an
 *              emulator does not: stalls, requests without an answer, short
 *              packets of 64 bytes at full speed, scratch pages, a firmware
 *              that owns it, a device that goes away, descriptors that lie.
 *              It also sees whether the driver frees what it still uses.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rust_usb.h"

/* What the archive defines. */
int ir0_usb_host_init(void);
int ir0_usb_host_controller_count(void);
int ir0_usb_device_enumerated(void);
int ir0_usb_topology_name(char *buf, size_t len);
int ir0_usb_sysfs_id_vendor(char *buf, size_t len);
int ir0_usb_device_descriptor(uint8_t *buf, size_t len);
uint64_t clock_get_uptime_milliseconds(void);

static int failures;

#define CHECK(cond)                                                      \
	do                                                               \
	{                                                                \
		if (!(cond))                                             \
		{                                                        \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__,   \
			       #cond);                                   \
			failures++;                                      \
		}                                                        \
	} while (0)

#define REGS_SIZE 0x10000
#define GUARD 4096
#define OP 0x20
#define RT 0x1000
#define DB 0x2000
#define EXT 0x3000
#define PORTS 4
#define SLOTS 8
#define USB_BAR 0xfebf0000u

#define SPEED_FULL 1u
#define SPEED_HIGH 3u

#define CODE_OK 1u
#define CODE_BABBLE 3u
#define CODE_ERROR 4u
#define CODE_STALL 6u
#define CODE_SHORT 13u

/* A device that is plugged in. */
struct usb_device
{
	uint32_t speed;
	uint8_t packet;
	const uint8_t *config;
	size_t config_len;
	const uint8_t *report[2];
	size_t report_len[2];
	bool no_idle;
	/* It never answers when asked for a string. */
	bool no_strings;
};

struct ring
{
	uint64_t at;
	uint32_t cycle;
};

struct slot
{
	int port;
	uint32_t packet;
	struct ring control;
	bool halted;
	/* A transfer that the device does not answer, and one that was stopped. */
	bool waiting;
	bool stopped;
	bool configured;
	uint8_t setup[8];
	/* Endpoints 1 and 2, in: DCI 3 and 5. */
	struct ring in[2];
};

static struct
{
	uint8_t *regs;
	bool running;
	struct ring commands;
	uint64_t events;
	uint32_t events_max;
	uint32_t event_index;
	uint32_t event_cycle;
	uint32_t context;
	const struct usb_device *device[PORTS + 1];
	struct slot slots[SLOTS + 1];
	/* What it does wrong. */
	bool deaf;
	bool never_halts;
	bool wild;
	bool no_slot;
	uint32_t code;
	int noise;
	uint8_t desc_len;
} xhc;

static void (*irq_fn)(uint32_t, void *);
static void *irq_data;

static uint32_t reg(size_t off)
{
	uint32_t value;

	memcpy(&value, xhc.regs + off, 4);
	return value;
}

static uint64_t reg64(size_t off)
{
	return reg(off) | (uint64_t)reg(off + 4) << 32;
}

static void set_reg(size_t off, uint32_t value)
{
	memcpy(xhc.regs + off, &value, 4);
}

static uint64_t param(const uint32_t *trb)
{
	return trb[0] | (uint64_t)trb[1] << 32;
}

static uint32_t type(const uint32_t *trb)
{
	return trb[3] >> 10 & 0x3f;
}

/* The next TRB of @ring that the driver handed over, or NULL. */
static uint32_t *ring_next(struct ring *ring)
{
	uint32_t *trb = (uint32_t *)(uintptr_t)ring->at;

	if (!trb || (trb[3] & 1) != ring->cycle)
		return NULL;
	if (type(trb) == 6)
	{
		CHECK(trb[3] & 2);
		ring->at = param(trb);
		ring->cycle ^= 1;
		return ring_next(ring);
	}
	ring->at += 16;
	return trb;
}

static void ring_set(struct ring *ring, uint64_t dequeue)
{
	ring->at = dequeue & ~15ull;
	ring->cycle = dequeue & 1;
}

static void event(const void *trb, uint32_t kind, uint32_t code, uint32_t left,
		  uint32_t flags)
{
	uint32_t *out = (uint32_t *)(uintptr_t)xhc.events + xhc.event_index * 4;
	uint64_t at = (uintptr_t)trb;

	out[0] = (uint32_t)at;
	out[1] = (uint32_t)(at >> 32);
	out[2] = code << 24 | left;
	out[3] = flags | kind << 10 | xhc.event_cycle;
	if (++xhc.event_index == xhc.events_max)
	{
		xhc.event_index = 0;
		xhc.event_cycle ^= 1;
	}
	set_reg(OP + 4, reg(OP + 4) | 1u << 3);
}

static void command_configure(struct slot *slot, const uint8_t *input)
{
	uint32_t add;

	memcpy(&add, input + 4, 4);
	for (int i = 0; i < 2; i++)
	{
		uint32_t dci = 3 + 2 * (uint32_t)i;
		uint32_t ep[5];

		if (!(add >> dci & 1))
			continue;
		memcpy(ep, input + xhc.context * (dci + 1), sizeof(ep));
		/* Interrupt in; a period of 1 ms or more at full speed. */
		CHECK((ep[1] >> 3 & 7) == 7 && ep[1] >> 16 != 0);
		CHECK((ep[0] >> 16 & 0xff) <= 15);
		if (xhc.device[slot->port]->speed == SPEED_FULL)
			CHECK((ep[0] >> 16 & 0xff) >= 3);
		ring_set(&slot->in[i], ep[2] | (uint64_t)ep[3] << 32);
	}
}

static uint32_t run_command(const uint32_t *trb, uint32_t *id)
{
	const uint8_t *input = (const uint8_t *)(uintptr_t)param(trb);
	struct slot *slot;

	if (xhc.code != CODE_OK)
		return xhc.code;
	if (type(trb) == 9)
	{
		*id = 0;
		for (uint32_t i = 1; i <= SLOTS && !xhc.no_slot && !*id; i++)
		{
			if (!xhc.slots[i].port)
				*id = i;
		}
		if (*id)
			xhc.slots[*id].port = -1;
		return CODE_OK;
	}
	*id = trb[3] >> 24;
	CHECK(*id >= 1 && *id <= SLOTS);
	if (*id < 1 || *id > SLOTS)
		return CODE_ERROR;
	slot = &xhc.slots[*id];
	switch (type(trb))
	{
	case 10:
		memset(slot, 0, sizeof(*slot));
		break;
	case 11:
	{
		uint32_t words[2];
		uint64_t dequeue;

		memcpy(words, input + xhc.context, sizeof(words));
		slot->port = words[1] >> 16 & 0xff;
		CHECK(slot->port >= 1 && slot->port <= PORTS && xhc.device[slot->port]);
		CHECK((words[0] >> 20 & 0xf) == xhc.device[slot->port]->speed);
		memcpy(words, input + xhc.context * 2, sizeof(words));
		slot->packet = words[1] >> 16;
		memcpy(&dequeue, input + xhc.context * 2 + 8, 8);
		ring_set(&slot->control, dequeue);
		/* The device context has to be there for the controller. */
		CHECK(((uint64_t *)(uintptr_t)reg64(OP + 0x30))[*id] != 0);
		break;
	}
	case 12:
		command_configure(slot, input);
		break;
	case 13:
	{
		uint32_t words[2];

		memcpy(words, input + xhc.context * 2, sizeof(words));
		slot->packet = words[1] >> 16;
		break;
	}
	case 14:
		CHECK(slot->halted && (trb[3] >> 16 & 0x1f) == 1);
		break;
	case 15:
		CHECK(slot->waiting && (trb[3] >> 16 & 0x1f) == 1);
		slot->waiting = false;
		slot->stopped = true;
		break;
	case 16:
		CHECK((slot->halted || slot->stopped) && (trb[3] >> 16 & 0x1f) == 1);
		slot->halted = false;
		slot->stopped = false;
		ring_set(&slot->control, param(trb));
		break;
	default:
		CHECK(!"a command that this driver has no use for");
	}
	return CODE_OK;
}

/* What the device answers to an IN request: its length, or -1 for a stall. */
static int answer(const struct slot *slot, uint8_t *out)
{
	const struct usb_device *dev = xhc.device[slot->port];
	const uint8_t *setup = slot->setup;
	const uint8_t desc[18] = { xhc.desc_len, 1, 0, 2, 0, 0, 0, dev->packet,
				   0x27, 0x06, 0x01, 0x00, 0, 1, 1, 2, 0, 1 };
	static const char *const strings[] = { "ACME", "Input \"9\"" };

	if (setup[1] != 6)
		return -1;
	if (setup[0] == 0x81 && setup[3] == 0x22 && setup[4] < 2 && dev->report[setup[4]])
	{
		CHECK(slot->configured);
		memcpy(out, dev->report[setup[4]], dev->report_len[setup[4]]);
		return (int)dev->report_len[setup[4]];
	}
	if (setup[0] != 0x80)
		return -1;
	switch (setup[3])
	{
	case 1:
		memcpy(out, desc, sizeof(desc));
		return sizeof(desc);
	case 2:
		if (!dev->config)
			return -1;
		memcpy(out, dev->config, dev->config_len);
		return (int)dev->config_len;
	case 3:
	{
		const char *text = strings[(setup[2] - 1) & 1];
		int len = 2 + 2 * (int)strlen(text);

		out[0] = (uint8_t)len;
		out[1] = 3;
		for (int i = 2; i < len; i++)
			out[i] = i % 2 ? 0 : (uint8_t)text[i / 2 - 1];
		return len;
	}
	default:
		return -1;
	}
}

static void run_control(uint32_t id)
{
	struct slot *slot = &xhc.slots[id];
	uint32_t flags = id << 24 | 1u << 16;
	uint32_t *trb;

	while (!slot->halted && !slot->waiting && (trb = ring_next(&slot->control)) != NULL)
	{
		static uint8_t data[8192];
		uint32_t code = CODE_OK;
		uint32_t left = 0;

		if (type(trb) == 2)
		{
			memcpy(slot->setup, trb, 8);
			continue;
		}
		if (type(trb) == 3)
		{
			uint32_t room = trb[2] & 0x1ffff;
			int len = answer(slot, data);

			if (xhc.device[slot->port]->no_strings && slot->setup[3] == 3)
			{
				slot->waiting = true;
				return;
			}
			if (len < 0)
				code = CODE_STALL;
			else if (len > (int)slot->packet && room > slot->packet &&
				 slot->packet != xhc.device[slot->port]->packet &&
				 xhc.device[slot->port]->packet)
				code = CODE_BABBLE;
			else
			{
				uint32_t n = (uint32_t)len < room ? (uint32_t)len : room;

				memcpy((void *)(uintptr_t)param(trb), data, n);
				left = room - n;
				code = left ? CODE_SHORT : CODE_OK;
			}
		}
		else
		{
			CHECK(type(trb) == 4);
			if (slot->setup[0] == 0 && slot->setup[1] == 9)
				slot->configured = true;
			else if (slot->setup[0] == 0x21 && xhc.device[slot->port]->no_idle)
				code = CODE_STALL;
		}
		if (xhc.code != CODE_OK)
			code = xhc.code;
		slot->halted = code != CODE_OK && code != CODE_SHORT;
		event(trb, 32, code, left, flags);
	}
}

void usb_step(void)
{
	uint32_t *trb;
	uint32_t cmd;

	if (!xhc.regs || xhc.wild)
		return;
	/* The firmware lets go when it is asked. */
	if (reg(EXT + 8) & 1u << 24)
		set_reg(EXT + 8, reg(EXT + 8) & ~(1u << 16));
	cmd = reg(OP);
	if (cmd & 2 || !(cmd & 1))
	{
		xhc.running = false;
		if (cmd & 2)
			set_reg(OP, 0);
		set_reg(OP + 4, xhc.never_halts ? 0 : 1);
		return;
	}
	if (!xhc.running)
	{
		const uint32_t *segment = (const uint32_t *)(uintptr_t)reg64(RT + 0x30);
		const uint64_t *contexts = (const uint64_t *)(uintptr_t)reg64(OP + 0x30);

		xhc.running = true;
		set_reg(OP + 4, 0);
		ring_set(&xhc.commands, reg64(OP + 0x18));
		xhc.events = param(segment);
		xhc.events_max = segment[2];
		xhc.event_index = 0;
		xhc.event_cycle = 1;
		CHECK(!(reg(EXT + 8) & 1u << 16));
		if (reg(0x08))
		{
			const uint64_t *list = (const uint64_t *)(uintptr_t)contexts[0];

			CHECK(list && list[0] && list[1] && !(list[0] & 4095) && !(list[1] & 4095));
		}
	}
	for (int port = 1; port <= PORTS; port++)
	{
		size_t at = OP + 0x400 + (size_t)(port - 1) * 16;

		if (reg(at) & 1u << 4)
			set_reg(at, 1 | 1u << 1 | 1u << 9 | xhc.device[port]->speed << 10 | 1u << 21);
	}
	if (xhc.deaf)
		return;
	while ((trb = ring_next(&xhc.commands)) != NULL)
	{
		uint32_t id = 0;
		uint32_t code = run_command(trb, &id);

		for (int i = 0; i < xhc.noise; i++)
			event(NULL, 34, 1, 0, 0);
		event(trb, 33, code, 0, id << 24);
	}
	for (uint32_t id = 1; id <= SLOTS; id++)
	{
		if (reg(DB + id * 4) == 1)
		{
			set_reg(DB + id * 4, 0);
			run_control(id);
		}
	}
}

static bool inside(uint64_t at, const void *block, size_t len)
{
	return at - (uintptr_t)block < len;
}

void usb_freed(const void *block, size_t len)
{
	const uint64_t *contexts;

	if (!xhc.regs || xhc.wild || !xhc.running || !(reg(OP) & 1))
		return;
	contexts = (const uint64_t *)(uintptr_t)reg64(OP + 0x30);
	CHECK(!inside(xhc.commands.at, block, len) && !inside(xhc.events, block, len));
	CHECK(!inside((uintptr_t)contexts, block, len));
	for (int id = 1; id <= SLOTS; id++)
	{
		const struct slot *slot = &xhc.slots[id];

		if (slot->port <= 0)
			continue;
		CHECK(!inside(contexts[id], block, len));
		CHECK(!inside(slot->control.at, block, len));
		CHECK(!inside(slot->in[0].at, block, len));
		CHECK(!inside(slot->in[1].at, block, len));
	}
}

static void xhc_new(uint32_t context)
{
	uint8_t *regs = xhc.regs;

	memset(&xhc, 0, sizeof(xhc));
	xhc.regs = regs;
	xhc.context = context;
	xhc.code = CODE_OK;
	xhc.desc_len = 18;
	memset(regs, 0, REGS_SIZE);
	regs[0] = OP;
	set_reg(0x04, (uint32_t)PORTS << 24 | SLOTS);
	set_reg(0x10, context == 64 ? 5 : 1);
	set_reg(0x14, DB);
	set_reg(0x18, RT);
	set_reg(OP + 4, 1);
	set_reg(OP + 8, 1);
}

static void plug(int port, const struct usb_device *dev)
{
	xhc.device[port] = dev;
	set_reg(OP + 0x400 + (size_t)(port - 1) * 16, 1);
}

uint32_t usb_pci_config(uint8_t off)
{
	switch (off)
	{
	case 0x00:
		return 0x000d1b36;
	case 0x04:
		return 0xffff0000;
	case 0x08:
		return 0x0c033001;
	case 0x10:
		return USB_BAR | 4;
	case 0x3c:
		return USB_IRQ;
	default:
		return 0;
	}
}

void *usb_ioremap(uintptr_t phys, size_t size)
{
	if (phys != USB_BAR)
		return NULL;
	CHECK(size <= REGS_SIZE);
	return xhc.regs;
}

int usb_irq_request(void (*fn)(uint32_t, void *), void *data)
{
	irq_fn = fn;
	irq_data = data;
	return 0;
}

/* The input core: it keeps what the driver says. */

struct input_dev
{
	const char *name;
	const char *phys;
	const char *uniq;
	uint16_t id[4];
	uint8_t rest[4096];
};

#define INPUTS_MAX 8

struct told
{
	uint32_t type;
	uint32_t code;
	int value;
};

static struct input_dev *inputs[INPUTS_MAX];
static int inputs_count;
static uint8_t keys[768];
static int abs_max[64];
static bool repeats;
static struct told told[256];
static int told_count;

void *kmalloc(size_t size);
void ir0_rust_kfree(void *ptr);

struct input_dev *input_allocate_device(void)
{
	return kmalloc(sizeof(struct input_dev));
}

void input_free_device(struct input_dev *dev)
{
	ir0_rust_kfree(dev);
}

int input_register_device(struct input_dev *dev)
{
	inputs[inputs_count++ % INPUTS_MAX] = dev;
	return 0;
}

void input_set_capability(struct input_dev *dev, unsigned int kind, unsigned int code)
{
	(void)dev;
	if (kind == 1 && code < sizeof(keys))
		keys[code] = 1;
	if (kind == 0x14)
		repeats = true;
}

void input_set_abs_params(struct input_dev *dev, unsigned int axis, int min, int max,
			  int fuzz, int flat)
{
	(void)dev;
	(void)min;
	(void)fuzz;
	(void)flat;
	abs_max[axis % 64] = max;
}

void input_abs_set_res(struct input_dev *dev, unsigned int axis, int res)
{
	(void)dev;
	(void)axis;
	(void)res;
}

void input_event(struct input_dev *dev, unsigned int kind, unsigned int code, int value)
{
	CHECK(dev);
	if (told_count < (int)(sizeof(told) / sizeof(told[0])))
		told[told_count++] = (struct told){ kind, code, value };
}

/* The events since the last call are these, of 3 numbers each. */
static bool told_is(const int *want, int count)
{
	bool same = told_count == count;

	for (int i = 0; same && i < count; i++)
	{
		same = told[i].type == (uint32_t)want[i * 3] &&
		       told[i].code == (uint32_t)want[i * 3 + 1] && told[i].value == want[i * 3 + 2];
	}
	if (!same)
	{
		for (int i = 0; i < told_count; i++)
			printf("  told %u %u %d\n", told[i].type, told[i].code, told[i].value);
	}
	told_count = 0;
	return same;
}

#define TOLD(...)                                                        \
	told_is((const int[]){ __VA_ARGS__ },                            \
		(int)(sizeof((const int[]){ __VA_ARGS__ }) / (3 * sizeof(int))))

/* The device of slot @id writes @data on its endpoint @ep, and interrupts. */
static void report(uint32_t id, int ep, uint32_t code, const void *data, uint32_t len)
{
	uint32_t *trb = ring_next(&xhc.slots[id].in[ep]);
	uint32_t room;

	CHECK(trb && type(trb) == 1);
	if (!trb)
		return;
	room = trb[2] & 0x1ffff;
	CHECK(len <= room);
	memcpy((void *)(uintptr_t)param(trb), data, len < room ? len : room);
	if (code == CODE_OK && len < room)
		code = CODE_SHORT;
	event(trb, 32, code, room - len, id << 24 | (3u + 2 * (uint32_t)ep) << 16);
	irq_fn(USB_IRQ, irq_data);
	/* A one clears the bit in hardware; here it stays as it was written. */
	CHECK(reg(OP + 4) == 1u << 3 && reg(RT + 0x20) == 3);
	set_reg(OP + 4, 0);
}

static const uint8_t keyboard_report[] = {
	0x05, 0x01, 0x09, 0x06, 0xa1, 0x01,
	0x75, 0x01, 0x95, 0x08, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7,
	0x15, 0x00, 0x25, 0x01, 0x81, 0x02,
	0x95, 0x01, 0x75, 0x08, 0x81, 0x01,
	0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02,
	0x95, 0x01, 0x75, 0x03, 0x91, 0x01,
	0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0xff,
	0x05, 0x07, 0x19, 0x00, 0x29, 0xff, 0x81, 0x00,
	0xc0,
};

/* Report 1: a mouse with a wheel. Report 2: volume keys. */
static const uint8_t mouse_report[] = {
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x85, 0x01, 0x09, 0x01, 0xa1, 0x00,
	0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01,
	0x95, 0x05, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x03, 0x81, 0x01,
	0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0xf8, 0x26, 0xff, 0x07,
	0x75, 0x0c, 0x95, 0x02, 0x81, 0x06,
	0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
	0xc0, 0xc0,
	0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, 0x02,
	0x09, 0xe9, 0x09, 0xea, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02,
	0x95, 0x06, 0x81, 0x03, 0xc0,
};

static const uint8_t tablet_report[] = {
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00,
	0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
	0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
	0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xff, 0x7f,
	0x75, 0x10, 0x95, 0x02, 0x81, 0x02, 0xc0, 0xc0,
};

/*
 * Sleep, power and wake, in that order, as an array; and volume up, which
 * says how hard it is pressed.
 */
static const uint8_t panel_report[] = {
	0x05, 0x01, 0x09, 0x80, 0xa1, 0x01,
	0x09, 0x82, 0x09, 0x81, 0x09, 0x83, 0x15, 0x01, 0x25, 0x03,
	0x75, 0x02, 0x95, 0x01, 0x81, 0x00,
	0x05, 0x0c, 0x09, 0xe9, 0x15, 0x00, 0x81, 0x02,
	0x75, 0x04, 0x81, 0x01, 0xc0,
};

#define INTERFACE(_number, _len, _ep, _packet, _interval)                    \
	9, 4, _number, 0, 1, 3, 0, 0, 0,                                     \
	9, 0x21, 0x11, 0x01, 0, 1, 0x22, (_len) & 0xff, (_len) >> 8,         \
	7, 5, 0x80 | (_ep), 3, _packet, 0, _interval

static const uint8_t combo_config[] = {
	9, 2, 59, 0, 2, 1, 0, 0xa0, 50,
	INTERFACE(0, sizeof(keyboard_report), 1, 8, 10),
	INTERFACE(1, sizeof(mouse_report), 2, 8, 1),
};
static const uint8_t tablet_config[] = {
	9, 2, 34, 0, 1, 1, 0, 0xa0, 50,
	INTERFACE(0, sizeof(tablet_report), 1, 8, 4),
};

static const uint8_t panel_config[] = {
	9, 2, 34, 0, 1, 1, 0, 0xa0, 50,
	INTERFACE(0, sizeof(panel_report), 1, 8, 4),
};

static const struct usb_device disk = { .speed = SPEED_HIGH, .packet = 64 };
static const struct usb_device combo = {
	.speed = SPEED_FULL, .packet = 64, .no_idle = true,
	.config = combo_config, .config_len = sizeof(combo_config),
	.report = { keyboard_report, mouse_report },
	.report_len = { sizeof(keyboard_report), sizeof(mouse_report) },
};
static const struct usb_device tablet = {
	.speed = SPEED_HIGH, .packet = 64,
	.config = tablet_config, .config_len = sizeof(tablet_config),
	.report = { tablet_report }, .report_len = { sizeof(tablet_report) },
};
static const struct usb_device panel = {
	.speed = SPEED_HIGH, .packet = 64, .no_strings = true,
	.config = panel_config, .config_len = sizeof(panel_config),
	.report = { panel_report }, .report_len = { sizeof(panel_report) },
};

static void usb_none(void)
{
	char text[32];
	long before = rust_test_blocks();

	CHECK(ir0_usb_host_init() == 0);
	CHECK(ir0_usb_host_controller_count() == 1);
	CHECK(ir0_usb_device_enumerated() == 0);
	CHECK(ir0_usb_topology_name(text, sizeof(text)) == -ENODEV);
	/* A controller that does not stop keeps its memory, on purpose. */
	CHECK(rust_test_blocks() == before || xhc.never_halts || xhc.wild);
}

static void disk_new(void)
{
	xhc_new(32);
	plug(2, &disk);
}

/* A device that is no input device: it is listed, and the controller stops. */
static void test_enumeration(void)
{
	uint8_t desc[18];
	char text[32];
	uint64_t start;

	for (uint32_t context = 32; context <= 64; context += 32)
	{
		long before = rust_test_blocks();

		xhc_new(context);
		plug(2, &disk);
		CHECK(ir0_usb_host_init() == 0);
		CHECK(ir0_usb_device_enumerated() == 1);
		CHECK(rust_test_blocks() == before);
		CHECK(!(reg(OP) & 1));
	}
	CHECK(ir0_usb_topology_name(text, sizeof(text)) == 3);
	CHECK(strcmp(text, "1-2") == 0);
	CHECK(ir0_usb_topology_name(text, 2) == 1 && strcmp(text, "1") == 0);
	CHECK(ir0_usb_sysfs_id_vendor(text, sizeof(text)) == 5);
	CHECK(strcmp(text, "0627\n") == 0);
	CHECK(ir0_usb_device_descriptor(desc, 4) == -EINVAL);
	CHECK(ir0_usb_device_descriptor(desc, sizeof(desc)) == 18);
	CHECK(desc[8] == 0x27);

	/* More events than the ring holds pass by before each answer. */
	disk_new();
	xhc.noise = 200;
	CHECK(ir0_usb_host_init() == 0 && ir0_usb_device_enumerated() == 1);

	/* It asks for two pages, and the firmware has it. */
	disk_new();
	set_reg(0x08, 2u << 27);
	set_reg(0x10, EXT / 4 << 16 | 1);
	set_reg(EXT, 2 << 8 | 2);
	set_reg(EXT + 8, 1u << 16 | 1);
	set_reg(EXT + 12, 1u << 0 | 1u << 4 | 7u << 13);
	CHECK(ir0_usb_host_init() == 0 && ir0_usb_device_enumerated() == 1);
	CHECK(!(reg(EXT + 12) & (1u << 0 | 1u << 4 | 7u << 13)));

	xhc_new(32);
	usb_none();
	/* It answers no command: not one wait for each port. */
	disk_new();
	plug(1, &disk);
	plug(3, &disk);
	plug(4, &disk);
	xhc.deaf = true;
	start = clock_get_uptime_milliseconds();
	usb_none();
	CHECK(clock_get_uptime_milliseconds() - start < 7000);
	/* It has 32-bit addresses, and memory is above them. */
	disk_new();
	set_reg(0x10, 0);
	rust_test_phys_offset((uintptr_t)1 << 32);
	usb_none();
	rust_test_phys_offset(0);
	disk_new();
	xhc.code = CODE_ERROR;
	usb_none();
	disk_new();
	xhc.no_slot = true;
	usb_none();
	disk_new();
	xhc.desc_len = 0;
	usb_none();
	disk_new();
	xhc.never_halts = true;
	usb_none();
	disk_new();
	xhc.regs[0] = 0xff;
	usb_none();
	disk_new();
	set_reg(0x14, 0xfffffffc);
	usb_none();
	disk_new();
	set_reg(0x18, 0xffe0);
	usb_none();
	disk_new();
	set_reg(OP + 8, 2);
	usb_none();
	for (int i = 0; i < 300; i++)
	{
		xhc_new(32);
		xhc.wild = true;
		for (int k = 0; k < REGS_SIZE; k++)
			xhc.regs[k] = (uint8_t)(rand() >> 8);
		usb_none();
	}
}

/*
 * Slot 1 is the keyboard and mouse, slot 2 the tablet, slot 3 the panel,
 * whose name nobody could read.
 */
static void test_reports(void)
{
	static const uint8_t idle[8];

	xhc_new(32);
	plug(1, &combo);
	plug(3, &tablet);
	plug(4, &panel);
	CHECK(ir0_usb_host_init() == 0 && ir0_usb_device_enumerated() == 1);
	CHECK(inputs_count == 4 && irq_fn);
	if (inputs_count != 4 || !irq_fn)
		return;
	CHECK(strcmp(inputs[3]->name, "HID 0627:0001") == 0);
	CHECK(keys[116] && keys[142] && keys[143]);
	CHECK(reg(OP) & 1);
	CHECK(strcmp(inputs[0]->name, "ACME Input ?9?") == 0);
	CHECK(inputs[0]->id[0] == 3 && inputs[0]->id[1] == 0x0627 && inputs[0]->id[3] == 0x0111);
	CHECK(keys[30] && keys[29] && keys[126] && keys[115] && keys[0x110] && keys[0x114]);
	CHECK(!keys[0] && !keys[0x115] && repeats);
	CHECK(abs_max[0] == 0x7fff && abs_max[1] == 0x7fff);

	/* Shift and a; then b too; then only b. */
	report(1, 0, CODE_OK, (uint8_t[8]){ 2, 0, 4 }, 8);
	CHECK(TOLD(1, 42, 1, 1, 30, 1, 0, 0, 0));
	report(1, 0, CODE_OK, (uint8_t[8]){ 0, 0, 4, 5 }, 8);
	CHECK(TOLD(1, 42, 0, 1, 48, 1, 0, 0, 0));
	report(1, 0, CODE_OK, (uint8_t[8]){ 0, 0, 5 }, 8);
	CHECK(TOLD(1, 30, 0, 0, 0, 0));
	/* Too many keys: the report says nothing about them. */
	report(1, 0, CODE_OK, (uint8_t[8]){ 0, 0, 1, 1, 1, 1, 1, 1 }, 8);
	CHECK(told_count == 0);
	report(1, 0, CODE_OK, idle, 8);
	CHECK(TOLD(1, 48, 0, 0, 0, 0));
	/* A short report holds no keys, and an empty one nothing. */
	report(1, 0, CODE_OK, (uint8_t[8]){ 1 }, 1);
	CHECK(TOLD(1, 29, 1, 0, 0, 0));
	report(1, 0, CODE_OK, idle, 0);
	CHECK(told_count == 0);

	/* Left button, 5 right, 2 up, one notch down; then only motion. */
	report(1, 1, CODE_OK, (uint8_t[]){ 1, 1, 0x05, 0xe0, 0xff, 0xff }, 6);
	CHECK(TOLD(1, 0x110, 1, 2, 0, 5, 2, 1, -2, 2, 8, -1, 0, 0, 0));
	report(1, 1, CODE_OK, (uint8_t[]){ 1, 1, 0x05, 0x00, 0x00, 0x00 }, 6);
	CHECK(TOLD(2, 0, 5, 0, 0, 0));
	report(1, 1, CODE_OK, (uint8_t[]){ 2, 1 }, 2);
	CHECK(TOLD(1, 115, 1, 0, 0, 0));
	/* Past the range it gave, as a fast mouse does. */
	report(1, 1, CODE_OK, (uint8_t[]){ 1, 1, 0x00, 0x08, 0x00, 0x00 }, 6);
	CHECK(TOLD(2, 0, -2048, 0, 0, 0));
	/* A report that nobody described. */
	report(1, 1, CODE_OK, (uint8_t[]){ 7, 1 }, 2);
	CHECK(told_count == 0);

	report(2, 0, CODE_OK, (uint8_t[]){ 0, 0x34, 0x12, 0xff, 0x7f }, 5);
	CHECK(TOLD(3, 0, 0x1234, 3, 1, 0x7fff, 0, 0, 0));
	/* 0x8000 is out of its range: no position. */
	report(2, 0, CODE_OK, (uint8_t[]){ 0, 0x34, 0x12, 0x00, 0x80 }, 5);
	CHECK(told_count == 0);

	report(3, 0, CODE_OK, (uint8_t[]){ 2 }, 1);
	CHECK(TOLD(1, 116, 1, 0, 0, 0));
	report(3, 0, CODE_OK, (uint8_t[]){ 1 | 2 << 2 }, 1);
	CHECK(TOLD(1, 115, 1, 1, 116, 0, 1, 142, 1, 0, 0, 0));
	report(3, 0, CODE_OK, (uint8_t[]){ 1 | 3 << 2 }, 1);
	CHECK(told_count == 0);

	/* Many times around the ring and the events. */
	for (int i = 1; i <= 2000; i++)
	{
		report(2, 0, CODE_OK, (uint8_t[]){ 0, (uint8_t)i, (uint8_t)(i >> 8), 0, 0 }, 5);
		CHECK(told_count >= 2 && told[0].type == 3 && told[0].value == i);
		told_count = 0;
	}

	/* Another card of a shared line raised it. */
	irq_fn(USB_IRQ, irq_data);
	CHECK(told_count == 0 && reg(OP + 4) == 0);

	/* Unplugged with a key down: it goes up, once. */
	report(1, 0, CODE_ERROR, idle, 0);
	CHECK(TOLD(1, 29, 0, 0, 0, 0));
	report(1, 0, CODE_ERROR, idle, 0);
	CHECK(told_count == 0);
	report(1, 1, CODE_ERROR, idle, 0);
	CHECK(TOLD(1, 0x110, 0, 1, 115, 0, 0, 0, 0));
}

/*
 * Every allocation fails once. usb_freed() sees what the driver frees while
 * the controller runs. The last round has no allocation left to fail.
 */
static void test_no_memory(void)
{
	bool failed = true;

	for (long after = 0; failed; after++)
	{
		xhc_new(32);
		plug(1, &combo);
		plug(3, &tablet);
		(void)rust_test_fail_alloc(after);
		CHECK(ir0_usb_host_init() == 0);
		failed = rust_test_fail_alloc(-1);
	}
	CHECK(ir0_usb_device_enumerated() == 1);
}

/* Descriptors with bytes changed, cut or made up. */
static void test_liars(void)
{
	for (int i = 0; i < 3000; i++)
	{
		uint8_t config[sizeof(combo_config)];
		uint8_t first[sizeof(keyboard_report)];
		uint8_t second[sizeof(mouse_report)];
		struct usb_device liar = combo;
		uint8_t data[64];

		memcpy(config, combo_config, sizeof(config));
		memcpy(first, keyboard_report, sizeof(first));
		memcpy(second, mouse_report, sizeof(second));
		for (int k = rand() % 4; k > 0; k--)
			config[9 + rand() % (int)(sizeof(config) - 9)] = (uint8_t)rand();
		for (int k = rand() % 6; k > 0; k--)
		{
			first[rand() % (int)sizeof(first)] = (uint8_t)rand();
			second[rand() % (int)sizeof(second)] = (uint8_t)rand();
		}
		liar.config = config;
		liar.report[0] = first;
		liar.report[1] = second;
		liar.report_len[0] = 1 + (size_t)rand() % sizeof(first);
		liar.report_len[1] = sizeof(second);
		xhc_new(rand() % 2 ? 32 : 64);
		plug(1, &liar);
		irq_fn = NULL;
		CHECK(ir0_usb_host_init() == 0 && ir0_usb_device_enumerated() == 1);
		/* While the driver has room for controllers, it listens. */
		for (int k = 0; irq_fn && reg(OP) & 1 && k < 200; k++)
		{
			int ep = rand() % 2;
			struct ring next = xhc.slots[1].in[ep];
			const uint32_t *trb = ring_next(&next);

			for (size_t n = 0; n < sizeof(data); n++)
				data[n] = (uint8_t)rand();
			if (trb && type(trb) == 1 && (trb[2] & 0x1ffff) <= sizeof(data))
				report(1, ep, CODE_OK, data, trb[2] & 0x1ffff);
		}
		told_count = 0;
	}
}

int rust_usb_test(void)
{
	uint8_t *regs = aligned_alloc(4096, REGS_SIZE + GUARD);

	/* What is after the registers must stay as it is. */
	memset(regs + REGS_SIZE, 0x5a, GUARD);
	xhc.regs = regs;
	test_enumeration();
	test_reports();
	test_liars();
	test_no_memory();
	for (int i = 0; i < GUARD; i++)
		CHECK(regs[REGS_SIZE + i] == 0x5a);
	xhc.regs = NULL;
	free(regs);
	return failures;
}

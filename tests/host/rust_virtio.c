/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — A virtio-blk disk on the host
 *
 * File: rust_virtio.c
 * Description: A modern virtio-blk PCI function for the host driver test.
 *              It can hold a request past the driver's timeout and finish it
 *              only if a reset has not taken the buffers back.
 */

#include <errno.h>
#include <ir0/blockdev.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "rust_virtio.h"

#define SECTOR 512
#define SECTORS 64
#define BAR 0xfec00000u
#define BAR_LEN 0x400
#define COMMON 0x000
#define NOTIFY 0x100
#define ISR 0x200
#define DEVICE 0x300
#define DESC_SIZE 16
#define DESC_F_NEXT 1
#define DESC_F_WRITE 2
#define T_IN 0
#define STATUS_OK 0

int virtio_pci_probe(void);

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

static struct
{
	uint8_t cfg[256];
	uint8_t bar[BAR_LEN];
	uint8_t media[SECTORS][SECTOR];
	uint16_t queue_size;
	bool queue_on;
	uint64_t desc;
	uint64_t avail;
	uint64_t used;
	uint16_t last_avail;
	uint16_t used_idx;
	uint16_t head;
	uint8_t seen_status;
	uint16_t seen_notify;
	/* A request the device still owns. */
	bool pending;
	uint8_t *data;
	uint32_t data_len;
	uint64_t lba;
	void (*irq)(uint32_t irq, void *data);
	void *irq_data;
	struct ir0_block_device disk;
	int disks;
	unsigned int resets;
} vt;

static uint32_t load32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static void store16(uint8_t *p, uint16_t v)
{
	memcpy(p, &v, sizeof(v));
}

static void store32(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

static uint8_t *phys(uint64_t addr)
{
	return (uint8_t *)(uintptr_t)addr;
}

static void put_cap(uint8_t at, uint8_t next, uint8_t type, uint32_t off,
		    uint32_t len)
{
	vt.cfg[at] = 0x09;
	vt.cfg[at + 1] = next;
	vt.cfg[at + 2] = 16;
	vt.cfg[at + 3] = type;
	vt.cfg[at + 4] = 0;
	vt.cfg[at + 5] = 0;
	vt.cfg[at + 6] = 0;
	vt.cfg[at + 7] = 0;
	store32(vt.cfg + at + 8, off);
	store32(vt.cfg + at + 12, len);
}

static void device_new(void)
{
	memset(&vt.cfg, 0, sizeof(vt.cfg));
	memset(&vt.bar, 0, sizeof(vt.bar));
	vt.cfg[0] = 0xf4;
	vt.cfg[1] = 0x1a;
	vt.cfg[2] = 0x42;
	vt.cfg[3] = 0x10;
	vt.cfg[6] = 0x10; /* capability list */
	vt.cfg[0x34] = 0x40;
	vt.cfg[0x3c] = VIRTIO_IRQ;
	store32(vt.cfg + 0x10, BAR);
	/* Notify capabilities are 20 bytes: the multiplier follows the header. */
	put_cap(0x40, 0x54, 1, COMMON, 0x38);
	put_cap(0x54, 0x68, 2, NOTIFY, 4);
	store32(vt.cfg + 0x54 + 16, 1);
	put_cap(0x68, 0x7c, 3, ISR, 1);
	put_cap(0x7c, 0, 4, DEVICE, 16);
	/*
	 * Both feature pages read as 1: bit 0 of the high page is
	 * VIRTIO_F_VERSION_1, and the driver reads them before the device
	 * is next stepped.
	 */
	store32(vt.bar + COMMON + 0x04, 1);
	vt.queue_size = 16;
	store16(vt.bar + COMMON + 0x18, vt.queue_size);
	store16(vt.bar + COMMON + 0x1a, 0xffff);
	{
		uint64_t cap = SECTORS;

		memcpy(vt.bar + DEVICE, &cap, sizeof(cap));
	}
	vt.pending = false;
	vt.queue_on = false;
	vt.last_avail = 0;
	vt.used_idx = 0;
	vt.seen_status = 0;
	vt.seen_notify = 0xffff;
	store16(vt.bar + NOTIFY, 0xffff);
	vt.resets = 0;
}

uint32_t virtio_pci_config(uint8_t off)
{
	uint8_t at = off & ~3u;

	return load32(vt.cfg + at);
}

void virtio_pci_write(uint8_t off, uint32_t value)
{
	uint8_t at = off & ~3u;

	store32(vt.cfg + at, value);
}

void *virtio_ioremap(uintptr_t phys_addr, size_t size)
{
	if (phys_addr < BAR || phys_addr >= BAR + BAR_LEN)
		return NULL;
	if (size > BAR + BAR_LEN - phys_addr)
		return NULL;
	return vt.bar + (phys_addr - BAR);
}

int virtio_irq_request(void (*fn)(uint32_t, void *), void *data)
{
	vt.irq = fn;
	vt.irq_data = data;
	return 0;
}

/* The disk the driver registered, kept apart from the IDE disk. */
void virtio_block_registered(struct ir0_block_device *dev)
{
	if (strncmp(dev->info.name, "vd", 2) == 0)
	{
		vt.disk = *dev;
		vt.disks++;
	}
}

static void reset_device(void)
{
	vt.resets++;
	vt.pending = false;
	vt.queue_on = false;
	vt.last_avail = 0;
	vt.used_idx = 0;
	vt.bar[COMMON + 0x14] = 0;
	vt.bar[ISR] = 0;
	store16(vt.bar + COMMON + 0x18, vt.queue_size);
	store16(vt.bar + COMMON + 0x1c, 0);
}

static void finish_request(void)
{
	uint8_t *used = phys(vt.used);
	uint16_t slot = vt.used_idx % vt.queue_size;

	store32(used + 4 + 8 * slot, vt.head);
	store32(used + 8 + 8 * slot, vt.data_len + 1);
	vt.used_idx++;
	store16(used + 2, vt.used_idx);
	vt.pending = false;
	vt.bar[ISR] = 1;
	if (vt.irq)
		vt.irq(VIRTIO_IRQ, vt.irq_data);
}

static void take_request(void)
{
	uint8_t *desc = phys(vt.desc);
	uint8_t *avail = phys(vt.avail);
	uint16_t idx;
	uint16_t head;
	uint16_t at;
	uint32_t type;
	uint64_t lba;
	uint8_t *data = NULL;
	uint32_t data_len = 0;
	uint8_t *status = NULL;

	memcpy(&idx, avail + 2, sizeof(idx));
	if (idx == vt.last_avail)
		return;
	memcpy(&head, avail + 4 + 2 * (vt.last_avail % vt.queue_size), sizeof(head));
	vt.last_avail++;
	vt.head = head;
	at = head;
	for (int n = 0; n < 4; n++)
	{
		uint8_t *d = desc + at * DESC_SIZE;
		uint64_t addr;
		uint32_t len;
		uint16_t flags;
		uint16_t next;

		memcpy(&addr, d, sizeof(addr));
		memcpy(&len, d + 8, sizeof(len));
		memcpy(&flags, d + 12, sizeof(flags));
		memcpy(&next, d + 14, sizeof(next));
		if (n == 0)
		{
			memcpy(&type, phys(addr), sizeof(type));
			memcpy(&lba, phys(addr) + 8, sizeof(lba));
		}
		else if (flags & DESC_F_WRITE && len == 1)
			status = phys(addr);
		else
		{
			data = phys(addr);
			data_len = len;
		}
		if (!(flags & DESC_F_NEXT))
			break;
		at = next;
	}
	CHECK(type == T_IN && data && status && data_len % SECTOR == 0);
	CHECK(lba + data_len / SECTOR <= SECTORS);
	/* Hold the buffers: the driver must not take them back yet. */
	vt.pending = true;
	vt.data = data;
	vt.data_len = data_len;
	vt.lba = lba;
	(void)status;
}

/* Finish the held request only while the device still owns it. */
void virtio_finish_late(void)
{
	uint32_t i;

	if (!vt.pending)
		return;
	for (i = 0; i < vt.data_len; i++)
		vt.data[i] = vt.media[(vt.lba + i / SECTOR) % SECTORS][i % SECTOR];
	vt.data[vt.data_len] = STATUS_OK;
	finish_request();
}

static void common_written(void)
{
	uint16_t select;
	uint16_t enable;
	uint8_t status = vt.bar[COMMON + 0x14];

	/* A reset is the transition to status 0, not the idle value itself. */
	if (status == 0 && vt.seen_status != 0)
	{
		reset_device();
		vt.seen_status = 0;
		return;
	}
	vt.seen_status = status;
	if (status == 0)
		return;
	memcpy(&select, vt.bar + COMMON + 0x16, sizeof(select));
	if (select != 0)
		return;
	memcpy(&enable, vt.bar + COMMON + 0x1c, sizeof(enable));
	vt.queue_on = enable != 0;
	if (vt.queue_on)
	{
		memcpy(&vt.desc, vt.bar + COMMON + 0x20, sizeof(vt.desc));
		memcpy(&vt.avail, vt.bar + COMMON + 0x28, sizeof(vt.avail));
		memcpy(&vt.used, vt.bar + COMMON + 0x30, sizeof(vt.used));
	}
}

/* The driver wrote a register: notice a reset, a queue, or a kick. */
void virtio_step(void)
{
	uint16_t notify;

	common_written();
	memcpy(&notify, vt.bar + NOTIFY, sizeof(notify));
	if (notify != vt.seen_notify)
	{
		vt.seen_notify = notify;
		if (vt.queue_on && !vt.pending && vt.desc && vt.avail)
			take_request();
	}
}

int rust_virtio_test(void)
{
	static uint8_t buf[SECTOR];
	const struct ir0_block_ops *ops;
	void *ctx;
	unsigned int i;
	unsigned int resets;

	failures = 0;
	device_new();
	for (i = 0; i < SECTOR; i++)
		vt.media[3][i] = (uint8_t)(0xa0 + i);
	CHECK(virtio_pci_probe() == 1);
	CHECK(vt.disks == 1 && vt.disk.ops && vt.disk.ops->read);
	ops = vt.disk.ops;
	ctx = vt.disk.ctx;
	resets = vt.resets;

	/*
	 * The device takes the read and does not answer. The driver gives up.
	 * The caller then owns @buf again and writes a marker. A device that
	 * was not reset still owns that memory and the late answer overwrites
	 * the marker.
	 */
	CHECK(ops->read(ctx, 3, 1, buf) == -EIO);
	/* A reset the driver wrote is visible only once the device looks. */
	virtio_step();
	memset(buf, 0x5a, sizeof(buf));
	virtio_finish_late();
	for (i = 0; i < SECTOR; i++)
		CHECK(buf[i] == 0x5a);
	/* The timeout reset the device, so it no longer holds the request. */
	CHECK(!vt.pending);
	CHECK(vt.resets > resets);
	return failures;
}

/* Polled from the host clock and from register reads the driver spins on. */
uint8_t virtio_status(void)
{
	virtio_step();
	return vt.bar[COMMON + 0x14];
}

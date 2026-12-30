/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — The IDE driver on the host
 *
 * File: rust_ata.c
 * Description: A PIIX with a disk and a CD-ROM on its first channel, at the
 *              level of its ports, for rust_drivers.c. It checks what the
 *              bus master is told and can fail in the ways a drive does.
 */

#include <errno.h>
#include <ir0/blockdev.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "rust_ata.h"

#define SECTOR		512
#define SECTORS		(UINT64_C(300) << 21)	/* 300 GiB: past 28 bits */
#define KEPT		1024			/* sectors with memory behind */
#define CMD		0x1f0
#define CTL		0x3f6
#define BM		0xc000
#define COOKIE		0x10000UL

int ata_piix_probe(void);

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

enum fail { FAIL_NONE, FAIL_BUS_MASTER, FAIL_SILENT, FAIL_UNC, FAIL_ABORT, FAIL_NO_IRQ };

static struct
{
	uint8_t media[KEPT][SECTOR];
	uint8_t reg[8];
	uint8_t high[8];
	uint8_t control;
	uint8_t status;
	uint8_t bm_command;
	uint8_t bm_status;
	uint32_t prd;
	/* The command that runs. */
	uint8_t command;
	uint64_t lba;
	uint32_t count;
	uint16_t pio[256];
	uint32_t pio_left;
	bool pio_write;
	/* What it does wrong, in how many more commands; and what it saw. */
	enum fail fail;
	int fail_left;
	unsigned int dma_commands;
	unsigned int pio_commands;
	unsigned int flushes;
	unsigned int resets;
	/* Slot 1 has nothing in place of the CD-ROM. */
	bool alone;
	/* Looks at the status it stays busy for after a reset, deaf meanwhile. */
	unsigned int reset_looks;
	unsigned int busy_looks;
	bool saw_ext;
	/* A silent command still owns this buffer until DMA stops. */
	bool late;
	uint8_t *late_buf;
	uint32_t late_len;
	uint64_t late_lba;
	/* The driver's side. */
	void (*irq)(uint32_t irq, void *data);
	void *irq_data;
	struct ir0_block_device disk;
	int disks;
} ide;

uint32_t ata_pci_config(uint8_t off)
{
	switch (off)
	{
	case 0x00:
		return 0x70108086;
	case 0x08:
		return 0x01018000;
	case 0x20:
		return BM | 1;
	default:
		return 0;
	}
}

struct device *pci_get_class(uint32_t class, struct device *from, uint8_t *bus,
			     uint8_t *slot, uint8_t *func)
{
	static char device;

	if (class != 0x010180 || from)
		return NULL;
	*bus = 0;
	*slot = ATA_PCI_SLOT;
	*func = 0;
	return (struct device *)(void *)&device;
}

int ata_irq_request(void (*fn)(uint32_t, void *), void *data)
{
	ide.irq = fn;
	ide.irq_data = data;
	return 0;
}

void resource_register_ioport(uint16_t start, uint16_t end, const char *name)
{
	CHECK(start <= end && name);
}

void virtio_block_registered(struct ir0_block_device *dev);

int ir0_block_register(struct ir0_block_device *dev)
{
	if (strncmp(dev->info.name, "vd", 2) == 0)
	{
		virtio_block_registered(dev);
		return 0;
	}
	ide.disk = *dev;
	ide.disks++;
	return 0;
}

static void raise_irq(void)
{
	ide.bm_status |= 4;
	if (!(ide.control & 2) && ide.fail != FAIL_NO_IRQ && ide.irq)
		ide.irq(14, ide.irq_data);
}

static bool failing(enum fail how)
{
	return ide.fail == how && ide.fail_left > 0;
}

static void end_command(uint8_t status, uint8_t error)
{
	ide.status = status;
	ide.reg[1] = error;
	ide.bm_status &= (uint8_t)~1;
	raise_irq();
}

/* Move the data of the PRD table, which must be as SFF-8038i wants it. */
static void run_dma(void)
{
	const uint32_t *prd = (const uint32_t *)(uintptr_t)ide.prd;
	bool to_memory = ide.bm_command & 8;
	uint32_t left = ide.count * SECTOR;
	uint32_t at = 0;

	if (failing(FAIL_SILENT))
	{
		ide.fail_left--;
		/* Hold the buffer: a late answer may still write it. */
		ide.late = true;
		ide.late_buf = (uint8_t *)(uintptr_t)prd[0];
		ide.late_len = left;
		ide.late_lba = ide.lba;
		return;
	}
	if (failing(FAIL_BUS_MASTER))
	{
		ide.fail_left--;
		ide.bm_status |= 2;
		end_command(0x50, 0);
		return;
	}
	if (failing(FAIL_UNC))
	{
		ide.fail_left--;
		end_command(0x51, 0x40);
		return;
	}
	CHECK(to_memory == (ide.command == 0xc8 || ide.command == 0x25));
	while (left)
	{
		uint32_t len = prd[1] & 0xffff ? prd[1] & 0xffff : 65536;
		uint8_t *mem = (uint8_t *)(uintptr_t)prd[0];

		CHECK(prd[0] % 2 == 0 && len % 2 == 0 && len <= left);
		CHECK(prd[0] / 65536 == (prd[0] + len - 1) / 65536);
		if (len > left)
			break;
		for (uint32_t i = 0; i < len; i++, at++)
		{
			uint8_t *sector = ide.media[(ide.lba + at / SECTOR) % KEPT];

			if (to_memory)
				mem[i] = sector[at % SECTOR];
			else
				sector[at % SECTOR] = mem[i];
		}
		left -= len;
		CHECK(!!(prd[1] >> 31) == !left);
		if (prd[1] >> 31)
			break;
		prd += 2;
	}
	end_command(0x50, 0);
}

static void pio_sector(void)
{
	if (!ide.pio_write)
		memcpy(ide.pio, ide.media[ide.lba % KEPT], SECTOR);
	ide.status = 0x58;
}

static void identify(void)
{
	memset(ide.pio, 0, sizeof(ide.pio));
	ide.pio[0] = 0x0040;
	ide.pio[27] = 'S' << 8 | 'I';
	ide.pio[28] = 'M' << 8 | ' ';
	ide.pio[49] = 1 << 9 | 1 << 8;
	ide.pio[60] = 0xffff;
	ide.pio[61] = 0x0fff;
	ide.pio[83] = 1 << 14 | 1 << 13 | 1 << 12 | 1 << 10;
	for (int i = 0; i < 4; i++)
		ide.pio[100 + i] = (uint16_t)(SECTORS >> (16 * i));
	ide.pio[217] = 1;
}

static void start_command(uint8_t command)
{
	bool ext = command == 0x25 || command == 0x35 || command == 0x24 ||
		   command == 0x34 || command == 0xea;

	/* The CD-ROM aborts whatever is for a disk. */
	if (ide.reg[6] & 0x10)
	{
		end_command(0x51, 4);
		return;
	}
	ide.command = command;
	ide.saw_ext = ext;
	ide.lba = ide.reg[3] | (uint64_t)ide.reg[4] << 8 | (uint64_t)ide.reg[5] << 16;
	ide.count = ide.reg[2];
	if (ext)
		ide.lba |= (uint64_t)ide.high[3] << 24 | (uint64_t)ide.high[4] << 32 |
			   (uint64_t)ide.high[5] << 40;
	else
		ide.lba |= (uint64_t)(ide.reg[6] & 0xf) << 24;
	if (failing(FAIL_ABORT) && ide.count)
	{
		ide.fail_left--;
		end_command(0x51, 4);
		return;
	}
	switch (command)
	{
	case 0xec:
		identify();
		ide.pio_left = 1;
		ide.pio_write = false;
		ide.status = 0x58;
		return;
	case 0xe7:
	case 0xea:
		ide.flushes++;
		end_command(0x50, 0);
		return;
	case 0xc8:
	case 0xca:
	case 0x25:
	case 0x35:
		CHECK(ide.lba + ide.count <= SECTORS);
		ide.dma_commands++;
		ide.status = 0xd0;
		return;
	case 0x20:
	case 0x30:
	case 0x24:
	case 0x34:
		ide.pio_commands++;
		ide.pio_left = ide.count;
		ide.pio_write = command == 0x30 || command == 0x34;
		pio_sector();
		return;
	default:
		CHECK(!"a command this drive knows");
	}
}

void *ioport_map(unsigned long port, unsigned int nr)
{
	return nr ? (void *)(port + COOKIE) : NULL;
}

/* The selected slot is empty: its registers read 0. */
static bool nobody(void)
{
	return ide.alone && (ide.reg[6] & 0x10);
}

static uint8_t drive_status(void)
{
	uint8_t status = ide.busy_looks ? 0xd0 : ide.status;

	if (ide.busy_looks)
		ide.busy_looks--;
	return nobody() ? 0 : status;
}

uint8_t ioread8(const void *addr)
{
	uintptr_t port = (uintptr_t)addr - COOKIE;

	if (port == CTL || port == CMD + 7)
		return drive_status();
	if (port >= CMD && port < CMD + 7 && nobody())
		return 0;
	if (port >= CMD && port < CMD + 7)
		return ide.reg[port - CMD];
	if (port == BM)
		return ide.bm_command;
	if (port == BM + 2)
		return ide.bm_status;
	/* The second channel has no drives. */
	return 0xff;
}

void iowrite8(uint8_t value, void *addr)
{
	uintptr_t port = (uintptr_t)addr - COOKIE;

	if (port == CTL)
	{
		if (!(value & 4) && (ide.control & 4))
		{
			ide.resets++;
			ide.status = 0x50;
			ide.reg[1] = 1;
			ide.reg[4] = 0;
			ide.reg[5] = 0;
			ide.pio_left = 0;
			ide.busy_looks = ide.reset_looks;
		}
		ide.control = value;
	}
	else if (port >= CMD && port <= CMD + 7 && ide.busy_looks)
		return;
	else if (port == CMD + 7 && nobody())
		return;
	else if (port == CMD + 7)
		start_command(value);
	else if (port >= CMD && port < CMD + 7)
	{
		ide.high[port - CMD] = ide.reg[port - CMD];
		ide.reg[port - CMD] = value;
		/* After a reset the CD-ROM shows what it is. */
		if (port == CMD + 6 && ide.command == 0 && value & 0x10)
		{
			ide.reg[4] = 0x14;
			ide.reg[5] = 0xeb;
		}
	}
	else if (port == BM)
	{
		bool start = (value & 1) && !(ide.bm_command & 1);

		ide.bm_command = value;
		if (start)
		{
			ide.bm_status |= 1;
			run_dma();
		}
		else if (!(value & 1))
		{
			ide.bm_status &= (uint8_t)~1;
			ide.late = false;
		}
	}
	else if (port == BM + 2)
		ide.bm_status = (uint8_t)((ide.bm_status & ~(value & 6) & 7) | (value & 0x60));
}

void iowrite32(uint32_t value, void *addr)
{
	CHECK((uintptr_t)addr - COOKIE == BM + 4);
	CHECK(value % 4 == 0);
	ide.prd = value;
}

void ioread16_rep(const void *addr, void *buf, unsigned long count)
{
	CHECK((uintptr_t)addr - COOKIE == CMD && count == 256);
	CHECK((ide.status & 0x88) == 0x08 && !ide.pio_write);
	memcpy(buf, ide.pio, SECTOR);
	ide.lba++;
	ide.status = 0x50;
	if (--ide.pio_left)
		pio_sector();
}

void iowrite16_rep(void *addr, const void *buf, unsigned long count)
{
	CHECK((uintptr_t)addr - COOKIE == CMD && count == 256);
	CHECK((ide.status & 0x88) == 0x08 && ide.pio_write);
	memcpy(ide.media[ide.lba % KEPT], buf, SECTOR);
	ide.lba++;
	ide.status = 0x50;
	if (--ide.pio_left)
		pio_sector();
}

static void fill(uint8_t *buf, size_t len, uint8_t seed)
{
	for (size_t i = 0; i < len; i++)
		buf[i] = (uint8_t)(i * 7 + i / SECTOR + seed);
}

/* Write and read @count sectors at @lba through @buf; the media agrees. */
static bool round_trip(uint8_t *buf, uint64_t lba, uint32_t count, uint8_t seed)
{
	static uint8_t want[128 * SECTOR];
	size_t len = (size_t)count * SECTOR;

	fill(want, len, seed);
	memcpy(buf, want, len);
	if (ide.disk.ops->write(ide.disk.ctx, lba, count, buf) != 0 ||
	    memcmp(buf, want, len) != 0)
		return false;
	for (uint32_t i = 0; i < count; i++)
	{
		if (memcmp(ide.media[(lba + i) % KEPT], want + i * SECTOR, SECTOR) != 0)
			return false;
	}
	memset(buf, 0, len);
	return ide.disk.ops->read(ide.disk.ctx, lba, count, buf) == 0 &&
	       memcmp(buf, want, len) == 0;
}

static void ide_new(bool alone, unsigned int reset_looks)
{
	memset(&ide, 0, sizeof(ide));
	ide.status = 0x50;
	ide.alone = alone;
	ide.reset_looks = reset_looks;
	CHECK(ata_piix_probe() == 1);
	CHECK(ide.disks == 1 && ide.irq);
}

int rust_ata_test(void)
{
	static uint8_t low[(128 + 2) * SECTOR + 65536] __attribute__((aligned(65536)));
	uint8_t *high = mmap((void *)(UINT64_C(5) << 30), 1 << 20, PROT_READ | PROT_WRITE,
			     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	const struct ir0_block_info *info = &ide.disk.info;
	const struct ir0_block_ops *ops;
	void *ctx;
	unsigned int i;

	/* One drive, slower than the empty slot next to it to be over a reset. */
	ide_new(true, 50);
	ide_new(false, 0);
	ops = ide.disk.ops;
	ctx = ide.disk.ctx;
	CHECK(strcmp(info->name, "hda") == 0 && ide.disk.major == 3);
	/* Not what the 28-bit words say. */
	CHECK(info->sector_count == SECTORS);
	CHECK(info->flags & IR0_BLOCK_FLAG_NONROT);

	/* Whole, across a 64 KiB boundary, unaligned, out of the DMA's reach. */
	CHECK(round_trip(low, 0, 128, 1));
	CHECK(round_trip(low + 65536 - 1024, 100, 5, 2));
	CHECK(round_trip(low + 6, 200, 128, 3));
	CHECK(round_trip(low + 1, 300, 9, 4));
	CHECK(high != MAP_FAILED && (uintptr_t)high >= UINT64_C(1) << 32);
	CHECK(round_trip(high + 512, 400, 128, 5));
	CHECK(ide.pio_commands == 0 && ide.dma_commands == 10);
	CHECK(!ide.saw_ext);
	CHECK(round_trip(low, (UINT64_C(1) << 28) - 1, 2, 6) && ide.saw_ext);
	CHECK(round_trip(low, SECTORS - 8, 8, 7) && ide.saw_ext);
	CHECK(ops->read(ctx, SECTORS - 7, 8, low) == -EIO);
	CHECK(ops->read(ctx, UINT64_MAX, 2, low) == -EIO);
	CHECK(ops->flush(ctx) == 0 && ide.flushes == 1);
	CHECK(ide.resets == 1);

	/* A bad transfer or a silent drive is tried again. */
	ide.fail = FAIL_BUS_MASTER;
	ide.fail_left = 1;
	CHECK(round_trip(low, 10, 16, 8) && ide.resets == 2);
	ide.fail = FAIL_SILENT;
	ide.fail_left = 1;
	CHECK(round_trip(low, 20, 16, 9) && ide.resets == 3);
	CHECK(ide.pio_commands == 0);

	/* A bad sector is an error, and does not cost the drive its DMA. */
	ide.fail = FAIL_UNC;
	ide.fail_left = 3;
	CHECK(ops->read(ctx, 30, 8, low) == -EIO && ide.fail_left == 0);
	CHECK(round_trip(low, 30, 8, 10) && ide.pio_commands == 0);

	/* Nor does one that the drive just aborts, by DMA and by PIO. */
	ide.fail = FAIL_ABORT;
	ide.fail_left = 3;
	CHECK(ops->write(ctx, 30, 8, low) == -EIO && ide.fail_left == 0);
	CHECK(round_trip(low, 30, 8, 10) && ide.pio_commands == 0);

	/* DMA that never works: PIO, with the same data. */
	ide.fail = FAIL_BUS_MASTER;
	ide.fail_left = 1000;
	CHECK(round_trip(low + 1, 40, 128, 11));
	CHECK(ide.fail_left == 998 && ide.pio_commands == 2);
	CHECK(round_trip(high, (UINT64_C(1) << 28) + 5, 3, 12) && ide.saw_ext);
	CHECK(ops->flush(ctx) == 0);

	/* Interrupts that do not arrive: asked, then polled. */
	ide_new(false, 0);
	ide.fail = FAIL_NO_IRQ;
	for (uint8_t i = 0; i < 4; i++)
		CHECK(round_trip(low, i, 128, i));
	CHECK(ide.control & 2);
	CHECK(ide.resets == 1 && ide.pio_commands == 0);

	/*
	 * The drive takes the read and never answers. After the driver gives
	 * up, the caller owns @low again. A drive that was not stopped still
	 * owns that memory, and the late answer overwrites the marker.
	 */
	ide_new(false, 0);
	ops = ide.disk.ops;
	ctx = ide.disk.ctx;
	ide.fail = FAIL_SILENT;
	ide.fail_left = 1000;
	/*
	 * DMA stays silent, so the drive may finish the read by PIO. Either
	 * way the timed-out DMA must have released @low before that.
	 */
	(void)ops->read(ctx, 3, 1, low);
	memset(low, 0x5a, SECTOR);
	if (ide.late && (ide.bm_command & 1))
	{
		for (i = 0; i < ide.late_len; i++)
			ide.late_buf[i] = ide.media[(ide.late_lba + i / SECTOR) % KEPT][i % SECTOR];
		ide.late = false;
	}
	for (i = 0; i < SECTOR; i++)
		CHECK(low[i] == 0x5a);
	CHECK(!ide.late);
	CHECK(ide.resets > 1);
	munmap(high, 1 << 20);
	return failures;
}

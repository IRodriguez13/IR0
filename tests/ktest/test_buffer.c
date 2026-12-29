/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: test_buffer.c
 * Description: The cache of block devices: what reaches the disk, and when.
 */

#include <tests/ktest/ktest_harness.h>
#include <ir0/blockdev.h>
#include <ir0/buffer.h>
#include <ir0/errno.h>
#include <string.h>

#define DISK_SECTORS	256U
#define SECTOR		512U
#define DISK_MAX_IO	128U

static uint8_t disk_data[DISK_SECTORS * SECTOR];
static unsigned int disk_reads;
static unsigned int disk_writes;
static int disk_error;

static int disk_read(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
	(void)ctx;
	disk_reads++;
	if (disk_error)
		return disk_error;
	memcpy(buf, disk_data + lba * SECTOR, (size_t)count * SECTOR);
	return 0;
}

static int disk_write(void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
	(void)ctx;
	disk_writes++;
	if (disk_error)
		return disk_error;
	memcpy(disk_data + lba * SECTOR, buf, (size_t)count * SECTOR);
	return 0;
}

static const struct ir0_block_ops disk_ops = {
	.read = disk_read,
	.write = disk_write,
};

static dev_t disk_register(void)
{
	struct ir0_block_device dev = {
		.ops = &disk_ops,
		.info = {
			.sector_size = SECTOR,
			.max_sectors_per_io = DISK_MAX_IO,
			.sector_count = DISK_SECTORS,
			.name = "ktest-cache",
		},
	};

	return ir0_block_register(&dev) == 0 ?
		       ir0_block_lookup_by_name(dev.info.name) : 0;
}

static uint8_t disk_byte(uint32_t sector)
{
	return (uint8_t)(sector * 3 + 1);
}

/* The sectors @first to @first + @count read back as the disk was made. */
static int reads_back(dev_t dev, uint32_t first, uint32_t count)
{
	uint8_t buf[SECTOR];
	uint32_t i;

	for (i = first; i < first + count; i++)
	{
		if (bdev_read(dev, i * SECTOR, buf, SECTOR) != 0 || buf[0] != disk_byte(i) ||
		    buf[SECTOR - 1] != disk_byte(i))
			return 0;
	}
	return 1;
}

/*
 * A write that goes past the cache is on the disk at once, and a page that the
 * cache has, changed or not, says the same as the disk from then on.
 */
static void direct_write_is_seen(dev_t dev)
{
	static uint8_t page[3 * 8 * SECTOR];
	uint8_t buf[SECTOR];

	KASSERT_EQ(invalidate_bdev(dev), 0);
	memset(buf, 0x11, sizeof(buf));
	KASSERT_EQ(bdev_write(dev, 41 * SECTOR, buf, SECTOR), 0);
	memset(page, 0x22, sizeof(page));
	KASSERT_EQ(bdev_write_direct(dev, 32 * SECTOR, page, sizeof(page)), 0);
	KASSERT_EQ(disk_data[32 * SECTOR], 0x22);
	KASSERT_EQ(disk_data[55 * SECTOR], 0x22);
	KASSERT_EQ(bdev_read(dev, 41 * SECTOR, buf, SECTOR), 0);
	KASSERT_EQ(buf[0], 0x22);
	KASSERT_EQ(bdev_read(dev, 33 * SECTOR, buf, SECTOR), 0);
	KASSERT_EQ(buf[0], 0x22);
	KASSERT_EQ(sync_blockdev(dev), 0);
	KASSERT_EQ(disk_data[41 * SECTOR], 0x22);
	KASSERT_EQ(disk_data[56 * SECTOR], disk_byte(56));
	disk_error = -EIO;
	KASSERT_EQ(bdev_write_direct(dev, 0, page, 8 * SECTOR) != 0 ||
			   sync_blockdev(dev) != 0, 1);
	disk_error = 0;
	(void)sync_blockdev(dev);
}

void ktest_buffer_cache_contract(void)
{
	uint8_t buf[2 * SECTOR];
	errseq_t second;
	errseq_t first;
	dev_t dev;
	uint32_t i;

	KTEST_BEGIN("buffer_cache_contract");
	/* The disk has its data before it is added: add_disk() reads it. */
	for (i = 0; i < DISK_SECTORS; i++)
		memset(disk_data + i * SECTOR, disk_byte(i), SECTOR);
	dev = disk_register();
	KASSERT(dev != 0);
	KASSERT_EQ(invalidate_bdev(dev), 0);
	disk_reads = 0;

	/* The whole disk, sector by sector, in a few requests; then in none. */
	KASSERT(reads_back(dev, 0, DISK_SECTORS));
	KASSERT(disk_reads <= 4);
	disk_reads = 0;
	KASSERT(reads_back(dev, 0, DISK_SECTORS));
	KASSERT_EQ(disk_reads, 0U);

	/* A write is there for the next read, and on the disk after a sync. */
	memset(buf, 0xEE, sizeof(buf));
	for (i = 64; i < 128; i++)
		KASSERT_EQ(bdev_write(dev, i * SECTOR, buf, SECTOR), 0);
	memset(buf, 0, sizeof(buf));
	KASSERT_EQ(bdev_read(dev, 100 * SECTOR, buf, 2 * SECTOR), 0);
	KASSERT_EQ(buf[0], 0xEE);
	KASSERT_EQ(disk_writes, 0U);
	KASSERT_EQ(sync_blockdev(dev), 0);
	KASSERT_EQ(disk_writes, 1U);
	KASSERT_EQ(disk_data[64 * SECTOR], 0xEE);
	KASSERT_EQ(disk_data[128 * SECTOR - 1], 0xEE);
	KASSERT_EQ(disk_data[63 * SECTOR], disk_byte(63));
	KASSERT_EQ(disk_data[128 * SECTOR], disk_byte(128));
	KASSERT_EQ(sync_blockdev(dev), 0);
	KASSERT_EQ(disk_writes, 1U);

	/* Forgotten, it is read again: what the disk says now. */
	KASSERT_EQ(invalidate_bdev(dev), 0);
	memset(disk_data, 0x77, SECTOR);
	KASSERT_EQ(bdev_read(dev, 0, buf, SECTOR), 0);
	KASSERT_EQ(buf[0], 0x77);

	/* Part of a page the cache has not read does not need the rest. */
	disk_reads = 0;
	KASSERT_EQ(bdev_write(dev, 201 * SECTOR, buf, SECTOR), 0);
	KASSERT_EQ(sync_blockdev(dev), 0);
	KASSERT_EQ(disk_reads, 0U);
	KASSERT_EQ(disk_data[201 * SECTOR], 0x77);
	KASSERT_EQ(disk_data[200 * SECTOR], disk_byte(200));
	KASSERT(reads_back(dev, 202, 6));

	/* Bytes across two sectors: the rest of both is what it was. */
	KASSERT_EQ(invalidate_bdev(dev), 0);
	KASSERT_EQ(bdev_write(dev, 151 * SECTOR - 2, buf, 5), 0);
	KASSERT_EQ(sync_blockdev(dev), 0);
	KASSERT_EQ(disk_data[151 * SECTOR - 3], disk_byte(150));
	KASSERT_EQ(disk_data[151 * SECTOR - 2], 0x77);
	KASSERT_EQ(disk_data[151 * SECTOR + 2], 0x77);
	KASSERT_EQ(disk_data[151 * SECTOR + 3], disk_byte(151));
	/* A read across two pages. */
	KASSERT_EQ(bdev_read(dev, 160 * SECTOR - 1, buf, 2), 0);
	KASSERT_EQ(buf[0], disk_byte(159));
	KASSERT_EQ(buf[1], disk_byte(160));
	KASSERT_EQ(bdev_read(dev, DISK_SECTORS * SECTOR - 1, buf, 2), -EIO);
	memset(buf, 0x77, sizeof(buf));
	KASSERT_EQ(invalidate_bdev(dev), 0);

	/* A failed write back is told once, by the next sync. */
	KASSERT_EQ(bdev_write(dev, 8 * SECTOR, buf, SECTOR), 0);
	disk_error = -EIO;
	KASSERT_EQ(sync_blockdev(dev), -EIO);
	KASSERT_EQ(bdev_read(dev, 240 * SECTOR, buf, SECTOR), -EIO);
	disk_error = 0;
	KASSERT_EQ(sync_blockdev(dev), 0);

	/* And once to each that watches the disk, whoever writes it back. */
	first = bdev_wb_err_sample(dev);
	second = first;
	KASSERT_EQ(bdev_write(dev, 8 * SECTOR, buf, SECTOR), 0);
	disk_error = -EIO;
	KASSERT_EQ(sync_blockdev_since(dev, &first), -EIO);
	disk_error = 0;
	KASSERT_EQ(sync_blockdev_since(dev, &first), 0);
	KASSERT_EQ(sync_blockdev_since(dev, &second), -EIO);
	KASSERT_EQ(sync_blockdev_since(dev, &second), 0);
	/* One that comes now does not hear of it. */
	first = bdev_wb_err_sample(dev);
	KASSERT_EQ(sync_blockdev_since(dev, &first), 0);
	/* The same error once more is another one. */
	KASSERT_EQ(bdev_write(dev, 8 * SECTOR, buf, SECTOR), 0);
	disk_error = -EIO;
	KASSERT_EQ(sync_blockdev_since(dev, &second), -EIO);
	disk_error = 0;
	KASSERT_EQ(sync_blockdev_since(dev, &first), -EIO);
	KASSERT_EQ(sync_blockdev(dev), -EIO);
	KASSERT_EQ(sync_blockdev(dev), 0);

	KASSERT_EQ(bdev_read(dev, DISK_SECTORS * SECTOR, buf, SECTOR), -EIO);
	KASSERT_EQ(bdev_write(dev, (DISK_SECTORS - 1) * SECTOR, buf, 2 * SECTOR), -EIO);
	KASSERT_EQ(invalidate_bdev(dev), 0);
	direct_write_is_seen(dev);
	KTEST_END();
}

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - WebAssembly: disks
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: disk.c
 * Description: The host's disks as block devices.
 */

#include "wasm.h"

#include <ir0/blockdev.h>
#include <ir0/errno.h>
#include <stdint.h>
#include <string.h>

#define WASM_SECTOR 512U
#define WASM_MAX_SECTORS 2048U

static unsigned int disk_of(void *ctx)
{
	return (unsigned int)(uintptr_t)ctx;
}

static int wasm_disk_read(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
	return host_disk_read(disk_of(ctx), lba * WASM_SECTOR, buf,
			      (size_t)count * WASM_SECTOR);
}

static int wasm_disk_write(void *ctx, uint64_t lba, uint32_t count,
			     const void *buf)
{
	return host_disk_write(disk_of(ctx), lba * WASM_SECTOR, buf,
			       (size_t)count * WASM_SECTOR);
}

static int wasm_disk_flush(void *ctx)
{
	return host_disk_flush(disk_of(ctx));
}

static const struct ir0_block_ops wasm_disk_ops = {
	.read = wasm_disk_read,
	.write = wasm_disk_write,
	.flush = wasm_disk_flush,
};

int wasm_disks_init(void)
{
	unsigned int disk;

	for (disk = 0; disk < IR0_BLOCKDEV_MAX && host_disk_size(disk); disk++)
	{
		struct ir0_block_device bdev;
		int ret;

		memset(&bdev, 0, sizeof(bdev));
		bdev.ctx = (void *)(uintptr_t)disk;
		bdev.ops = &wasm_disk_ops;
		bdev.info.sector_size = WASM_SECTOR;
		bdev.info.max_sectors_per_io = WASM_MAX_SECTORS;
		bdev.info.sector_count = host_disk_size(disk) / WASM_SECTOR;
		memcpy(bdev.info.name, "vda", 4);
		bdev.info.name[2] = (char)('a' + disk);
		/* Named as virtio disks, numbered as Linux numbers them. */
		ret = register_blkdev(0, "virtblk");
		if (ret < 0)
			return ret;
		bdev.major = (unsigned int)ret;
		bdev.minors = 16;
		ret = ir0_block_register(&bdev);
		if (ret != 0)
			return ret;
	}
	return 0;
}

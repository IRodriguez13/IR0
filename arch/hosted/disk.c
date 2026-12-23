/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: disks
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: disk.c
 * Description: The disk=FILE of the command line as block devices. They are
 *              named like the paravirtual disks of a virtual machine, so
 *              root=/dev/vda says the same here as there.
 */

#include "host.h"
#include "hosted.h"

#include <ir0/blockdev.h>
#include <ir0/errno.h>
#include <stdint.h>
#include <string.h>

#define HOSTED_SECTOR 512U
#define HOSTED_MAX_SECTORS 2048U

static unsigned int disk_of(void *ctx)
{
	return (unsigned int)(uintptr_t)ctx;
}

static int hosted_disk_read(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
	return host_disk_read(disk_of(ctx), lba * HOSTED_SECTOR, buf,
			      (size_t)count * HOSTED_SECTOR);
}

static int hosted_disk_write(void *ctx, uint64_t lba, uint32_t count,
			     const void *buf)
{
	return host_disk_write(disk_of(ctx), lba * HOSTED_SECTOR, buf,
			       (size_t)count * HOSTED_SECTOR);
}

static int hosted_disk_flush(void *ctx)
{
	return host_disk_flush(disk_of(ctx));
}

static const struct ir0_block_ops hosted_disk_ops = {
	.read = hosted_disk_read,
	.write = hosted_disk_write,
	.flush = hosted_disk_flush,
};

int hosted_disks_init(void)
{
	unsigned int disk;

	for (disk = 0; disk < IR0_BLOCKDEV_MAX && host_disk_size(disk); disk++)
	{
		struct ir0_block_device bdev;
		int ret;

		memset(&bdev, 0, sizeof(bdev));
		bdev.ctx = (void *)(uintptr_t)disk;
		bdev.ops = &hosted_disk_ops;
		bdev.info.sector_size = HOSTED_SECTOR;
		bdev.info.max_sectors_per_io = HOSTED_MAX_SECTORS;
		bdev.info.sector_count = host_disk_size(disk) / HOSTED_SECTOR;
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

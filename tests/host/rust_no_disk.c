/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — What fs/fat calls, for a test without a volume
 *
 * File: rust_no_disk.c
 * Description: The library of the kernel has fs/fat, and rust_drivers.c has
 *              no disk to mount: these are never called there. The test of
 *              fs/fat is rust_fat.c.
 */

#include <errno.h>
#include <ir0/buffer.h>

void abort(void) __attribute__((noreturn));

struct super_block;
struct vfs_bdev;

int bdev_write(dev_t dev, uint64_t pos, const void *buf, size_t len)
{
	(void)dev, (void)pos, (void)buf, (void)len;
	abort();
}

int bdev_read_direct(dev_t dev, uint64_t pos, void *buf, size_t len)
{
	(void)dev, (void)pos, (void)buf, (void)len;
	abort();
}

int bdev_write_direct(dev_t dev, uint64_t pos, const void *buf, size_t len)
{
	(void)dev, (void)pos, (void)buf, (void)len;
	abort();
}

int sync_blockdev(dev_t dev)
{
	(void)dev;
	abort();
}

int lookup_bdev(const char *source, struct vfs_bdev *bdev)
{
	(void)source, (void)bdev;
	abort();
}

void *inode_orphan(struct super_block *sb, uint32_t ino)
{
	(void)sb, (void)ino;
	abort();
}

uint64_t ktime_get_real_ns(void)
{
	abort();
}

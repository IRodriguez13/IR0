/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: bdev_file.c
 * Description: A disk or a partition as an open file (Linux block/fops.c
 *              and block/ioctl.c): bytes at any position, inside its extent.
 */

#include <linux/fs.h>
#include <linux/hdreg.h>
#include <ir0/blockdev.h>
#include <ir0/capability.h>
#include <ir0/copy_user.h>
#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/paging.h>
#include <ir0/partition.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <string.h>

#define SECTOR_SIZE 512U
#define SECTOR_SHIFT 9
/* What one request to the disk carries at most. */
#define BDEV_CHUNK (32U * 1024U)
/* The geometry every disk without one reports. */
#define BDEV_HEADS 255U
#define BDEV_SECTORS 63U

/* One open of a disk or a partition: its part of the disk. */
struct bdev_file
{
	dev_t dev;
	uint8_t disk_id;
	uint64_t start;		/* sectors */
	uint64_t sectors;
	uint32_t flags;		/* IR0_BLOCK_FLAG_* */
};

/*
 * Writes to one disk, one at a time: a write that does not cover whole
 * sectors reads them first, and must not undo another one in between.
 */
static struct mutex bdev_write_lock[MAX_DISKS] = {
	[0 ... MAX_DISKS - 1] = MUTEX_INIT,
};

static uint64_t bdev_size(const struct bdev_file *b)
{
	return b->sectors > INT64_MAX >> SECTOR_SHIFT
		       ? (uint64_t)INT64_MAX & ~(uint64_t)(SECTOR_SIZE - 1)
		       : b->sectors << SECTOR_SHIFT;
}

static int bdev_open(struct file *f)
{
	const struct bdev_node *node = f->dev_node->entry.driver_data;
	const char *name = ir0_block_legacy_name(node->disk_id);
	dev_t dev = name ? ir0_block_lookup_by_name(name) : 0;
	struct ir0_block_info info;
	partition_info_t part;
	struct bdev_file *b;

	if (!ir0_block_is_present(dev) || ir0_block_get_info(dev, &info) != 0)
		return -ENXIO;
	if (!node->is_whole &&
	    get_partition_info(node->disk_id, node->partition_number,
			       &part) != 0)
		return -ENXIO;
	b = kmalloc(sizeof(*b));
	if (!b)
		return -ENOMEM;
	b->dev = dev;
	b->disk_id = node->disk_id;
	b->flags = info.flags;
	b->start = node->is_whole ? 0 : part.start_lba;
	b->sectors = node->is_whole ? info.sector_count : part.total_sectors;
	f->private_data = b;
	return 0;
}

static void bdev_release(struct file *f)
{
	kfree(f->private_data);
}

/* Of @count bytes at @pos, those the sectors of one request hold. */
static size_t bdev_chunk(uint64_t pos, size_t count, uint32_t *sectors)
{
	size_t skip = (size_t)(pos % SECTOR_SIZE);
	size_t n = BDEV_CHUNK - skip;

	if (n > count)
		n = count;
	*sectors = (uint32_t)((skip + n + SECTOR_SIZE - 1) / SECTOR_SIZE);
	return n;
}

static int64_t bdev_pread(struct file *f, void *buf, size_t count, uint64_t pos)
{
	const struct bdev_file *b = f->private_data;
	uint64_t size = bdev_size(b);
	size_t done = 0;
	int64_t ret = 0;
	uint8_t *kbuf;

	if (count == 0 || pos >= size)
		return 0;
	if (count > size - pos)
		count = (size_t)(size - pos);
	kbuf = kmalloc(BDEV_CHUNK);
	if (!kbuf)
		return -ENOMEM;
	while (done < count)
	{
		uint64_t at = pos + done;
		uint32_t sectors;
		size_t n = bdev_chunk(at, count - done, &sectors);

		if (ir0_block_read(b->dev, b->start + (at >> SECTOR_SHIFT),
				   sectors, kbuf) != 0)
		{
			ret = -EIO;
			break;
		}
		if (copy_to_user((uint8_t *)buf + done,
				 kbuf + at % SECTOR_SIZE, n) != 0)
		{
			ret = -EFAULT;
			break;
		}
		done += n;
		if (done < count && signal_pending(process_get_current()))
		{
			ret = -EINTR;
			break;
		}
	}
	kfree(kbuf);
	return done ? (int64_t)done : ret;
}

/* @n bytes of @user at @at, through the @sectors sectors that hold them. */
static int bdev_write_chunk(const struct bdev_file *b, uint8_t *kbuf,
			    const void *user, uint64_t at, size_t n,
			    uint32_t sectors)
{
	uint64_t lba = b->start + (at >> SECTOR_SHIFT);
	size_t skip = (size_t)(at % SECTOR_SIZE);
	uint32_t last = sectors - 1;
	int ret = 0;

	mutex_lock(&bdev_write_lock[b->disk_id]);
	if (skip || n < SECTOR_SIZE)
		ret = ir0_block_read(b->dev, lba, 1, kbuf);
	if (ret == 0 && last && (skip + n) % SECTOR_SIZE)
		ret = ir0_block_read(b->dev, lba + last, 1,
				     kbuf + last * SECTOR_SIZE);
	if (ret != 0)
		ret = -EIO;
	else if (copy_from_user(kbuf + skip, user, n) != 0)
		ret = -EFAULT;
	else if (ir0_block_write(b->dev, lba, sectors, kbuf) != 0)
		ret = -EIO;
	mutex_unlock(&bdev_write_lock[b->disk_id]);
	return ret;
}

static int64_t bdev_pwrite(struct file *f, const void *buf, size_t count,
			   uint64_t pos)
{
	const struct bdev_file *b = f->private_data;
	uint64_t size = bdev_size(b);
	size_t done = 0;
	int ret = 0;
	uint8_t *kbuf;

	if (b->flags & IR0_BLOCK_FLAG_READONLY)
		return -EPERM;
	if (count == 0)
		return 0;
	if (pos >= size)
		return -ENOSPC;
	if (count > size - pos)
		count = (size_t)(size - pos);
	kbuf = kmalloc(BDEV_CHUNK);
	if (!kbuf)
		return -ENOMEM;
	while (done < count)
	{
		uint32_t sectors;
		size_t n = bdev_chunk(pos + done, count - done, &sectors);

		ret = bdev_write_chunk(b, kbuf, (const uint8_t *)buf + done,
				       pos + done, n, sectors);
		if (ret != 0)
			break;
		done += n;
		if (done < count && signal_pending(process_get_current()))
		{
			ret = -EINTR;
			break;
		}
	}
	kfree(kbuf);
	return done ? (int64_t)done : ret;
}

/* Linux blkdev_llseek(): never past the end of the device. */
static int64_t bdev_llseek(struct file *f, off_t offset, int whence)
{
	uint64_t size = bdev_size(f->private_data);
	uint64_t old;
	int64_t ret;

	mutex_lock(&f->f_pos_lock);
	old = f->offset;
	ret = file_seek(f, (off_t)size, offset, whence);
	if (ret > 0 && (uint64_t)ret > size)
	{
		f->offset = old;
		ret = -EINVAL;
	}
	mutex_unlock(&f->f_pos_lock);
	return ret;
}

static int bdev_fsync(struct file *f)
{
	const struct bdev_file *b = f->private_data;

	return ir0_block_flush(b->dev) == 0 ? 0 : -EIO;
}

static int64_t bdev_put(void *arg, const void *value, size_t size)
{
	return copy_to_user(arg, value, size) == 0 ? 0 : -EFAULT;
}

static int64_t bdev_ioctl(struct file *f, uint32_t request, void *arg)
{
	const struct bdev_file *b = f->private_data;
	struct hd_geometry geo;
	uint64_t cylinders;
	uint64_t bytes;
	unsigned long sectors;
	int value;

	switch (request)
	{
	case BLKGETSIZE64:
		bytes = bdev_size(b);
		return bdev_put(arg, &bytes, sizeof(bytes));
	case BLKGETSIZE:
		sectors = (unsigned long)b->sectors;
		return bdev_put(arg, &sectors, sizeof(sectors));
	case BLKSSZGET:
	case BLKBSZGET:
	case BLKPBSZGET:
	case BLKIOMIN:
		value = SECTOR_SIZE;
		return bdev_put(arg, &value, sizeof(value));
	case BLKIOOPT:
	case BLKALIGNOFF:
		value = 0;
		return bdev_put(arg, &value, sizeof(value));
	case BLKROGET:
		value = (b->flags & IR0_BLOCK_FLAG_READONLY) != 0;
		return bdev_put(arg, &value, sizeof(value));
	case BLKFLSBUF:
		if (!capable(CAP_SYS_ADMIN))
			return -EACCES;
		return bdev_fsync(f);
	case HDIO_GETGEO:
		memset(&geo, 0, sizeof(geo));
		cylinders = b->sectors / (BDEV_HEADS * BDEV_SECTORS);
		geo.heads = BDEV_HEADS;
		geo.sectors = BDEV_SECTORS;
		geo.cylinders = cylinders > UINT16_MAX ? UINT16_MAX
						       : (uint16_t)cylinders;
		geo.start = (unsigned long)b->start;
		return bdev_put(arg, &geo, sizeof(geo));
	default:
		return -ENOTTY;
	}
}

const struct file_operations bdev_fops = {
	.type = FILE_DEVFS,
	.unlocked = true,
	.name = "block",
	.open = bdev_open,
	.read = file_pos_read,
	.write = file_pos_write,
	.pread = bdev_pread,
	.pwrite = bdev_pwrite,
	.ioctl = bdev_ioctl,
	.llseek = bdev_llseek,
	.fsync = bdev_fsync,
	.release = bdev_release,
};

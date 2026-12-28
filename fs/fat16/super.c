/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: super.c
 * Description: FAT16: mounting, the device and the tables.
 */

#include "fat16_internal.h"

int fat16_read_sectors(struct fat16_vol *v, uint32_t rel_lba, uint8_t count,
			      void *buf)
{
	if (!v || !buf || count == 0)
		return -EINVAL;
	if (bdev_read(v->dev, ((uint64_t)v->base_lba + rel_lba) * FAT16_SECTOR, buf,
		      (size_t)count * FAT16_SECTOR))
		return -EIO;
	return 0;
}

int fat16_write_sectors(struct fat16_vol *v, uint32_t rel_lba, uint8_t count,
			       const void *buf)
{
	if (!v || !buf || count == 0)
		return -EINVAL;
	if (bdev_write(v->dev, ((uint64_t)v->base_lba + rel_lba) * FAT16_SECTOR, buf,
		       (size_t)count * FAT16_SECTOR))
		return -EIO;
	return 0;
}

int fat16_read_sector(struct fat16_vol *v, uint32_t rel_lba, void *buf)
{
	return fat16_read_sectors(v, rel_lba, 1, buf);
}

int fat16_write_sector(struct fat16_vol *v, uint32_t rel_lba, const void *buf)
{
	return fat16_write_sectors(v, rel_lba, 1, buf);
}

int fat16_disk_probe_bpb(const uint8_t sector[512], uint16_t *bytes_per_sector_out)
{
	uint16_t bps;
	uint16_t fat_sectors;
	uint16_t root_cnt;
	uint32_t root_secs;
	uint32_t data_secs;
	uint32_t total_sec;

	if (!sector)
		return -EINVAL;

	if (sector[510] != 0x55 || sector[511] != 0xAA)
		return -EINVAL;

	bps = (uint16_t)sector[0x0B] | ((uint16_t)sector[0x0C] << 8);
	if (bps != 512)
		return -ENOTSUPP;

	if (memcmp(&sector[0x36], "FAT16   ", 8) != 0 &&
	    memcmp(&sector[0x36], "FAT     ", 8) != 0)
		return -ENOTSUPP;

	fat_sectors = (uint16_t)sector[0x16] | ((uint16_t)sector[0x17] << 8);
	if (fat_sectors == 0)
	{
		fat_sectors = (uint16_t)sector[0x24] | ((uint16_t)sector[0x25] << 8);
		if (fat_sectors == 0)
			return -EINVAL;
	}

	root_cnt = (uint16_t)sector[0x11] | ((uint16_t)sector[0x12] << 8);
	root_secs = ((uint32_t)root_cnt * 32U + (uint32_t)bps - 1U) / (uint32_t)bps;

	total_sec = (uint16_t)sector[0x13] | ((uint16_t)sector[0x14] << 8);
	if (total_sec == 0)
		total_sec = (uint32_t)sector[0x20] | ((uint32_t)sector[0x21] << 8) |
			    ((uint32_t)sector[0x22] << 16) | ((uint32_t)sector[0x23] << 24);

	data_secs = total_sec - (uint32_t)sector[0x0E] -
		    (uint32_t)sector[0x10] * (uint32_t)fat_sectors - root_secs;
	if (data_secs == 0)
		return -EINVAL;

	if (bytes_per_sector_out)
		*bytes_per_sector_out = bps;
	return 0;
}

int fat16_load_bpb(struct fat16_vol *v, const uint8_t *sector)
{
	uint16_t total16;
	uint32_t total32;
	uint32_t root_secs;

	if (fat16_disk_probe_bpb(sector, &v->bytes_per_sector) != 0)
		return -EINVAL;

	v->sectors_per_cluster = sector[0x0D];
	if (v->sectors_per_cluster == 0 ||
	    (v->sectors_per_cluster & (v->sectors_per_cluster - 1)) != 0)
		return -EINVAL;

	v->reserved_sectors = (uint16_t)sector[0x0E] | ((uint16_t)sector[0x0F] << 8);
	v->num_fats = sector[0x10];
	if (v->num_fats == 0)
		return -EINVAL;

	v->root_entry_count = (uint16_t)sector[0x11] | ((uint16_t)sector[0x12] << 8);
	v->fat_sectors = (uint16_t)sector[0x16] | ((uint16_t)sector[0x17] << 8);
	if (v->fat_sectors == 0)
		v->fat_sectors = (uint16_t)sector[0x24] | ((uint16_t)sector[0x25] << 8);

	total16 = (uint16_t)sector[0x13] | ((uint16_t)sector[0x14] << 8);
	total32 = (uint32_t)sector[0x20] | ((uint32_t)sector[0x21] << 8) |
		  ((uint32_t)sector[0x22] << 16) | ((uint32_t)sector[0x23] << 24);
	v->total_sectors = total16 ? total16 : total32;

	root_secs = ((uint32_t)v->root_entry_count * 32U + 511U) / 512U;
	v->root_dir_sectors = root_secs;
	v->first_data_sector = (uint32_t)v->reserved_sectors +
			       (uint32_t)v->num_fats * (uint32_t)v->fat_sectors +
			       root_secs;

	{
		uint32_t data_secs = v->total_sectors - v->first_data_sector;

		v->data_clusters = data_secs / (uint32_t)v->sectors_per_cluster;
	}
	return 0;
}

int fat16_find_fat16_partition(dev_t dev, uint32_t *lba_out)
{
	uint8_t mbr[512];
	int i;

	if (bdev_read(dev, 0, mbr, sizeof(mbr)))
		return -EIO;
	if (mbr[510] != 0x55 || mbr[511] != 0xAA)
		return -ENOENT;

	for (i = 0; i < 4; i++)
	{
		const uint8_t *ent = &mbr[0x1BE + i * 16];
		uint8_t sys = ent[4];
		uint32_t start = (uint32_t)ent[8] | ((uint32_t)ent[9] << 8) |
				 ((uint32_t)ent[10] << 16) | ((uint32_t)ent[11] << 24);

		if (sys == 0x04 || sys == 0x06 || sys == 0x0E)
		{
			*lba_out = start;
			return 0;
		}
	}
	return -ENOENT;
}

/*
 * Resolve relative path under mount. If want_parent, fill leaf + parent dir
 * without requiring the leaf to exist (for create/mkdir).
 */
/* A whole disk with no BPB: its first FAT partition. */
static int fat16_read_super(struct fat16_vol *v, const char *source)
{
	struct vfs_bdev bdev;
	uint8_t boot[512];
	int ret;

	if (!source)
		return -EINVAL;
	ret = lookup_bdev(source, &bdev);
	if (ret != 0)
		return ret;
	v->dev = bdev.dev;
	if (bdev_read(v->dev, 0, boot, sizeof(boot)))
		return -EIO;
	if (fat16_disk_probe_bpb(boot, NULL) != 0)
	{
		if (fat16_find_fat16_partition(v->dev, &v->base_lba) != 0)
			return -EINVAL;
		if (bdev_read(v->dev, (uint64_t)v->base_lba * FAT16_SECTOR, boot,
			      sizeof(boot)))
			return -EIO;
	}
	return fat16_load_bpb(v, boot);
}

int fat16_fill_super(struct super_block *sb, const struct fs_context *fc)
{
	struct fat16_vol *v = kcalloc(1, sizeof(*v));

	if (!v)
		return -ENOMEM;
	v->sb = sb;
	sb->s_fs_info = v;
	return fat16_read_super(v, fc->source);
}

void fat16_kill_sb(struct super_block *sb)
{
	kfree(sb->s_fs_info);
}

static const struct super_operations fat16_super_ops = {
	.open_inode = fat16_iopen,
	.evict_inode = fat16_ievict,
	.free_inode = fat16_irelease,
};

struct file_system_type fat16_fs_type = {
	.name = "fat16",
	.fs_flags = FS_REQUIRES_DEV,
	.s_op = &fat16_super_ops,
	.i_op = &fat16_inode_ops,
	.io_op = &fat16_io_ops,
	.fill_super = fat16_fill_super,
	.kill_sb = fat16_kill_sb,
};

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: super.c
 * Description: ext2 volumes: mount, superblock, disk access
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "ext2.h"

#include <ir0/blockdev.h>
#include <ir0/buffer.h>
#include <ir0/clock.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/klog.h>
#include <ir0/statfs.h>
#include <string.h>

/* The mounted volumes (fs-op lock). */

uint32_t ext2_now(void)
{
	return (uint32_t)clock_get_current_time();
}

/*
 * Whole sectors go straight to or from @buf; the bytes of one that is only
 * partly in the range go through @sector.
 */
static int ext2_dev_rw(struct ext2_vol *v, uint64_t pos, uint8_t *buf,
		       size_t len, int write)
{
	uint8_t sector[EXT2_SECTOR_SIZE];

	if (pos + len > (uint64_t)v->super.s_blocks_count * v->block_size)
		return -EIO;
	while (len > 0)
	{
		uint64_t lba = pos / EXT2_SECTOR_SIZE;
		size_t off = pos % EXT2_SECTOR_SIZE;
		size_t chunk;
		int ret;

		if (off == 0 && len >= EXT2_SECTOR_SIZE)
		{
			uint32_t count = (uint32_t)(len / EXT2_SECTOR_SIZE);

			chunk = (size_t)count * EXT2_SECTOR_SIZE;
			ret = write ? bdev_write(v->dev, lba, count, buf) :
				      bdev_read(v->dev, lba, count, buf);
		}
		else
		{
			chunk = EXT2_SECTOR_SIZE - off;
			if (chunk > len)
				chunk = len;
			ret = bdev_read(v->dev, lba, 1, sector);
			if (ret == 0 && write)
			{
				memcpy(sector + off, buf, chunk);
				ret = bdev_write(v->dev, lba, 1, sector);
			}
			else if (ret == 0)
			{
				memcpy(buf, sector + off, chunk);
			}
		}
		if (ret != 0)
			return -EIO;
		pos += chunk;
		buf += chunk;
		len -= chunk;
	}
	return 0;
}

int ext2_dev_read(struct ext2_vol *v, uint64_t pos, void *buf, size_t len)
{
	return ext2_dev_rw(v, pos, buf, len, 0);
}

int ext2_dev_write(struct ext2_vol *v, uint64_t pos, const void *buf,
		   size_t len)
{
	return ext2_dev_rw(v, pos, (uint8_t *)(uintptr_t)buf, len, 1);
}

int ext2_zero_block(struct ext2_vol *v, uint32_t block)
{
	static const uint8_t zero[EXT2_SECTOR_SIZE];
	uint64_t pos = ext2_block_pos(v, block);
	uint32_t off;

	for (off = 0; off < v->block_size; off += sizeof(zero))
	{
		int ret = ext2_dev_write(v, pos + off, zero, sizeof(zero));

		if (ret != 0)
			return ret;
	}
	return 0;
}

int ext2_write_super(struct ext2_vol *v, uint32_t group)
{
	uint64_t table = ext2_block_pos(v, v->super.s_first_data_block + 1);
	int ret;

	/* Until umount the medium says that it is in use: fsck looks at it. */
	if (!v->dirtied)
	{
		v->dirtied = 1;
		v->super.s_state &= (uint16_t)~EXT2_VALID_FS;
		v->super.s_mtime = ext2_now();
		v->super.s_mnt_count++;
	}
	v->super.s_wtime = ext2_now();
	ret = ext2_dev_write(v, EXT2_SUPER_OFFSET, &v->super, sizeof(v->super));
	if (ret == 0)
		ret = ext2_dev_write(v, table + group * sizeof(*v->group),
				     &v->group[group], sizeof(*v->group));
	return ret;
}

/* Whether @group has a copy of the superblock and the descriptors. */
static int ext2_group_has_super(const struct ext2_vol *v, uint32_t group)
{
	uint32_t base;

	if (group <= 1 || !(v->super.s_feature_ro_compat &
			    EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER))
		return 1;
	for (base = 3; base <= 7; base += 2)
	{
		uint32_t n = base;

		while (n < group)
			n *= base;
		if (n == group)
			return 1;
	}
	return 0;
}

/* What ext2 can have and this driver can keep right. */
static int ext2_check_super(const struct ext2_super *s)
{
	if (s->s_magic != EXT2_SUPER_MAGIC)
		return -EINVAL;
	if (s->s_log_block_size > 2 || s->s_blocks_per_group == 0 ||
	    s->s_inodes_per_group == 0 ||
	    s->s_blocks_per_group > (1024U << s->s_log_block_size) * 8 ||
	    s->s_inodes_per_group > (1024U << s->s_log_block_size) * 8 ||
	    s->s_blocks_count <= s->s_first_data_block)
		return -EINVAL;
	if (s->s_rev_level == 0)
		return 0;
	if ((s->s_feature_incompat & ~EXT2_FEATURE_INCOMPAT_FILETYPE) != 0 ||
	    (s->s_feature_ro_compat & ~(EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER |
					EXT2_FEATURE_RO_COMPAT_LARGE_FILE)) != 0)
		return -EINVAL;
	if (s->s_inode_size < EXT2_GOOD_OLD_INODE_SIZE ||
	    s->s_inode_size > (1024U << s->s_log_block_size) ||
	    (s->s_inode_size & (s->s_inode_size - 1)) != 0)
		return -EINVAL;
	return 0;
}

/* Fill @v from the medium; what it allocates is freed by ext2_vol_free(). */
static int ext2_read_super(struct ext2_vol *v)
{
	uint8_t raw[2 * EXT2_SECTOR_SIZE];
	uint32_t group;
	uint32_t table;
	size_t size;
	int ret;

	if (bdev_read(v->dev, EXT2_SUPER_OFFSET / EXT2_SECTOR_SIZE, 2, raw) != 0)
		return -EIO;
	memcpy(&v->super, raw, sizeof(v->super));
	ret = ext2_check_super(&v->super);
	if (ret != 0)
		return ret;
	if (v->super.s_rev_level == 0)
	{
		v->super.s_first_ino = EXT2_GOOD_OLD_FIRST_INO;
		v->super.s_inode_size = EXT2_GOOD_OLD_INODE_SIZE;
		v->super.s_feature_incompat = 0;
		v->super.s_feature_ro_compat = 0;
	}
	v->clean_state = v->super.s_state;
	v->block_size = 1024U << v->super.s_log_block_size;
	v->ptrs = v->block_size / sizeof(uint32_t);
	v->inode_size = v->super.s_inode_size;
	v->groups = (v->super.s_blocks_count - v->super.s_first_data_block +
		     v->super.s_blocks_per_group - 1) /
		    v->super.s_blocks_per_group;
	if (v->super.s_inodes_count > (uint64_t)v->groups *
				      v->super.s_inodes_per_group)
		return -EINVAL;
	size = v->groups * sizeof(*v->group);
	v->group = kmalloc(size);
	if (!v->group)
		return -ENOMEM;
	ret = ext2_dev_read(v, ext2_block_pos(v, v->super.s_first_data_block + 1),
			    v->group, size);
	if (ret != 0)
		return ret;

	table = (v->super.s_inodes_per_group * v->inode_size + v->block_size - 1) /
		v->block_size;
	v->overhead = v->super.s_first_data_block;
	for (group = 0; group < v->groups; group++)
	{
		const struct ext2_group *g = &v->group[group];

		if (g->bg_block_bitmap >= v->super.s_blocks_count ||
		    g->bg_inode_bitmap >= v->super.s_blocks_count ||
		    g->bg_inode_table >= v->super.s_blocks_count)
			return -EINVAL;
		v->overhead += 2 + table;
		if (ext2_group_has_super(v, group))
			v->overhead += 1 + (uint32_t)((size + v->block_size - 1) /
						      v->block_size);
	}
	return 0;
}

static void ext2_vol_free(struct ext2_vol *v)
{
	ext2_dir_cache_free(v);
	kfree(v->group);
	kfree(v);
}

static int ext2_fill_super(struct super_block *sb, const struct fs_context *fc)
{
	struct ext2_vol *v;
	int ret;

	if (!fc->source || strncmp(fc->source, "/dev/", 5) != 0)
		return -EINVAL;
	v = kcalloc(1, sizeof(*v));
	if (!v)
		return -ENOMEM;
	v->dev = ir0_block_lookup_by_name(fc->source + 5);
	ret = ir0_block_is_present(v->dev) ? ext2_read_super(v) : -ENXIO;
	if (ret != 0)
	{
		ext2_vol_free(v);
		return ret;
	}
	v->sb = sb;
	sb->s_fs_info = v;
	sb->s_root_ino = EXT2_ROOT_INO;
	klog_smoke("EXT2_MOUNT_OK");
	return 0;
}

static void ext2_kill_sb(struct super_block *sb)
{
	struct ext2_vol *v = sb->s_fs_info;

	if (!v)
		return;
	if (v->dirtied)
	{
		v->super.s_state = v->clean_state;
		(void)ext2_write_super(v, 0);
	}
	ext2_vol_free(v);
}

/* Linux ext2_remount(): read-only, the disk says it was left clean. */
static int ext2_remount(struct super_block *sb, int rdonly)
{
	struct ext2_vol *v = sb->s_fs_info;
	int ret;

	if (!rdonly || !v->dirtied)
		return 0;
	v->super.s_state = v->clean_state;
	ret = ext2_write_super(v, 0);
	/* The next write says again that the disk is in use. */
	if (ret == 0)
		v->dirtied = 0;
	return ret;
}

static int ext2_statfs(struct super_block *sb, struct ir0_statfs *buf)
{
	const struct ext2_vol *v = sb->s_fs_info;

	buf->f_type = EXT2_SUPER_MAGIC;
	buf->f_bsize = v->block_size;
	buf->f_frsize = v->block_size;
	buf->f_blocks = v->super.s_blocks_count - v->overhead;
	buf->f_bfree = v->super.s_free_blocks_count;
	if (buf->f_bfree > v->super.s_r_blocks_count)
		buf->f_bavail = buf->f_bfree - v->super.s_r_blocks_count;
	buf->f_files = v->super.s_inodes_count;
	buf->f_ffree = v->super.s_free_inodes_count;
	buf->f_namelen = EXT2_NAME_MAX;
	return 0;
}

static const struct super_operations ext2_super_ops = {
	.evict_inode = ext2_ievict,
	.statfs = ext2_statfs,
	.remount = ext2_remount,
};

struct file_system_type ext2_fs_type = {
	.name = "ext2",
	.fs_flags = FS_REQUIRES_DEV,
	.s_op = &ext2_super_ops,
	.i_op = &ext2_inode_ops,
	.io_op = &ext2_io_ops,
	.fill_super = ext2_fill_super,
	.kill_sb = ext2_kill_sb,
};

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: super.c
 * Description: MINIX v1: mounting, the device and the tables.
 */

#include "minix_fs_internal.h"
#include <ir0/buffer.h>
#include <ir0/cmdline.h>

minix_fs_info_t minix_fs;
static dev_t minix_root_dev;
static int minix_blockdev_classified;

/* The mount of the one MINIX instance (fill_super). */
struct super_block *minix_sb;

uint32_t minix_now_seconds(void)
{
	return (uint32_t)clock_get_current_time();
}

static dev_t minix_root_dev_id(void)
{
	if (minix_root_dev == 0)
		minix_root_dev = early_lookup_bdev(ir0_cmdline_root_device());
	return minix_root_dev;
}

dev_t minix_backing_dev(void)
{
	return minix_root_dev_id();
}

static void minix_emit_blockdev_classify(void)
{
	if (minix_blockdev_classified)
		return;
	minix_blockdev_classified = 1;
	klog_info("MINIX", "CLASSIFY MINIX_USES_BLOCKDEV_FACADE");
}

bool minix_root_block_present(void)
{
	dev_t dev = minix_root_dev_id();

	return dev != 0 && ir0_block_is_present(dev);
}

int minix_read_block(uint32_t block_num, void *buffer)
{
	dev_t dev;
	int ret;

	minix_emit_blockdev_classify();
	dev = minix_root_dev_id();
	if (dev == 0)
		return -ENODEV;

	ret = bdev_read(dev, (uint64_t)block_num * MINIX_BLOCK_SIZE, buffer,
			MINIX_BLOCK_SIZE);
	if (ret != 0)
		return -EIO;

	return 0;
}

int minix_write_block(uint32_t block_num, const void *buffer)
{
	dev_t dev;
	int ret;

	minix_emit_blockdev_classify();
	dev = minix_root_dev_id();
	if (dev == 0)
		return -ENODEV;

	ret = bdev_write(dev, (uint64_t)block_num * MINIX_BLOCK_SIZE, buffer,
			 MINIX_BLOCK_SIZE);
	if (ret != 0)
		return -EIO;

	return 0;
}

static bool minix_fs_is_working(void)
{
    return minix_fs.initialized;
}

/*
 * A disk that is not MINIX, or is damaged, does not mount and stays as it is:
 * only mkfs writes a filesystem.
 */
static int minix_fs_init(void)
{
  /* Read superblock from disk (block-sized buffer to avoid overflow) */
  uint8_t block_buffer[MINIX_BLOCK_SIZE];
  if (minix_read_block(1, block_buffer) != 0)
  {
    return -EIO;
  }
  memcpy(&minix_fs.superblock, block_buffer, sizeof(minix_superblock_t));
  klog_info_fmt("MINIX", "superblock read OK magic=0x%x", minix_fs.superblock.s_magic);

  /* Check magic number */
  if (minix_fs.superblock.s_magic != MINIX_SUPER_MAGIC)
  {
    return -EINVAL;
  }

  /*
   * Reject absurd geometry before kmalloc(zmap). A corrupt s_zmap_blocks
   * (historically written by minix_fs_free_inode into the superblock) used
   * to panic with "kmalloc: size too large".
   */
  if (minix_fs.superblock.s_imap_blocks == 0 ||
      minix_fs.superblock.s_zmap_blocks == 0 ||
      minix_fs.superblock.s_zmap_blocks > 256 ||
      minix_fs.superblock.s_imap_blocks > 16)
  {
    klog_warn_fmt("MINIX", "corrupt geometry imap=%u zmap=%u",
                  minix_fs.superblock.s_imap_blocks,
                  minix_fs.superblock.s_zmap_blocks);
    return -EINVAL;
  }

  // Read bitmaps
  // Block 2 is always the first inode bitmap block
  uint32_t imap_block = 2;
  uint32_t zmap_block = 2 + minix_fs.superblock.s_imap_blocks;
  size_t zmap_bytes;
  uint16_t zb;

  if (!minix_fs.inode_bitmap)
  {
    minix_fs.inode_bitmap = kmalloc(MINIX_BLOCK_SIZE);
    if (!minix_fs.inode_bitmap)
      return -ENOMEM;
  }

  zmap_bytes = minix_zmap_bytes();
  if (minix_fs.zone_bitmap)
  {
    kfree(minix_fs.zone_bitmap);
    minix_fs.zone_bitmap = NULL;
  }
  minix_fs.zone_bitmap = kmalloc(zmap_bytes);
  if (!minix_fs.zone_bitmap)
    return -ENOMEM;

  if (minix_read_block(imap_block, minix_fs.inode_bitmap) != 0)
  {
    return -EIO;
  }

  for (zb = 0; zb < minix_fs.superblock.s_zmap_blocks; zb++)
  {
    if (minix_read_block(zmap_block + zb,
                         minix_fs.zone_bitmap +
                             (size_t)zb * MINIX_BLOCK_SIZE) != 0)
    {
      return -EIO;
    }
  }
  minix_zmap_dirty = 0;
  minix_zmap_search_start = minix_fs.superblock.s_firstdatazone;

  // Double check root inode - if it's all zeros, the disk is corrupt or uninitialized
  minix_inode_t root_inode_check;
  minix_fs.initialized = true; // Temporary set to allow read_inode to work
  if (minix_read_inode(MINIX_ROOT_INODE, &root_inode_check) != 0 || root_inode_check.i_mode == 0)
  {
    klog_warn_fmt("MINIX", "root inode corrupt (mode=0x%x)", root_inode_check.i_mode);
    minix_fs.initialized = false;
    return -EINVAL;
  }

  if (minix_fs_ensure_root_inode() != 0)
  {
    minix_fs.initialized = false;
    return -EINVAL;
  }

  if (minix_read_inode(MINIX_ROOT_INODE, &root_inode_check) != 0)
  {
    minix_fs.initialized = false;
    return -EINVAL;
  }

  klog_info_fmt("MINIX", "root inode OK mode=0x%x (dir=%d)", root_inode_check.i_mode,
                ((root_inode_check.i_mode & MINIX_IFMT) == MINIX_IFDIR) ? 1 : 0);

  /* Valid filesystem found */
  minix_fs.initialized = true;
  return 0;
}

/* The driver reads the disk of the root, and has room for one mount. */
static int minix_fill_super(struct super_block *sb, const struct fs_context *fc)
{
	struct vfs_bdev bdev;
	int ret;

	if (minix_sb)
		return -EBUSY;
	if (fc->source && lookup_bdev(fc->source, &bdev) == 0 &&
	    bdev.dev != minix_root_dev_id())
		return -ENOTSUPP;
	ret = minix_fs_is_working() ? 0 : minix_fs_init();
	if (ret != 0)
	{
		klog_error("MINIX", "mount: minix_fs_init failed");
		return ret;
	}
	minix_sb = sb;
	sb->s_bdev = minix_root_dev_id();
	sb->s_root_ino = MINIX_ROOT_INODE;
	return 0;
}

static void minix_kill_sb(struct super_block *sb)
{
	if (minix_sb == sb)
		minix_sb = NULL;
}

int minix_fs_statfs(struct super_block *sb, struct ir0_statfs *buf)
{
	uint32_t first;
	uint32_t limit;
	uint32_t z;
	uint32_t free_z = 0;
	uint32_t free_i = 0;
	uint32_t i;

	(void)sb;

	if (!buf)
		return -EINVAL;
	if (!minix_fs.initialized || !minix_fs.zone_bitmap)
		return -ENODEV;

	memset(buf, 0, sizeof(*buf));
	first = minix_fs.superblock.s_firstdatazone;
	limit = minix_fs.superblock.s_nzones;
	if (limit > MINIX_MAX_ZONES)
		limit = MINIX_MAX_ZONES;
	if (first >= limit)
		return -EINVAL;

	for (z = first; z < limit; z++)
	{
		if (minix_is_zone_free(z))
			free_z++;
	}

	/* Inode bitmap polarity is opposite of zones: bit 1 = used. */
	for (i = 1; i <= minix_fs.superblock.s_ninodes && i < MINIX_MAX_INODES; i++)
	{
		uint32_t byte = i / 8;
		uint32_t bit = i % 8;

		if ((minix_fs.inode_bitmap[byte] & (1U << bit)) == 0)
			free_i++;
	}

	buf->f_type = IR0_MINIX_SUPER_MAGIC;
	buf->f_bsize = MINIX_BLOCK_SIZE;
	buf->f_frsize = MINIX_BLOCK_SIZE;
	buf->f_blocks = (unsigned long)(limit - first);
	buf->f_bfree = (unsigned long)free_z;
	buf->f_bavail = (unsigned long)free_z;
	buf->f_files = (unsigned long)minix_fs.superblock.s_ninodes;
	buf->f_ffree = (unsigned long)free_i;
	buf->f_namelen = MINIX_NAME_LEN;
	buf->f_flags = 0;
	return 0;
}

static const struct super_operations minix_super_ops = {
	.evict_inode = minix_ievict,
	.statfs = minix_fs_statfs,
};

struct file_system_type minix_fs_type = {
	.name = "minix",
	.fs_flags = FS_REQUIRES_DEV,
	.s_op = &minix_super_ops,
	.i_op = &minix_inode_ops,
	.io_op = &minix_io_ops,
	.fill_super = minix_fill_super,
	.kill_sb = minix_kill_sb,
	.next = NULL,
};

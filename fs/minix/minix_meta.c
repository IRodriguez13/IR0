/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fs/minix/minix_meta.c
 * Description: MINIX metadata operations: stat/statfs/setattr.
 */

#include "minix_fs_internal.h"

int minix_fs_statfs(const char *path, struct ir0_statfs *buf)
{
	uint32_t first;
	uint32_t limit;
	uint32_t z;
	uint32_t free_z = 0;
	uint32_t free_i = 0;
	uint32_t i;

	(void)path;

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

/* Fill @buf for inode @inode_num, whose on-disk copy is @inode. */
static int minix_fill_stat(uint16_t inode_num, const minix_inode_t *inode,
                           stat_t *buf)
{
  /* A zero mode is a free (stale) slot, not a file. */
  if ((inode->i_mode & MINIX_IFMT) == 0)
    return -ENOENT;

  memset(buf, 0, sizeof(*buf));
  buf->st_ino = inode_num;
  buf->st_nlink = inode->i_nlinks;
  buf->st_uid = inode->i_uid;
  buf->st_gid = inode->i_gid;
  buf->st_size = inode->i_size;
  buf->st_blksize = MINIX_BLOCK_SIZE;
  buf->st_blocks = (blkcnt_t)(((uint64_t)inode->i_size + 511ULL) / 512ULL);
  buf->st_atime = inode->i_time;
  buf->st_mtime = inode->i_time;
  buf->st_ctime = inode->i_time;
  buf->st_mode = inode->i_mode;
  if (S_ISCHR(inode->i_mode) || S_ISBLK(inode->i_mode))
    buf->st_rdev = inode->i_zone[0];
  return 0;
}

/* vfs_inode_ops.stat: a file by number, named or not. */
int minix_stat_ino(ino_t ino, stat_t *buf)
{
  minix_inode_t inode;

  if (!minix_fs.initialized)
    return -ENODEV;
  if (!buf || ino == 0 || ino > UINT16_MAX)
    return -EINVAL;
  if (minix_read_inode((uint32_t)ino, &inode) != 0)
    return -EIO;
  return minix_fill_stat((uint16_t)ino, &inode, buf);
}

int minix_fs_stat(const char *pathname, stat_t *buf)
{
  minix_inode_t inode;
  uint16_t inode_num;
  int rc;

  if (!minix_fs.initialized || !pathname || !buf)
  {
    klog_debug_fmt("MINIX", "stat('%s') rejected: init=%d", pathname ? pathname : "(null)",
                   minix_fs.initialized);
    if (!minix_fs.initialized)
      return -ENODEV;
    return -EINVAL;
  }

  memset(buf, 0, sizeof(*buf));
  rc = minix_lookup(pathname, &inode, &inode_num);
  if (rc != 0)
  {
    klog_debug_fmt("MINIX", "stat('%s') inode not found", pathname);
    return rc;
  }

  rc = minix_fill_stat(inode_num, &inode, buf);
  if (rc != 0)
  {
    klog_debug_fmt("MINIX", "stat('%s') invalid mode 0x%x (stale)", pathname,
                   inode.i_mode);
    return rc;
  }

  if (strcmp(pathname, "/") == 0 && klog_trace_enabled(KLOG_TRACE_VFS_STAT))
    klog_trace_fmt("MINIX", "stat('%s') OK ino=%u mode=0x%x", pathname, inode_num, buf->st_mode);
  return 0;
}

/*
 * vfs_inode_ops.setattr. A MINIX v1 inode keeps a single timestamp: the
 * modification time wins, and stat() reports it for all three.
 */
int minix_isetattr(struct inode *vfs_inode, const struct iattr *ia)
{
	minix_inode_t inode;

	if (vfs_inode->i_ino == 0 || vfs_inode->i_ino > UINT16_MAX)
		return -EINVAL;
	if (minix_read_inode((uint32_t)vfs_inode->i_ino, &inode) != 0)
		return -EIO;
	if (ia->ia_valid & ATTR_UID)
		inode.i_uid = (uint16_t)ia->ia_uid;
	if (ia->ia_valid & ATTR_GID)
		inode.i_gid = (uint8_t)ia->ia_gid;
	if (ia->ia_valid & ATTR_MODE)
		inode.i_mode = (uint16_t)((inode.i_mode & (uint16_t)~07777) |
					  ((uint16_t)ia->ia_mode & 07777));
	if (ia->ia_valid & ATTR_MTIME)
		inode.i_time = (uint32_t)ia->ia_mtime.tv_sec;
	return minix_fs_write_inode((uint16_t)vfs_inode->i_ino, &inode);
}

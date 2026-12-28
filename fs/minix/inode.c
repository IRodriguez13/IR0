/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: inode.c
 * Description: MINIX v1: inodes and their attributes.
 */

#include "minix_fs_internal.h"

/* Free inode @inode_num (on-disk copy @inode) and every zone it owns. */
int minix_inode_release(uint16_t inode_num, minix_inode_t *inode)
{
  minix_inode_truncate_zones(inode, inode_num, inode->i_size, 0);
  inode->i_size = 0;
  if (minix_fs_write_inode(inode_num, inode) != 0)
    return -EIO;
  if (minix_fs_free_inode(inode_num) != 0)
  {
    klog_error("MINIX", "Could not free inode");
    return -EIO;
  }
  return 0;
}

/* super_operations.evict_inode: the last reference to an unlinked file went. */
void minix_evict_ino(ino_t ino)
{
  minix_inode_t inode;

  if (!minix_fs.initialized || ino == 0 || ino > UINT16_MAX)
    return;
  if (minix_read_inode((uint32_t)ino, &inode) != 0 || inode.i_nlinks != 0)
    return;
  (void)minix_inode_release((uint16_t)ino, &inode);
}

/*
 * minix_fs_ensure_root_inode - Repair root when superblock is valid but the
 * on-disk root inode lost its directory type bits (seen on some disk.img builds
 * as mode=0xa35 with IFMT=0). Without IFDIR, vfs_mkdir on "/" fails ENOTDIR.
 */
int minix_fs_ensure_root_inode(void)
{
  minix_inode_t root;
  mode_t perms;

  if (minix_read_inode(MINIX_ROOT_INODE, &root) != 0)
    return -1;

  if ((root.i_mode & MINIX_IFMT) == MINIX_IFDIR)
    return 0;

  klog_warn_fmt("MINIX", "root inode mode=0x%x missing IFDIR, repairing",
                root.i_mode);

  perms = (mode_t)(root.i_mode & 0777);
  if (perms == 0)
    perms = (mode_t)(MINIX_IRWXU | MINIX_IRGRP | MINIX_IXGRP |
                     MINIX_IROTH | MINIX_IXOTH);

  root.i_mode = (uint16_t)(MINIX_IFDIR | perms);

  if (root.i_zone[0] == 0)
    root.i_zone[0] = minix_fs.superblock.s_firstdatazone;
  if (root.i_nlinks < 2)
    root.i_nlinks = 2;
  if (root.i_size == 0)
    root.i_size = (uint32_t)(2 * sizeof(minix_dir_entry_t));

  if (minix_fs_write_inode(MINIX_ROOT_INODE, &root) != 0)
    return -1;

  if (root.i_zone[0] != 0)
  {
    uint8_t dir_block[MINIX_BLOCK_SIZE];

    if (minix_read_block(root.i_zone[0], dir_block) == 0)
    {
      minix_dir_entry_t *entries = (minix_dir_entry_t *)dir_block;

      if (entries[0].inode == 0)
      {
        entries[0].inode = MINIX_ROOT_INODE;
        strncpy(entries[0].name, ".", MINIX_NAME_LEN);
        entries[1].inode = MINIX_ROOT_INODE;
        strncpy(entries[1].name, "..", MINIX_NAME_LEN);
        if (minix_write_block(root.i_zone[0], dir_block) != 0)
          return -1;
      }
    }
  }

  return 0;
}

int minix_istat(struct inode *inode, stat_t *buf)
{
	return minix_stat_ino(inode->i_ino, buf);
}

void minix_ievict(struct inode *inode)
{
	minix_evict_ino(inode->i_ino);
}

int minix_read_inode(uint32_t inode_num, minix_inode_t *inode)
{

  if (inode_num == 0 || inode_num >= MINIX_MAX_INODES || !inode)
  {
    klog_error_fmt("MINIX", "read_inode: invalid inode %u", (unsigned)inode_num);
    return -1;
  }

  // Check if filesystem is initialized
  if (!minix_fs.initialized)
  {
    klog_error("MINIX", "read_inode: filesystem not initialized");
    return -1;
  }

  // Validate superblock values before using them
  if (minix_fs.superblock.s_magic != MINIX_SUPER_MAGIC)
  {
    klog_debug_fmt("MINIX", "read_inode: invalid magic=0x%x", minix_fs.superblock.s_magic);
    return -1;
  }
  if (minix_fs.superblock.s_imap_blocks == 0 || minix_fs.superblock.s_zmap_blocks == 0)
  {
    klog_debug_fmt("MINIX", "read_inode: invalid bitmaps imap=%u zmap=%u",
                   minix_fs.superblock.s_imap_blocks, minix_fs.superblock.s_zmap_blocks);
    return -1;
  }

  uint32_t inode_table_start =
      2 + minix_fs.superblock.s_imap_blocks + minix_fs.superblock.s_zmap_blocks;
  uint32_t inode_block =
      inode_table_start +
      ((inode_num - 1) * sizeof(minix_inode_t)) / MINIX_BLOCK_SIZE;
  uint32_t inode_offset =
      ((inode_num - 1) * sizeof(minix_inode_t)) % MINIX_BLOCK_SIZE;

  uint8_t block_buffer[MINIX_BLOCK_SIZE];
  int result = minix_read_block(inode_block, block_buffer);
  if (result != 0)
  {
    klog_debug_fmt("MINIX", "read_inode: read_block failed ino=%u", inode_num);
    return -1;
  }

  memcpy(inode, block_buffer + inode_offset, sizeof(minix_inode_t));
  return 0;
}

int minix_fs_write_inode(uint16_t inode_num, const minix_inode_t *inode)
{
  if (!inode || inode_num == 0)
  {
    return -EINVAL;
  }

  // Calcular la posición del inode en el disco (DEBE SER IGUAL A minix_read_inode)
  // Block layout: 0=boot, 1=super, 2=imap, 3=zmap, 4=inodes, 5+=data
  uint32_t inode_table_start =
      2 + minix_fs.superblock.s_imap_blocks + minix_fs.superblock.s_zmap_blocks;
  uint32_t inode_block =
      inode_table_start +
      ((inode_num - 1) * sizeof(minix_inode_t)) / MINIX_BLOCK_SIZE;
  uint32_t inode_offset =
      ((inode_num - 1) * sizeof(minix_inode_t)) % MINIX_BLOCK_SIZE;

  // Leer el bloque que contiene el inode
  uint8_t block_buffer[MINIX_BLOCK_SIZE];
  if (minix_read_block(inode_block, block_buffer) != 0)
  {
    return -EIO;
  }

  // Copiar el inode al buffer
  memcpy(block_buffer + inode_offset, inode, sizeof(minix_inode_t));

  // Escribir el bloque actualizado
  if (minix_write_block(inode_block, block_buffer) != 0)
  {
    return -EIO;
  }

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

/* inode_operations.stat: a file by number, named or not. */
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

/*
 * inode_operations.setattr. A MINIX v1 inode keeps a single timestamp: the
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

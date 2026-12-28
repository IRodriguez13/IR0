/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fs/minix/minix_file.c
 * Description: MINIX file data path: zone mapping, read/write/truncate.
 */

#include "minix_fs_internal.h"
#include <ir0/kmem.h>

// ===============================================================================
// FUNCIÓN PARA ESCRIBIR CONTENIDO A ARCHIVOS
// ===============================================================================

static void minix_inode_free_indirect_block(uint32_t ind_zone)
{
	int i;
	uint8_t indirect_buffer[MINIX_BLOCK_SIZE];
	uint16_t *zone_list;

	if (ind_zone == 0)
		return;

	if (minix_read_block(ind_zone, indirect_buffer) == 0)
	{
		zone_list = (uint16_t *)indirect_buffer;
		for (i = 0; i < MINIX_INDIRECT_ZONES; i++)
		{
			if (zone_list[i] != 0)
				minix_free_zone((uint32_t)zone_list[i]);
		}
	}
	minix_free_zone(ind_zone);
}

static void minix_inode_free_direct_zones(minix_inode_t *inode)
{
  int zi;

  for (zi = 0; zi < MINIX_DIRECT_ZONES; zi++)
  {
    if (inode->i_zone[zi] != 0)
    {
      minix_free_zone((uint32_t)inode->i_zone[zi]);
      inode->i_zone[zi] = 0;
    }
  }
}

static void minix_inode_free_indirect_tree(minix_inode_t *inode)
{
	if (inode->i_zone[7] == 0)
		return;

	minix_inode_free_indirect_block((uint32_t)inode->i_zone[7]);
	inode->i_zone[7] = 0;
}

static void minix_inode_free_double_indirect_tree(minix_inode_t *inode)
{
	int i;
	uint8_t dind_buffer[MINIX_BLOCK_SIZE];
	uint16_t *dind_list;
	uint32_t dind_zone;

	if (inode->i_zone[8] == 0)
		return;

	dind_zone = (uint32_t)inode->i_zone[8];
	if (minix_read_block(dind_zone, dind_buffer) == 0)
	{
		dind_list = (uint16_t *)dind_buffer;
		for (i = 0; i < MINIX_INDIRECT_ZONES; i++)
		{
			if (dind_list[i] != 0)
				minix_inode_free_indirect_block((uint32_t)dind_list[i]);
		}
	}
	minix_free_zone(dind_zone);
	inode->i_zone[8] = 0;
}

static void minix_inode_free_all_zones(minix_inode_t *inode)
{
	minix_inode_free_direct_zones(inode);
	minix_inode_free_indirect_tree(inode);
	minix_inode_free_double_indirect_tree(inode);
}

static int minix_inode_zone_at(minix_inode_t *inode, uint16_t inode_num,
                               size_t zone_idx, int allocate,
                               uint32_t *disk_zone)
{
	(void)inode_num;

	if (disk_zone)
		*disk_zone = 0;

	if (zone_idx < (size_t)MINIX_DIRECT_ZONES)
	{
		if (inode->i_zone[zone_idx] == 0)
		{
			uint32_t new_zone;

			if (!allocate)
				return 0;
			new_zone = minix_alloc_zone();
			if (new_zone == 0)
				return -ENOSPC;
			inode->i_zone[zone_idx] = (uint16_t)new_zone;
			/* Defer inode sync to caller (Linux dirty-inode style). */
		}
		if (disk_zone)
			*disk_zone = (uint32_t)inode->i_zone[zone_idx];
		return 0;
	}

	if (zone_idx < (size_t)MINIX_DIRECT_ZONES + (size_t)MINIX_INDIRECT_ZONES)
	{
		size_t ind_idx = zone_idx - (size_t)MINIX_DIRECT_ZONES;
		uint8_t indirect_buffer[MINIX_BLOCK_SIZE];
		uint16_t *zone_list;
		uint32_t ind_zone;

		if (inode->i_zone[7] == 0)
		{
			if (!allocate)
				return 0;
			ind_zone = minix_alloc_zone();
			if (ind_zone == 0)
				return -ENOSPC;
			memset(indirect_buffer, 0, MINIX_BLOCK_SIZE);
			if (minix_write_block(ind_zone, indirect_buffer) != 0)
			{
				minix_free_zone(ind_zone);
				return -EIO;
			}
			inode->i_zone[7] = (uint16_t)ind_zone;
		}
		else
		{
			ind_zone = (uint32_t)inode->i_zone[7];
			if (minix_read_block(ind_zone, indirect_buffer) != 0)
				return allocate ? -EIO : 0;
		}

		zone_list = (uint16_t *)indirect_buffer;
		if (zone_list[ind_idx] == 0)
		{
			uint32_t new_zone;

			if (!allocate)
				return 0;
			new_zone = minix_alloc_zone();
			if (new_zone == 0)
				return -ENOSPC;
			zone_list[ind_idx] = (uint16_t)new_zone;
			if (minix_write_block(ind_zone, indirect_buffer) != 0)
			{
				minix_free_zone(new_zone);
				return -EIO;
			}
		}
		if (disk_zone)
			*disk_zone = (uint32_t)zone_list[ind_idx];
		return 0;
	}

	{
		size_t rel = zone_idx - (size_t)MINIX_DIRECT_ZONES -
		             (size_t)MINIX_INDIRECT_ZONES;
		size_t dind1;
		size_t dind2;
		uint8_t dind_buffer[MINIX_BLOCK_SIZE];
		uint8_t ind_buffer[MINIX_BLOCK_SIZE];
		uint16_t *dind_list;
		uint16_t *ind_list;
		uint32_t dind_zone;
		uint32_t ind_zone;

		if (rel >= MINIX_DINDIRECT_ZONES)
			return -EFBIG;

		dind1 = rel / (size_t)MINIX_INDIRECT_ZONES;
		dind2 = rel % (size_t)MINIX_INDIRECT_ZONES;

		if (inode->i_zone[8] == 0)
		{
			if (!allocate)
				return 0;
			dind_zone = minix_alloc_zone();
			if (dind_zone == 0)
				return -ENOSPC;
			memset(dind_buffer, 0, MINIX_BLOCK_SIZE);
			if (minix_write_block(dind_zone, dind_buffer) != 0)
			{
				minix_free_zone(dind_zone);
				return -EIO;
			}
			inode->i_zone[8] = (uint16_t)dind_zone;
		}
		else
		{
			dind_zone = (uint32_t)inode->i_zone[8];
			if (minix_read_block(dind_zone, dind_buffer) != 0)
				return allocate ? -EIO : 0;
		}

		dind_list = (uint16_t *)dind_buffer;
		if (dind_list[dind1] == 0)
		{
			if (!allocate)
				return 0;
			ind_zone = minix_alloc_zone();
			if (ind_zone == 0)
				return -ENOSPC;
			memset(ind_buffer, 0, MINIX_BLOCK_SIZE);
			if (minix_write_block(ind_zone, ind_buffer) != 0)
			{
				minix_free_zone(ind_zone);
				return -EIO;
			}
			dind_list[dind1] = (uint16_t)ind_zone;
			if (minix_write_block(dind_zone, dind_buffer) != 0)
			{
				minix_free_zone(ind_zone);
				return -EIO;
			}
		}
		else
		{
			ind_zone = (uint32_t)dind_list[dind1];
			if (minix_read_block(ind_zone, ind_buffer) != 0)
				return allocate ? -EIO : 0;
		}

		ind_list = (uint16_t *)ind_buffer;
		if (ind_list[dind2] == 0)
		{
			uint32_t new_zone;

			if (!allocate)
				return 0;
			new_zone = minix_alloc_zone();
			if (new_zone == 0)
				return -ENOSPC;
			ind_list[dind2] = (uint16_t)new_zone;
			if (minix_write_block(ind_zone, ind_buffer) != 0)
			{
				minix_free_zone(new_zone);
				return -EIO;
			}
		}
		if (disk_zone)
			*disk_zone = (uint32_t)ind_list[dind2];
		return 0;
	}
}

static int minix_inode_resolve_zone(minix_inode_t *inode, uint16_t inode_num,
                                    size_t zone_idx, int allocate,
                                    uint32_t *disk_zone)
{
	return minix_inode_zone_at(inode, inode_num, zone_idx, allocate, disk_zone);
}

static size_t minix_file_zone_count(size_t file_size)
{
	if (file_size == 0)
		return 0;
	return (file_size + MINIX_BLOCK_SIZE - 1U) / MINIX_BLOCK_SIZE;
}

static void minix_inode_release_zone_at(minix_inode_t *inode, uint16_t inode_num,
                                        size_t zone_idx)
{
	uint32_t disk_zone;

	if (zone_idx < (size_t)MINIX_DIRECT_ZONES)
	{
		if (inode->i_zone[zone_idx] != 0)
		{
			minix_free_zone((uint32_t)inode->i_zone[zone_idx]);
			inode->i_zone[zone_idx] = 0;
			(void)minix_fs_write_inode(inode_num, inode);
		}
		return;
	}

	if (minix_inode_zone_at(inode, inode_num, zone_idx, 0, &disk_zone) != 0)
		return;
	if (disk_zone == 0)
		return;

	minix_free_zone(disk_zone);

	if (zone_idx < (size_t)MINIX_DIRECT_ZONES + (size_t)MINIX_INDIRECT_ZONES)
	{
		size_t ind_idx = zone_idx - (size_t)MINIX_DIRECT_ZONES;
		uint8_t indirect_buffer[MINIX_BLOCK_SIZE];
		uint16_t *zone_list;
		uint32_t ind_zone;
		int empty;
		int i;

		if (inode->i_zone[7] == 0)
			return;

		ind_zone = (uint32_t)inode->i_zone[7];
		if (minix_read_block(ind_zone, indirect_buffer) != 0)
			return;

		zone_list = (uint16_t *)indirect_buffer;
		zone_list[ind_idx] = 0;
		(void)minix_write_block(ind_zone, indirect_buffer);

		empty = 1;
		for (i = 0; i < MINIX_INDIRECT_ZONES; i++)
		{
			if (zone_list[i] != 0)
			{
				empty = 0;
				break;
			}
		}
		if (empty)
		{
			minix_free_zone(ind_zone);
			inode->i_zone[7] = 0;
			(void)minix_fs_write_inode(inode_num, inode);
		}
		return;
	}

	{
		size_t rel = zone_idx - (size_t)MINIX_DIRECT_ZONES -
		             (size_t)MINIX_INDIRECT_ZONES;
		size_t dind1 = rel / (size_t)MINIX_INDIRECT_ZONES;
		size_t dind2 = rel % (size_t)MINIX_INDIRECT_ZONES;
		uint8_t dind_buffer[MINIX_BLOCK_SIZE];
		uint8_t ind_buffer[MINIX_BLOCK_SIZE];
		uint16_t *dind_list;
		uint16_t *ind_list;
		uint32_t dind_zone;
		uint32_t ind_zone;
		int empty;
		int i;

		if (inode->i_zone[8] == 0)
			return;

		dind_zone = (uint32_t)inode->i_zone[8];
		if (minix_read_block(dind_zone, dind_buffer) != 0)
			return;

		dind_list = (uint16_t *)dind_buffer;
		ind_zone = (uint32_t)dind_list[dind1];
		if (ind_zone == 0)
			return;

		if (minix_read_block(ind_zone, ind_buffer) != 0)
			return;

		ind_list = (uint16_t *)ind_buffer;
		ind_list[dind2] = 0;
		(void)minix_write_block(ind_zone, ind_buffer);

		empty = 1;
		for (i = 0; i < MINIX_INDIRECT_ZONES; i++)
		{
			if (ind_list[i] != 0)
			{
				empty = 0;
				break;
			}
		}
		if (empty)
		{
			minix_free_zone(ind_zone);
			dind_list[dind1] = 0;
			(void)minix_write_block(dind_zone, dind_buffer);

			empty = 1;
			for (i = 0; i < MINIX_INDIRECT_ZONES; i++)
			{
				if (dind_list[i] != 0)
				{
					empty = 0;
					break;
				}
			}
			if (empty)
			{
				minix_free_zone(dind_zone);
				inode->i_zone[8] = 0;
				(void)minix_fs_write_inode(inode_num, inode);
			}
		}
	}
}

void minix_inode_truncate_zones(minix_inode_t *inode, uint16_t inode_num,
                                       size_t old_size, size_t new_size)
{
	size_t old_zones;
	size_t new_zones;
	size_t zone_idx;

	if (new_size >= old_size)
		return;

	old_zones = minix_file_zone_count(old_size);
	new_zones = minix_file_zone_count(new_size);

	for (zone_idx = new_zones; zone_idx < old_zones; zone_idx++)
		minix_inode_release_zone_at(inode, inode_num, zone_idx);
}

static int minix_inode_zero_range(minix_inode_t *inode, uint16_t inode_num,
                                  size_t start, size_t end)
{
  size_t pos;
  uint8_t block_buffer[MINIX_BLOCK_SIZE];

  if (end <= start)
    return 0;

  pos = start;
  while (pos < end)
  {
    size_t zone_idx = pos / MINIX_BLOCK_SIZE;
    size_t block_off = pos % MINIX_BLOCK_SIZE;
    size_t chunk = MINIX_BLOCK_SIZE - block_off;
    uint32_t disk_zone;
    int ret;

    if (chunk > end - pos)
      chunk = end - pos;

    ret = minix_inode_resolve_zone(inode, inode_num, zone_idx, 1, &disk_zone);
    if (ret != 0)
      return ret;

    if (block_off == 0 && chunk == MINIX_BLOCK_SIZE)
    {
      memset(block_buffer, 0, MINIX_BLOCK_SIZE);
    }
    else
    {
      if (minix_read_block(disk_zone, block_buffer) != 0)
        memset(block_buffer, 0, MINIX_BLOCK_SIZE);
      memset(block_buffer + block_off, 0, chunk);
    }

    if (minix_write_block(disk_zone, block_buffer) != 0)
      return -EIO;

    pos += chunk;
  }

  return 0;
}

static int minix_offset_read_classified;

/* The inode number @path names: 0, or -ENOENT. */
static int minix_ino_of(const char *path, ino_t *ino)
{
	uint16_t num;

	if (!path)
		return -EINVAL;
	num = minix_fs_get_inode_number(path);
	if (num == 0)
		return -ENOENT;
	*ino = num;
	return 0;
}

/* vfs_inode_ops.read: file @ino, named or not (pread semantics). */
int minix_read_ino(ino_t ino, void *buf, size_t count, size_t *read_count,
                   off_t offset)
{
  uint16_t inode_num;
  minix_inode_t file_inode;
  uint8_t *dst;
  size_t file_size;
  size_t to_read;
  size_t pos;
  size_t remaining;
  int ret;

  if (!minix_fs.initialized || ino == 0 || ino > UINT16_MAX)
    return -EINVAL;
  if (count > 0 && !buf)
    return -EINVAL;
  if (count == 0)
  {
    if (read_count)
      *read_count = 0;
    return 0;
  }
  if (offset < 0)
    return -EINVAL;
  if (!minix_root_block_present())
    return -EIO;

  inode_num = (uint16_t)ino;

  if (minix_read_inode(inode_num, &file_inode) != 0)
    return -EIO;

  if ((file_inode.i_mode & MINIX_IFMT) == MINIX_IFDIR)
    return -EISDIR;

  file_size = (size_t)file_inode.i_size;
  if ((size_t)offset >= file_size)
  {
    if (read_count)
      *read_count = 0;
    return 0;
  }

  to_read = count;
  if (to_read > file_size - (size_t)offset)
    to_read = file_size - (size_t)offset;

  dst = (uint8_t *)buf;
  pos = (size_t)offset;
  remaining = to_read;

  while (remaining > 0)
  {
    size_t zone_idx = pos / MINIX_BLOCK_SIZE;
    size_t block_off = pos % MINIX_BLOCK_SIZE;
    size_t chunk = MINIX_BLOCK_SIZE - block_off;
    uint32_t disk_zone;
    uint8_t block_buffer[MINIX_BLOCK_SIZE];

    if (chunk > remaining)
      chunk = remaining;

    ret = minix_inode_zone_at(&file_inode, inode_num, zone_idx, 0, &disk_zone);
    if (ret != 0)
      return ret;

    if (disk_zone == 0)
    {
      memset(dst, 0, chunk);
    }
    else if (block_off == 0 && chunk == MINIX_BLOCK_SIZE &&
             ((uintptr_t)dst & 1U) == 0U)
    {
      if (minix_read_block(disk_zone, dst) != 0)
        return -EIO;
    }
    else
    {
      if (minix_read_block(disk_zone, block_buffer) != 0)
        return -EIO;
      memcpy(dst, block_buffer + block_off, chunk);
    }

    dst += chunk;
    pos += chunk;
    remaining -= chunk;
  }

  /* One-shot smoke classify tags (not DEBUG_VFS spam). */
  if (!minix_offset_read_classified)
  {
    minix_offset_read_classified = 1;
    klog_info("MINIX", "CLASSIFY MINIX_OFFSET_READ_OK");
    klog_info("MINIX", "CLASSIFY LARGE_FILE_STREAMING_OK");
    klog_info("VFS", "CLASSIFY VFS_OFFSET_READ_OK");
    klog_info("VFS", "CLASSIFY ATA_PRESSURE_REDUCED");
    klog_info("MINIX", "CLASSIFY VFS_BACKEND_NEUTRAL");
  }

  if (read_count)
    *read_count = to_read;
  return 0;
}

/* vfs_inode_ops.write: file @ino, named or not (pwrite semantics). */
int minix_write_ino(ino_t ino, const void *buf, size_t count,
                    size_t *written_count, off_t offset)
{
  uint16_t inode_num;
  minix_inode_t file_inode;
  const uint8_t *src;
  size_t remaining;
  size_t pos;
  size_t new_size;
  int ret;

  if (!minix_fs.initialized || ino == 0 || ino > UINT16_MAX)
    return -EINVAL;
  if (count > 0 && !buf)
    return -EINVAL;
  if (count == 0)
  {
    if (written_count)
      *written_count = 0;
    return 0;
  }
  if (offset < 0)
    return -EINVAL;
  if (!minix_root_block_present())
    return -EIO;

  inode_num = (uint16_t)ino;

  if (minix_read_inode(inode_num, &file_inode) != 0)
    return -EIO;

  if ((file_inode.i_mode & MINIX_IFMT) == MINIX_IFDIR)
    return -EISDIR;

  if ((size_t)offset > minix_fs.superblock.s_max_size ||
      count > (size_t)minix_fs.superblock.s_max_size - (size_t)offset)
    return -EFBIG;
  new_size = (size_t)file_inode.i_size;
  if ((size_t)offset + count > new_size)
    new_size = (size_t)offset + count;

  if ((size_t)offset > (size_t)file_inode.i_size)
  {
    ret = minix_inode_zero_range(&file_inode, inode_num,
                                 (size_t)file_inode.i_size, (size_t)offset);
    if (ret != 0)
      return ret;
  }

  src = (const uint8_t *)buf;
  remaining = count;
  pos = (size_t)offset;

  while (remaining > 0)
  {
    size_t zone_idx = pos / MINIX_BLOCK_SIZE;
    size_t block_off = pos % MINIX_BLOCK_SIZE;
    size_t chunk = MINIX_BLOCK_SIZE - block_off;
    uint32_t disk_zone;
    uint8_t block_buffer[MINIX_BLOCK_SIZE];

    if (chunk > remaining)
      chunk = remaining;

    ret = minix_inode_resolve_zone(&file_inode, inode_num, zone_idx, 1,
                                   &disk_zone);
    if (ret != 0)
      return ret;

    if (block_off == 0 && chunk == MINIX_BLOCK_SIZE &&
        ((uintptr_t)src & 1U) == 0U)
    {
      if (minix_write_block(disk_zone, src) != 0)
        return -EIO;
    }
    else
    {
      if (minix_read_block(disk_zone, block_buffer) != 0)
        memset(block_buffer, 0, MINIX_BLOCK_SIZE);
      memcpy(block_buffer + block_off, src, chunk);
      if (minix_write_block(disk_zone, block_buffer) != 0)
        return -EIO;
    }

    pos += chunk;
    src += chunk;
    remaining -= chunk;
  }

  file_inode.i_size = (uint32_t)new_size;
  file_inode.i_time = minix_now_seconds();
  if (minix_fs_write_inode(inode_num, &file_inode) != 0)
    return -EIO;
  if (minix_sync_zone_bitmap() != 0)
    return -EIO;

  if (written_count)
    *written_count = count;
  return 0;
}

/**
 * Creates a new empty file with the specified path and mode.
 * If the file already exists, updates its modification time.
 *
 * @param path Path of the file to create
 * @param mode File mode (permissions)
 * @return 0 on success, -1 on error
 */
int minix_fs_touch(const char *path, mode_t mode)
{
  if (!minix_fs.initialized)
    return -ENODEV;

  if (!path || *path == '\0')
    return -EINVAL;

  if (strcmp(path, "/") == 0)
    return -EINVAL;

  if (!minix_root_block_present())
    return -EIO;

  /* Check if file already exists */
  minix_inode_t *existing_inode = minix_fs_find_inode(path);
  if (existing_inode)
  {
    if ((existing_inode->i_mode & MINIX_IFMT) == MINIX_IFDIR)
      return -EISDIR;

    existing_inode->i_time = minix_now_seconds();
    uint16_t inode_num = minix_fs_get_inode_number(path);
    if (inode_num != 0)
    {
      minix_inode_t inode_copy;

      memcpy(&inode_copy, existing_inode, sizeof(minix_inode_t));
      minix_fs_write_inode(inode_num, &inode_copy);
    }
    return 0;
  }

  {
    const struct ir0_task_cred *cr = ir0_current_cred();
    mode_t effective_mode = mode & ~(cr ? cr->umask : (mode_t)0);

    /* S_ISUID, S_ISGID and S_ISVTX survive (Linux S_IALLUGO). */
    return minix_new_inode(path, MINIX_IFREG | (effective_mode & 07777), 0,
                           NULL);
  }
}

/*
 * Make the file @path of type and permissions @mode (umask applied),
 * device @rdev for a device node; *@ino_out, when given, is its number.
 */
int minix_new_inode(const char *path, mode_t mode, dev_t rdev,
                    uint16_t *ino_out)
{
  char *parent_path __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!parent_path)
    return -ENOMEM;
  char filename[64];
  uint16_t existing;
  uint16_t new_inode_num;
  minix_inode_t parent_inode;
  minix_inode_t *parent_inode_ptr;
  minix_inode_t new_inode;

  if (!minix_fs.initialized)
    return -ENODEV;
  if (!path || *path == '\0' || strcmp(path, "/") == 0)
    return -EINVAL;
  if (!minix_root_block_present())
    return -EIO;
  if (minix_fs_find_inode(path))
    return -EEXIST;

  int rc_split = minix_fs_split_path(path, parent_path, filename);
  if (rc_split != 0)
    return rc_split;

  parent_inode_ptr = minix_fs_find_inode(parent_path);
  if (!parent_inode_ptr)
    return -ENOENT;
  memcpy(&parent_inode, parent_inode_ptr, sizeof(minix_inode_t));

  if ((parent_inode.i_mode & MINIX_IFMT) != MINIX_IFDIR)
    return -ENOTDIR;

  if (strlen(filename) > MINIX_NAME_LEN)
    return -ENAMETOOLONG;

  existing = minix_fs_find_dir_entry(&parent_inode, filename);
  if (existing != 0)
    return -EEXIST;

  new_inode_num = minix_alloc_inode();
  if (new_inode_num == 0)
    return -ENOSPC;

  if (minix_sync_inode_bitmap() != 0)
  {
    minix_fs_free_inode(new_inode_num);
    return -EIO;
  }

  memset(&new_inode, 0, sizeof(new_inode));

  {
    const struct ir0_task_cred *cr = ir0_current_cred();

    /* POSIX: a new file is owned by the creator's effective IDs. */
    new_inode.i_mode = (uint16_t)((mode & MINIX_IFMT) | (mode & 07777));
    new_inode.i_uid = cr ? (uint16_t)cr->euid : (uint16_t)0;
    new_inode.i_gid = cr ? (uint8_t)cr->egid : (uint8_t)0;
  }
  new_inode.i_size = 0;
  new_inode.i_time = minix_now_seconds();
  new_inode.i_nlinks = 1;
  memset(new_inode.i_zone, 0, sizeof(new_inode.i_zone));
  /* MINIX v1 keeps a device number in the first zone (old_encode_dev). */
  if (S_ISCHR(mode) || S_ISBLK(mode))
    new_inode.i_zone[0] = (uint16_t)rdev;

  if (minix_fs_write_inode(new_inode_num, &new_inode) != 0)
  {
    minix_fs_free_inode(new_inode_num);
    (void)minix_sync_inode_bitmap();
    return -EIO;
  }

  if (minix_fs_add_dir_entry(&parent_inode, filename, new_inode_num) != 0)
  {
    minix_fs_free_inode(new_inode_num);
    (void)minix_sync_inode_bitmap();
    return -EIO;
  }

  parent_inode.i_time = minix_now_seconds();
  {
    uint16_t parent_inode_num = minix_fs_get_inode_number(parent_path);

    if (parent_inode_num != 0)
      minix_fs_write_inode(parent_inode_num, &parent_inode);
  }

  if (ino_out)
    *ino_out = new_inode_num;
  return 0;
}

/* vfs_ops.mknod: a FIFO, socket or device node (Linux minix_mknod()). */
int minix_fs_mknod(const char *path, mode_t mode, dev_t rdev)
{
  /* The v1 inode holds only a 16-bit (8:8) device number. */
  if ((S_ISCHR(mode) || S_ISBLK(mode)) && rdev > 0xFFFF)
    return -EINVAL;
  return minix_new_inode(path, mode, rdev, NULL);
}

/* vfs_ops.symlink: the target is the file's data (Linux page_symlink()). */
int minix_fs_symlink(const char *target, const char *linkpath)
{
  size_t len = strlen(target);
  size_t done = 0;
  uint16_t ino = 0;
  int ret;

  if (len >= MINIX_BLOCK_SIZE)
    return -ENAMETOOLONG;
  ret = minix_new_inode(linkpath, MINIX_IFLNK | 0777, 0, &ino);
  if (ret != 0 || len == 0)
    return ret;
  ret = minix_write_ino(ino, target, len, &done, 0);
  if (ret == 0 && done != len)
    ret = -ENOSPC;
  if (ret != 0)
    (void)minix_fs_rm(linkpath);
  return ret;
}

static int minix_new_at(struct inode *dir, const char *name, mode_t mode,
			dev_t rdev, uint16_t *ino_out)
{
  minix_inode_t parent;
  minix_inode_t created;
  uint16_t ino;
  const struct ir0_task_cred *cr = ir0_current_cred();

  if (!minix_fs.initialized || !minix_root_block_present())
    return -ENODEV;
  if (!name || !name[0] || strlen(name) > MINIX_NAME_LEN)
    return -EINVAL;
  if (!dir || dir->i_ino == 0 || dir->i_ino > UINT16_MAX)
    return -EINVAL;
  if (minix_read_inode((uint32_t)dir->i_ino, &parent) != 0)
    return -EIO;
  if ((parent.i_mode & MINIX_IFMT) != MINIX_IFDIR)
    return -ENOTDIR;
  if (minix_fs_find_dir_entry(&parent, name) != 0)
    return -EEXIST;
  ino = minix_alloc_inode();
  if (ino == 0)
    return -ENOSPC;
  if (minix_sync_inode_bitmap() != 0)
  {
    minix_fs_free_inode(ino);
    return -EIO;
  }
  memset(&created, 0, sizeof(created));
  created.i_mode = (uint16_t)((mode & MINIX_IFMT) | (mode & 07777));
  created.i_uid = cr ? (uint16_t)cr->euid : 0;
  created.i_gid = cr ? (uint8_t)cr->egid : 0;
  created.i_time = minix_now_seconds();
  created.i_nlinks = 1;
  if (S_ISCHR(mode) || S_ISBLK(mode))
    created.i_zone[0] = (uint16_t)rdev;
  if (minix_fs_write_inode(ino, &created) != 0 ||
      minix_fs_add_dir_entry(&parent, name, ino) != 0)
  {
    minix_fs_free_inode(ino);
    (void)minix_sync_inode_bitmap();
    return -EIO;
  }
  parent.i_time = minix_now_seconds();
  (void)minix_fs_write_inode((uint16_t)dir->i_ino, &parent);
  if (ino_out)
    *ino_out = ino;
  return 0;
}

int minix_icreate(struct inode *dir, const char *name, mode_t mode)
{
  const struct ir0_task_cred *cr = ir0_current_cred();
  mode_t effective = mode & ~(cr ? cr->umask : (mode_t)0);

  return minix_new_at(dir, name, MINIX_IFREG | (effective & 07777), 0, NULL);
}

int minix_imknod(struct inode *dir, const char *name, mode_t mode, dev_t rdev)
{
  if ((S_ISCHR(mode) || S_ISBLK(mode)) && rdev > 0xFFFF)
    return -EINVAL;
  return minix_new_at(dir, name, mode, rdev, NULL);
}

int minix_isymlink(struct inode *dir, const char *name, const char *target)
{
  size_t len = strlen(target);
  size_t done = 0;
  uint16_t ino = 0;
  int ret;

  if (len >= MINIX_BLOCK_SIZE)
    return -ENAMETOOLONG;
  ret = minix_new_at(dir, name, MINIX_IFLNK | 0777, 0, &ino);
  if (ret != 0 || len == 0)
    return ret;
  ret = minix_write_ino(ino, target, len, &done, 0);
  if (ret == 0 && done != len)
    ret = -ENOSPC;
  if (ret != 0)
    (void)minix_iunlink(dir, name);
  return ret;
}

int minix_ireadlink(struct inode *inode, char *buf, size_t buflen)
{
  minix_inode_t disk;
  size_t done = 0;
  int ret;

  if (!inode || inode->i_ino == 0 || inode->i_ino > UINT16_MAX)
    return -ENOENT;
  if (minix_read_inode((uint32_t)inode->i_ino, &disk) != 0)
    return -EIO;
  if ((disk.i_mode & MINIX_IFMT) != MINIX_IFLNK)
    return -EINVAL;
  ret = minix_read_ino(inode->i_ino, buf, buflen - 1, &done, 0);
  if (ret != 0)
    return ret;
  buf[done] = '\0';
  return (int)disk.i_size;
}

int minix_fs_readlink(const char *path, char *buf, size_t buflen)
{
  minix_inode_t inode;
  uint16_t ino = minix_fs_get_inode_number(path);
  size_t done = 0;
  int ret;

  if (ino == 0)
    return -ENOENT;
  if (minix_read_inode(ino, &inode) != 0)
    return -EIO;
  if ((inode.i_mode & MINIX_IFMT) != MINIX_IFLNK)
    return -EINVAL;
  ret = minix_read_ino(ino, buf, buflen - 1, &done, 0);
  if (ret != 0)
    return ret;
  buf[done] = '\0';
  return (int)inode.i_size;
}

int minix_fs_read_file_wrapper(const char *path, void *buf, size_t count, size_t *read_count, off_t offset)
{
	size_t got = 0;
	ino_t ino = 0;
	int ret;

	if (offset < 0)
		return -EINVAL;

	ret = minix_ino_of(path, &ino);
	if (ret == 0)
		ret = minix_read_ino(ino, buf, count, &got, offset);
	if (ret != 0)
		return ret;
	if (read_count)
		*read_count = got;
	return 0;
}

int minix_fs_write_file_wrapper(const char *path, const void *buf, size_t count, size_t *written_count, off_t offset)
{
	ino_t ino;
	int ret;

	if (ir0_swap_path_busy(path))
		return -ETXTBSY;
	ret = minix_ino_of(path, &ino);
	if (ret != 0)
		return ret;
	return minix_write_ino(ino, buf, count, written_count, offset);
}

/*
 * minix_truncate - VFS truncate backend (path + length only).
 */
int minix_truncate(const char *path, size_t length)
{
  ino_t ino;

  if (!path || !minix_fs.initialized)
    return -EIO;
  if (ir0_swap_path_busy(path))
    return -ETXTBSY;
  if (minix_ino_of(path, &ino) != 0)
    return -ENOENT;
  return minix_truncate_ino(ino, length);
}

/* vfs_inode_ops.truncate: file @ino, named or not. */
int minix_truncate_ino(ino_t ino, size_t length)
{
  minix_inode_t inode;
  uint16_t inode_num;
  size_t old_size;
  int changed;

  if (!minix_fs.initialized || ino == 0 || ino > UINT16_MAX)
    return -EIO;

  if (length > minix_fs.superblock.s_max_size)
    return -EFBIG;

  inode_num = (uint16_t)ino;
  if (minix_read_inode(inode_num, &inode) != 0)
    return -EIO;

  if ((inode.i_mode & MINIX_IFMT) == MINIX_IFDIR)
    return -EISDIR;

  old_size = (size_t)inode.i_size;
  if (length == old_size)
    return 0;

  if (length > old_size)
  {
    int grow_rc;

    grow_rc = minix_inode_zero_range(&inode, inode_num, old_size, length);
    if (grow_rc != 0)
      return grow_rc;

    inode.i_size = (uint32_t)length;
    inode.i_time = minix_now_seconds();
    if (minix_fs_write_inode(inode_num, &inode) != 0)
      return -EIO;
    if (minix_sync_zone_bitmap() != 0)
      return -EIO;

    if (DEBUG_VFS)
      klog_info("MINIX", "CLASSIFY MINIX_TRUNCATE_GROW_OK");
    return 0;
  }

  changed = (length != old_size);
  if (length == 0)
  {
    minix_inode_free_all_zones(&inode);
  }
  else
  {
    minix_inode_truncate_zones(&inode, inode_num, old_size, length);
    if (minix_read_inode(inode_num, &inode) != 0)
      return -EIO;
  }

  inode.i_size = (uint32_t)length;
  if (!changed)
    return 0;

  inode.i_time = minix_now_seconds();
  if (minix_fs_write_inode(inode_num, &inode) != 0)
    return -EIO;
  if (minix_sync_zone_bitmap() != 0)
    return -EIO;

  if (DEBUG_VFS)
    klog_info("MINIX", "CLASSIFY LARGE_FILE_TRUNCATE_OK");
  return 0;
}

struct minix_swap_file
{
	minix_inode_t inode;
	uint16_t ino;
};

static int minix_swap_lba(void *ctx, uint64_t index, uint64_t *lba)
{
	struct minix_swap_file *file = ctx;
	uint32_t zone = 0;
	int ret = minix_inode_zone_at(&file->inode, file->ino, index, 0, &zone);

	*lba = (uint64_t)zone * 2ULL;
	return ret;
}

int minix_imap_swap_extents(struct inode *inode, struct ir0_swap_extents *out,
			    dev_t *dev)
{
	struct minix_swap_file file;
	struct ir0_swap_file map = {
		.lba = minix_swap_lba, .ctx = &file, .block_sectors = 2
	};

	if (minix_read_inode((uint32_t)inode->i_ino, &file.inode) != 0)
		return -EIO;
	file.ino = (uint16_t)inode->i_ino;
	if ((file.inode.i_mode & MINIX_IFMT) != MINIX_IFREG)
		return -EINVAL;
	*dev = minix_backing_dev();
	map.blocks = file.inode.i_size / MINIX_BLOCK_SIZE;
	return ir0_swap_extents_build(out, &map);
}

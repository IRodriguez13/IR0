/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: balloc.c
 * Description: MINIX v1: free blocks and inodes.
 */

#include "minix_fs_internal.h"

int minix_zmap_dirty;
uint32_t minix_zmap_search_start;

size_t minix_zmap_bytes(void)
{
	uint16_t blocks = minix_fs.superblock.s_zmap_blocks;

	if (blocks == 0)
		blocks = 1;
	return (size_t)blocks * (size_t)MINIX_BLOCK_SIZE;
}

int minix_sync_zone_bitmap(void)
{
	uint32_t zmap_block;
	uint16_t blocks;
	uint16_t b;

	if (!minix_fs.zone_bitmap || !minix_zmap_dirty)
		return 0;

	blocks = minix_fs.superblock.s_zmap_blocks;
	if (blocks == 0)
		return -EIO;

	zmap_block = 2 + minix_fs.superblock.s_imap_blocks;
	for (b = 0; b < blocks; b++)
	{
		if (minix_write_block(zmap_block + b,
				      minix_fs.zone_bitmap +
					  (size_t)b * MINIX_BLOCK_SIZE) != 0)
			return -EIO;
	}
	minix_zmap_dirty = 0;
	return 0;
}

bool minix_is_zone_free(uint32_t zone_num)
{
  uint32_t byte_index;
  uint32_t bit_index;

  if (!minix_fs.zone_bitmap)
    return false;
  if (zone_num < minix_fs.superblock.s_firstdatazone ||
      zone_num >= MINIX_MAX_ZONES)
    return false;

  byte_index = (zone_num - minix_fs.superblock.s_firstdatazone) / 8;
  bit_index = (zone_num - minix_fs.superblock.s_firstdatazone) % 8;
  if (byte_index >= minix_zmap_bytes())
    return false;

  /* MINIX: bit 1 = free, bit 0 = used */
  return (minix_fs.zone_bitmap[byte_index] & (1U << bit_index)) != 0;
}

static void minix_mark_zone_used(uint32_t zone_num)
{
  uint32_t byte_index;
  uint32_t bit_index;

  if (!minix_fs.zone_bitmap)
    return;
  if (zone_num < minix_fs.superblock.s_firstdatazone ||
      zone_num >= MINIX_MAX_ZONES)
    return;

  byte_index = (zone_num - minix_fs.superblock.s_firstdatazone) / 8;
  bit_index = (zone_num - minix_fs.superblock.s_firstdatazone) % 8;
  if (byte_index >= minix_zmap_bytes())
    return;

  minix_fs.zone_bitmap[byte_index] &= ~(1U << bit_index);
  minix_zmap_dirty = 1;
  if (zone_num + 1 > minix_zmap_search_start)
    minix_zmap_search_start = zone_num + 1;
}

uint32_t minix_alloc_zone(void)
{
  uint32_t limit = minix_fs.superblock.s_nzones;
  uint32_t first = minix_fs.superblock.s_firstdatazone;
  uint32_t start;
  uint32_t i;

  if (limit == 0 || limit > MINIX_MAX_ZONES)
    limit = MINIX_MAX_ZONES;
  if (first >= limit)
    return 0;

  start = minix_zmap_search_start;
  if (start < first || start >= limit)
    start = first;

  for (i = start; i < limit; i++)
  {
    if (minix_is_zone_free(i))
    {
      minix_mark_zone_used(i);
      return i;
    }
  }
  for (i = first; i < start; i++)
  {
    if (minix_is_zone_free(i))
    {
      minix_mark_zone_used(i);
      return i;
    }
  }
  return 0;
}

void minix_free_zone(uint32_t zone_num)
{
  uint32_t byte_index;
  uint32_t bit_index;

  if (!minix_fs.zone_bitmap)
    return;
  if (zone_num < minix_fs.superblock.s_firstdatazone ||
      zone_num >= MINIX_MAX_ZONES)
    return;

  byte_index = (zone_num - minix_fs.superblock.s_firstdatazone) / 8;
  bit_index = (zone_num - minix_fs.superblock.s_firstdatazone) % 8;
  if (byte_index >= minix_zmap_bytes())
    return;

  minix_fs.zone_bitmap[byte_index] |= (1U << bit_index);
  minix_zmap_dirty = 1;
  if (zone_num < minix_zmap_search_start)
    minix_zmap_search_start = zone_num;
}

uint32_t minix_alloc_inode(void)
{
  uint32_t limit = minix_fs.superblock.s_ninodes;

  if (limit == 0 || limit >= MINIX_MAX_INODES)
    limit = MINIX_MAX_INODES - 1;

  for (uint32_t i = 1; i <= limit; i++)
  {
    uint32_t byte = i / 8;
    uint32_t bit = i % 8;

    if (!(minix_fs.inode_bitmap[byte] & (1 << bit)))
    {
      minix_fs.inode_bitmap[byte] |= (1 << bit);
      return i;
    }
  }

  return 0;
}

int minix_sync_inode_bitmap(void)
{
  uint32_t imap_block = 2;

  if (!minix_fs.inode_bitmap)
    return -EIO;
  if (minix_write_block(imap_block, minix_fs.inode_bitmap) != 0)
    return -EIO;
  return 0;
}

int minix_fs_free_inode(uint16_t inode_num)
{
  uint32_t byte_index;
  uint32_t bit_index;

  if (inode_num == 0 || inode_num > minix_fs.superblock.s_ninodes)
    return -EINVAL;

  /*
   * Inode bitmap lives at block 2 (same as minix_sync_inode_bitmap /
   * minix_alloc_inode). A previous off-by-one used block 1 and corrupted
   * s_zmap_blocks in the superblock — next mount then kmalloc'd ~64MiB.
   * Bit polarity matches alloc: bit set = used, clear = free.
   */
  byte_index = (uint32_t)inode_num / 8;
  bit_index = (uint32_t)inode_num % 8;
  if (byte_index >= (uint32_t)minix_fs.superblock.s_imap_blocks * MINIX_BLOCK_SIZE)
    return -EINVAL;

  if (minix_fs.inode_bitmap)
    minix_fs.inode_bitmap[byte_index] &= ~(1u << bit_index);

  if (minix_sync_inode_bitmap() != 0)
    return -EIO;
  return 0;
}

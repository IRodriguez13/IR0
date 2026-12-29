/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: balloc.c
 * Description: ext2: free blocks and inodes.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "ext2.h"
#include <ir0/capability.h>
#include <ir0/cred.h>

/* Bits of a bitmap that a sector holds. */
#define EXT2_SECTOR_BITS (EXT2_SECTOR_SIZE * 8U)

/*
 * Take the first clear bit of [@first, @limit) of the bitmap in @block, and
 * the clear ones that follow it in its sector: *@count at most, and how many
 * goes there. -ENOSPC when they are all set.
 */
static int ext2_bitmap_take(struct ext2_vol *v, uint32_t block, uint32_t first,
			    uint32_t limit, uint32_t *bit, uint32_t *count)
{
	uint8_t map[EXT2_SECTOR_SIZE];
	uint32_t n = first;
	uint32_t end;

	while (n < limit)
	{
		uint32_t base = n - n % EXT2_SECTOR_BITS;
		uint64_t pos = ext2_block_pos(v, block) + base / 8;
		int ret = ext2_dev_read(v, pos, map, sizeof(map));

		if (ret != 0)
			return ret;
		for (; n < limit && n < base + EXT2_SECTOR_BITS; n++)
		{
			uint8_t *byte = &map[(n - base) / 8];

			if (n % 8 == 0 && *byte == 0xFF)
			{
				n += 7;
				continue;
			}
			if (*byte & (1U << (n % 8)))
				continue;
			end = base + EXT2_SECTOR_BITS;
			if (end > limit)
				end = limit;
			if (end - n > *count)
				end = n + *count;
			*bit = n;
			for (; n < end && !(map[(n - base) / 8] & (1U << (n % 8))); n++)
				map[(n - base) / 8] |= (uint8_t)(1U << (n % 8));
			*count = n - *bit;
			return ext2_dev_write(v, pos + (*bit - base) / 8, byte,
					      (n - 1) / 8 - *bit / 8 + 1);
		}
	}
	return -ENOSPC;
}

/* Clear @count bits from @first of the bitmap in @block: how many were set. */
static uint32_t ext2_bitmap_clear(struct ext2_vol *v, uint32_t block,
				  uint32_t first, uint32_t count)
{
	uint8_t map[EXT2_SECTOR_SIZE];
	uint32_t cleared = 0;
	uint32_t n = first;

	while (n < first + count)
	{
		uint32_t base = n - n % EXT2_SECTOR_BITS;
		uint64_t pos = ext2_block_pos(v, block) + base / 8;

		if (ext2_dev_read(v, pos, map, sizeof(map)) != 0)
			break;
		for (; n < first + count && n < base + EXT2_SECTOR_BITS; n++)
		{
			uint8_t *byte = &map[(n - base) / 8];

			if (!(*byte & (1U << (n % 8))))
				continue;
			*byte &= (uint8_t)~(1U << (n % 8));
			cleared++;
		}
		if (ext2_dev_write(v, pos, map, sizeof(map)) != 0)
			break;
	}
	return cleared;
}

/* The blocks of @group; the last one may be short. */
static uint32_t ext2_group_blocks(const struct ext2_vol *v, uint32_t group)
{
	uint32_t first = v->super.s_first_data_block +
			 group * v->super.s_blocks_per_group;
	uint32_t left = v->super.s_blocks_count - first;

	return left < v->super.s_blocks_per_group ? left :
						    v->super.s_blocks_per_group;
}

/*
 * How many blocks the caller may take. Linux ext2_has_free_blocks(): the last
 * ones are for CAP_SYS_RESOURCE and for the user and the group the superblock
 * names (no group when it is 0).
 */
static uint32_t ext2_blocks_to_take(const struct ext2_vol *v)
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	uint32_t resgid = v->super.s_def_resgid;
	uint32_t free = v->super.s_free_blocks_count;

	if (!cred || free == 0 || v->super.s_r_blocks_count == 0 ||
	    cred->euid == v->super.s_def_resuid ||
	    (resgid != ROOT_GID && cred_in_group(cred, resgid)))
		return free;
	if (free > v->super.s_r_blocks_count)
		return free - v->super.s_r_blocks_count;
	return capable(CAP_SYS_RESOURCE) ? free : 0;
}

/* alloc_lock held. Up to *@count blocks in a row, 1 or more: how many goes there. */
static int ext2_take_blocks(struct ext2_vol *v, uint32_t goal, uint32_t *block,
			    uint32_t *count)
{
	uint32_t most = ext2_blocks_to_take(v);
	uint32_t first = v->super.s_first_data_block;
	uint32_t per_group = v->super.s_blocks_per_group;
	uint32_t group;
	uint32_t start;
	uint32_t i;

	if (most == 0)
		return -ENOSPC;
	if (*count > most)
		*count = most;
	if (goal < first || goal >= v->super.s_blocks_count)
		goal = first;
	group = (goal - first) / per_group;
	start = (goal - first) % per_group;
	/* Once more the first group: what is before the goal. */
	for (i = 0; i <= v->groups; i++)
	{
		struct ext2_group *g = &v->group[group];
		uint32_t bit;
		int ret = -ENOSPC;

		if (g->bg_free_blocks_count != 0)
			ret = ext2_bitmap_take(v, g->bg_block_bitmap, start,
					       ext2_group_blocks(v, group), &bit,
					       count);
		if (ret == 0)
		{
			g->bg_free_blocks_count -= (uint16_t)*count;
			v->super.s_free_blocks_count -= *count;
			*block = first + group * per_group + bit;
			return ext2_write_super(v, group);
		}
		if (ret != -ENOSPC)
			return ret;
		group = (group + 1) % v->groups;
		start = 0;
	}
	return -ENOSPC;
}

int ext2_alloc_block(struct ext2_vol *v, uint32_t goal, struct ext2_ahead *ahead,
		     uint32_t *block)
{
	int ret = 0;

	if (ahead->count == 0)
	{
		uint32_t count = ahead->want;

		mutex_lock(&v->alloc_lock);
		ret = ext2_take_blocks(v, goal, &ahead->block, &count);
		mutex_unlock(&v->alloc_lock);
		if (ret != 0)
			return ret;
		ahead->count = count;
	}
	*block = ahead->block++;
	ahead->count--;
	return 0;
}

void ext2_put_ahead(struct ext2_vol *v, struct ext2_ahead *ahead)
{
	if (ahead->count != 0)
		ext2_free_blocks(v, ahead->block, ahead->count);
	ahead->count = 0;
}

void ext2_free_blocks(struct ext2_vol *v, uint32_t block, uint32_t count)
{
	uint32_t first = v->super.s_first_data_block;

	if (block < first || block >= v->super.s_blocks_count ||
	    count > v->super.s_blocks_count - block)
		return;
	mutex_lock(&v->alloc_lock);
	while (count > 0)
	{
		uint32_t group = (block - first) / v->super.s_blocks_per_group;
		uint32_t bit = (block - first) % v->super.s_blocks_per_group;
		uint32_t run = ext2_group_blocks(v, group) - bit;
		uint32_t freed;

		if (run > count)
			run = count;
		freed = ext2_bitmap_clear(v, v->group[group].bg_block_bitmap,
					  bit, run);
		v->group[group].bg_free_blocks_count += (uint16_t)freed;
		v->super.s_free_blocks_count += freed;
		(void)ext2_write_super(v, group);
		block += run;
		count -= run;
	}
	mutex_unlock(&v->alloc_lock);
}

/*
 * Where a new inode goes: a file beside its directory, a directory in the
 * group with most room (Linux find_group_dir()).
 */
static uint32_t ext2_inode_group(const struct ext2_vol *v, uint32_t parent,
				 int directory)
{
	uint32_t best = (parent - 1) / v->super.s_inodes_per_group;
	uint32_t average = v->super.s_free_inodes_count / v->groups;
	uint32_t group;
	int found = 0;

	if (!directory)
		return best;
	for (group = 0; group < v->groups; group++)
	{
		const struct ext2_group *g = &v->group[group];

		if (g->bg_free_inodes_count == 0 ||
		    g->bg_free_inodes_count < average)
			continue;
		if (!found || g->bg_free_blocks_count >
			      v->group[best].bg_free_blocks_count)
			best = group;
		found = 1;
	}
	return best;
}

/* alloc_lock held. */
static int ext2_take_inode(struct ext2_vol *v, uint32_t parent, int directory,
			   uint32_t *ino)
{
	uint32_t group = ext2_inode_group(v, parent, directory);
	uint32_t i;

	for (i = 0; i < v->groups; i++, group = (group + 1) % v->groups)
	{
		struct ext2_group *g = &v->group[group];
		uint32_t first = group == 0 ? v->super.s_first_ino - 1 : 0;
		uint32_t bit;
		uint32_t one = 1;
		int ret = -ENOSPC;

		if (g->bg_free_inodes_count != 0)
			ret = ext2_bitmap_take(v, g->bg_inode_bitmap, first,
					       v->super.s_inodes_per_group, &bit,
					       &one);
		if (ret == 0)
		{
			g->bg_free_inodes_count--;
			v->super.s_free_inodes_count--;
			if (directory)
				g->bg_used_dirs_count++;
			*ino = group * v->super.s_inodes_per_group + bit + 1;
			return ext2_write_super(v, group);
		}
		if (ret != -ENOSPC)
			return ret;
	}
	return -ENOSPC;
}

int ext2_alloc_inode(struct ext2_vol *v, uint32_t parent, int directory,
		     uint32_t *ino)
{
	int ret;

	mutex_lock(&v->alloc_lock);
	ret = ext2_take_inode(v, parent, directory, ino);
	mutex_unlock(&v->alloc_lock);
	return ret;
}

void ext2_free_inode(struct ext2_vol *v, uint32_t ino, int directory)
{
	uint32_t group = (ino - 1) / v->super.s_inodes_per_group;
	uint32_t bit = (ino - 1) % v->super.s_inodes_per_group;
	struct ext2_group *g = &v->group[group];

	mutex_lock(&v->alloc_lock);
	if (ext2_bitmap_clear(v, g->bg_inode_bitmap, bit, 1) != 0)
	{
		g->bg_free_inodes_count++;
		v->super.s_free_inodes_count++;
		if (directory && g->bg_used_dirs_count != 0)
			g->bg_used_dirs_count--;
		(void)ext2_write_super(v, group);
	}
	mutex_unlock(&v->alloc_lock);
}

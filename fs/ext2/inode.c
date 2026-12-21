/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: inode.c
 * Description: ext2 inodes: block maps, file data, size
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "ext2.h"

#include <ir0/errno.h>
#include <ir0/swap.h>
#include <string.h>

/* i_blocks counts sectors in 32 bits; the room is for the tables. */
#define EXT2_MAX_SIZE ((1ULL << 41) - (1ULL << 32))
/* Larger needs EXT2_FEATURE_RO_COMPAT_LARGE_FILE. */
#define EXT2_SMALL_FILE_MAX 0x7FFFFFFFULL
/* Table entries handled at a time. */
#define EXT2_PTR_BATCH 64U

/* Blocks to free, gathered while they follow each other. */
struct ext2_run
{
	uint32_t block;
	uint32_t count;
};

static int ext2_inode_pos(const struct ext2_vol *v, uint32_t ino, uint64_t *pos)
{
	uint32_t group;
	uint32_t index;

	if (ino == 0 || ino > v->super.s_inodes_count)
		return -EIO;
	group = (ino - 1) / v->super.s_inodes_per_group;
	index = (ino - 1) % v->super.s_inodes_per_group;
	*pos = ext2_block_pos(v, v->group[group].bg_inode_table) +
	       (uint64_t)index * v->inode_size;
	return 0;
}

int ext2_read_inode(struct ext2_vol *v, uint32_t ino, struct ext2_inode *out)
{
	uint64_t pos;
	int ret = ext2_inode_pos(v, ino, &pos);

	return ret == 0 ? ext2_dev_read(v, pos, out, sizeof(*out)) : ret;
}

int ext2_write_inode(struct ext2_vol *v, uint32_t ino,
		     const struct ext2_inode *in)
{
	uint64_t pos;
	int ret = ext2_inode_pos(v, ino, &pos);

	return ret == 0 ? ext2_dev_write(v, pos, in, sizeof(*in)) : ret;
}

int ext2_init_inode(struct ext2_vol *v, uint32_t ino,
		    const struct ext2_inode *in)
{
	static const uint8_t zero[EXT2_GOOD_OLD_INODE_SIZE];
	uint64_t pos;
	uint32_t off;
	int ret = ext2_inode_pos(v, ino, &pos);

	for (off = sizeof(*in); ret == 0 && off < v->inode_size;
	     off += sizeof(zero))
		ret = ext2_dev_write(v, pos + off, zero, sizeof(zero));
	return ret == 0 ? ext2_dev_write(v, pos, in, sizeof(*in)) : ret;
}

uint64_t ext2_inode_size(const struct ext2_inode *inode)
{
	uint64_t size = inode->i_size;

	if (S_ISREG(inode->i_mode))
		size |= (uint64_t)inode->i_size_high << 32;
	return size;
}

static int ext2_set_size(struct ext2_vol *v, struct ext2_inode *inode,
			 uint64_t size)
{
	int ret = 0;

	if (size > EXT2_SMALL_FILE_MAX &&
	    !(v->super.s_feature_ro_compat & EXT2_FEATURE_RO_COMPAT_LARGE_FILE))
	{
		if (v->super.s_rev_level == 0)
			return -EFBIG;
		v->super.s_feature_ro_compat |= EXT2_FEATURE_RO_COMPAT_LARGE_FILE;
		ret = ext2_write_super(v, 0);
	}
	inode->i_size = (uint32_t)size;
	if (S_ISREG(inode->i_mode))
		inode->i_size_high = (uint32_t)(size >> 32);
	return ret;
}

/*
 * Devices keep their number in i_block and a short symlink its target:
 * those have no blocks (Linux ext2_inode_is_fast_symlink()).
 */
static int ext2_has_blocks(const struct ext2_vol *v,
			   const struct ext2_inode *inode)
{
	uint32_t acl = inode->i_file_acl ? v->block_size / EXT2_SECTOR_SIZE : 0;

	if (S_ISLNK(inode->i_mode))
		return inode->i_blocks != acl;
	return S_ISREG(inode->i_mode) || S_ISDIR(inode->i_mode);
}

/* A block number read from the medium that can hold data. */
static int ext2_block_valid(const struct ext2_vol *v, uint32_t block)
{
	return block > v->super.s_first_data_block &&
	       block < v->super.s_blocks_count;
}

/*
 * The way to block @index of a file: @slot[0] in i_block, each next one in
 * the table that the one before names. Returns how many, or -EFBIG.
 */
static int ext2_block_path(const struct ext2_vol *v, uint64_t index,
			   uint32_t slot[4])
{
	uint64_t span = 1;
	int depth;
	int i;

	if (index < EXT2_NDIR_BLOCKS)
	{
		slot[0] = (uint32_t)index;
		return 1;
	}
	index -= EXT2_NDIR_BLOCKS;
	for (depth = 2; depth <= 4; depth++)
	{
		span *= v->ptrs;
		if (index < span)
			break;
		index -= span;
	}
	if (depth > 4)
		return -EFBIG;
	slot[0] = EXT2_NDIR_BLOCKS + (uint32_t)depth - 2;
	for (i = depth - 1; i > 0; i--)
	{
		slot[i] = (uint32_t)(index % v->ptrs);
		index /= v->ptrs;
	}
	return depth;
}

static uint64_t ext2_slot_pos(const struct ext2_vol *v, uint32_t table,
			      uint32_t slot)
{
	return ext2_block_pos(v, table) + slot * sizeof(uint32_t);
}

/* Where to look for a new block: after the one before it in the file. */
static uint32_t ext2_goal(struct ext2_vol *v, uint32_t ino,
			  const struct ext2_inode *inode, uint32_t table,
			  uint32_t slot)
{
	uint32_t before = 0;

	if (table == 0)
		before = slot > 0 ? inode->i_block[slot - 1] : 0;
	else if (slot == 0 ||
		 ext2_dev_read(v, ext2_slot_pos(v, table, slot - 1), &before,
			       sizeof(before)) != 0 ||
		 before == 0)
		before = table;
	if (before != 0)
		return before + 1;
	return v->super.s_first_data_block +
	       (ino - 1) / v->super.s_inodes_per_group *
		       v->super.s_blocks_per_group;
}

int ext2_bmap(struct ext2_vol *v, uint32_t ino, struct ext2_inode *inode,
	      uint64_t index, int create, uint32_t *block, int *fresh)
{
	uint32_t slot[4];
	uint32_t table = 0;
	int depth = ext2_block_path(v, index, slot);
	int level;

	*block = 0;
	if (fresh)
		*fresh = 0;
	if (depth < 0)
		return depth;
	for (level = 0; level < depth; level++)
	{
		uint64_t pos = ext2_slot_pos(v, table, slot[level]);
		uint32_t next = inode->i_block[slot[0]];
		int ret = 0;

		if (level > 0)
			ret = ext2_dev_read(v, pos, &next, sizeof(next));
		if (ret != 0)
			return ret;
		if (next == 0)
		{
			if (!create)
				return 0;
			ret = ext2_alloc_block(v, ext2_goal(v, ino, inode, table,
							    slot[level]), &next);
			if (ret != 0)
				return ret;
			/* A table is empty before anything names it. */
			if (level < depth - 1)
				ret = ext2_zero_block(v, next);
			if (ret == 0 && level > 0)
				ret = ext2_dev_write(v, pos, &next, sizeof(next));
			if (ret != 0)
			{
				ext2_free_blocks(v, next, 1);
				return ret;
			}
			if (level == 0)
				inode->i_block[slot[0]] = next;
			inode->i_blocks += v->block_size / EXT2_SECTOR_SIZE;
			if (fresh)
				*fresh = 1;
		}
		if (!ext2_block_valid(v, next))
			return -EIO;
		table = next;
	}
	*block = table;
	return 0;
}

int ext2_file_read(struct ext2_vol *v, uint32_t ino, void *buf, size_t count,
		   size_t *done, off_t offset)
{
	struct ext2_inode inode;
	uint8_t *to = buf;
	uint64_t pos = (uint64_t)offset;
	uint64_t size;
	int ret;

	if (!done || offset < 0 || (count > 0 && !buf))
		return -EINVAL;
	*done = 0;
	ret = ext2_read_inode(v, ino, &inode);
	if (ret != 0)
		return ret;
	if (S_ISDIR(inode.i_mode))
		return -EISDIR;
	size = ext2_inode_size(&inode);
	if (pos >= size)
		return 0;
	if (count > size - pos)
		count = (size_t)(size - pos);

	while (count > 0)
	{
		uint64_t index = pos / v->block_size;
		uint32_t off = (uint32_t)(pos % v->block_size);
		size_t chunk = v->block_size - off;
		uint32_t first;
		uint32_t blocks = 1;

		ret = ext2_bmap(v, ino, &inode, index, 0, &first, NULL);
		if (ret != 0)
			break;
		/* Blocks that follow on the medium too go in one read. */
		while (first != 0 && chunk < count)
		{
			uint32_t next;

			if (ext2_bmap(v, ino, &inode, index + blocks, 0, &next,
				      NULL) != 0 || next != first + blocks)
				break;
			blocks++;
			chunk += v->block_size;
		}
		if (chunk > count)
			chunk = count;
		if (first == 0)
			memset(to, 0, chunk);
		else
			ret = ext2_dev_read(v, ext2_block_pos(v, first) + off, to,
					    chunk);
		if (ret != 0)
			break;
		to += chunk;
		pos += chunk;
		*done += chunk;
		count -= chunk;
	}
	return *done > 0 ? 0 : ret;
}

int ext2_file_write(struct ext2_vol *v, uint32_t ino, const void *buf,
		    size_t count, size_t *done, off_t offset)
{
	struct ext2_inode inode;
	const uint8_t *from = buf;
	uint64_t pos = (uint64_t)offset;
	uint32_t sectors;
	int ret;

	if (!done || offset < 0 || (count > 0 && !buf))
		return -EINVAL;
	*done = 0;
	ret = ext2_read_inode(v, ino, &inode);
	if (ret != 0)
		return ret;
	if (S_ISDIR(inode.i_mode))
		return -EISDIR;
	if (count == 0)
		return 0;
	if (pos >= EXT2_MAX_SIZE)
		return -EFBIG;
	if (count > EXT2_MAX_SIZE - pos)
		count = (size_t)(EXT2_MAX_SIZE - pos);

	sectors = inode.i_blocks;
	while (count > 0)
	{
		uint32_t off = (uint32_t)(pos % v->block_size);
		size_t chunk = v->block_size - off;
		uint32_t block;
		int fresh;

		if (chunk > count)
			chunk = count;
		ret = ext2_bmap(v, ino, &inode, pos / v->block_size, 1, &block,
				&fresh);
		/* What the block held before is never seen in the file. */
		if (ret == 0 && fresh && chunk < v->block_size)
			ret = ext2_zero_block(v, block);
		if (ret == 0)
			ret = ext2_dev_write(v, ext2_block_pos(v, block) + off,
					     from, chunk);
		if (ret != 0)
			break;
		from += chunk;
		pos += chunk;
		*done += chunk;
		count -= chunk;
	}
	if (*done > 0)
	{
		if (pos > ext2_inode_size(&inode))
		{
			int err = ext2_set_size(v, &inode, pos);

			if (err != 0)
			{
				*done = 0;
				ret = err;
			}
		}
		inode.i_mtime = ext2_now();
		inode.i_ctime = inode.i_mtime;
	}
	if (*done > 0 || inode.i_blocks != sectors)
	{
		int err = ext2_write_inode(v, ino, &inode);

		if (err != 0)
		{
			*done = 0;
			ret = err;
		}
	}
	return *done > 0 ? 0 : ret;
}

static void ext2_run_flush(struct ext2_vol *v, struct ext2_run *run)
{
	if (run->count != 0)
		ext2_free_blocks(v, run->block, run->count);
	run->count = 0;
}

static void ext2_run_add(struct ext2_vol *v, struct ext2_inode *inode,
			 struct ext2_run *run, uint32_t block)
{
	if (!ext2_block_valid(v, block))
		return;
	if (run->count == 0 || block != run->block + run->count)
	{
		ext2_run_flush(v, run);
		run->block = block;
	}
	run->count++;
	inode->i_blocks -= v->block_size / EXT2_SECTOR_SIZE;
}

/*
 * Free what the table @table holds from its data block @keep on. @depth is
 * 1 when its entries are data blocks, one more for each level of tables
 * below. The table itself goes when nothing is kept.
 */
static int ext2_free_table(struct ext2_vol *v, struct ext2_inode *inode,
			   struct ext2_run *run, uint32_t table, int depth,
			   uint64_t keep)
{
	uint32_t entry[EXT2_PTR_BATCH];
	uint64_t span = 1;
	uint32_t slot;
	int i;

	if (!ext2_block_valid(v, table))
		return 0;
	for (i = 1; i < depth; i++)
		span *= v->ptrs;
	slot = (uint32_t)(keep / span);
	while (slot < v->ptrs)
	{
		uint32_t base = slot - slot % EXT2_PTR_BATCH;
		uint64_t pos = ext2_slot_pos(v, table, base);
		int changed = 0;
		int ret = ext2_dev_read(v, pos, entry, sizeof(entry));

		if (ret != 0)
			return ret;
		for (; slot < base + EXT2_PTR_BATCH; slot++)
		{
			uint32_t *block = &entry[slot - base];
			uint64_t first = slot * span;
			uint64_t below = keep > first ? keep - first : 0;

			if (*block == 0)
				continue;
			if (depth > 1)
				ret = ext2_free_table(v, inode, run, *block,
						      depth - 1, below);
			else
				ext2_run_add(v, inode, run, *block);
			if (ret != 0)
				return ret;
			if (below == 0)
			{
				*block = 0;
				changed = 1;
			}
		}
		if (changed && keep > 0)
			ret = ext2_dev_write(v, pos, entry, sizeof(entry));
		if (ret != 0)
			return ret;
	}
	if (keep == 0)
		ext2_run_add(v, inode, run, table);
	return 0;
}

/* Free the blocks of @inode from its block @keep on. */
static int ext2_free_from(struct ext2_vol *v, struct ext2_inode *inode,
			  uint64_t keep)
{
	struct ext2_run run = { 0, 0 };
	uint64_t first = EXT2_NDIR_BLOCKS;
	uint64_t span = v->ptrs;
	uint32_t i;
	int depth;
	int ret = 0;

	for (i = 0; i < EXT2_NDIR_BLOCKS; i++)
	{
		if (i < keep || inode->i_block[i] == 0)
			continue;
		ext2_run_add(v, inode, &run, inode->i_block[i]);
		inode->i_block[i] = 0;
	}
	for (depth = 1; ret == 0 && depth <= 3; depth++)
	{
		uint32_t *table = &inode->i_block[EXT2_NDIR_BLOCKS + depth - 1];
		uint64_t below = keep > first ? keep - first : 0;

		if (*table != 0 && below < span)
		{
			ret = ext2_free_table(v, inode, &run, *table, depth, below);
			if (ret == 0 && below == 0)
				*table = 0;
		}
		first += span;
		span *= v->ptrs;
	}
	ext2_run_flush(v, &run);
	return ret;
}

int ext2_file_truncate(struct ext2_vol *v, uint32_t ino, uint64_t length)
{
	struct ext2_inode inode;
	uint32_t tail = (uint32_t)(length % v->block_size);
	int ret;
	int err;

	ret = ext2_read_inode(v, ino, &inode);
	if (ret != 0)
		return ret;
	if (S_ISDIR(inode.i_mode))
		return -EISDIR;
	if (length > EXT2_MAX_SIZE)
		return -EFBIG;
	if (length < ext2_inode_size(&inode))
	{
		uint32_t block = 0;

		/* A file that grows again reads zeros past the cut. */
		if (tail != 0)
			ret = ext2_bmap(v, ino, &inode, length / v->block_size, 0,
					&block, NULL);
		for (; ret == 0 && block != 0 && tail < v->block_size;)
		{
			static const uint8_t zero[EXT2_SECTOR_SIZE];
			uint32_t n = EXT2_SECTOR_SIZE - tail % EXT2_SECTOR_SIZE;

			ret = ext2_dev_write(v, ext2_block_pos(v, block) + tail,
					     zero, n);
			tail += n;
		}
		if (ret == 0)
			ret = ext2_free_from(v, &inode,
					     (length + v->block_size - 1) /
						     v->block_size);
	}
	if (ret == 0)
	{
		ret = ext2_set_size(v, &inode, length);
		inode.i_mtime = ext2_now();
		inode.i_ctime = inode.i_mtime;
	}
	err = ext2_write_inode(v, ino, &inode);
	return ret != 0 ? ret : err;
}

int ext2_stat_inode(struct ext2_vol *v, uint32_t ino, stat_t *st)
{
	struct ext2_inode inode;
	int ret = ext2_read_inode(v, ino, &inode);

	if (ret != 0)
		return ret;
	memset(st, 0, sizeof(*st));
	st->st_dev = v->dev;
	st->st_ino = ino;
	st->st_mode = inode.i_mode;
	st->st_nlink = inode.i_links_count;
	st->st_uid = inode.i_uid | (uint32_t)inode.i_uid_high << 16;
	st->st_gid = inode.i_gid | (uint32_t)inode.i_gid_high << 16;
	st->st_size = (off_t)ext2_inode_size(&inode);
	st->st_blksize = v->block_size;
	st->st_blocks = inode.i_blocks;
	st->st_atime = inode.i_atime;
	st->st_mtime = inode.i_mtime;
	st->st_ctime = inode.i_ctime;
	/* Linux ext2_iget(): a 16-bit number is in the first word. */
	if (S_ISCHR(inode.i_mode) || S_ISBLK(inode.i_mode))
		st->st_rdev = inode.i_block[0] ? inode.i_block[0] :
						 inode.i_block[1];
	return 0;
}

/* The block of extended attributes, which inodes can share. */
static void ext2_free_acl(struct ext2_vol *v, struct ext2_inode *inode)
{
	uint64_t pos = ext2_block_pos(v, inode->i_file_acl) + sizeof(uint32_t);
	uint32_t users;

	if (!ext2_block_valid(v, inode->i_file_acl) ||
	    ext2_dev_read(v, pos, &users, sizeof(users)) != 0)
		return;
	if (users > 1)
	{
		users--;
		(void)ext2_dev_write(v, pos, &users, sizeof(users));
		return;
	}
	ext2_free_blocks(v, inode->i_file_acl, 1);
}

void ext2_delete_inode(struct ext2_vol *v, uint32_t ino,
		       struct ext2_inode *inode)
{
	int directory = S_ISDIR(inode->i_mode);
	uint16_t mode = inode->i_mode;

	if (ext2_has_blocks(v, inode))
		(void)ext2_free_from(v, inode, 0);
	if (inode->i_file_acl != 0)
		ext2_free_acl(v, inode);
	memset(inode, 0, sizeof(*inode));
	inode->i_mode = mode;
	inode->i_dtime = ext2_now();
	(void)ext2_write_inode(v, ino, inode);
	ext2_free_inode(v, ino, directory);
}

/* The block of the medium with block @index of a file with no hole there. */
static int ext2_swap_block(struct ext2_vol *v, uint32_t ino,
			   struct ext2_inode *inode, uint64_t index,
			   uint32_t *block)
{
	int ret = ext2_bmap(v, ino, inode, index, 0, block, NULL);

	return ret == 0 && *block == 0 ? -EINVAL : ret;
}

int ext2_swap_extents(struct ext2_vol *v, uint32_t ino,
		      struct ir0_swap_extent *out, size_t max, size_t *count)
{
	const uint32_t per_page = IR0_SWAP_PAGE_SIZE / v->block_size;
	const uint32_t page_sectors = IR0_SWAP_PAGE_SIZE / EXT2_SECTOR_SIZE;
	struct ext2_inode inode;
	uint64_t pages;
	uint64_t page;
	size_t n = 0;
	int ret = ext2_read_inode(v, ino, &inode);

	*count = 0;
	if (ret != 0)
		return ret;
	pages = ext2_inode_size(&inode) / IR0_SWAP_PAGE_SIZE;
	if (!S_ISREG(inode.i_mode) || pages < 2)
		return -EINVAL;
	for (page = 0; page < pages; page++)
	{
		struct ir0_swap_extent *last = n > 0 ? &out[n - 1] : NULL;
		uint32_t first;
		uint64_t lba;
		uint32_t i;

		ret = ext2_swap_block(v, ino, &inode, page * per_page, &first);
		for (i = 1; ret == 0 && i < per_page; i++)
		{
			uint32_t block;

			ret = ext2_swap_block(v, ino, &inode, page * per_page + i,
					      &block);
			if (ret == 0 && block != first + i)
				ret = -EINVAL;
		}
		if (ret != 0)
			return ret;
		lba = ext2_block_pos(v, first) / EXT2_SECTOR_SIZE;
		if (last && last->phys_lba +
				    (uint64_t)last->nr_pages * page_sectors == lba)
		{
			last->nr_pages++;
			continue;
		}
		if (n >= max)
			return -ENOSPC;
		out[n].file_page = page;
		out[n].phys_lba = lba;
		out[n].nr_pages = 1;
		n++;
	}
	*count = n;
	return 0;
}

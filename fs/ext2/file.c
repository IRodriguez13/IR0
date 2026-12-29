/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: file.c
 * Description: ext2: the contents of a file.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "ext2.h"
#include <ir0/errno.h>
#include <string.h>

/* i_blocks counts sectors in 32 bits; the room is for the tables. */
#define EXT2_MAX_SIZE ((1ULL << 41) - (1ULL << 32))

/* Table entries handled at a time. */
#define EXT2_PTR_BATCH 64U

/* Blocks to free, gathered while they follow each other. */
struct ext2_run
{
	uint32_t block;
	uint32_t count;
};

/* A file whose blocks swapon(2) asks for. */
struct ext2_swap_file
{
	struct ext2_vol *v;
	uint32_t ino;
	struct ext2_inode inode;
};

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

		ret = ext2_bmap(v, ino, &inode, index, NULL, &first, NULL);
		if (ret != 0)
			break;
		/* Blocks that follow on the medium too go in one read. */
		while (first != 0 && chunk < count)
		{
			uint32_t next;

			if (ext2_bmap(v, ino, &inode, index + blocks, NULL, &next,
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
			ret = ext2_data_read(v, ext2_block_pos(v, first) + off,
					     to, chunk);
		if (ret != 0)
			break;
		to += chunk;
		pos += chunk;
		*done += chunk;
		count -= chunk;
	}
	return *done > 0 ? 0 : ret;
}

/* What ext2_write_blocks() does to the inode besides its blocks. */
#define EXT2_WRITE_INODE 1 /* the size grows to hold them, and the times change */

/*
 * Blocks for @count bytes at @offset, and @buf in them unless it is NULL. How
 * many have them goes to *@done: fewer when the disk is full.
 */
static int ext2_write_blocks(struct ext2_vol *v, uint32_t ino, const void *buf,
			     size_t count, size_t *done, off_t offset, int flags)
{
	struct ext2_inode inode;
	struct ext2_inode was;
	const uint8_t *from = buf;
	uint64_t pos = (uint64_t)offset;
	struct ext2_ahead ahead = { 0 };
	/* Of what is behind @pos: data still to write, where on the medium. */
	uint64_t run_pos = 0;
	size_t run = 0;
	/* What the page cache writes back it keeps: not here too. */
	int (*const put)(struct ext2_vol *, uint64_t, const void *, size_t) =
		(flags & EXT2_WRITE_INODE) ? ext2_dev_write : ext2_data_write;
	int err = 0;
	int ret;

	*done = 0;
	ret = ext2_read_inode(v, ino, &inode);
	if (ret != 0)
		return ret;
	if (S_ISDIR(inode.i_mode))
		return -EISDIR;
	if (count > 0 && pos >= EXT2_MAX_SIZE)
		return -EFBIG;
	if (count > EXT2_MAX_SIZE - pos)
		count = (size_t)(EXT2_MAX_SIZE - pos);

	was = inode;
	while (count > 0)
	{
		uint32_t off = (uint32_t)(pos % v->block_size);
		size_t chunk = v->block_size - off;
		uint64_t at;
		uint32_t block;
		int fresh;

		if (chunk > count)
			chunk = count;
		ahead.want = (uint32_t)((off + count + v->block_size - 1) /
					v->block_size);
		ret = ext2_bmap(v, ino, &inode, pos / v->block_size, &ahead,
				&block, &fresh);
		/* What the block held before is never seen in the file. */
		if (ret == 0 && fresh && chunk < v->block_size)
			ret = ext2_zero_block(v, block);
		if (ret != 0)
			break;
		at = ext2_block_pos(v, block) + off;
		if (from && run && at != run_pos + run)
		{
			err = put(v, run_pos, from + *done, run);
			if (err != 0)
				break;
			*done += run;
			run = 0;
		}
		if (run == 0)
			run_pos = at;
		run += chunk;
		pos += chunk;
		count -= chunk;
	}
	ext2_put_ahead(v, &ahead);
	/* What has its blocks is written, even if the next ones had none. */
	if (err == 0 && from && run)
		err = put(v, run_pos, from + *done, run);
	if (err == 0)
		*done += run;
	else
		ret = err;
	pos = (uint64_t)offset + *done;
	if ((flags & EXT2_WRITE_INODE) && (*done > 0 || ret == 0))
	{
		if (pos > ext2_inode_size(&inode) && *done > 0)
		{
			err = ext2_set_size(v, &inode, pos);
			if (err != 0)
			{
				*done = 0;
				ret = err;
			}
		}
		inode.i_mtime = ext2_now();
		inode.i_ctime = inode.i_mtime;
	}
	/* Within a second, one more write of the same blocks changes nothing. */
	if (memcmp(&inode, &was, sizeof(inode)) != 0)
	{
		err = ext2_write_inode_data(v, ino, &inode);
		if (err != 0)
		{
			*done = 0;
			ret = err;
		}
	}
	return *done > 0 ? 0 : ret;
}

int ext2_file_write(struct ext2_vol *v, uint32_t ino, const void *buf,
		    size_t count, size_t *done, off_t offset)
{
	if (!done || offset < 0 || (count > 0 && !buf))
		return -EINVAL;
	*done = 0;
	if (count == 0)
		return 0;
	return ext2_write_blocks(v, ino, buf, count, done, offset,
				 EXT2_WRITE_INODE);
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
int ext2_free_from(struct ext2_vol *v, struct ext2_inode *inode,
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
			ret = ext2_bmap(v, ino, &inode, length / v->block_size, NULL,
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
	err = ext2_write_inode_data(v, ino, &inode);
	return ret != 0 ? ret : err;
}

static int ext2_swap_lba(void *ctx, uint64_t index, uint64_t *lba)
{
	struct ext2_swap_file *file = ctx;
	uint32_t block = 0;
	int ret = ext2_bmap(file->v, file->ino, &file->inode, index, NULL, &block,
			    NULL);

	if (ret == 0)
		*lba = block ? ext2_block_pos(file->v, block) / EXT2_SECTOR_SIZE : 0;
	return ret;
}

int ext2_swap_extents(struct ext2_vol *v, uint32_t ino,
		      struct ir0_swap_extents *out)
{
	struct ext2_swap_file file = { .v = v, .ino = ino };
	struct ir0_swap_file map = { .lba = ext2_swap_lba, .ctx = &file };
	int ret = ext2_read_inode(v, ino, &file.inode);

	if (ret != 0)
		return ret;
	if (!S_ISREG(file.inode.i_mode))
		return -EINVAL;
	map.blocks = ext2_inode_size(&file.inode) / v->block_size;
	map.block_sectors = v->block_size / EXT2_SECTOR_SIZE;
	return ir0_swap_extents_build(out, &map);
}

int ext2_iread(struct inode *inode, void *buf, size_t count,
		      size_t *done, off_t offset)
{
	return ext2_file_read(ext2_vol_of(inode), (uint32_t)inode->i_ino, buf,
			      count, done, offset);
}

int ext2_iwrite(struct inode *inode, const void *buf, size_t count,
		       size_t *done, off_t offset)
{
	return ext2_file_write(ext2_vol_of(inode), (uint32_t)inode->i_ino, buf,
			       count, done, offset);
}

static int ext2_ireserve(struct inode *inode, size_t count, size_t *done,
			 off_t offset)
{
	return ext2_write_blocks(ext2_vol_of(inode), (uint32_t)inode->i_ino, NULL,
				 count, done, offset, EXT2_WRITE_INODE);
}

static int ext2_iwritepage(struct inode *inode, const void *buf, size_t count,
			   off_t offset)
{
	size_t done;
	int ret = ext2_write_blocks(ext2_vol_of(inode), (uint32_t)inode->i_ino,
				    buf, count, &done, offset, 0);

	return ret == 0 && done < count ? -ENOSPC : ret;
}

int ext2_itruncate(struct inode *inode, size_t length)
{
	return ext2_file_truncate(ext2_vol_of(inode), (uint32_t)inode->i_ino,
				  length);
}

static int ext2_imap_swap_extents(struct inode *inode,
				  struct ir0_swap_extents *out, dev_t *dev)
{
	struct ext2_vol *v = ext2_vol_of(inode);

	*dev = v->dev;
	return ext2_swap_extents(v, (uint32_t)inode->i_ino, out);
}

const struct inode_io_operations ext2_io_ops = {
	.page_cache = true,
	.own_locks = true,
	.read = ext2_iread,
	.write = ext2_iwrite,
	.reserve = ext2_ireserve,
	.writepage = ext2_iwritepage,
	.truncate = ext2_itruncate,
	.map_swap_extents = ext2_imap_swap_extents,
};

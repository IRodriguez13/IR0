/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: inode.c
 * Description: ext2: inodes and their attributes.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "ext2.h"
#include <ir0/errno.h>
#include <string.h>

/* Larger needs EXT2_FEATURE_RO_COMPAT_LARGE_FILE. */
#define EXT2_SMALL_FILE_MAX 0x7FFFFFFFULL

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

int ext2_write_inode_data(struct ext2_vol *v, uint32_t ino,
			  const struct ext2_inode *in)
{
	struct ext2_inode disk;
	int ret;

	mutex_lock(&v->inode_lock);
	ret = ext2_read_inode(v, ino, &disk);
	if (ret == 0)
	{
		disk.i_size = in->i_size;
		disk.i_size_high = in->i_size_high;
		disk.i_blocks = in->i_blocks;
		memcpy(disk.i_block, in->i_block, sizeof(disk.i_block));
		disk.i_mtime = in->i_mtime;
		disk.i_ctime = in->i_ctime;
		/* Its entries changed and the hashed index, if any, did not. */
		if (S_ISDIR(disk.i_mode))
			disk.i_flags &= ~EXT2_INDEX_FL;
		ret = ext2_write_inode(v, ino, &disk);
	}
	mutex_unlock(&v->inode_lock);
	return ret;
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

int ext2_set_size(struct ext2_vol *v, struct ext2_inode *inode,
			 uint64_t size)
{
	int ret = 0;

	if (size > EXT2_SMALL_FILE_MAX &&
	    !(v->super.s_feature_ro_compat & EXT2_FEATURE_RO_COMPAT_LARGE_FILE))
	{
		if (v->super.s_rev_level == 0)
			return -EFBIG;
		mutex_lock(&v->alloc_lock);
		v->super.s_feature_ro_compat |= EXT2_FEATURE_RO_COMPAT_LARGE_FILE;
		ret = ext2_write_super(v, 0);
		mutex_unlock(&v->alloc_lock);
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
int ext2_block_valid(const struct ext2_vol *v, uint32_t block)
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

uint64_t ext2_slot_pos(const struct ext2_vol *v, uint32_t table,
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
	      uint64_t index, struct ext2_ahead *ahead, uint32_t *block,
	      int *fresh)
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
			if (!ahead)
				return 0;
			ret = ext2_alloc_block(v, ext2_goal(v, ino, inode, table,
							    slot[level]),
					       ahead, &next);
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

int ext2_stat_inode(struct ext2_vol *v, uint32_t ino, stat_t *st)
{
	struct ext2_inode inode;
	int ret = ext2_read_inode(v, ino, &inode);

	if (ret != 0)
		return ret;
	memset(st, 0, sizeof(*st));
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
	int ret;

	if (!ext2_block_valid(v, inode->i_file_acl))
		return;
	mutex_lock(&v->inode_lock);
	ret = ext2_dev_read(v, pos, &users, sizeof(users));
	if (ret == 0 && users > 0)
	{
		users--;
		ret = ext2_dev_write(v, pos, &users, sizeof(users));
	}
	mutex_unlock(&v->inode_lock);
	if (ret == 0 && users == 0)
		ext2_free_blocks(v, inode->i_file_acl, 1);
}

void ext2_delete_inode(struct ext2_vol *v, uint32_t ino,
		       struct ext2_inode *inode)
{
	int directory = S_ISDIR(inode->i_mode);
	uint16_t mode = inode->i_mode;

	/* Before the number can be another directory's. */
	if (directory)
		ext2_dir_forget(v, ino);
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

/* What @ia names on inode @ino, and its change time (Linux ext2_setattr()). */
int ext2_setattr_ino(struct ext2_vol *v, uint32_t ino,
			    struct ext2_inode *inode, const struct iattr *ia)
{
	uid_t owner = inode->i_uid | (uid_t)inode->i_uid_high << 16;
	gid_t group = inode->i_gid | (gid_t)inode->i_gid_high << 16;

	if (ia->ia_valid & ATTR_UID)
		owner = ia->ia_uid;
	if (ia->ia_valid & ATTR_GID)
		group = ia->ia_gid;
	ext2_set_owner(inode, owner, group);
	if (ia->ia_valid & ATTR_MODE)
		inode->i_mode = (uint16_t)((inode->i_mode & S_IFMT) | (ia->ia_mode & 07777));
	if (ia->ia_valid & ATTR_ATIME)
		inode->i_atime = (uint32_t)ia->ia_atime.tv_sec;
	if (ia->ia_valid & ATTR_MTIME)
		inode->i_mtime = (uint32_t)ia->ia_mtime.tv_sec;
	inode->i_ctime = ext2_now();
	return ext2_write_inode(v, ino, inode);
}

struct ext2_vol *ext2_vol_of(const struct inode *inode)
{
	return inode->i_sb->s_fs_info;
}

int ext2_istat(struct inode *inode, stat_t *st)
{
	return ext2_stat_inode(ext2_vol_of(inode), (uint32_t)inode->i_ino, st);
}

void ext2_ievict(struct inode *inode)
{
	struct ext2_vol *v = ext2_vol_of(inode);
	uint32_t ino = (uint32_t)inode->i_ino;
	struct ext2_inode disk;

	if (ext2_read_inode(v, ino, &disk) == 0 && disk.i_links_count == 0 &&
	    disk.i_dtime == 0)
		ext2_delete_inode(v, ino, &disk);
}

int ext2_isetattr(struct inode *inode, const struct iattr *ia)
{
	struct ext2_vol *v = ext2_vol_of(inode);
	uint32_t ino = (uint32_t)inode->i_ino;
	struct ext2_inode disk;
	int ret;

	mutex_lock(&v->inode_lock);
	ret = ext2_read_inode(v, ino, &disk);
	if (ret == 0)
		ret = ext2_setattr_ino(v, ino, &disk, ia);
	mutex_unlock(&v->inode_lock);
	return ret;
}

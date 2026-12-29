/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: ext2.h
 * Description: ext2 on-disk format and the interface between its parts
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <fs/vfs.h>
#include <ir0/inode.h>
#include <ir0/mutex.h>
#include <ir0/stat.h>
#include <ir0/types.h>
#include <ir0/vfs_backend.h>
#include <stddef.h>
#include <stdint.h>

#define EXT2_SUPER_MAGIC  0xEF53
#define EXT2_SUPER_OFFSET 1024U
#define EXT2_ROOT_INO     2U
#define EXT2_GOOD_OLD_FIRST_INO  11U
#define EXT2_GOOD_OLD_INODE_SIZE 128U
#define EXT2_LINK_MAX     32000U
#define EXT2_NAME_MAX     255U

#define EXT2_VALID_FS 0x0001 /* s_state: unmounted cleanly */

#define EXT2_FEATURE_INCOMPAT_FILETYPE      0x0002U
#define EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER 0x0001U
#define EXT2_FEATURE_RO_COMPAT_LARGE_FILE   0x0002U

#define EXT2_INDEX_FL 0x00001000U /* i_flags: a hashed directory */

/* i_block: direct blocks, then one, two and three levels of tables. */
#define EXT2_NDIR_BLOCKS 12U
#define EXT2_N_BLOCKS    15U
/* A shorter symlink target is in i_block itself. */
#define EXT2_FAST_SYMLINK_MAX (EXT2_N_BLOCKS * 4U)

#define EXT2_SECTOR_SIZE 512U
/* Blocks of 1, 2 or 4 KiB. */
#define EXT2_MAX_LOG_BLOCK 2U
#define EXT2_MAX_BLOCK_SIZE (1024U << EXT2_MAX_LOG_BLOCK)

struct ext2_super
{
	uint32_t s_inodes_count;
	uint32_t s_blocks_count;
	uint32_t s_r_blocks_count;
	uint32_t s_free_blocks_count;
	uint32_t s_free_inodes_count;
	uint32_t s_first_data_block;
	uint32_t s_log_block_size;
	uint32_t s_log_frag_size;
	uint32_t s_blocks_per_group;
	uint32_t s_frags_per_group;
	uint32_t s_inodes_per_group;
	uint32_t s_mtime;
	uint32_t s_wtime;
	uint16_t s_mnt_count;
	uint16_t s_max_mnt_count;
	uint16_t s_magic;
	uint16_t s_state;
	uint16_t s_errors;
	uint16_t s_minor_rev_level;
	uint32_t s_lastcheck;
	uint32_t s_checkinterval;
	uint32_t s_creator_os;
	uint32_t s_rev_level;
	uint16_t s_def_resuid;
	uint16_t s_def_resgid;
	uint32_t s_first_ino;
	uint16_t s_inode_size;
	uint16_t s_block_group_nr;
	uint32_t s_feature_compat;
	uint32_t s_feature_incompat;
	uint32_t s_feature_ro_compat;
} __attribute__((packed));

struct ext2_group
{
	uint32_t bg_block_bitmap;
	uint32_t bg_inode_bitmap;
	uint32_t bg_inode_table;
	uint16_t bg_free_blocks_count;
	uint16_t bg_free_inodes_count;
	uint16_t bg_used_dirs_count;
	uint16_t bg_pad;
	uint32_t bg_reserved[3];
};

struct ext2_inode
{
	uint16_t i_mode;
	uint16_t i_uid;
	uint32_t i_size;
	uint32_t i_atime;
	uint32_t i_ctime;
	uint32_t i_mtime;
	uint32_t i_dtime;
	uint16_t i_gid;
	uint16_t i_links_count;
	uint32_t i_blocks; /* in sectors, tables included */
	uint32_t i_flags;
	uint32_t i_osd1;
	uint32_t i_block[EXT2_N_BLOCKS];
	uint32_t i_generation;
	uint32_t i_file_acl;
	uint32_t i_size_high; /* regular files; i_dir_acl of a directory */
	uint32_t i_faddr;
	uint32_t i_osd2_frag;
	uint16_t i_uid_high;
	uint16_t i_gid_high;
	uint32_t i_osd2_reserved;
};

_Static_assert(sizeof(struct ext2_inode) == 128, "ext2 inode is 128 bytes");
_Static_assert(sizeof(struct ext2_group) == 32, "ext2 group is 32 bytes");

struct ext2_dirent
{
	uint32_t inode; /* 0: free room */
	uint16_t rec_len;
	uint8_t name_len;
	uint8_t file_type;
	char name[];
} __attribute__((packed));

/*
 * A mounted volume. The VFS locks the names of a directory and the data of a
 * file with the i_data_sem of each, and the attributes with the i_mutex
 * (own_locks). What those share has a lock here; none is taken inside another.
 */
struct ext2_vol
{
	dev_t dev;
	uint32_t block_size;
	uint32_t ptrs;	      /* block numbers in a block */
	uint32_t inode_size;
	uint32_t groups;
	uint32_t overhead;    /* blocks that never hold files */
	int dirtied;	      /* the medium says it is mounted */
	uint16_t clean_state; /* s_state to leave at umount */
	struct ext2_super super;
	struct ext2_group *group;
	struct super_block *sb; /* the VFS mount */
	/* The bitmaps, @super, @group and @dirtied. */
	struct mutex alloc_lock;
	/* An inode on the medium, from its read to its write. */
	struct mutex inode_lock;
	/* @dirs: the names of the directories used last. */
	struct mutex dir_lock;
	struct ext2_dir_cache *dirs; /* dir.c */
};

/* super.c */
/* Copy @len bytes from or to byte @pos of the volume. 0, -EIO or -ENOMEM. */
int ext2_dev_read(struct ext2_vol *v, uint64_t pos, void *buf, size_t len);
/* The contents of a file: see bdev_read_direct(). */
int ext2_data_read(struct ext2_vol *v, uint64_t pos, void *buf, size_t len);
int ext2_dev_write(struct ext2_vol *v, uint64_t pos, const void *buf,
		   size_t len);
/* The contents of a file: see bdev_write_direct(). */
int ext2_data_write(struct ext2_vol *v, uint64_t pos, const void *buf,
		    size_t len);
int ext2_zero_block(struct ext2_vol *v, uint32_t block);
/* The superblock, and the descriptor of @group, to the medium. alloc_lock held. */
int ext2_write_super(struct ext2_vol *v, uint32_t group);
uint32_t ext2_now(void);

static inline uint64_t ext2_block_pos(const struct ext2_vol *v, uint32_t block)
{
	return (uint64_t)block * v->block_size;
}

/* balloc.c */
/*
 * Blocks taken at once for who writes: @count from @block on are in no file
 * yet, and the next time up to @want are taken, 1 or more. Who has it gives
 * back what is left (ext2_put_ahead()).
 */
struct ext2_ahead
{
	uint32_t block;
	uint32_t count;
	uint32_t want;
};

/*
 * A free block, of @ahead or the nearest after @goal there is; its contents
 * are stale.
 */
int ext2_alloc_block(struct ext2_vol *v, uint32_t goal, struct ext2_ahead *ahead,
		     uint32_t *block);
void ext2_put_ahead(struct ext2_vol *v, struct ext2_ahead *ahead);
void ext2_free_blocks(struct ext2_vol *v, uint32_t block, uint32_t count);
int ext2_alloc_inode(struct ext2_vol *v, uint32_t parent, int directory,
		     uint32_t *ino);
void ext2_free_inode(struct ext2_vol *v, uint32_t ino, int directory);

/* inode.c */
int ext2_read_inode(struct ext2_vol *v, uint32_t ino, struct ext2_inode *out);
int ext2_write_inode(struct ext2_vol *v, uint32_t ino,
		     const struct ext2_inode *in);
/* Of @in only what the data of the file changes: its size, blocks and times. */
int ext2_write_inode_data(struct ext2_vol *v, uint32_t ino,
			  const struct ext2_inode *in);
/* ext2_write_inode() of a new inode: clears what a large one has after it. */
int ext2_init_inode(struct ext2_vol *v, uint32_t ino,
		    const struct ext2_inode *in);
uint64_t ext2_inode_size(const struct ext2_inode *inode);
/*
 * The block of @inode, number @ino, that holds its block @index; 0: a hole.
 * With @ahead a hole gets a block: *@fresh says that its contents are stale.
 * @inode changes in memory only.
 */
int ext2_bmap(struct ext2_vol *v, uint32_t ino, struct ext2_inode *inode,
	      uint64_t index, struct ext2_ahead *ahead, uint32_t *block,
	      int *fresh);
int ext2_file_read(struct ext2_vol *v, uint32_t ino, void *buf, size_t count,
		   size_t *done, off_t offset);
int ext2_file_write(struct ext2_vol *v, uint32_t ino, const void *buf,
		    size_t count, size_t *done, off_t offset);
int ext2_file_truncate(struct ext2_vol *v, uint32_t ino, uint64_t length);
int ext2_stat_inode(struct ext2_vol *v, uint32_t ino, stat_t *st);
/* Where on the disk a file with no holes is, for swapon(2). */
int ext2_swap_extents(struct ext2_vol *v, uint32_t ino,
		      struct ir0_swap_extents *out);
/* Free the file @ino, which has no link and no user, with its blocks. */
void ext2_delete_inode(struct ext2_vol *v, uint32_t ino,
		       struct ext2_inode *inode);
struct ext2_vol *ext2_vol_of(const struct inode *inode);
int ext2_istat(struct inode *inode, stat_t *st);
int ext2_isetattr(struct inode *inode, const struct iattr *ia);
int ext2_set_size(struct ext2_vol *v, struct ext2_inode *inode,
			 uint64_t size);
int ext2_block_valid(const struct ext2_vol *v, uint32_t block);
uint64_t ext2_slot_pos(const struct ext2_vol *v, uint32_t table,
			      uint32_t slot);

/* dir.c */
int ext2_dir_find(struct ext2_vol *v, uint32_t dir, const char *name,
		  size_t len, uint32_t *ino);
int ext2_dir_add(struct ext2_vol *v, uint32_t dir, const char *name,
		 uint32_t child, mode_t mode);
int ext2_dir_remove(struct ext2_vol *v, uint32_t dir, const char *name);
/* Write the first block of directory @dir, @inode in memory: "." and "..". */
int ext2_dir_init(struct ext2_vol *v, uint32_t dir, struct ext2_inode *inode,
		  uint32_t parent);
int ext2_dir_set(struct ext2_vol *v, uint32_t dir, const char *name,
		 uint32_t child, mode_t mode);
/* 0 when @dir holds only "." and "..", else -ENOTEMPTY or an I/O error. */
int ext2_dir_empty(struct ext2_vol *v, uint32_t dir);
int ext2_dir_list(struct ext2_vol *v, uint32_t dir, struct vfs_dirent *entries,
		  int max);
/* Drop the in-memory index of @dir, which changed or goes. */
void ext2_dir_forget(struct ext2_vol *v, uint32_t dir);
/* And those of the whole volume, which is going away. */
void ext2_dir_cache_free(struct ext2_vol *v);
int ext2_ireaddir(struct inode *dir, struct vfs_dirent *entries, int max);

/* namei.c */
int ext2_new_inode(struct ext2_vol *v, uint32_t parent, mode_t mode,
		   uint16_t nlink, dev_t rdev, const char *target,
		   uint32_t *out);
int ext2_create_in(struct ext2_vol *v, uint32_t parent, const char *name,
		   mode_t mode, dev_t rdev, const char *target);
mode_t ext2_masked(mode_t mode);
int ext2_readlink_ino(struct ext2_vol *v, uint32_t ino, char *buf,
		      size_t buflen);
int ext2_unlink_in(struct ext2_vol *v, uint32_t parent, const char *name);
int ext2_rmdir_in(struct ext2_vol *v, uint32_t parent, const char *name);
/* @nameless: a file without a link may have its first one (O_TMPFILE). */
int ext2_add_link(struct ext2_vol *v, uint32_t ino, uint32_t dir,
		  const char *name, int nameless);
int ext2_rename_in(struct ext2_vol *v, uint32_t old_dir, const char *old_name,
		   uint32_t new_dir, const char *new_name);
int ext2_setattr_ino(struct ext2_vol *v, uint32_t ino, struct ext2_inode *inode,
		     const struct iattr *ia);
void ext2_set_owner(struct ext2_inode *inode, uid_t uid, gid_t gid);

/* file.c */
int ext2_free_from(struct ext2_vol *v, struct ext2_inode *inode,
			  uint64_t keep);

/* The tables. */
extern const struct inode_operations ext2_inode_ops;
extern const struct inode_io_operations ext2_io_ops;
void ext2_ievict(struct inode *inode);

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: vfs_backend.h
 * Description: VFS ↔ filesystem backend contract (see docs/fs-vfs-contract.md).
 */

#pragma once

#include <stdbool.h>
#include <ir0/stat.h>
#include <ir0/swap.h>
#include <ir0/time.h>
#include <stddef.h>
#include <stdint.h>
#include <ir0/types.h>

/* Linux struct iattr: which attributes a setattr changes (ia_valid). */
#define ATTR_MODE 0x1u
#define ATTR_UID 0x2u
#define ATTR_GID 0x4u
#define ATTR_ATIME 0x10u
#define ATTR_MTIME 0x20u

struct file;
struct inode;
struct mmap_region;
struct path;
struct ns_cred;
struct ir0_statfs;
struct super_block;
struct poll_table_struct;
struct vfs_dirent;
struct vfs_file;

struct iattr {
	unsigned int ia_valid;
	mode_t ia_mode;		/* permission bits; the file type stays */
	uid_t ia_uid;
	gid_t ia_gid;
	struct timespec ia_atime;
	struct timespec ia_mtime;
};

/*
 * What a filesystem gives the VFS: a struct file_system_type (<fs/vfs.h>)
 * with three tables, none NULL, that every mount of it copies to its
 * super_block. All of it is about inodes, never paths: a filesystem does not
 * know where it is mounted.
 *
 * An inode names its mount (i_sb, whose s_fs_info is the filesystem's), the
 * file (i_ino) and what the filesystem keeps for it (i_private). A name is one
 * component of the directory inode it comes with, never "." or "..".
 *
 * All return 0 or a negative errno, one call at a time on a filesystem without
 * own_locks unless it says otherwise, with the permissions checked. An operation left out fails
 * as in Linux with what each comment says. A filesystem must not depend on
 * syscalls or on the state of the process.
 */

/* The filesystem as a whole and the life of its inodes. All optional. */
struct super_operations {
	/* Fill i_private of a new inode, @name of @dir (NULL: the root). */
	int (*open_inode)(struct inode *inode, struct inode *dir,
			  const char *name);
	/* The inode goes: free i_private. */
	void (*free_inode)(struct inode *inode);
	/*
	 * Free the file, whose link count is 0, when its last reference goes
	 * (inode_orphan() in <ir0/inode.h>). Before free_inode.
	 */
	void (*evict_inode)(struct inode *inode);
	/* statfs(2), @buf zeroed. Without it: an empty filesystem. */
	int (*statfs)(struct super_block *sb, struct ir0_statfs *buf);
	/*
	 * @sb becomes read-only, with nothing left to write but its superblock,
	 * or writable again (Linux reconfigure). Without it the VFS flag is all.
	 */
	int (*remount)(struct super_block *sb, int rdonly);
};

/*
 * Which names are one, where that is not the same bytes (Linux struct
 * dentry_operations). Called in an RCU reader or with a spinlock: they only
 * look at the names, which end by their length.
 */
struct dentry_operations {
	/* Equal for names that are one. */
	unsigned int (*d_hash)(const char *name, size_t len);
	bool (*d_compare)(const char *a, size_t alen, const char *b,
			  size_t blen);
};

/* Names and attributes. */
struct inode_operations {
	/*
	 * These calls, and evict_inode and free_inode, need only what the VFS
	 * gives them: the i_data_sem of the directory, shared for lookup and
	 * readdir, exclusive for what changes its names; of both directories in
	 * a rename; of a directory that is removed, replaced or changes parent.
	 * What files share in the filesystem has its own lock, taken inside.
	 * Without it there is one call at a time on the filesystem.
	 */
	bool own_locks;
	/*
	 * Fill @st for the entry @name of @dir; st_ino names the inode.
	 * -ENOENT when there is none, -ENOTDIR when @dir is no directory.
	 */
	int (*lookup)(struct inode *dir, const char *name, stat_t *st);
	/* Works on every inode lookup returns, directories included. */
	int (*stat)(struct inode *inode, stat_t *buf);
	/*
	 * Change what @ia->ia_valid names and the change time; -ENOSYS for
	 * what the filesystem cannot keep. Without it: it keeps none.
	 */
	int (*setattr)(struct inode *inode, const struct iattr *ia);
	/* The number of entries put in @entries. Not a directory: -ENOTDIR. */
	int (*readdir)(struct inode *dir, struct vfs_dirent *entries, int max);
	/*
	 * Change @dir. The VFS checked that the name is free, or that the
	 * caller may remove it. Without one: EPERM, EACCES for create.
	 */
	int (*create)(struct inode *dir, const char *name, mode_t mode);
	int (*mkdir)(struct inode *dir, const char *name, mode_t mode);
	int (*mknod)(struct inode *dir, const char *name, mode_t mode,
		     dev_t rdev);
	int (*symlink)(struct inode *dir, const char *name, const char *target);
	int (*unlink)(struct inode *dir, const char *name);
	int (*rmdir)(struct inode *dir, const char *name);
	/*
	 * Same filesystem. @new_name may exist: another file of the same kind,
	 * checked by the VFS, or an empty directory. It is replaced, and at no
	 * time missing: a failure leaves the old file or the new one there.
	 */
	int (*rename)(struct inode *old_dir, const char *old_name,
		      struct inode *new_dir, const char *new_name);
	/* One more name for @inode, open or not: link(2), linkat(2). */
	int (*link)(struct inode *inode, struct inode *dir, const char *name);
	/*
	 * A regular file with no name, link count 0 and @mode, the umask
	 * applied, on the filesystem of @dir; fills @st. evict_inode frees it
	 * unless link named it. Without it O_TMPFILE is EOPNOTSUPP.
	 */
	int (*tmpfile)(struct inode *dir, mode_t mode, stat_t *st);
	/* The target of the symlink. Without it: EINVAL. */
	int (*readlink)(struct inode *inode, char *buf, size_t buflen);
	/*
	 * A magic link (Linux nd_jump_link()) leads to a file, whatever its text
	 * says: 0 with a reference in @to, or in *@file to an open file that is
	 * nowhere in the tree. 1: @link goes by its text. Under no lock.
	 */
	int (*jump_link)(struct inode *link, struct path *to, struct file **file);
	/* Extended attributes. Without them: EOPNOTSUPP. */
	int (*setxattr)(struct inode *inode, const char *name,
			const void *value, size_t size, int flags);
	ssize_t (*getxattr)(struct inode *inode, const char *name, void *value,
			    size_t size);
	ssize_t (*listxattr)(struct inode *inode, char *list, size_t size);
	int (*removexattr)(struct inode *inode, const char *name);
};

/*
 * The contents of a file (part of Linux file_operations and
 * address_space_operations; struct file_operations is of an open file of any
 * kind). read and write put the bytes done, fewer at the end, in *bytes_*.
 */
struct inode_io_operations {
	/*
	 * read takes the locks it needs: it reports what others own, the
	 * mappings of a process for one, whose mmap_lock comes before the
	 * lock the VFS holds over the other calls.
	 */
	bool unlocked_read;
	/*
	 * These calls need only what the VFS gives them: inode.i_data_sem, shared
	 * for read and exclusive for the others. Files are read and written at
	 * once, while names change; what files share in the filesystem has its
	 * own lock, taken inside that one.
	 */
	bool own_locks;
	/*
	 * The files are on a medium and change by these calls alone: what was
	 * read stays in the page cache, and read(2) takes it from there.
	 */
	bool page_cache;
	int (*read)(struct inode *inode, void *buf, size_t count,
		    size_t *bytes_read, off_t offset);
	int (*write)(struct inode *inode, const void *buf, size_t count,
		     size_t *bytes_written, off_t offset);
	/*
	 * Both or none, with page_cache: write(2) stays in the page cache and
	 * reaches the file later (Linux write_begin and writepages). reserve
	 * does all of a write but its data: blocks for the @count bytes, fewer
	 * in *@done when the disk is full, the size and the times; with @count
	 * 0, the times alone. writepage puts @count bytes in the file, blocks
	 * where it has none too, and neither the size nor the times change: a
	 * program may have set those since.
	 */
	int (*reserve)(struct inode *inode, size_t count, size_t *done,
		       off_t offset);
	int (*writepage)(struct inode *inode, const void *buf, size_t count,
			 off_t offset);
	/*
	 * In place of write, for files that judge a write by who opened the
	 * file as well: a program with more rights can be handed a descriptor
	 * and made to write to it.
	 */
	int (*write_opened)(struct inode *inode, const struct ns_cred *opener,
			    const void *buf, size_t count,
			    size_t *bytes_written, off_t offset);
	int (*truncate)(struct inode *inode, size_t length);
	/*
	 * The files are in memory already: set @vma->vm_ops, and mapping to
	 * @inode, to map those very pages, and count it in i_mmapped. Without it
	 * mappings have the page cache's.
	 */
	int (*mmap)(struct inode *inode, struct mmap_region *vma);
	/*
	 * fallocate(2), checked already: FALLOC_FL_* @mode, @len > 0.
	 * Without it: EOPNOTSUPP.
	 */
	int (*fallocate)(struct inode *inode, int mode, uint64_t offset,
			 uint64_t len);
	/* @f is open but for its inode; an error fails the open(2). */
	int (*open)(struct inode *inode, struct vfs_file *f);
	/* Without it: always ready. */
	unsigned int (*poll)(struct inode *inode, struct file *file,
			     struct vfs_file *f, struct poll_table_struct *pt);
	/* After a read(2) of @f, for a poll that waits for what comes next. */
	void (*read_done)(struct inode *inode, struct vfs_file *f);
	/*
	 * Give open(2) its descriptor, for a file whose open files are objects
	 * of the filesystem (nsfs). Under no lock.
	 */
	int (*open_fd)(struct inode *inode, int flags);
	/*
	 * Where on its disk, @dev, the blocks of a swap file are, with
	 * ir0_swap_extents_build(). Without it no file is a swap area.
	 */
	int (*map_swap_extents)(struct inode *inode,
				struct ir0_swap_extents *out, dev_t *dev);
};

/*
 * VFS path helpers (implemented in fs/vfs*.c) — syscalls must use these,
 * never backend-specific minix_* or fat_* symbols.
 *
 * vfs_pread / vfs_pwrite: explicit offset; does not advance vfs_file->pos.
 * vfs_truncate(path, length): permission-checked truncate.
 * vfs_stat: metadata must reflect on-disk/in-memory
 * state after truncate and close (no stale inode cache).
 * vfs_rename: inode_operations.rename; EPERM without it.
 * vfs_readdir: maps to getdents-style directory listing (DT_DIR/DT_REG).
 */

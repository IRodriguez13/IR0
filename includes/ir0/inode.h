/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: inode.h
 * Description: In-memory inodes and the inode cache (Linux fs/inode.c).
 *              Design: Documentation/ai_driven_dev/vfs-inodes.md.
 */

#pragma once

#include <ir0/atomic.h>
#include <ir0/errseq.h>
#include <ir0/stat.h>
#include <ir0/mutex.h>
#include <ir0/rcupdate.h>
#include <ir0/refcount.h>
#include <ir0/rwsem.h>
#include <ir0/types.h>
#include <ir0/vfs_backend.h>
#include <ir0/vfs_file.h>
#include <stddef.h>

/* The one inode of Linux anon_inodefs: eventfd, epoll, timerfd... */
#define ANON_INODE_INO 1

struct filemap;
struct ir0_task_cred;
struct pipe;
struct user_namespace;

/*
 * One mounted filesystem (Linux super_block). Bind mounts of it share it.
 * Backend state hangs off s_fs_info (file_system_type.fill_super sets it).
 * icache_lock guards s_inodes and s_orphans; the mount table lock guards s_count.
 */
struct super_block
{
	/* The operations of its type, never NULL (<ir0/vfs_backend.h>). */
	const struct super_operations *s_op;
	const struct inode_operations *i_op;
	const struct inode_io_operations *io_op;
	const struct dentry_operations *s_d_op; /* NULL: names are bytes */
	void *s_fs_info;
	unsigned int s_flags;
	dev_t s_dev;  /* st_dev of its files: the disk's, or 0:N without one */
	dev_t s_bdev; /* that disk for <ir0/buffer.h>, or 0 */
	int s_count;  /* mount entries using it */
	int s_inodes; /* cached inodes: umount is EBUSY while any is held */
	int s_orphans; /* of those, the ones without a name (I_ORPHAN) */
	/* Who may remount it: CAP_SYS_ADMIN there. Referenced. */
	struct user_namespace *s_user_ns;
	/* One rename between directories at a time: the tree stays one. */
	struct mutex s_vfs_rename_mutex;
	/* One call at a time, without own_locks; the depth is the holder's. */
	struct mutex s_ops_lock;
	int s_ops_depth;
	atomic_t s_writers; /* through any mount, as vfs_mount.mnt_writers */
	struct rcu_head s_rcu;
	int s_detached; /* a mount of it left the tables */
	ino_t s_root_ino; /* the root directory; 0 for one without a number */
	/* Generated files: the path of the root, NULL for "" (<ir0/libfs.h>). */
	const char *s_root_name;
};

/*
 * s_flags: the filesystem can change behind the VFS (a host share), so a
 * name is looked up again every time (Linux v9fs without a cache).
 */
#define SB_NOCACHE 1u
/* Read-only on every mount of it (Linux SB_RDONLY). */
#define SB_RDONLY 2u

/* i_state: the last name is gone; the last iput() evicts the file. */
#define I_ORPHAN 1u
/* i_state: an O_TMPFILE file without O_EXCL: linkat(2) may name it. */
#define I_LINKABLE 2u
/*
 * i_state: a swap area is in it (Linux S_SWAPFILE), so nobody writes or removes
 * it. inode_set_swapfile() changes it with i_data_sem held exclusive; whoever
 * changes the data or the size looks at it under the same lock.
 */
#define I_SWAPFILE 4u

/* i_search: the bit, below a count of the changes of mode or ACL. */
#define INODE_SEARCH_ALL 1

/*
 * One file of one filesystem with inode operations, named
 * by (i_sb, i_ino). The backend stays the owner of the metadata.
 *
 * icache_lock (fs/inode.c) guards i_state and the hash, and the last reference
 * goes under it: what the hash holds has one. super_block.s_ops_lock or the filesystem's own locks
 * guard the backend data and i_private; i_mapping belongs to
 * mm/filemap, which holds one reference while the file is mapped.
 */
struct inode
{
	struct super_block *i_sb;
	ino_t i_ino;
	mode_t i_mode; /* file type, fixed for the inode's life */
	refcount_t i_count;
	atomic64_t i_version; /* a directory: how often its names changed */
	atomic_t i_writecount; /* > 0: open for writing; < 0: running */
	unsigned int i_state;
	struct filemap *i_mapping; /* made and dropped under i_map_mutex */
	atomic_t i_mmapped; /* regions that map it past the page cache */
	errseq_t i_wb_err; /* write backs of its pages that failed */
	void *i_private; /* backend per-file state (s_op->open_inode) */
	struct pipe *i_pipe; /* FIFO: the pipe while it is open (pipe_lock) */
	struct inode *i_next;
	struct rcu_head i_rcu; /* a walk may still look at i_mode, i_search */
	atomic_t i_search; /* inode_may_search() */
	/*
	 * Linux i_rwsem: one write(2) or truncate at a time, whole. Taken
	 * before mmap_lock and s_ops_lock.
	 */
	struct mutex i_mutex;
	/*
	 * One mapping of the file more or fewer, or one write back, at a time.
	 * After mmap_lock, before the locks of the filesystem and i_data_sem.
	 */
	struct mutex i_map_mutex;
	/*
	 * What the file holds: a read has it shared, whatever changes its data
	 * or its size exclusive (fs/inode.c takes it around the filesystem's
	 * own calls, mm/filemap around a page it moves). In a directory those
	 * are its names (Linux i_rwsem): fs/vfs_namei.c takes it, a directory
	 * before those below it. After mmap_lock and s_ops_lock; under it
	 * nothing takes either.
	 */
	struct rw_semaphore i_data_sem;
};

/*
 * The inode of the file @st describes on @sb, which has inode operations,
 * with one more reference, or NULL. A new inode gets its backend state
 * from s_op->open_inode, for name @name of directory @dir (NULL: the root
 * of @sb), whose names are locked since @st was resolved. st_ino 0 is a file
 * with no number (Linux new_inode() for proc's pid entries): every call makes
 * a new inode, never cached.
 */
struct inode *iget(struct super_block *sb, struct inode *dir, const char *name,
		   const stat_t *st);
/* The root directory of @sb, with one more reference, or NULL. */
struct inode *iget_root(struct super_block *sb);
/*
 * The file cached as number @from of @sb, if any, is number @to now: a
 * filesystem that numbers a file by where its entry is moved it. Under the
 * s_ops_lock, which keeps the returned inode alive until it is released.
 */
struct inode *inode_renumber(struct super_block *sb, ino_t from, ino_t to);
/*
 * May @cred search the directory @dir? That anyone may, on a filesystem that
 * changes its attributes only through this one's calls, stays known.
 */
int inode_may_search(struct inode *dir, const struct ir0_task_cred *cred);
/* Known to be a directory that anyone may search. In an RCU reader too. */
static inline int inode_search_all(const struct inode *dir)
{
	return atomic_read(&dir->i_search) & INODE_SEARCH_ALL;
}
void ihold(struct inode *inode);
/* How many references @inode has now. */
int inode_users(const struct inode *inode);

/* i_mutex of @inode, which may be NULL: a file that has no inode. */
static inline void inode_lock(struct inode *inode)
{
	if (inode)
		mutex_lock(&inode->i_mutex);
}

static inline void inode_unlock(struct inode *inode)
{
	if (inode)
		mutex_unlock(&inode->i_mutex);
}

/*
 * Give a reference back. The last one frees the file: not under the
 * i_data_sem of a directory.
 */
void iput(struct inode *inode);
/* How many inodes of @sb are cached, seen after what the caller wrote. */
int sb_inodes(const struct super_block *sb);

/*
 * A file is written or run, not both (Linux get_write_access() and
 * deny_write_access()). @who is 1 for a writer and -1 for a program: one more
 * of them, or -ETXTBSY while there is one of the others. @inode may be NULL.
 */
int inode_write_access(struct inode *inode, int who);
void inode_write_access_put(struct inode *inode, int who);
/*
 * Whether a file of @sb is open for writing or lives on without a name: @sb
 * cannot turn read-only (Linux sb_prepare_remount_readonly()).
 */
int inode_sb_busy(struct super_block *sb);
/* Whether @inode is a program that is running. */
int inode_text_busy(struct inode *inode);

/*
 * Backend unlink: the link count of file @ino of @sb reached 0. Returns the
 * inode when the VFS still holds it: it leaves the cache, and the backend
 * keeps the file and its blocks until s_op->evict_inode(inode). Returns NULL when
 * the backend frees it now. Its s_ops_lock keeps the returned inode alive
 * until it is released; without that lock (inode_operations.own_locks) only
 * whether it is NULL counts.
 */
struct inode *inode_orphan(struct super_block *sb, ino_t ino);
/* Set then clear i_state bits of @inode (I_ORPHAN, I_LINKABLE). */
void inode_state_change(struct inode *inode, unsigned int set,
			unsigned int clear);

/*
 * File I/O through an inode (its locks taken inside). They keep the
 * page cache coherent the way the path operations do.
 */
int inode_stat(struct inode *inode, stat_t *st);
/*
 * Linux get_next_ino(): an inode number for an object of no filesystem (a
 * pipe, a socket), never 0 or ANON_INODE_INO.
 */
ino_t get_next_ino(void);
int inode_read(struct inode *inode, void *buf, size_t count, size_t *done,
	       off_t offset);
/* @opener opened the file the write goes through. */
int inode_write(struct inode *inode, const struct ns_cred *opener,
		const void *buf, size_t count,
		size_t *done, off_t offset);
int inode_truncate(struct inode *inode, size_t length);
/*
 * fallocate(2) of @inode by its filesystem, -EOPNOTSUPP for one without;
 * the cached pages of its mappings see the new size or the punched zeros.
 */
int inode_fallocate(struct inode *inode, int mode, uint64_t offset, uint64_t len);
/* i_op->setattr; -ENOSYS when the backend has none. inode_lock() held. */
int inode_setattr(struct inode *inode, const struct iattr *ia);
/* The xattr hooks; -EOPNOTSUPP without them. To change one, inode_lock(). */
int inode_setxattr(struct inode *inode, const char *name, const void *value,
		   size_t size, int flags);
ssize_t inode_getxattr(struct inode *inode, const char *name, void *value,
		       size_t size);
ssize_t inode_listxattr(struct inode *inode, char *list, size_t size);
int inode_removexattr(struct inode *inode, const char *name);
/*
 * The regular file @inode begins to be a swap area, which holds a reference, or
 * ends: -EBUSY if it is one. No write is under way when this returns, and later
 * ones get -ETXTBSY.
 */
int inode_set_swapfile(struct inode *inode);
void inode_clear_swapfile(struct inode *inode);
/* io_op->map_swap_extents with the locks of a read; -EINVAL without it. */
int inode_map_swap_extents(struct inode *inode, struct ir0_swap_extents *out,
			   dev_t *dev);

/*
 * Directory operations of the VFS facade: the inode hook, or the error Linux has for a filesystem without it.
 */
struct vfs_dirent;
int inode_readdir(struct inode *dir, struct vfs_dirent *entries, int max);
int inode_create(struct inode *dir, const char *name, mode_t mode);
int inode_mkdir(struct inode *dir, const char *name, mode_t mode);
int inode_unlink(struct inode *dir, const char *name);
int inode_link(struct inode *inode, struct inode *dir, const char *name);
int inode_rmdir(struct inode *dir, const char *name);
int inode_rename(struct inode *old_dir, const char *old_name,
		 struct inode *new_dir, const char *new_name);
int inode_symlink(struct inode *dir, const char *name, const char *target);
int inode_readlink(struct inode *inode, char *buf, size_t buflen);
int inode_mknod(struct inode *dir, const char *name, mode_t mode, dev_t rdev);

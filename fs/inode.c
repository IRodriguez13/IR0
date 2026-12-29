/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: inode.c
 * Description: Inode cache, inode lifetime and inode I/O (Linux
 *              fs/inode.c iget_locked/iput/evict).
 */

#include <ir0/atomic.h>
#include <ir0/cred.h>
#include <ir0/errno.h>
#include <ir0/filemap.h>
#include <ir0/inode.h>
#include <ir0/libfs.h>
#include <ir0/kmem.h>
#include <ir0/spinlock.h>
#include <linux/xattr.h>
#include <string.h>
#include "vfs_internal.h"

#define ICACHE_BUCKETS 64
/* Linux FALLOC_FL_KEEP_SIZE and FALLOC_FL_PUNCH_HOLE. */
#define INODE_FALLOC_KEEP_SIZE 0x1
#define INODE_FALLOC_PUNCH_HOLE 0x2
#define INODE_ZERO_CHUNK 4096
/* name_ino(): the root's number (Linux PROC_ROOT_INO), and 32-bit FNV-1a. */
#define NAME_INO_ROOT 1U
#define NAME_INO_BASIS 2166136261U
#define NAME_INO_PRIME 16777619U

/*
 * The cached inodes. icache_lock guards the chains, i_state and the drop of a
 * last reference, so an inode found in a chain has one;
 * it is never held across backend I/O or together with filemap_lock.
 */
static struct inode *icache[ICACHE_BUCKETS];
static ir0_spinlock_t icache_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

static unsigned int icache_bucket(const struct super_block *sb, ino_t ino)
{
	uintptr_t h = ((uintptr_t)sb >> 4) ^ (uintptr_t)ino;

	return (unsigned int)(h % ICACHE_BUCKETS);
}

/* icache_lock held. */
static struct inode *icache_find(struct super_block *sb, ino_t ino)
{
	struct inode *inode;

	for (inode = icache[icache_bucket(sb, ino)]; inode; inode = inode->i_next)
	{
		if (inode->i_sb == sb && inode->i_ino == ino)
			return inode;
	}
	return NULL;
}

static void icache_unhash(struct inode *inode);

/*
 * icache_lock held. The cached inode for a file of type @mode numbered
 * @ino, or NULL. A cached inode of another type is a number the backend
 * freed and reused (a removed directory, a FAT slot): it leaves the hash
 * and lives on only for the references it still has.
 */
static struct inode *icache_find_type(struct super_block *sb, ino_t ino,
				      mode_t mode)
{
	struct inode *inode = icache_find(sb, ino);

	if (inode && inode->i_mode != (mode & S_IFMT))
	{
		icache_unhash(inode);
		inode = NULL;
	}
	return inode;
}

/* icache_lock held. */
static void icache_unhash(struct inode *inode)
{
	struct inode **link;

	link = &icache[icache_bucket(inode->i_sb, inode->i_ino)];
	for (; *link; link = &(*link)->i_next)
	{
		if (*link == inode)
		{
			*link = inode->i_next;
			inode->i_next = NULL;
			return;
		}
	}
}

/*
 * The number of generated file @inode, by its name (<ir0/libfs.h>): the same
 * each time, never that of the root.
 */
static ino_t name_ino(const struct inode *inode)
{
	uint32_t hash = NAME_INO_BASIS;
	const char *path;

	for (path = simple_name(inode); *path; path++)
		hash = (hash ^ (unsigned char)*path) * NAME_INO_PRIME;
	return hash > NAME_INO_ROOT ? hash : hash + NAME_INO_ROOT + 1;
}

struct inode *iget(struct super_block *sb, struct inode *dir, const char *name,
		   const stat_t *st)
{
	struct inode *inode;
	struct inode *fresh;
	unsigned long flags;
	if (!sb || !name || !st)
		return NULL;
	fresh = kcalloc(1, sizeof(*fresh));
	if (!fresh)
		return NULL;
	fresh->i_sb = sb;
	fresh->i_ino = st->st_ino;
	fresh->i_mode = st->st_mode & S_IFMT;
	refcount_set(&fresh->i_count, 1);
	mutex_init(&fresh->i_mutex);
	mutex_init(&fresh->i_map_mutex);
	init_rwsem(&fresh->i_data_sem);
	if (st->st_ino == 0)
	{
		/* Not numbered by its filesystem: one inode for each lookup. */
		if (sb->s_op->open_inode &&
		    sb->s_op->open_inode(fresh, dir, name) != 0)
		{
			kfree(fresh);
			return NULL;
		}
		if (inode_is_generated(fresh))
			fresh->i_ino = dir ? name_ino(fresh) : NAME_INO_ROOT;
		flags = ir0_spin_lock_irqsave(&icache_lock);
		sb->s_inodes++;
		ir0_spin_unlock_irqrestore(&icache_lock, flags);
		return fresh;
	}
	flags = ir0_spin_lock_irqsave(&icache_lock);
	inode = icache_find_type(sb, st->st_ino, st->st_mode);
	if (inode)
		ihold(inode);
	ir0_spin_unlock_irqrestore(&icache_lock, flags);
	if (inode)
	{
		kfree(fresh);
		return inode;
	}
	/* Backend per-file state: the names of @dir are locked, the file stays. */
	if (sb->s_op->open_inode &&
	    sb->s_op->open_inode(fresh, dir, name) != 0)
	{
		kfree(fresh);
		return NULL;
	}

	flags = ir0_spin_lock_irqsave(&icache_lock);
	inode = icache_find_type(sb, st->st_ino, st->st_mode);
	if (inode)
	{
		ihold(inode);
	}
	else
	{
		unsigned int b = icache_bucket(sb, fresh->i_ino);

		fresh->i_next = icache[b];
		icache[b] = fresh;
		sb->s_inodes++;
		inode = fresh;
		fresh = NULL;
	}
	ir0_spin_unlock_irqrestore(&icache_lock, flags);
	if (fresh && sb->s_op->free_inode)
		sb->s_op->free_inode(fresh);
	kfree(fresh);
	return inode;
}

struct inode *iget_root(struct super_block *sb)
{
	stat_t st = { .st_ino = sb->s_root_ino, .st_mode = S_IFDIR };

	return iget(sb, NULL, "", &st);
}

void ihold(struct inode *inode)
{
	if (inode)
		refcount_inc(&inode->i_count);
}

int inode_users(const struct inode *inode)
{
	return refcount_read(&inode->i_count);
}

/* For the calls on names and on data alike. */
static void sb_lock_ops(struct super_block *sb)
{
	if (!mutex_is_held(&sb->s_ops_lock))
		mutex_lock(&sb->s_ops_lock);
	sb->s_ops_depth++;
}

static void sb_unlock_ops(struct super_block *sb)
{
	if (--sb->s_ops_depth == 0)
		mutex_unlock(&sb->s_ops_lock);
}

void sb_ops_begin(struct super_block *sb)
{
	if (!sb->i_op->own_locks)
		sb_lock_ops(sb);
}

void sb_ops_end(struct super_block *sb)
{
	if (!sb->i_op->own_locks)
		sb_unlock_ops(sb);
}

/* Linux evict(): an unlinked file goes with its last reference. */
static void inode_evict(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	const struct super_operations *sop = sb->s_op;
	unsigned long flags;
	int unmounted;

	filemap_evict(inode);
	sb_ops_begin(sb);
	if ((inode->i_state & I_ORPHAN) && sop->evict_inode)
		sop->evict_inode(inode);
	if (sop->free_inode)
		sop->free_inode(inode);
	sb_ops_end(sb);
	/* Until here the inode keeps @sb. */
	flags = ir0_spin_lock_irqsave(&icache_lock);
	sb->s_inodes--;
	if (inode->i_state & I_ORPHAN)
		sb->s_orphans--;
	unmounted = sb->s_detached;
	ir0_spin_unlock_irqrestore(&icache_lock, flags);
	if (unmounted)
		vfs_reap_later();
}

/* Put a reference on @inode that is not the last one: false when it is. */
static bool iput_not_last(struct inode *inode)
{
	bool again;

	if (inode->i_state & I_ORPHAN)
		return filemap_put_orphan(inode);
	rcu_read_lock();
	if (!refcount_dec_not_one(&inode->i_count))
	{
		rcu_read_unlock();
		return false;
	}
	/*
	 * Its name went meanwhile, and the reference that is left may be that
	 * of the page cache, which nobody would put: do it as an orphan's.
	 */
	again = (READ_ONCE(inode->i_state) & I_ORPHAN) &&
		inode_users(inode) == 1 && refcount_inc_not_zero(&inode->i_count);
	rcu_read_unlock();
	return !again || filemap_put_orphan(inode);
}

void iput(struct inode *inode)
{
	unsigned long flags;
	int last;

	if (!inode || iput_not_last(inode))
		return;
	flags = ir0_spin_lock_irqsave(&icache_lock);
	last = refcount_dec_and_test(&inode->i_count);
	if (last)
		icache_unhash(inode);
	ir0_spin_unlock_irqrestore(&icache_lock, flags);
	if (!last)
		return;
	inode_evict(inode);
	kfree_rcu(inode, i_rcu);
}

/* Linux get_write_access() and deny_write_access(): one sign at a time. */
int inode_write_access(struct inode *inode, int who)
{
	int count;
	int seen;

	if (!inode)
		return 0;
	count = atomic_read(&inode->i_writecount);
	while (who > 0 ? count >= 0 : count <= 0)
	{
		seen = atomic_cmpxchg(&inode->i_writecount, count, count + who);
		if (seen == count)
			return 0;
		count = seen;
	}
	return -ETXTBSY;
}

void inode_write_access_put(struct inode *inode, int who)
{
	if (inode)
		atomic_add(-who, &inode->i_writecount);
}

/* icache_lock held. Files without a name keep their filesystem writable. */
static void inode_set_state(struct inode *inode, unsigned int state)
{
	inode->i_sb->s_orphans += !!(state & I_ORPHAN) -
				  !!(inode->i_state & I_ORPHAN);
	inode->i_state = state;
}

int sb_inodes(const struct super_block *sb)
{
	unsigned long flags = ir0_spin_lock_irqsave(&icache_lock);
	int n = sb->s_inodes;

	ir0_spin_unlock_irqrestore(&icache_lock, flags);
	return n;
}

int inode_sb_busy(struct super_block *sb)
{
	struct inode *inode;
	unsigned long flags;
	size_t i;
	int busy;

	flags = ir0_spin_lock_irqsave(&icache_lock);
	busy = sb->s_orphans > 0;
	for (i = 0; i < ICACHE_BUCKETS && !busy; i++)
	{
		for (inode = icache[i]; inode && !busy; inode = inode->i_next)
			busy = inode->i_sb == sb && atomic_read(&inode->i_writecount) > 0;
	}
	ir0_spin_unlock_irqrestore(&icache_lock, flags);
	return busy;
}

int inode_text_busy(struct inode *inode)
{
	return inode && atomic_read(&inode->i_writecount) < 0;
}

struct inode *inode_orphan(struct super_block *sb, ino_t ino)
{
	struct inode *inode;
	unsigned long flags;

	if (!sb)
		return NULL;
	flags = ir0_spin_lock_irqsave(&icache_lock);
	inode = icache_find(sb, ino);
	if (inode)
	{
		/* Nameless now: a new file reusing the number is another inode. */
		inode_set_state(inode, inode->i_state | I_ORPHAN);
		icache_unhash(inode);
	}
	ir0_spin_unlock_irqrestore(&icache_lock, flags);
	return inode;
}

struct inode *inode_renumber(struct super_block *sb, ino_t from, ino_t to)
{
	struct inode *inode;
	struct inode **slot;
	unsigned long flags;

	flags = ir0_spin_lock_irqsave(&icache_lock);
	inode = icache_find(sb, from);
	if (inode)
	{
		icache_unhash(inode);
		inode->i_ino = to;
		slot = &icache[icache_bucket(sb, to)];
		inode->i_next = *slot;
		*slot = inode;
	}
	ir0_spin_unlock_irqrestore(&icache_lock, flags);
	return inode;
}

void inode_state_change(struct inode *inode, unsigned int set,
			unsigned int clear)
{
	unsigned long flags;

	flags = ir0_spin_lock_irqsave(&icache_lock);
	inode_set_state(inode, (inode->i_state | set) & ~clear);
	ir0_spin_unlock_irqrestore(&icache_lock, flags);
}

/* One call at a time, for a filesystem that relies on it. */
static void inode_io_begin(struct inode *inode)
{
	if (!inode->i_sb->io_op->own_locks)
		sb_lock_ops(inode->i_sb);
}

static void inode_io_end(struct inode *inode)
{
	if (!inode->i_sb->io_op->own_locks)
		sb_unlock_ops(inode->i_sb);
}

/* Around a read of @inode: its data stays, and so does what the backend uses. */
static void inode_read_lock(struct inode *inode)
{
	inode_io_begin(inode);
	down_read(&inode->i_data_sem);
}

static void inode_read_unlock(struct inode *inode)
{
	up_read(&inode->i_data_sem);
	inode_io_end(inode);
}

/* Around a change of the data or size of @inode. */
static void inode_change_lock(struct inode *inode)
{
	inode_io_begin(inode);
	down_write(&inode->i_data_sem);
}

static void inode_change_unlock(struct inode *inode)
{
	up_write(&inode->i_data_sem);
	inode_io_end(inode);
}

/* Backend I/O of @inode without the page cache, between those. */
static int inode_raw_read(struct inode *inode, void *buf, size_t count,
			  size_t *done, off_t offset)
{
	const struct super_block *sb = inode->i_sb;

	if (!sb->io_op->read)
		return -ENOSYS;
	return sb->io_op->read(inode, buf, count, done, offset);
}

static int inode_raw_write(struct inode *inode, const void *buf, size_t count,
			   size_t *done, off_t offset)
{
	const struct super_block *sb = inode->i_sb;

	if (!sb->io_op->write)
		return -ENOSYS;
	return sb->io_op->write(inode, buf, count, done, offset);
}

static int inode_raw_stat(struct inode *inode, stat_t *st)
{
	const struct super_block *sb = inode->i_sb;
	int ret;

	if (!sb->i_op->stat)
		return -ENOSYS;
	ret = sb->i_op->stat(inode, st);
	if (ret == 0)
	{
		st->st_dev = inode->i_sb->s_dev;
		if (st->st_ino == 0)
			st->st_ino = inode->i_ino;
	}
	return ret;
}

int inode_stat(struct inode *inode, stat_t *st)
{
	int ret;

	if (!inode || !st)
		return -EINVAL;
	sb_ops_begin(inode->i_sb);
	ret = inode_raw_stat(inode, st);
	sb_ops_end(inode->i_sb);
	return ret;
}

int inode_read(struct inode *inode, void *buf, size_t count, size_t *done,
	       off_t offset)
{
	int ret;

	if (!inode)
		return -EINVAL;
	if (inode->i_sb->io_op->unlocked_read)
		return inode_raw_read(inode, buf, count, done, offset);
	inode_read_lock(inode);
	ret = inode_raw_read(inode, buf, count, done, offset);
	if (ret == 0 && done)
		filemap_sync_read(inode, buf, *done, offset);
	inode_read_unlock(inode);
	return ret;
}

/* The locks of a change of @inode held. */
static int inode_write_through(struct inode *inode, const struct ns_cred *opener,
			       const void *buf, size_t count, size_t *done,
			       off_t offset)
{
	const struct inode_io_operations *io = inode->i_sb->io_op;
	int ret = io->write_opened ?
			  io->write_opened(inode, opener, buf, count, done, offset) :
			  inode_raw_write(inode, buf, count, done, offset);

	if (ret == 0 && done)
		filemap_sync_write(inode, buf, *done, offset);
	return ret;
}

int inode_write(struct inode *inode, const struct ns_cred *opener,
		const void *buf, size_t count, size_t *done, off_t offset)
{
	size_t cached = 0;
	int ret = -ENOMEM;
	bool late;

	if (!inode)
		return -EINVAL;
	late = done && buf && count && offset >= 0 && filemap_write_begin(inode);
	inode_change_lock(inode);
	if (inode->i_state & I_SWAPFILE)
		ret = -ETXTBSY;
	else if (late)
		ret = filemap_write(inode, buf, count, &cached, offset);
	/* What has no memory to wait in goes to the file at once. */
	if (ret == -ENOMEM)
		ret = inode_write_through(inode, opener, (const char *)buf + cached,
					  count - cached, done,
					  offset + (off_t)cached);
	else if (done)
		*done = 0;
	inode_change_unlock(inode);
	if (cached == 0)
		return ret;
	/* What is in is an answer: the error comes with the next write. */
	*done = cached + (ret == 0 ? *done : 0);
	return 0;
}

/* What a punched hole reads as, a chunk at a time. */
static const char inode_zeros[INODE_ZERO_CHUNK];

int inode_fallocate(struct inode *inode, int mode, uint64_t offset, uint64_t len)
{
	const struct super_block *sb;
	stat_t st;
	int ret;

	if (!inode)
		return -EINVAL;
	sb = inode->i_sb;
	inode_change_lock(inode);
	if (inode->i_state & I_SWAPFILE)
		ret = -ETXTBSY;
	else
		ret = sb->io_op->fallocate ?
			      sb->io_op->fallocate(inode, mode, offset, len) :
			      -EOPNOTSUPP;
	if (ret == 0 && (mode & INODE_FALLOC_PUNCH_HOLE))
	{
		uint64_t done;

		for (done = 0; done < len; done += INODE_ZERO_CHUNK)
		{
			uint64_t n = len - done < INODE_ZERO_CHUNK ? len - done : INODE_ZERO_CHUNK;

			filemap_sync_write(inode, inode_zeros, (size_t)n, (off_t)(offset + done));
		}
	}
	else if (ret == 0 && !(mode & INODE_FALLOC_KEEP_SIZE) && sb->i_op->stat &&
		 sb->i_op->stat(inode, &st) == 0)
	{
		filemap_sync_truncate(inode, (size_t)st.st_size);
	}
	inode_change_unlock(inode);
	return ret;
}

/* The page cache's own I/O: vfs_pagecache_lock() and i_data_sem held. */
void vfs_pagecache_lock(struct inode *inode)
{
	inode_io_begin(inode);
}

void vfs_pagecache_unlock(struct inode *inode)
{
	inode_io_end(inode);
}

int vfs_pagecache_read(struct inode *inode, void *buf, size_t count,
		       off_t offset, size_t *done)
{
	return inode_raw_read(inode, buf, count, done, offset);
}

int vfs_pagecache_writepage(struct inode *inode, const void *buf, size_t count,
			    off_t offset)
{
	const struct inode_io_operations *io = inode->i_sb->io_op;
	size_t done = 0;

	return io->writepage ? io->writepage(inode, buf, count, offset) :
			       inode_raw_write(inode, buf, count, &done, offset);
}

int vfs_pagecache_reserve(struct inode *inode, size_t count, off_t offset,
			  size_t *done)
{
	return inode->i_sb->io_op->reserve(inode, count, done, offset);
}

int vfs_pagecache_size(struct inode *inode, size_t *size)
{
	stat_t st;
	int ret = inode_raw_stat(inode, &st);

	if (ret != 0)
		return ret;
	if (!S_ISREG(st.st_mode) || st.st_size < 0)
		return -ENODEV;
	*size = (size_t)st.st_size;
	return 0;
}

/* The names of @dir are not what they were: a listing of it is old. */
static void inode_inc_version(struct inode *dir)
{
	if (dir)
		atomic64_add(1, &dir->i_version);
}

/*
 * Call one inode hook, one at a time unless the filesystem has its own locks.
 * @none: what to return when the filesystem has no such hook, as the
 * vfs_*() of Linux fs/namei.c do. @changed: the directory whose names it
 * changes, or NULL.
 */
#define INODE_CALL(inode, changed, table, field, none, ...)		\
	do {								\
		struct super_block *sb;					\
		__typeof__(sb->table->field(__VA_ARGS__)) ret;		\
		if (!(inode) || !(inode)->i_sb)				\
			return -EINVAL;					\
		sb = (inode)->i_sb;					\
		if (!sb->table->field)					\
			return none;					\
		if (!sb->table->own_locks)				\
			sb_lock_ops(sb);				\
		ret = sb->table->field(__VA_ARGS__);			\
		inode_inc_version(changed);				\
		if (!sb->table->own_locks)				\
			sb_unlock_ops(sb);				\
		return ret;						\
	} while (0)

#define INODE_HOOK(inode, table, field, none, ...)			\
	INODE_CALL(inode, NULL, table, field, none, __VA_ARGS__)

#define DIR_HOOK(dir, field, none, ...)					\
	INODE_CALL(dir, dir, i_op, field, none, __VA_ARGS__)

/* After a change of the mode or the ACL of @inode, even one that failed. */
static void inode_search_changed(struct inode *inode)
{
	int old;

	if (!inode)
		return;
	do
		old = atomic_read(&inode->i_search);
	while (atomic_cmpxchg(&inode->i_search, old,
			      (old | INODE_SEARCH_ALL) + 1) != old);
}

static int inode_do_setattr(struct inode *inode, const struct iattr *ia)
{
	INODE_HOOK(inode, i_op, setattr, -ENOSYS, inode, ia);
}

int inode_setattr(struct inode *inode, const struct iattr *ia)
{
	int ret;

	if (!ia)
		return -EINVAL;
	ret = inode_do_setattr(inode, ia);
	inode_search_changed(inode);
	return ret;
}

static int inode_do_setxattr(struct inode *inode, const char *name,
			     const void *value, size_t size, int flags)
{
	INODE_HOOK(inode, i_op, setxattr, -EOPNOTSUPP,
		   inode, name, value, size, flags);
}

int inode_setxattr(struct inode *inode, const char *name, const void *value,
		   size_t size, int flags)
{
	int ret = inode_do_setxattr(inode, name, value, size, flags);

	inode_search_changed(inode);
	return ret;
}

ssize_t inode_getxattr(struct inode *inode, const char *name, void *value,
		       size_t size)
{
	INODE_HOOK(inode, i_op, getxattr, -EOPNOTSUPP,
		   inode, name, value, size);
}

int inode_may_search(struct inode *dir, const struct ir0_task_cred *cred)
{
	const mode_t all = S_IXUSR | S_IXGRP | S_IXOTH;
	const int seen = atomic_read_acquire(&dir->i_search);
	stat_t st;
	ssize_t acl;
	int ret;

	if (seen & INODE_SEARCH_ALL)
		return 0;
	ret = inode_stat(dir, &st);
	if (ret != 0)
		return ret;
	if (inode_permission(dir, cred, &st, ACCESS_EXEC) != 0)
		return -EACCES;
	if (!dir->i_sb->i_op->own_locks || (st.st_mode & all) != all)
		return 0;
	/* A change since @seen was read moved the count: then it is not set. */
	acl = inode_getxattr(dir, XATTR_NAME_POSIX_ACL_ACCESS, NULL, 0);
	if (acl == -ENODATA || acl == -EOPNOTSUPP)
		(void)atomic_cmpxchg(&dir->i_search, seen,
				     seen | INODE_SEARCH_ALL);
	return 0;
}

ssize_t inode_listxattr(struct inode *inode, char *list, size_t size)
{
	INODE_HOOK(inode, i_op, listxattr, -EOPNOTSUPP, inode, list, size);
}

int inode_removexattr(struct inode *inode, const char *name)
{
	INODE_HOOK(inode, i_op, removexattr, -EOPNOTSUPP, inode, name);
}

int inode_set_swapfile(struct inode *inode)
{
	int ret = -EBUSY;

	down_write(&inode->i_data_sem);
	if (!(inode->i_state & I_SWAPFILE))
	{
		inode_state_change(inode, I_SWAPFILE, 0);
		ihold(inode);
		ret = 0;
	}
	up_write(&inode->i_data_sem);
	return ret;
}

void inode_clear_swapfile(struct inode *inode)
{
	down_write(&inode->i_data_sem);
	inode_state_change(inode, 0, I_SWAPFILE);
	up_write(&inode->i_data_sem);
	iput(inode);
}

int inode_map_swap_extents(struct inode *inode, struct ir0_swap_extents *out,
			   dev_t *dev)
{
	INODE_HOOK(inode, io_op, map_swap_extents, -EINVAL, inode, out, dev);
}

int inode_truncate(struct inode *inode, size_t length)
{
	const struct super_block *sb;
	int ret;

	if (!inode)
		return -EINVAL;
	sb = inode->i_sb;
	if (!sb->io_op->truncate)
		return -EINVAL;
	inode_change_lock(inode);
	ret = (inode->i_state & I_SWAPFILE) ? -ETXTBSY :
	      sb->io_op->truncate(inode, length);
	if (ret == 0)
		filemap_sync_truncate(inode, length);
	inode_change_unlock(inode);
	return ret;
}

int inode_link(struct inode *inode, struct inode *dir, const char *name)
{
	INODE_CALL(inode, dir, i_op, link, -EPERM, inode, dir, name);
}

int inode_readdir(struct inode *dir, struct vfs_dirent *entries, int max)
{
	if (!entries || max <= 0)
		return -EINVAL;
	INODE_HOOK(dir, i_op, readdir, -ENOTDIR, dir, entries, max);
}

int inode_create(struct inode *dir, const char *name, mode_t mode)
{
	if (!name)
		return -EINVAL;
	DIR_HOOK(dir, create, -EACCES, dir, name, mode);
}

int inode_mkdir(struct inode *dir, const char *name, mode_t mode)
{
	if (!name)
		return -EINVAL;
	DIR_HOOK(dir, mkdir, -EPERM, dir, name, mode);
}

int inode_unlink(struct inode *dir, const char *name)
{
	if (!name)
		return -EINVAL;
	DIR_HOOK(dir, unlink, -EPERM, dir, name);
}

int inode_rmdir(struct inode *dir, const char *name)
{
	if (!name)
		return -EINVAL;
	DIR_HOOK(dir, rmdir, -EPERM, dir, name);
}

int inode_rename(struct inode *old_dir, const char *old_name,
		 struct inode *new_dir, const char *new_name)
{
	struct super_block *sb;
	int ret;

	if (!old_dir || !new_dir || !old_name || !new_name)
		return -EINVAL;
	if (!old_dir->i_sb)
		return -EINVAL;
	sb = old_dir->i_sb;
	if (!sb->i_op->rename)
		return -EPERM;
	sb_ops_begin(sb);
	ret = sb->i_op->rename(old_dir, old_name, new_dir, new_name);
	inode_inc_version(old_dir);
	inode_inc_version(new_dir);
	sb_ops_end(sb);
	return ret;
}

int inode_symlink(struct inode *dir, const char *name, const char *target)
{
	if (!name || !target)
		return -EINVAL;
	DIR_HOOK(dir, symlink, -EPERM, dir, name, target);
}

int inode_readlink(struct inode *inode, char *buf, size_t buflen)
{
	if (!buf || buflen == 0)
		return -EINVAL;
	INODE_HOOK(inode, i_op, readlink, -EINVAL, inode, buf, buflen);
}

int inode_mknod(struct inode *dir, const char *name, mode_t mode, dev_t rdev)
{
	if (!name)
		return -EINVAL;
	DIR_HOOK(dir, mknod, -EPERM, dir, name, mode, rdev);
}

static atomic64_t last_ino = ATOMIC_INIT(ANON_INODE_INO);

ino_t get_next_ino(void)
{
	return (ino_t)atomic64_add_return(1, &last_ino);
}

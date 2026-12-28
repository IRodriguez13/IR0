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
#include <ir0/errno.h>
#include <ir0/filemap.h>
#include <ir0/inode.h>
#include <ir0/kmem.h>
#include <ir0/spinlock.h>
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
 * The cached inodes. icache_lock guards the chains, i_count and i_state;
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

ino_t name_ino(const struct super_block *sb, const char *path)
{
	uint32_t hash = NAME_INO_BASIS;

	if (sb->s_backend && strcmp(path, sb->s_backend) == 0)
		return NAME_INO_ROOT;
	for (; *path; path++)
		hash = (hash ^ (unsigned char)*path) * NAME_INO_PRIME;
	return hash > NAME_INO_ROOT ? hash : hash + NAME_INO_ROOT + 1;
}

struct inode *iget(struct super_block *sb, const char *path, const stat_t *st)
{
	struct inode *inode;
	struct inode *fresh;
	unsigned long flags;
	if (!sb || !sb->s_op->iops || !path || !st)
		return NULL;
	fresh = kcalloc(1, sizeof(*fresh));
	if (!fresh)
		return NULL;
	fresh->i_sb = sb;
	fresh->i_ino = st->st_ino;
	fresh->i_mode = st->st_mode & S_IFMT;
	fresh->i_count = 1;
	mutex_init(&fresh->i_mutex);
	if (st->st_ino == 0)
	{
		/* No number, no identity: the inode lives for its references. */
		if (sb->s_op->iops->open_inode &&
		    sb->s_op->iops->open_inode(fresh, path) != 0)
		{
			kfree(fresh);
			return NULL;
		}
		flags = ir0_spin_lock_irqsave(&icache_lock);
		sb->s_inodes++;
		ir0_spin_unlock_irqrestore(&icache_lock, flags);
		return fresh;
	}
	flags = ir0_spin_lock_irqsave(&icache_lock);
	inode = icache_find_type(sb, st->st_ino, st->st_mode);
	if (inode)
		inode->i_count++;
	ir0_spin_unlock_irqrestore(&icache_lock, flags);
	if (inode)
	{
		kfree(fresh);
		return inode;
	}
	/* Backend per-file state; the fs-op lock keeps the key unclaimed. */
	if (sb->s_op->iops->open_inode &&
	    sb->s_op->iops->open_inode(fresh, path) != 0)
	{
		kfree(fresh);
		return NULL;
	}

	flags = ir0_spin_lock_irqsave(&icache_lock);
	inode = icache_find_type(sb, st->st_ino, st->st_mode);
	if (inode)
	{
		inode->i_count++;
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
	if (fresh && sb->s_op->iops->release)
		sb->s_op->iops->release(fresh);
	kfree(fresh);
	return inode;
}

void ihold(struct inode *inode)
{
	unsigned long flags;

	if (!inode)
		return;
	flags = ir0_spin_lock_irqsave(&icache_lock);
	inode->i_count++;
	ir0_spin_unlock_irqrestore(&icache_lock, flags);
}

int inode_users(const struct inode *inode)
{
	unsigned long flags = ir0_spin_lock_irqsave(&icache_lock);
	int users = inode->i_count;

	ir0_spin_unlock_irqrestore(&icache_lock, flags);
	return users;
}

void iput(struct inode *inode)
{
	unsigned long flags;
	int last;

	if (!inode)
		return;
	flags = ir0_spin_lock_irqsave(&icache_lock);
	last = --inode->i_count == 0;
	if (last)
		icache_unhash(inode);
	ir0_spin_unlock_irqrestore(&icache_lock, flags);
	if (!last)
		return;
	/* Linux evict(): an unlinked file goes with its last reference. */
	{
		struct super_block *sb = inode->i_sb;
		const struct vfs_inode_ops *iops = sb->s_op->iops;

		vfs_fs_op_acquire();
		if ((inode->i_state & I_ORPHAN) && iops->evict)
			iops->evict(inode);
		if (iops->release)
			iops->release(inode);
		/* Until here the inode keeps @sb. */
		flags = ir0_spin_lock_irqsave(&icache_lock);
		sb->s_inodes--;
		if (inode->i_state & I_ORPHAN)
			sb->s_orphans--;
		ir0_spin_unlock_irqrestore(&icache_lock, flags);
		if (sb->s_detached)
			vfs_reap_later();
		vfs_fs_op_release();
	}
	kfree(inode);
}

int inode_write_access(struct inode *inode, int who)
{
	unsigned long flags;
	int ret = 0;

	if (!inode)
		return 0;
	flags = ir0_spin_lock_irqsave(&icache_lock);
	if (who > 0 ? inode->i_writecount < 0 : inode->i_writecount > 0)
		ret = -ETXTBSY;
	else
		inode->i_writecount += who;
	ir0_spin_unlock_irqrestore(&icache_lock, flags);
	return ret;
}

void inode_write_access_put(struct inode *inode, int who)
{
	unsigned long flags;

	if (!inode)
		return;
	flags = ir0_spin_lock_irqsave(&icache_lock);
	inode->i_writecount -= who;
	ir0_spin_unlock_irqrestore(&icache_lock, flags);
}

/* icache_lock held. Files without a name keep their filesystem writable. */
static void inode_set_state(struct inode *inode, unsigned int state)
{
	inode->i_sb->s_orphans += !!(state & I_ORPHAN) -
				  !!(inode->i_state & I_ORPHAN);
	inode->i_state = state;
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
			busy = inode->i_sb == sb && inode->i_writecount > 0;
	}
	ir0_spin_unlock_irqrestore(&icache_lock, flags);
	return busy;
}

int inode_text_busy(struct inode *inode)
{
	unsigned long flags;
	int busy;

	if (!inode)
		return 0;
	flags = ir0_spin_lock_irqsave(&icache_lock);
	busy = inode->i_writecount < 0;
	ir0_spin_unlock_irqrestore(&icache_lock, flags);
	return busy;
}

struct inode *inode_orphan(struct super_block *sb, ino_t ino)
{
	struct inode *inode;
	unsigned long flags;

	if (!sb || !sb->s_op->iops)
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

/* Backend I/O of @inode without the page cache. fs-op lock held. */
static int inode_raw_read(struct inode *inode, void *buf, size_t count,
			  size_t *done, off_t offset)
{
	struct vfs_ops *fs = inode->i_sb->s_op;

	if (!fs->iops->read)
		return -ENOSYS;
	return fs->iops->read(inode, buf, count, done, offset);
}

static int inode_raw_write(struct inode *inode, const void *buf, size_t count,
			   size_t *done, off_t offset)
{
	struct vfs_ops *fs = inode->i_sb->s_op;

	if (!fs->iops->write)
		return -ENOSYS;
	return fs->iops->write(inode, buf, count, done, offset);
}

static int inode_raw_stat(struct inode *inode, stat_t *st)
{
	struct vfs_ops *fs = inode->i_sb->s_op;
	int ret;

	if (!fs->iops->stat)
		return -ENOSYS;
	ret = fs->iops->stat(inode, st);
	if (ret == 0)
	{
		st->st_dev = inode->i_sb->s_dev;
		if (st->st_ino == 0 && fs->iops == &simple_name_iops)
			st->st_ino = name_ino(inode->i_sb, inode->i_private);
	}
	return ret;
}

int inode_stat(struct inode *inode, stat_t *st)
{
	int ret;

	if (!inode || !st)
		return -EINVAL;
	vfs_fs_op_acquire();
	ret = inode_raw_stat(inode, st);
	vfs_fs_op_release();
	return ret;
}

int inode_read(struct inode *inode, void *buf, size_t count, size_t *done,
	       off_t offset)
{
	int ret;

	if (!inode)
		return -EINVAL;
	vfs_fs_op_acquire();
	ret = inode_raw_read(inode, buf, count, done, offset);
	if (ret == 0 && done)
		filemap_sync_read(inode, buf, *done, offset);
	vfs_fs_op_release();
	return ret;
}

int inode_write(struct inode *inode, const void *buf, size_t count,
		size_t *done, off_t offset)
{
	int ret;

	if (!inode)
		return -EINVAL;
	vfs_fs_op_acquire();
	ret = inode_raw_write(inode, buf, count, done, offset);
	if (ret == 0 && done)
		filemap_sync_write(inode, buf, *done, offset);
	vfs_fs_op_release();
	return ret;
}

/* What a punched hole reads as, a chunk at a time. */
static const char inode_zeros[INODE_ZERO_CHUNK];

int inode_fallocate(struct inode *inode, int mode, uint64_t offset, uint64_t len)
{
	struct vfs_ops *fs;
	stat_t st;
	int ret;

	if (!inode)
		return -EINVAL;
	fs = inode->i_sb->s_op;
	if (!fs->iops || !fs->iops->fallocate)
		return -EOPNOTSUPP;
	vfs_fs_op_acquire();
	ret = fs->iops->fallocate(inode, mode, offset, len);
	if (ret == 0 && (mode & INODE_FALLOC_PUNCH_HOLE))
	{
		uint64_t done;

		for (done = 0; done < len; done += INODE_ZERO_CHUNK)
		{
			uint64_t n = len - done < INODE_ZERO_CHUNK ? len - done : INODE_ZERO_CHUNK;

			filemap_sync_write(inode, inode_zeros, (size_t)n, (off_t)(offset + done));
		}
	}
	else if (ret == 0 && !(mode & INODE_FALLOC_KEEP_SIZE) && fs->iops->stat &&
		 fs->iops->stat(inode, &st) == 0)
	{
		filemap_sync_truncate(inode, (size_t)st.st_size);
	}
	vfs_fs_op_release();
	return ret;
}

int vfs_pagecache_read(struct inode *inode, void *buf, size_t count,
		       off_t offset, size_t *done)
{
	int ret;

	vfs_fs_op_acquire();
	ret = inode_raw_read(inode, buf, count, done, offset);
	vfs_fs_op_release();
	return ret;
}

int vfs_pagecache_write(struct inode *inode, const void *buf, size_t count,
			off_t offset, size_t *done)
{
	int ret;

	vfs_fs_op_acquire();
	ret = inode_raw_write(inode, buf, count, done, offset);
	vfs_fs_op_release();
	return ret;
}

int vfs_pagecache_size(struct inode *inode, size_t *size)
{
	stat_t st;
	int ret;

	vfs_fs_op_acquire();
	ret = inode_raw_stat(inode, &st);
	vfs_fs_op_release();
	if (ret != 0)
		return ret;
	if (!S_ISREG(st.st_mode) || st.st_size < 0)
		return -ENODEV;
	*size = (size_t)st.st_size;
	return 0;
}

/*
 * A filesystem whose files are named, not numbered (proc, sysfs, heart):
 * the inode keeps its backend path and asks vfs_ops.stat, which reports
 * st_ino 0, so each lookup makes a fresh inode (Linux proc_pid_lookup()
 * with new_inode()). What stat(2) shows is name_ino(). Called under the
 * fs-op lock.
 */
static int name_open_inode(struct inode *inode, const char *path)
{
	size_t len = strlen(path);
	char *copy = kmalloc(len + 1);

	if (!copy)
		return -ENOMEM;
	memcpy(copy, path, len + 1);
	inode->i_private = copy;
	return 0;
}

static void name_release(struct inode *inode)
{
	kfree(inode->i_private);
	inode->i_private = NULL;
}

static int name_stat(struct inode *inode, stat_t *st)
{
	return inode->i_sb->s_op->stat(inode->i_private, st);
}

static int name_lookup(struct inode *dir, const char *name, stat_t *st)
{
	const char *base = dir->i_private;
	size_t blen = strlen(base);
	size_t nlen = strlen(name);
	char *path __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!path)
		return -ENOMEM;

	if (blen + 1 + nlen >= VFS_PATH_MAX)
		return -ENAMETOOLONG;
	memcpy(path, base, blen);
	path[blen] = '/';
	memcpy(path + blen + 1, name, nlen + 1);
	return dir->i_sb->s_op->stat(path, st);
}

/* Backend path of directory @dir and one name, for a named filesystem. */
static int name_child(struct inode *dir, const char *name, char *path)
{
	const char *base = dir ? dir->i_private : NULL;
	size_t blen;
	size_t nlen;

	if (!base || !name)
		return -ENOENT;
	blen = strlen(base);
	nlen = strlen(name);
	if (blen + 1 + nlen >= VFS_PATH_MAX)
		return -ENAMETOOLONG;
	memcpy(path, base, blen);
	path[blen] = '/';
	memcpy(path + blen + 1, name, nlen + 1);
	return 0;
}

static int name_readdir(struct inode *dir, struct vfs_dirent *entries, int max)
{
	struct vfs_ops *ops = dir->i_sb->s_op;

	if (!dir->i_private)
		return -ENOENT;
	if (!ops->readdir)
		return -ENOTDIR;
	return ops->readdir(dir->i_private, entries, max);
}

static int name_create(struct inode *dir, const char *name, mode_t mode)
{
	char *path __free(kfree) = kmalloc(VFS_PATH_MAX);
	struct vfs_ops *ops = dir->i_sb->s_op;
	int ret;

	if (!path)
		return -ENOMEM;
	if (!ops->create)
		return -EACCES;
	ret = name_child(dir, name, path);
	return ret != 0 ? ret : ops->create(path, mode);
}

static int name_mkdir(struct inode *dir, const char *name, mode_t mode)
{
	char *path __free(kfree) = kmalloc(VFS_PATH_MAX);
	struct vfs_ops *ops = dir->i_sb->s_op;
	int ret;

	if (!path)
		return -ENOMEM;
	if (!ops->mkdir)
		return -EPERM;
	ret = name_child(dir, name, path);
	return ret != 0 ? ret : ops->mkdir(path, mode);
}

static int name_unlink(struct inode *dir, const char *name)
{
	char *path __free(kfree) = kmalloc(VFS_PATH_MAX);
	struct vfs_ops *ops = dir->i_sb->s_op;
	int ret;

	if (!path)
		return -ENOMEM;
	if (!ops->unlink)
		return -EPERM;
	ret = name_child(dir, name, path);
	return ret != 0 ? ret : ops->unlink(path);
}

static int name_rmdir(struct inode *dir, const char *name)
{
	char *path __free(kfree) = kmalloc(VFS_PATH_MAX);
	struct vfs_ops *ops = dir->i_sb->s_op;
	int ret;

	if (!path)
		return -ENOMEM;
	if (!ops->rmdir)
		return -EPERM;
	ret = name_child(dir, name, path);
	return ret != 0 ? ret : ops->rmdir(path);
}

static int name_rename(struct inode *old_dir, const char *old_name,
		       struct inode *new_dir, const char *new_name)
{
	char *old_path __free(kfree) = kmalloc(VFS_PATH_MAX);
	char *new_path __free(kfree) = kmalloc(VFS_PATH_MAX);
	struct vfs_ops *ops = old_dir->i_sb->s_op;
	int ret;

	if (!old_path || !new_path)
		return -ENOMEM;
	if (!ops->rename)
		return -EPERM;
	ret = name_child(old_dir, old_name, old_path);
	if (ret == 0)
		ret = name_child(new_dir, new_name, new_path);
	return ret != 0 ? ret : ops->rename(old_path, new_path);
}

static int name_symlink(struct inode *dir, const char *name, const char *target)
{
	char *path __free(kfree) = kmalloc(VFS_PATH_MAX);
	struct vfs_ops *ops = dir->i_sb->s_op;
	int ret;

	if (!path)
		return -ENOMEM;
	if (!ops->symlink)
		return -EPERM;
	ret = name_child(dir, name, path);
	return ret != 0 ? ret : ops->symlink(target, path);
}

static int name_readlink(struct inode *inode, char *buf, size_t buflen)
{
	struct vfs_ops *ops = inode->i_sb->s_op;

	if (!inode->i_private)
		return -ENOENT;
	if (!ops->readlink)
		return -EINVAL;
	return ops->readlink(inode->i_private, buf, buflen);
}

static int name_mknod(struct inode *dir, const char *name, mode_t mode,
		      dev_t rdev)
{
	char *path __free(kfree) = kmalloc(VFS_PATH_MAX);
	struct vfs_ops *ops = dir->i_sb->s_op;
	int ret;

	if (!path)
		return -ENOMEM;
	if (!ops->mknod)
		return -EPERM;
	ret = name_child(dir, name, path);
	return ret != 0 ? ret : ops->mknod(path, mode, rdev);
}

static int name_truncate(struct inode *inode, size_t length)
{
	struct vfs_ops *ops = inode->i_sb->s_op;

	if (!inode->i_private)
		return -ENOENT;
	return ops->truncate ? ops->truncate(inode->i_private, length) : -EINVAL;
}

static int name_setattr(struct inode *inode, const struct iattr *ia)
{
	struct vfs_ops *ops = inode->i_sb->s_op;
	const char *path = inode->i_private;
	int ret = 0;

	if (!path)
		return -ENOENT;
	if ((ia->ia_valid & (ATTR_ATIME | ATTR_MTIME)) ||
	    ((ia->ia_valid & ATTR_MODE) && !ops->chmod) ||
	    ((ia->ia_valid & (ATTR_UID | ATTR_GID)) && !ops->chown))
		return -ENOSYS;
	if (ia->ia_valid & (ATTR_UID | ATTR_GID))
		ret = ops->chown(path,
				 ia->ia_valid & ATTR_UID ? ia->ia_uid : (uid_t)-1,
				 ia->ia_valid & ATTR_GID ? ia->ia_gid : (gid_t)-1);
	if (ret == 0 && (ia->ia_valid & ATTR_MODE))
		ret = ops->chmod(path, ia->ia_mode);
	return ret;
}

const struct vfs_inode_ops simple_name_iops = {
	.lookup = name_lookup,
	.open_inode = name_open_inode,
	.stat = name_stat,
	.release = name_release,
	.readdir = name_readdir,
	.create = name_create,
	.mkdir = name_mkdir,
	.unlink = name_unlink,
	.rmdir = name_rmdir,
	.rename = name_rename,
	.symlink = name_symlink,
	.readlink = name_readlink,
	.mknod = name_mknod,
	.setattr = name_setattr,
	.truncate = name_truncate,
};

/*
 * Call one inode hook. The fs-op lock is taken here, as inode_stat() does.
 * @none: what to return when the filesystem has no such hook, as the
 * vfs_*() of Linux fs/namei.c do.
 */
#define INODE_HOOK(inode, field, call, none)				\
	do {								\
		const struct vfs_inode_ops *iops;			\
		__typeof__(call) ret;					\
		if (!(inode) || !(inode)->i_sb || !(inode)->i_sb->s_op)	\
			return -EINVAL;					\
		iops = (inode)->i_sb->s_op->iops;			\
		if (!iops || !iops->field)				\
			return none;					\
		vfs_fs_op_acquire();					\
		ret = call;						\
		vfs_fs_op_release();					\
		return ret;						\
	} while (0)

int inode_setattr(struct inode *inode, const struct iattr *ia)
{
	if (!ia)
		return -EINVAL;
	INODE_HOOK(inode, setattr, iops->setattr(inode, ia),
		   -ENOSYS);
}

int inode_setxattr(struct inode *inode, const char *name, const void *value,
		   size_t size, int flags)
{
	INODE_HOOK(inode, setxattr,
		      iops->setxattr(inode, name, value, size, flags),
		      -EOPNOTSUPP);
}

ssize_t inode_getxattr(struct inode *inode, const char *name, void *value,
		       size_t size)
{
	INODE_HOOK(inode, getxattr, iops->getxattr(inode, name, value, size),
		      -EOPNOTSUPP);
}

ssize_t inode_listxattr(struct inode *inode, char *list, size_t size)
{
	INODE_HOOK(inode, listxattr, iops->listxattr(inode, list, size),
		      -EOPNOTSUPP);
}

int inode_removexattr(struct inode *inode, const char *name)
{
	INODE_HOOK(inode, removexattr, iops->removexattr(inode, name),
		      -EOPNOTSUPP);
}

int inode_map_swap_extents(struct inode *inode, struct ir0_swap_extents *out,
			   dev_t *dev)
{
	INODE_HOOK(inode, map_swap_extents,
		      iops->map_swap_extents(inode, out, dev), -EINVAL);
}

int inode_truncate(struct inode *inode, size_t length)
{
	const struct vfs_inode_ops *iops;
	int ret;

	if (!inode)
		return -EINVAL;
	iops = inode->i_sb->s_op->iops;
	if (!iops->truncate)
		return -EINVAL;
	vfs_fs_op_acquire();
	ret = iops->truncate(inode, length);
	if (ret == 0)
		filemap_sync_truncate(inode, length);
	vfs_fs_op_release();
	return ret;
}

int inode_link(struct inode *inode, struct inode *dir, const char *name)
{
	INODE_HOOK(inode, link, iops->link(inode, dir, name), -EPERM);
}

int inode_readdir(struct inode *dir, struct vfs_dirent *entries, int max)
{
	if (!entries || max <= 0)
		return -EINVAL;
	INODE_HOOK(dir, readdir, iops->readdir(dir, entries, max),
		   -ENOTDIR);
}

int inode_create(struct inode *dir, const char *name, mode_t mode)
{
	if (!name)
		return -EINVAL;
	INODE_HOOK(dir, create, iops->create(dir, name, mode),
		   -EACCES);
}

int inode_mkdir(struct inode *dir, const char *name, mode_t mode)
{
	if (!name)
		return -EINVAL;
	INODE_HOOK(dir, mkdir, iops->mkdir(dir, name, mode),
		   -EPERM);
}

int inode_unlink(struct inode *dir, const char *name)
{
	if (!name)
		return -EINVAL;
	INODE_HOOK(dir, unlink, iops->unlink(dir, name),
		   -EPERM);
}

int inode_rmdir(struct inode *dir, const char *name)
{
	if (!name)
		return -EINVAL;
	INODE_HOOK(dir, rmdir, iops->rmdir(dir, name),
		   -EPERM);
}

int inode_rename(struct inode *old_dir, const char *old_name,
		 struct inode *new_dir, const char *new_name)
{
	const struct vfs_inode_ops *iops;
	int ret;

	if (!old_dir || !new_dir || !old_name || !new_name)
		return -EINVAL;
	if (!old_dir->i_sb || !old_dir->i_sb->s_op)
		return -EINVAL;
	iops = old_dir->i_sb->s_op->iops;
	if (!iops || !iops->rename)
		return -EPERM;
	vfs_fs_op_acquire();
	ret = iops->rename(old_dir, old_name, new_dir, new_name);
	vfs_fs_op_release();
	return ret;
}

int inode_symlink(struct inode *dir, const char *name, const char *target)
{
	if (!name || !target)
		return -EINVAL;
	INODE_HOOK(dir, symlink, iops->symlink(dir, name, target),
		   -EPERM);
}

int inode_readlink(struct inode *inode, char *buf, size_t buflen)
{
	if (!buf || buflen == 0)
		return -EINVAL;
	INODE_HOOK(inode, readlink, iops->readlink(inode, buf, buflen),
		   -EINVAL);
}

int inode_mknod(struct inode *dir, const char *name, mode_t mode, dev_t rdev)
{
	if (!name)
		return -EINVAL;
	INODE_HOOK(dir, mknod, iops->mknod(dir, name, mode, rdev),
		   -EPERM);
}

static atomic64_t last_ino = ATOMIC_INIT(ANON_INODE_INO);

ino_t get_next_ino(void)
{
	return (ino_t)atomic64_add_return(1, &last_ino);
}

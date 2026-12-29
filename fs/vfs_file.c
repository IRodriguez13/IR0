/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: vfs_file.c
 * Description: VFS open files — open, read, write, seek and the
 *              whole-file read used by exec.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "vfs.h"
#include <ir0/buffer.h>
#include <ir0/err.h>
#include <ir0/kmem.h>
#include <ir0/fcntl.h>
#include <ir0/file_lock.h>
#include <ir0/cred.h>
#include <ir0/dcache.h>
#include <ir0/filemap.h>
#include <ir0/uio.h>
#include <ir0/fsnotify.h>
#include <ir0/klog.h>
#include <ir0/overflow.h>
#include <ir0/inode.h>
#include <ir0/paging.h>
#include <ir0/path_user.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/swap.h>
#include <string.h>
#include "vfs_internal.h"

/* The buffer of vfs_write_iter(), when a page is not enough. */
#define WRITE_BUF_PAGES 16U

struct vfs_file *vfs_file_alloc(const char *path, int flags)
{
	size_t len = strlen(path) + 1;
	struct vfs_file *f;

	if (len > IR0_VFS_PATH_MAX)
		len = IR0_VFS_PATH_MAX;
	f = kmalloc(sizeof(*f) + len);
	if (!f)
		return NULL;
	memset(f, 0, sizeof(*f));
	memcpy(f->path, path, len - 1);
	f->path[len - 1] = '\0';
	f->flags = flags;
	ns_cred_get(&f->f_cred);
	return f;
}

/* ------------------------------------------------------------------ */
/*  File operations                                                    */
/* ------------------------------------------------------------------ */

/* @f writes its file (@who 1) or runs it (-1) until vfs_close(). */
static int vfs_file_claim(struct vfs_file *f, int who)
{
	int ret = inode_write_access(f->inode, who);

	if (ret == 0)
		f->write_access = who;
	return ret;
}

void vfs_allow_write(struct vfs_file *f)
{
	inode_write_access_put(f->inode, f->write_access);
	f->write_access = 0;
}

/* @f is an open of @inode, referenced: failures from now on are news to it. */
static void vfs_file_set_inode(struct vfs_file *f, struct inode *inode)
{
	f->inode = inode;
	f->f_wb_err = errseq_sample(&inode->i_wb_err);
	f->f_bdev_err = bdev_wb_err_sample(inode->i_sb->s_bdev);
	f->f_sb_err = f->f_bdev_err;
}

/* @f is an open of @inode, which it holds if it is a regular file or a directory. */
static int vfs_file_bind_inode(struct inode *inode, struct vfs_file *f)
{
    const struct inode_io_operations *io = inode->i_sb->io_op;
    int ret = 0;

    if (S_ISDIR(inode->i_mode))
    {
        ihold(inode);
        vfs_file_set_inode(f, inode);
        return 0;
    }
    if (!S_ISREG(inode->i_mode))
        return 0;
    if (io->open && !(f->flags & IR0_O_PATH))
    {
        sb_ops_begin(inode->i_sb);
        ret = io->open(inode, f);
        sb_ops_end(inode->i_sb);
    }
    if (ret != 0)
        return ret;
    ihold(inode);
    vfs_file_set_inode(f, inode);
    if ((f->flags & IR0_O_ACCMODE) != IR0_O_RDONLY)
        ret = vfs_file_claim(f, 1);
    return ret;
}

int vfs_tmpfile(const struct path *at, const char *dirname, unsigned int lookup,
                int flags, mode_t mode, struct vfs_file **out)
{
    const struct ir0_task_cred *cred = ir0_current_cred();
    char *name __free(putname) = __getname();
    if (!name)
        return -ENOMEM;
    struct super_block *sb = NULL;
    struct inode *dir = NULL;
    struct inode *inode = NULL;
    struct dentry *dentry = NULL;
    struct vfs_mount *mnt = NULL;
    struct vfs_file *f;
    struct path nd;
    stat_t st;
    int ret;

    if (!out)
        return -EFAULT;
    if (!cred)
        return -ESRCH;
    ret = filename_lookup(at, dirname, lookup | LOOKUP_PERM |
                          ((flags & IR0_O_NOFOLLOW) ? 0 : LOOKUP_FOLLOW), &nd);
    if (ret == 0)
    {
        dir = nd.dentry->d_inode;
        sb = nd.dentry->d_sb;
        ret = S_ISDIR(dir->i_mode) ? inode_stat(dir, &st) : -ENOTDIR;
    }
    /* Linux do_tmpfile(): mnt_want_write(), then vfs_tmpfile(). */
    if (ret == 0)
        ret = mnt_want_write(nd.mnt);
    if (ret == 0)
        mnt = nd.mnt;
    if (ret == 0 && inode_permission(dir, cred, &st,
                                     ACCESS_WRITE | ACCESS_EXEC) != 0)
        ret = -EACCES;
    if (ret == 0 && !sb->i_op->tmpfile)
        ret = -EOPNOTSUPP;
    if (ret == 0)
    {
        sb_ops_begin(sb);
        ret = sb->i_op->tmpfile(dir, S_IFREG | (mode & 07777 & ~cred->umask),
                                &st);
        sb_ops_end(sb);
    }
    if (ret == 0)
    {
        inode = iget(dir->i_sb, dir, "", &st);
        if (!inode)
        {
            struct inode lost = { .i_sb = dir->i_sb, .i_ino = st.st_ino,
                                  .i_mode = S_IFREG };

            if (sb->s_op->evict_inode)
                sb->s_op->evict_inode(&lost);
            ret = -ENOMEM;
        }
    }
    if (ret == 0)
    {
        /* Nameless: the last iput() evicts it unless linkat() names it. */
        inode_state_change(inode, I_ORPHAN |
                           ((flags & IR0_O_EXCL) ? 0 : I_LINKABLE), 0);
        /* What /proc/<pid>/fd/<n> shows, as Linux d_path(). */
        int len = d_absolute_path(&nd, name, VFS_PATH_MAX);

        if (len <= 1)
            len = 0;
        snprintf(name + len, VFS_PATH_MAX - (size_t)len, "/#%lu (deleted)",
                 (unsigned long)st.st_ino);
    }
    if (ret == 0)
    {
        ihold(inode);
        dentry = d_tmpfile(nd.dentry, inode);
        ret = dentry ? 0 : -ENOMEM;
    }
    path_put(&nd);
    f = ret == 0 ? vfs_file_alloc(name, flags) : NULL;
    if (!f)
    {
        dput(dentry);
        iput(inode);
        mnt_drop_write(mnt);
        return ret != 0 ? ret : -ENOMEM;
    }
    f->f_dentry = dentry;
    vfs_file_set_inode(f, inode);
    /* O_TMPFILE is always open to write. */
    f->f_mnt = mntget(mnt);
    f->mnt_writer = 1;
    if ((flags & IR0_O_ACCMODE) != IR0_O_RDONLY)
        (void)vfs_file_claim(f, 1); /* nobody runs a new file */
    fsnotify_file(f, IN_OPEN);
    *out = f;
    return 0;
}

/*
 * May the caller open what @n names, a file that is there (Linux do_open(),
 * may_open())? 1: yes, and it is one with an open of its own.
 */
static int may_open(const struct vfs_name *n, int flags)
{
    const struct ir0_task_cred *cred = ir0_current_cred();
    struct inode *inode = n->dentry->d_inode;
    const bool plain = (S_ISREG(inode->i_mode) || S_ISDIR(inode->i_mode)) &&
                       !inode->i_sb->io_op->open_fd;
    int accmode = flags & IR0_O_ACCMODE;
    int acc = 0;
    stat_t st;
    int ret;

    if ((flags & IR0_O_CREAT) && (flags & IR0_O_EXCL))
        return -EEXIST;
    if ((flags & IR0_O_CREAT) && S_ISDIR(inode->i_mode))
        return -EISDIR;
    if (((flags & IR0_O_DIRECTORY) || n->slash) && !S_ISDIR(inode->i_mode))
        return -ENOTDIR;
    /* O_PATH names any file and asks no access to it (Linux do_o_path()). */
    if (flags & IR0_O_PATH)
        return 0;
    /* O_NOFOLLOW: every other one was followed. */
    if (S_ISLNK(inode->i_mode))
        return -ELOOP;
    if (S_ISDIR(inode->i_mode) && accmode != IR0_O_RDONLY)
        return -EISDIR;
    if (S_ISSOCK(inode->i_mode))
        return -ENXIO;
    if (plain && accmode != IR0_O_RDONLY &&
        vfs_mnt_is_readonly(n->mounted ? n->mounted : n->nd.mnt))
        return -EROFS;
    if (accmode == IR0_O_RDONLY || accmode == IR0_O_RDWR)
        acc |= ACCESS_READ;
    if (accmode == IR0_O_WRONLY || accmode == IR0_O_RDWR)
        acc |= ACCESS_WRITE;
    ret = inode_stat(inode, &st);
    if (ret == 0 && inode_permission(inode, cred, &st, acc) != 0)
        ret = -EACCES;
    /* O_NOATIME needs the owner or CAP_FOWNER. */
    if (ret == 0 && (flags & IR0_O_NOATIME) &&
        !inode_owner_or_capable(cred, st.st_uid))
        ret = -EPERM;
    return ret != 0 ? ret : !plain;
}

/*
 * Make the regular file @n, which was not there, for open(O_CREAT). 1: somebody
 * else made it first, and @n is that.
 */
static int open_create(struct vfs_name *n, mode_t mode)
{
    int ret = vfs_name_lock(n);

    if (ret != 0 || n->dentry->d_inode)
    {
        vfs_name_unlock(n);
        return ret != 0 ? ret : 1;
    }
    ret = vfs_name_may_make(n);

    /* open(2): the caller's mode is authoritative, 0000 included. */
    if (ret == 0)
        ret = vfs_name_make(n, S_IFREG | (mode & 07777), 0, NULL);
    if (ret == 0)
        ret = vfs_name_init_owner(n);
    vfs_name_unlock(n);
    return ret;
}

/*
 * @f is an open of @dentry through @mnt, which stays writable while @f is open
 * to write.
 */
static int vfs_file_bind(struct vfs_file *f, struct vfs_mount *mnt,
                         struct dentry *dentry)
{
    struct inode *inode = dentry->d_inode;
    int ret = 0;

    f->f_mnt = mntget(mnt);
    f->f_dentry = dget(dentry);
    if ((f->flags & IR0_O_ACCMODE) != IR0_O_RDONLY &&
        !(f->flags & IR0_O_PATH))
    {
        ret = mnt_want_write(mnt);
        f->mnt_writer = ret == 0;
    }
    return ret != 0 ? ret : vfs_file_bind_inode(inode, f);
}

/* Does an open with @flags go on from the link @n (Linux LOOKUP_FOLLOW)? */
static bool open_follows(const struct vfs_name *n, int flags)
{
    const struct inode *inode = n->dentry ? n->dentry->d_inode : NULL;

    if (!inode || !S_ISLNK(inode->i_mode) ||
        ((flags & IR0_O_CREAT) && (flags & IR0_O_EXCL)))
        return false;
    /* "link/" is the directory, never the link. */
    return !(flags & IR0_O_NOFOLLOW) || n->slash;
}

/*
 * What open(2) with @flags finds as @n: made if it was not there, and every
 * link at its end followed. 0, 1 for a file that opens its own way, @n->nd.file
 * maybe, or -errno.
 */
static int open_find(struct vfs_name *n, int flags, mode_t mode)
{
    for (;;)
    {
        int ret;

        if ((flags & IR0_O_CREAT) && n->nd.last_type == LAST_NORM && n->slash)
            return -EISDIR;
        if (!n->dentry || !n->dentry->d_inode)
        {
            ret = (flags & IR0_O_CREAT) ? open_create(n, mode) : -ENOENT;
            if (ret <= 0)
                return ret;
        }
        if (!open_follows(n, flags))
            return may_open(n, flags);
        ret = vfs_name_follow(n);
        if (ret != 0)
            return ret;
        if (n->nd.file)
            return (flags & IR0_O_DIRECTORY) || n->slash ? -ENOTDIR : 1;
    }
}

/* vfs_open() but for the pages mapped past the end of the file it emptied. */
static int vfs_open_file(const struct path *dir, const char *name, int flags,
                         mode_t mode, struct vfs_file **out,
                         struct vfs_special *special, struct inode **truncated)
{
    struct vfs_file *f = NULL;
    struct vfs_name n;
    struct inode *inode;
    struct path file;
    const char *path;
    int ret;

    if (!out)
        return -EFAULT;
    if (!ir0_open_flags_ok_for_vfs(flags))
        return -EINVAL;
    ret = vfs_name_get(dir, name, LOOKUP_PERM | (special ? special->lookup : 0) |
                       ((flags & IR0_O_CREAT) ? LOOKUP_LOCK : 0), &n);
    if (ret == 0)
        ret = open_find(&n, flags, mode);
    file.mnt = n.mounted ? n.mounted : n.nd.mnt;
    file.dentry = n.dentry;
    if (ret == 1 && special)
    {
        special->file = n.nd.file ? get_file(n.nd.file) : NULL;
        if (!n.nd.file)
        {
            special->path = file;
            path_get(&file);
        }
    }
    else if (ret == 1)
    {
        ret = -ENXIO;
    }
    inode = ret == 0 ? n.dentry->d_inode : NULL;
    if (ret == 0)
    {
        /* To be shown only: a file too deep for a name opens all the same. */
        path = vfs_name_path(&n);
        f = vfs_file_alloc(IS_ERR(path) ? n.nd.last : path, flags);
        ret = f ? vfs_file_bind(f, file.mnt, file.dentry) : -ENOMEM;
    }
    if (ret == 0 && (flags & IR0_O_TRUNC) && S_ISREG(inode->i_mode) &&
        (flags & IR0_O_ACCMODE) != IR0_O_RDONLY && !(flags & IR0_O_PATH))
    {
        ret = vfs_truncate_inode(inode, 0);
        if (ret == 0)
        {
            fsnotify_file(f, IN_MODIFY);
            ihold(inode);
            *truncated = inode;
        }
    }
    vfs_name_put(&n);
    /* A name for O_PATH is no open. */
    if (ret == 0 && !(flags & IR0_O_PATH))
        fsnotify_file(f, IN_OPEN);
    if (ret == 0)
        *out = f;
    else if (f)
        (void)vfs_close(f);
    return ret;
}

int vfs_open(const struct path *dir, const char *name, int flags, mode_t mode,
             struct vfs_file **out, struct vfs_special *special)
{
    struct inode *truncated = NULL;
    int ret = vfs_open_file(dir, name, flags, mode, out, special, &truncated);

    filemap_unmap_truncated(truncated, 0);
    iput(truncated);
    return ret;
}

int vfs_open_exec(const struct path *dir, const char *name,
		  struct vfs_file **out)
{
	char *path __free(putname) = __getname();
	struct vfs_file *f = NULL;
	struct path file;
	int ret;

	if (!path)
		return -ENOMEM;
	ret = filename_lookup(dir, name, LOOKUP_FOLLOW | LOOKUP_PERM, &file);
	if (ret == 0 &&
	    (!S_ISREG(file.dentry->d_inode->i_mode) ||
	     vfs_permission(&file, ACCESS_EXEC, ir0_current_cred()) != 0))
		ret = -EACCES;
	if (ret == 0)
	{
		/* To be shown only. */
		if (d_absolute_path(&file, path, VFS_PATH_MAX) < 0)
			snprintf(path, VFS_PATH_MAX, "%s", name);
		f = vfs_file_alloc(path, IR0_O_RDONLY);
		ret = f ? 0 : -ENOMEM;
	}
	if (ret == 0)
	{
		f->f_mnt = mntget(file.mnt);
		f->f_dentry = dget(file.dentry);
		ihold(file.dentry->d_inode);
		vfs_file_set_inode(f, file.dentry->d_inode);
		ret = vfs_file_claim(f, -1);
	}
	path_put(&file);
	if (ret == 0)
	{
		fsnotify_file(f, IN_OPEN);
		*out = f;
	}
	else if (f)
		(void)vfs_close(f);
	return ret;
}

/* What the disk of @sb does not have yet; 0 for a file system without one. */
static int vfs_sync_disk(const struct super_block *sb, errseq_t *since)
{
	return sb->s_bdev ? sync_blockdev_since(sb->s_bdev, since) : 0;
}

/*
 * Linux vfs_fsync(): the pages of this file, then the blocks of its disk with
 * the rest of it. The cache of the disk does not know whose a block is, so
 * they are all that wait; an error there may be of another file.
 */
int vfs_fsync(struct vfs_file *f)
{
	struct inode *inode = f->inode;
	int disk;
	int ret;

	if (!inode)
		return 0;
	/* Its error, like those of before, is in i_wb_err. */
	(void)filemap_writeback(inode);
	disk = vfs_sync_disk(inode->i_sb, &f->f_bdev_err);
	mutex_lock(&inode->i_map_mutex);
	ret = errseq_check_and_advance(&inode->i_wb_err, &f->f_wb_err);
	mutex_unlock(&inode->i_map_mutex);
	return ret ? ret : disk;
}

int vfs_syncfs(struct vfs_file *f)
{
	if (!f->inode)
		return 0;
	filemap_writeback_all();
	return vfs_sync_disk(f->inode->i_sb, &f->f_sb_err);
}

/* What follows a read: the next poll waits for a change after it. */
static void vfs_file_read_done(struct vfs_file *f, size_t done)
{
    const struct inode_io_operations *io = f->inode->i_sb->io_op;

    if (io->read_done)
        io->read_done(f->inode, f);
    if (done)
        fsnotify_file(f, IN_ACCESS);
}

/* read(2) and pread(2) of an open file. */
static int vfs_file_io_read(struct vfs_file *f, void *buf, size_t count,
                            size_t *done, off_t offset)
{
    struct iov_iter to;
    struct iovec iov;
    size_t cached;
    int ret;

    *done = 0;
    if (!f->inode || S_ISDIR(f->inode->i_mode))
        return -EISDIR;
    iov_iter_kvec(&to, &iov, buf, count);
    ret = filemap_read(f->inode, &to, offset, &cached);
    if (ret == -EAGAIN)
    {
        ret = inode_read(f->inode, (char *)buf + cached, count - cached, done,
                         offset + (off_t)cached);
        /* What came is an answer: the error comes with the next read. */
        if (ret != 0 && cached)
        {
            *done = 0;
            ret = 0;
        }
    }
    if (ret == 0)
        *done += cached;
    return ret;
}

int vfs_read_iter(struct vfs_file *f, struct iov_iter *to, off_t offset,
                  size_t *done)
{
    int ret;

    *done = 0;
    if ((f->flags & IR0_O_ACCMODE) == IR0_O_WRONLY)
        return -EBADF;
    if (!f->inode || S_ISDIR(f->inode->i_mode))
        return -EISDIR;
    ret = filemap_read(f->inode, to, offset, done);
    if (*done)
        vfs_file_read_done(f, *done);
    return ret;
}

static int vfs_file_io_write(struct vfs_file *f, const void *buf, size_t count,
                             size_t *done, off_t offset)
{
    if (!f->inode || S_ISDIR(f->inode->i_mode))
        return -EISDIR;
    return inode_write(f->inode, &f->f_cred, buf, count, done, offset);
}

int vfs_fstat(struct vfs_file *f, stat_t *st)
{
    if (!f || !st)
        return -EINVAL;
    if (f->inode)
        return inode_stat(f->inode, st);
    return f->f_dentry ? inode_stat(f->f_dentry->d_inode, st) : -EBADF;
}

int vfs_ftruncate(struct vfs_file *f, size_t length)
{
    int ret;

    if (!f)
        return -EBADF;
    if (!f->inode)
        return -EINVAL;
    inode_lock(f->inode);
    ret = inode_truncate(f->inode, length);
    if (ret == 0)
        filemap_unmap_truncated(f->inode, length);
    inode_unlock(f->inode);
    return ret;
}

int vfs_fallocate(struct vfs_file *f, int mode, uint64_t offset, uint64_t len)
{
    int ret;

    if (!f)
        return -EBADF;
    if (!f->inode)
        return -EOPNOTSUPP;
    inode_lock(f->inode);
    ret = inode_fallocate(f->inode, mode, offset, len);
    inode_unlock(f->inode);
    return ret;
}

int vfs_read(struct vfs_file *f, char *buf, size_t count)
{
    off_t new_pos;
    if (!f)   return -EBADF;
    if (count == 0) return 0;
    if (!buf) return -EFAULT;
    if ((f->flags & IR0_O_ACCMODE) == IR0_O_WRONLY)
        return -EBADF;

    size_t done = 0;
    int ret = vfs_file_io_read(f, buf, count, &done, f->pos);
    if (ret != 0)
        return ret;
    if (done > count)
        return -EIO;
    if (ir0_off_add_size_overflow(f->pos, done, &new_pos))
        return -EOVERFLOW;
    f->pos = new_pos;
    vfs_file_read_done(f, done);
    return (int)done;
}

/* @done bytes of @from at *@pos, by the @size bytes at @buf. */
static int vfs_write_some(struct vfs_file *f, struct iov_iter *from, off_t *pos,
			  void *buf, size_t size, size_t *done)
{
	size_t len = copy_from_iter(buf, size, from);
	off_t end;
	int ret;

	*done = 0;
	if (len == 0)
		return -EFAULT;
	ret = vfs_file_io_write(f, buf, len, done, *pos);
	if (ret != 0)
		return ret;
	if (*done > len)
		return -EIO;
	if (ir0_off_add_size_overflow(*pos, *done, &end))
		return -EOVERFLOW;
	*pos = end;
	return 0;
}

int64_t vfs_write_iter(struct vfs_file *f, struct iov_iter *from, off_t *pos)
{
	const size_t count = iov_iter_count(from);
	char page[PAGE_SIZE_4KB];
	size_t size = sizeof(page);
	size_t pages = 0;
	uintptr_t phys = 0;
	size_t total = 0;
	void *buf = page;
	int ret = 0;
	stat_t st;

	if ((f->flags & IR0_O_ACCMODE) == IR0_O_RDONLY)
		return -EBADF;
	if (count == 0)
		return 0;
	/* pwrite(2) BUGS: Linux appends whatever the offset. */
	if ((f->flags & IR0_O_APPEND) && vfs_fstat(f, &st) == 0)
		*pos = st.st_size;
	/* Who has a page cache takes more at once; others count on a page. */
	if (count > size && f->inode && f->inode->i_sb->io_op->page_cache)
	{
		pages = (count + size - 1) / size;
		if (pages > WRITE_BUF_PAGES)
			pages = WRITE_BUF_PAGES;
		phys = pmm_alloc_frames(pages);
	}
	if (phys)
	{
		buf = phys_to_virt(phys);
		size *= pages;
	}
	while (total < count)
	{
		size_t want = count - total;
		size_t done;

		if (want > size)
			want = size;
		ret = vfs_write_some(f, from, pos, buf, want, &done);
		/* What can be read of a buffer that ends in it is written. */
		if (ret == -EFAULT && size > sizeof(page))
		{
			size = sizeof(page);
			continue;
		}
		total += done;
		if (ret != 0 || done == 0 || iov_iter_count(from) != count - total)
			break;
	}
	for (; phys && pages; pages--)
		pmm_free_frame(phys + (pages - 1) * PAGE_SIZE_4KB);
	if (total)
		fsnotify_file(f, IN_MODIFY);
	return total ? (int64_t)total : ret;
}

int vfs_pread(struct vfs_file *f, char *buf, size_t count, off_t offset)
{
    if (!f)
        return -EBADF;
    if (count == 0)
        return 0;
    if (!buf)
        return -EFAULT;
    if (offset < 0)
        return -EINVAL;
    if ((f->flags & IR0_O_ACCMODE) == IR0_O_WRONLY)
        return -EBADF;

    size_t done = 0;
    int ret = vfs_file_io_read(f, buf, count, &done, offset);

    if (ret != 0)
        return ret;
    vfs_file_read_done(f, done);
    return (int)done;
}

int vfs_pwrite(struct vfs_file *f, const char *buf, size_t count, off_t offset)
{
    if (!f)
        return -EBADF;
    if (count == 0)
        return 0;
    if (!buf)
        return -EFAULT;
    if (offset < 0)
        return -EINVAL;
    if ((f->flags & IR0_O_ACCMODE) == IR0_O_RDONLY)
        return -EBADF;

    /*
     * pwrite(2) BUGS: on an O_APPEND file Linux appends whatever the
     * offset (generic_write_checks()); the file position does not move.
     */
    if (f->flags & IR0_O_APPEND) {
        stat_t st;

        if (vfs_fstat(f, &st) == 0)
            offset = st.st_size;
    }

    size_t done = 0;
    int ret = vfs_file_io_write(f, buf, count, &done, offset);

    if (ret != 0)
        return ret;
    if (done)
        fsnotify_file(f, IN_MODIFY);
    return (int)done;
}

int vfs_close(struct vfs_file *f)
{
	if (!f)
		return -EBADF;
	if (f->inode && !(f->flags & IR0_O_PATH))
		fsnotify_file(f, (f->flags & IR0_O_ACCMODE) == IR0_O_RDONLY ?
					IN_CLOSE_NOWRITE :
					IN_CLOSE_WRITE);
	locks_remove_file(f);
	vfs_allow_write(f);
	iput(f->inode);
	dput(f->f_dentry);
	kfree(f->dirents);
	ns_cred_put(&f->f_cred);
	if (f->mnt_writer)
		mnt_drop_write(f->f_mnt);
	mntput(f->f_mnt);
	kfree(f);
	return 0;
}

off_t vfs_lseek(struct vfs_file *f, off_t offset, int whence)
{
    if (!f)
        return -EBADF;

    off_t new_pos;
    switch (whence) {
    case SEEK_SET:
        new_pos = offset;
        break;
    case SEEK_CUR:
        if (ir0_add_overflow(f->pos, offset, &new_pos))
            return -EOVERFLOW;
        break;
    case SEEK_END: {
        stat_t st;
        int ret = vfs_fstat(f, &st);

        if (ret != 0)
            return ret;
        if (ir0_add_overflow(st.st_size, offset, &new_pos))
            return -EOVERFLOW;
        break;
    }
    default:
        return -EINVAL;
    }

    if (new_pos < 0)
        return -EINVAL;
    f->pos = new_pos;
    return new_pos;
}

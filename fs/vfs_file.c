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
#include <ir0/kmem.h>
#include <ir0/fcntl.h>
#include <ir0/file_lock.h>
#include <ir0/cred.h>
#include <ir0/dcache.h>
#include <ir0/filemap.h>
#include <ir0/fsnotify.h>
#include <ir0/klog.h>
#include <ir0/overflow.h>
#include <ir0/inode.h>
#include <ir0/process.h>
#include <ir0/swap.h>
#include <string.h>
#include "vfs_internal.h"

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

/*
 * Pin the inode of the regular file @path opens (Linux do_dentry_open()
 * takes the inode from the dentry). The walk and the reference share one
 * fs-op critical section, so no unlink frees the file in between.
 */
static int vfs_file_bind_inode(const char *path, struct vfs_file *f)
{
    struct nameidata nd;
    int ret;

    vfs_fs_op_acquire();
    ret = vfs_path_walk(path, 0, &nd);
    /* A named file (proc, sysfs) does its I/O by name. */
    if (ret == 0 && S_ISREG(nd.dentry->d_inode->i_mode) &&
        nd.dentry->d_sb->s_op->iops->read)
    {
        f->inode = nd.dentry->d_inode;
        ihold(f->inode);
        if ((f->flags & IR0_O_ACCMODE) != IR0_O_RDONLY)
            ret = vfs_file_claim(f, 1);
    }
    vfs_path_release(&nd);
    vfs_fs_op_release();
    return ret;
}

int vfs_tmpfile(const char *path, int flags, mode_t mode,
                struct vfs_file **out)
{
    const struct ir0_task_cred *cred = ir0_current_cred();
    char *name __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!name)
        return -ENOMEM;
    const struct vfs_inode_ops *iops = NULL;
    struct inode *dir = NULL;
    struct inode *inode = NULL;
    struct vfs_file *f;
    struct nameidata nd;
    stat_t st;
    int ret;

    if (!out)
        return -EFAULT;
    if (!cred)
        return -ESRCH;
    ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;
    vfs_fs_op_acquire();
    ret = vfs_path_walk(path, LOOKUP_FOLLOW | LOOKUP_PERM, &nd);
    if (ret == 0)
    {
        dir = nd.dentry->d_inode;
        iops = nd.dentry->d_sb->s_op->iops;
        ret = S_ISDIR(dir->i_mode) ? inode_stat(dir, &st) : -ENOTDIR;
    }
    /* Linux do_tmpfile(): mnt_want_write(), then vfs_tmpfile(). */
    if (ret == 0 && vfs_mount_is_readonly(nd.path))
        ret = -EROFS;
    if (ret == 0 && generic_permission(cred, &st,
                                       ACCESS_WRITE | ACCESS_EXEC) != 0)
        ret = -EACCES;
    if (ret == 0 && !iops->tmpfile)
        ret = -EOPNOTSUPP;
    if (ret == 0)
        ret = iops->tmpfile(dir, S_IFREG | (mode & 07777 & ~cred->umask),
                            &st);
    if (ret == 0)
    {
        inode = iget(dir->i_sb, nd.path, &st);
        if (!inode)
        {
            struct inode lost = { .i_sb = dir->i_sb, .i_ino = st.st_ino,
                                  .i_mode = S_IFREG };

            if (iops->evict)
                iops->evict(&lost);
            ret = -ENOMEM;
        }
    }
    if (ret == 0)
    {
        /* Nameless: the last iput() evicts it unless linkat() names it. */
        inode_state_change(inode, I_ORPHAN |
                           ((flags & IR0_O_EXCL) ? 0 : I_LINKABLE), 0);
        /* What /proc/<pid>/fd/<n> shows, as Linux d_path(). */
        snprintf(name, VFS_PATH_MAX, "%s/#%lu (deleted)",
                 strcmp(nd.path, "/") == 0 ? "" : nd.path,
                 (unsigned long)st.st_ino);
    }
    vfs_path_release(&nd);
    vfs_fs_op_release();
    if (ret != 0)
        return ret;
    f = vfs_file_alloc(name, flags);
    if (!f)
    {
        iput(inode);
        return -ENOMEM;
    }
    f->inode = inode;
    if ((flags & IR0_O_ACCMODE) != IR0_O_RDONLY)
        (void)vfs_file_claim(f, 1); /* nobody runs a new file */
    fsnotify_change(f->path, f->inode, IN_OPEN);
    *out = f;
    return 0;
}

/* vfs_open() under the fs-op lock. *@truncated: a mapped file it emptied. */
static int vfs_open_file(const char *path, int flags, mode_t mode,
                         struct vfs_file **out, struct inode **truncated)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    char *rpath __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rpath)
        return -ENOMEM;
    stat_t st;
    int ret = vfs_validate_path(path);
    if (ret != 0) return ret;
    vfs_resolve_dirs(path, rpath, VFS_PATH_MAX);
    path = rpath;
    if (!out)     return -EFAULT;
    if (!ir0_current_cred())
        return -ESRCH;

    if (!ir0_open_flags_ok_for_vfs(flags))
    {
        if (DEBUG_VFS)
            klog_info("VFS", "CLASSIFY VFS_LINUX_RAW_FLAGS_REJECTED");
        return -EINVAL;
    }

    if (vfs_mount_is_readonly(path) &&
        ((flags & IR0_O_ACCMODE) != IR0_O_RDONLY || (flags & IR0_O_CREAT)))
        return -EROFS;

    ret = vfs_check_dir_traverse(path);
    if (ret != 0)
        return ret;

    struct vfs_ops *ops = vfs_ops_for_path(path);
    if (!ops)
        return -ENODEV;

    ret = vfs_stat(path, &st);
    if (ret != 0 && !(flags & IR0_O_CREAT))
        return ret == -ENOTDIR ? ret : -ENOENT;
    if (ret != 0)
    {
        /* Only a new file changes the parent directory. */
        ret = may_create(path);
        if (ret != 0)
            return ret;
        /* open(2): the caller's mode is authoritative, 0000 included. */
        {
            struct nameidata nd;
            int used = 0;

            ret = vfs_path_walk(path, LOOKUP_PARENT, &nd);
            if (ret == 0 && nd.dentry && nd.dentry->d_inode && nd.last[0])
            {
                ret = inode_create(nd.dentry->d_inode, nd.last, mode & 07777);
                used = ret != -ENOSYS;
            }
            vfs_path_release(&nd);
            if (used)
            {
                if (ret == 0)
                {
                    vfs_dcache_invalidate(path);
                    fsnotify_create(path);
                }
            }
            else if (!ops->create)
                return -ENOSYS;
            else
                ret = vfs_ops_create(ops, path, mode & 07777);
        }
        if (ret == 0)
            ret = vfs_init_owner(ops, path);
        if (ret != 0)
            return ret;
        if (DEBUG_VFS)
            klog_info("VFS", "CLASSIFY VFS_CREATE_SEMANTICS_GENERIC");
    }
    else
    {
        int accmode = flags & IR0_O_ACCMODE;
        int acc = 0;

        /* O_CREAT never replaces a directory, which only opens to read. */
        if (S_ISDIR(st.st_mode) &&
            ((flags & IR0_O_CREAT) || accmode != IR0_O_RDONLY))
            return -EISDIR;
        if ((flags & IR0_O_CREAT) && (flags & IR0_O_EXCL))
            return -EEXIST;
        if ((flags & IR0_O_DIRECTORY) && !S_ISDIR(st.st_mode))
            return -ENOTDIR;
        /*
         * The caller looked before, and the name was not special then.
         * O_PATH names any file and asks no access to it (Linux
         * do_o_path()); its filesystem does not open it either.
         */
        if (!(flags & IR0_O_PATH) && !S_ISREG(st.st_mode) &&
            !S_ISDIR(st.st_mode))
            return -ESTALE;

        if (accmode == IR0_O_RDONLY || accmode == IR0_O_RDWR)
            acc |= ACCESS_READ;
        if (accmode == IR0_O_WRONLY || accmode == IR0_O_RDWR)
            acc |= ACCESS_WRITE;
        if (!(flags & IR0_O_PATH) &&
            inode_permission(path, ir0_current_cred(), &st, acc) != 0)
            return -EACCES;
    }

    /* Linux may_open(): O_NOATIME needs the owner or CAP_FOWNER. */
    if ((flags & IR0_O_NOATIME) && ops->stat &&
        vfs_ops_stat(ops, path, &st) == 0 &&
        !inode_owner_or_capable(ir0_current_cred(), st.st_uid))
        return -EPERM;

    if ((flags & IR0_O_TRUNC) && ((flags & IR0_O_ACCMODE) != IR0_O_RDONLY))
    {
        if (!ops->stat || vfs_ops_stat(ops, path, &st) != 0)
            return -ENOENT;
        if (S_ISDIR(st.st_mode))
            return -EISDIR;
        if (S_ISREG(st.st_mode))
        {
            ret = vfs_truncate_file(path, 0, truncated);
            if (ret != 0)
                return ret;
            if (DEBUG_VFS)
                klog_info("VFS", "CLASSIFY VFS_TRUNCATE_GENERIC");
        }
    }

    if (ops->open && !(flags & IR0_O_PATH))
    {
        ret = vfs_ops_open(ops, path, flags);
        if (ret != 0)
            return ret;
    }

    struct vfs_file *f = vfs_file_alloc(path, flags);
    if (!f)
        return -ENOMEM;
    ret = vfs_file_bind_inode(path, f);
    if (ret != 0)
    {
        vfs_close(f);
        return ret;
    }
    vfs_mount_file_opened(f);
    vfs_sysfs_file_opened(f);

    *out = f;
    return 0;
}

int vfs_open(const char *path, int flags, mode_t mode, struct vfs_file **out)
{
    struct inode *truncated = NULL;
    int ret = vfs_open_file(path, flags, mode, out, &truncated);

    filemap_unmap_truncated(truncated, 0);
    iput(truncated);
    return ret;
}

int vfs_open_exec(const char *path, struct vfs_file **out)
{
	vfs_op_t op __free(vfs_op) = vfs_op_begin();
	struct vfs_file *f = NULL;
	struct nameidata nd;
	stat_t st;
	int ret = vfs_validate_path(path);

	if (ret != 0)
		return ret;
	ret = vfs_path_walk(path, LOOKUP_FOLLOW | LOOKUP_PERM, &nd);
	if (ret == 0)
		ret = inode_stat(nd.dentry->d_inode, &st);
	if (ret == 0 &&
	    (!S_ISREG(st.st_mode) ||
	     generic_permission(ir0_current_cred(), &st, ACCESS_EXEC) != 0))
		ret = -EACCES;
	if (ret == 0)
	{
		f = vfs_file_alloc(nd.path, IR0_O_RDONLY);
		if (!f)
			ret = -ENOMEM;
	}
	if (ret == 0 && nd.dentry->d_sb->s_op->iops->read)
	{
		f->inode = nd.dentry->d_inode;
		ihold(f->inode);
		ret = vfs_file_claim(f, -1);
	}
	vfs_path_release(&nd);
	if (ret == 0)
		*out = f;
	else if (f)
		(void)vfs_close(f);
	return ret;
}

/*
 * Backend I/O of an open file: through its inode when it has one, else
 * through its name.
 */
static int vfs_file_io_read(struct vfs_file *f, void *buf, size_t count,
                            size_t *done, off_t offset)
{
    struct vfs_ops *ops;

    if (f->inode)
        return inode_read(f->inode, buf, count, done, offset);
    ops = vfs_ops_for_path(f->path);
    if (!ops || !ops->read)
        return -ENOSYS;
    return vfs_ops_read(ops, f->path, buf, count, done, offset);
}

static int vfs_file_io_write(struct vfs_file *f, const void *buf, size_t count,
                             size_t *done, off_t offset)
{
    struct vfs_ops *ops;

    if (f->inode)
    {
        /* Linux IS_SWAPFILE(): an active swap file is not written. */
        if (ir0_swap_path_busy(f->path))
            return -ETXTBSY;
        return inode_write(f->inode, buf, count, done, offset);
    }
    ops = vfs_ops_for_path(f->path);
    if (!ops || !ops->write)
        return -ENOSYS;
    return vfs_ops_write(ops, f->path, buf, count, done, offset);
}

int vfs_fstat(struct vfs_file *f, stat_t *st)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    if (!f || !st)
        return -EINVAL;
    if (f->inode)
        return inode_stat(f->inode, st);
    return vfs_stat(f->path, st);
}

int vfs_ftruncate(struct vfs_file *f, size_t length)
{
    int ret;

    if (!f)
        return -EBADF;
    if (!f->inode)
        return vfs_truncate(f->path, length);
    if (ir0_swap_path_busy(f->path))
        return -ETXTBSY;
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
    if (ir0_swap_path_busy(f->path))
        return -ETXTBSY;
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
    vfs_sysfs_file_read(f);
    if (done)
        fsnotify_change(f->path, f->inode, IN_ACCESS);
    return (int)done;
}

int vfs_write(struct vfs_file *f, const char *buf, size_t count)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    off_t new_pos;
    if (!f)   return -EBADF;
    if (count == 0) return 0;
    if (!buf) return -EFAULT;
    if ((f->flags & IR0_O_ACCMODE) == IR0_O_RDONLY)
        return -EBADF;
    if (vfs_mount_is_readonly(f->path))
        return -EROFS;

    /*
     * O_APPEND: move to end before every write.
     * We grab the current size via stat.
     */
    if (f->flags & IR0_O_APPEND) {
        stat_t st;
        if (vfs_fstat(f, &st) == 0)
            f->pos = st.st_size;
    }

    size_t done = 0;
    int ret = vfs_file_io_write(f, buf, count, &done, f->pos);
    if (ret != 0)
        return ret;
    if (done > count)
        return -EIO;
    if (ir0_off_add_size_overflow(f->pos, done, &new_pos))
        return -EOVERFLOW;
    f->pos = new_pos;
    if (done)
        fsnotify_change(f->path, f->inode, IN_MODIFY);
    return (int)done;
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
    vfs_sysfs_file_read(f);
    if (done)
        fsnotify_change(f->path, f->inode, IN_ACCESS);
    return (int)done;
}

int vfs_pwrite(struct vfs_file *f, const char *buf, size_t count, off_t offset)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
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
    if (vfs_mount_is_readonly(f->path))
        return -EROFS;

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
        fsnotify_change(f->path, f->inode, IN_MODIFY);
    return (int)done;
}

int vfs_close(struct vfs_file *f)
{
	if (!f)
		return -EBADF;
	if (f->inode)
		fsnotify_change(f->path, f->inode,
				(f->flags & IR0_O_ACCMODE) == IR0_O_RDONLY ?
					IN_CLOSE_NOWRITE :
					IN_CLOSE_WRITE);
	locks_remove_file(f);
	vfs_allow_write(f);
	iput(f->inode);
	kfree(f->dirents);
	kfree(f);
	return 0;
}

off_t vfs_lseek(struct vfs_file *f, off_t offset, int whence)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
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

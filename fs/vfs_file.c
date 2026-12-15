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
#include <ir0/flock.h>
#include <ir0/exec_read_trace.h>
#include <ir0/cred.h>
#include <ir0/dcache.h>
#include <ir0/klog.h>
#include <ir0/overflow.h>
#include <ir0/inode.h>
#include <ir0/process.h>
#include <ir0/smp_lock.h>
#include <ir0/swap.h>
#include <string.h>
#include "vfs_internal.h"

#define VFS_READ_FILE_MAX_BYTES (64U * 1024U * 1024U)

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

static int vfs_exec_audit_active;
static const char *vfs_exec_audit_path;

void vfs_exec_audit_begin(const char *path)
{
    /* Exec ATA dump retired; KTM covers validation. */
    (void)path;
    vfs_exec_audit_active = 0;
    vfs_exec_audit_path = NULL;
}

void vfs_exec_audit_end(void)
{
    vfs_exec_audit_active = 0;
    vfs_exec_audit_path = NULL;
}

int vfs_exec_audit_is_active(void)
{
    return vfs_exec_audit_active;
}

static void vfs_exec_audit_log(const char *stage, const char *path, int ret,
                               off_t offset, size_t req, size_t got,
                               uint64_t st_ino, int64_t st_size)
{
    if (!vfs_exec_audit_active)
        return;

    klog_info_fmt("EXEC_AUDIT",
                  "VFS stage=%s path=%s ret=%d offset=0x%llx req=0x%llx got=0x%llx st_ino=0x%llx st_size=0x%llx",
                  stage ? stage : "?", path ? path : "(null)", ret,
                  (unsigned long long)offset, (unsigned long long)req,
                  (unsigned long long)got, (unsigned long long)st_ino,
                  (unsigned long long)st_size);
}

/* ------------------------------------------------------------------ */
/*  File operations                                                    */
/* ------------------------------------------------------------------ */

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
    *out = f;
    return 0;
}

int vfs_open(const char *path, int flags, mode_t mode, struct vfs_file **out)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    char *rpath __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rpath)
        return -ENOMEM;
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

    if (flags & IR0_O_CREAT)
    {
        stat_t st;
        int target_exists;

        target_exists = (ops->stat && vfs_ops_stat(ops, path, &st) == 0) ? 1 : 0;

        /* open(2): O_CREAT never replaces a directory; it is EISDIR. */
        if (target_exists && S_ISDIR(st.st_mode))
            return -EISDIR;

        if (!target_exists)
        {
            /* Only a new file changes the parent directory. */
            ret = may_create(path);
            if (ret != 0)
                return ret;
            if (ops->create)
            {
                /* open(2): the caller's mode is authoritative, 0000 included. */
                mode_t fmode = mode & 07777;

                ret = vfs_ops_create(ops, path, fmode);
                if (ret == 0)
                    ret = vfs_init_owner(ops, path);
                if (ret != 0)
                    return ret;
                if (DEBUG_VFS)
                    klog_info("VFS", "CLASSIFY VFS_CREATE_SEMANTICS_GENERIC");
            }
            else
            {
                return -ENOSYS;
            }
        }
        else if (flags & IR0_O_EXCL)
        {
            return -EEXIST;
        }
    }
    else
    {
        int acc = 0;
        int accmode = flags & IR0_O_ACCMODE;
        stat_t st;

        ret = vfs_stat(path, &st);
        if (ret != 0)
            return ret == -ENOTDIR ? ret : -ENOENT;
        /* open(2): a directory opens read-only. */
        if (S_ISDIR(st.st_mode) && accmode != IR0_O_RDONLY)
            return -EISDIR;

        if (accmode == IR0_O_RDONLY || accmode == IR0_O_RDWR)
            acc |= ACCESS_READ;
        if (accmode == IR0_O_WRONLY || accmode == IR0_O_RDWR)
            acc |= ACCESS_WRITE;
        if (generic_permission(ir0_current_cred(), &st, acc) != 0)
            return -EACCES;
    }

    /* Linux may_open(): O_NOATIME needs the owner or privilege. */
    if ((flags & IR0_O_NOATIME) && !ir0_cred_is_root())
    {
        stat_t st;

        if (ops->stat && vfs_ops_stat(ops, path, &st) == 0 &&
            st.st_uid != ir0_current_cred()->euid)
            return -EPERM;
    }

    if ((flags & IR0_O_TRUNC) && ((flags & IR0_O_ACCMODE) != IR0_O_RDONLY))
    {
        stat_t st;

        if (!ops->stat || vfs_ops_stat(ops, path, &st) != 0)
            return -ENOENT;
        if (S_ISDIR(st.st_mode))
            return -EISDIR;
        if (S_ISREG(st.st_mode))
        {
            ret = vfs_truncate(path, 0);
            if (ret != 0)
                return ret;
            if (DEBUG_VFS)
                klog_info("VFS", "CLASSIFY VFS_TRUNCATE_GENERIC");
        }
    }

    if (ops->open)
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

    *out = f;
    return 0;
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
    /* proc, sys and dev report state that others change under it. */
    lock_kernel();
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
    lock_kernel();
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
    inode_unlock(f->inode);
    return ret;
}

int vfs_read(struct vfs_file *f, char *buf, size_t count)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    off_t new_pos;
    if (!f)   return -EBADF;
    if (count == 0) return 0;
    if (!buf) return -EFAULT;
    if ((f->flags & IR0_O_ACCMODE) == IR0_O_WRONLY)
        return -EBADF;

    size_t done = 0;
    int ret = vfs_file_io_read(f, buf, count, &done, f->pos);
    if (vfs_exec_audit_active)
    {
        vfs_exec_audit_log("vfs_read", f->path, ret, f->pos, count, done, 0, -1);
    }
    if (ret != 0)
        return ret;
    if (done > count)
        return -EIO;
    if (ir0_off_add_size_overflow(f->pos, done, &new_pos))
        return -EOVERFLOW;
    f->pos = new_pos;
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
    return (int)done;
}

int vfs_pread(struct vfs_file *f, char *buf, size_t count, off_t offset)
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
    if ((f->flags & IR0_O_ACCMODE) == IR0_O_WRONLY)
        return -EBADF;

    size_t done = 0;
    int ret = vfs_file_io_read(f, buf, count, &done, offset);

    if (ret != 0)
        return ret;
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
    return (int)done;
}

int vfs_close(struct vfs_file *f)
{
	if (!f)
		return -EBADF;
	ir0_flock_release_file(f);
	locks_remove_file(f);
	iput(f->inode);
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

int vfs_read_file(const char *path, void **data, size_t *size)
{
    struct vfs_ops *ops;
    char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!backend)
        return -ENOMEM;
    stat_t st;
    int ret;
    size_t fsize;
    void *buf;
    size_t total;

    if (!path || !data || !size || path[0] != '/')
    {
        if (vfs_exec_audit_active)
            vfs_exec_audit_log("read_file_bad_path", path, -EINVAL, 0, 0, 0, 0, -1);
        return -EINVAL;
    }

    ops = vfs_ops_for_path(path);
    if (!ops || !ops->read || !ops->stat)
    {
        if (vfs_exec_audit_active)
        {
            klog_info_fmt("EXEC_AUDIT", "VFS stage=lookup_no_ops path=%s ops=%p",
                          path, (const void *)ops);
            vfs_exec_audit_log("lookup_fail", path, -ENOSYS, 0, 0, 0, 0, -1);
        }
        return -ENOSYS;
    }

    if (vfs_exec_audit_active)
    {
        klog_info_fmt("EXEC_AUDIT", "VFS stage=lookup_ok path=%s ops=%p", path,
                      (const void *)ops);
    }

    ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
    if (ret != 0)
        return ret;
    vfs_fs_op_acquire();

    ret = ops->stat(backend, &st);
    if (ret != 0)
    {
        vfs_exec_audit_log("stat_fail", path, ret, 0, 0, 0, 0, -1);
        vfs_fs_op_release();
        return ret;
    }

    if (st.st_size < 0)
    {
        vfs_exec_audit_log("stat_bad_size", path, -EIO, 0, 0, 0,
                           (uint64_t)st.st_ino, st.st_size);
        vfs_fs_op_release();
        return -EIO;
    }

    fsize = (size_t)st.st_size;
    vfs_exec_audit_log("stat_ok", path, 0, 0, 0, 0,
                       (uint64_t)st.st_ino, st.st_size);

    if (fsize > VFS_READ_FILE_MAX_BYTES)
    {
        vfs_exec_audit_log("file_too_large", path, -EFBIG, 0, fsize, 0,
                           (uint64_t)st.st_ino, st.st_size);
        vfs_fs_op_release();
        return -EFBIG;
    }
    if (fsize == 0)
    {
        *data = NULL;
        *size = 0;
        vfs_exec_audit_log("file_size_zero", path, 0, 0, 0, 0,
                           (uint64_t)st.st_ino, 0);
        vfs_fs_op_release();
        return 0;
    }

    buf = kmalloc(fsize);
    if (!buf)
    {
        /* Audit is usually off; this path decides whether an -ENOMEM from
         * exec is the image buffer or something further down. */
        klog_notice_fmt("VFS", "read_file no mem size=%x\n",
                        (unsigned)fsize);
        vfs_exec_audit_log("kmalloc_fail", path, -ENOMEM, 0, fsize, 0,
                           (uint64_t)st.st_ino, st.st_size);
        vfs_fs_op_release();
        return -ENOMEM;
    }

    total = 0;

    while (total < fsize)
    {
        size_t chunk = 0;

        ret = ops->read(backend, (uint8_t *)buf + total, fsize - total,
                        &chunk, (off_t)total);
        if (ret != 0)
        {
            vfs_exec_audit_log("read_err", path, ret, (off_t)total,
                               fsize - total, total,
                               (uint64_t)st.st_ino, st.st_size);
            exec_read_trace_vfs_read_file(path, (uint64_t)st.st_ino,
                                          st.st_size, (off_t)total,
                                          fsize - total, ret);
            kfree(buf);
            vfs_fs_op_release();
            return ret;
        }
        if (chunk == 0)
        {
            vfs_exec_audit_log("read_zero", path, -EIO, (off_t)total,
                               fsize - total, total,
                               (uint64_t)st.st_ino, st.st_size);
            kfree(buf);
            vfs_fs_op_release();
            return -EIO;
        }
        vfs_exec_audit_log("read_chunk", path, 0, (off_t)total,
                           fsize - total, chunk,
                           (uint64_t)st.st_ino, st.st_size);
        total += chunk;
    }

    if (total < fsize)
    {
        vfs_exec_audit_log("read_short", path, -EIO, (off_t)total,
                           fsize, total,
                           (uint64_t)st.st_ino, st.st_size);
        kfree(buf);
        vfs_fs_op_release();
        return -EIO;
    }

    *data = buf;
    *size = total;
    vfs_exec_audit_log("read_ok", path, 0, 0, fsize, total,
                       (uint64_t)st.st_ino, st.st_size);
    vfs_fs_op_release();
    return 0;
}

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: vfs.c
 * Description: VFS core — fs-op serialization, backend path
 *              translation and the path helpers the vfs_*.c units
 *              share.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/chmod.h>
#include <ir0/cred.h>
#include <ir0/cpu.h>
#include <ir0/dcache.h>
#include <ir0/filemap.h>
#include <ir0/fsnotify.h>
#include <ir0/inode.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/problems.h>
#include <ir0/process.h>
#include <string.h>
#include "vfs_internal.h"

/*
 * One fs_ops critical section at a time. Recursive: vfs_open() ->
 * vfs_truncate(), vfs_utimens() -> vfs_stat(), by the same task. The depth
 * is the holder's; the boot context, before the first task, has no task.
 */
static DEFINE_MUTEX(vfs_fs_op_lock);
static int vfs_fs_op_depth;

void vfs_fs_op_acquire(void)
{
	if (!mutex_is_held(&vfs_fs_op_lock))
		mutex_lock(&vfs_fs_op_lock);
	vfs_fs_op_depth++;
}

void vfs_fs_op_release(void)
{
	if (--vfs_fs_op_depth == 0)
		mutex_unlock(&vfs_fs_op_lock);
}

/*
 * The inode whose page cache must follow I/O by name on @backend, with a
 * reference, or NULL when no cache exists. fs-op lock held.
 */
static struct inode *vfs_cached_inode(const char *path, const char *backend)
{
	return filemap_active() ? ilookup(vfs_sb_for_path(path), backend) : NULL;
}

int vfs_ops_stat(struct vfs_ops *ops, const char *path, stat_t *st)
{
	struct super_block *sb;
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	int ret;

	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	vfs_fs_op_acquire();
	ret = ops->stat(backend, st);
	if (ret == 0 && (sb = vfs_sb_for_path(path)) != NULL)
	{
		st->st_dev = sb->s_dev;
		if (st->st_ino == 0 && ops->iops == &simple_name_iops)
			st->st_ino = name_ino(sb, backend);
	}
	vfs_fs_op_release();
	return ret;
}

int vfs_ops_read(struct vfs_ops *ops, const char *path, void *buf,
		 size_t count, size_t *done, off_t offset)
{
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	int ret;

	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	if (ops->unlocked_read)
		return ops->read(backend, buf, count, done, offset);
	vfs_fs_op_acquire();
	ret = ops->read(backend, buf, count, done, offset);
	if (ret == 0 && done)
	{
		struct inode *inode = vfs_cached_inode(path, backend);

		filemap_sync_read(inode, buf, *done, offset);
		iput(inode);
	}
	vfs_fs_op_release();
	return ret;
}

int vfs_ops_write(struct vfs_ops *ops, const char *path, const void *buf,
		  size_t count, size_t *done, off_t offset)
{
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	int ret;

	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	vfs_fs_op_acquire();
	ret = ops->write(backend, buf, count, done, offset);
	if (ret == 0 && done)
	{
		struct inode *inode = vfs_cached_inode(path, backend);

		filemap_sync_write(inode, buf, *done, offset);
		iput(inode);
	}
	vfs_fs_op_release();
	return ret;
}

int vfs_ops_create(struct vfs_ops *ops, const char *path, mode_t mode)
{
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	int ret;

	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	vfs_fs_op_acquire();
	ret = ops->create(backend, mode);
	if (ret == 0)
	{
		vfs_dcache_invalidate(path);
	}
	vfs_fs_op_release();
	if (ret == 0)
		fsnotify_create(path);
	return ret;
}

int vfs_ops_mkdir(struct vfs_ops *ops, const char *path, mode_t mode)
{
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	int ret;

	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	vfs_fs_op_acquire();
	ret = ops->mkdir(backend, mode);
	if (ret == 0)
	{
		vfs_dcache_invalidate(path);
	}
	vfs_fs_op_release();
	if (ret == 0)
		fsnotify_create(path);
	return ret;
}

int vfs_ops_unlink(struct vfs_ops *ops, const char *path)
{
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	struct fsnotify_obj obj;
	int ret;

	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	fsnotify_prepare(path, &obj);
	vfs_fs_op_acquire();
	ret = ops->unlink(backend);
	if (ret == 0)
	{
		vfs_dcache_invalidate(path);
	}
	vfs_fs_op_release();
	if (ret == 0)
		fsnotify_remove(path, &obj);
	return ret;
}

int vfs_ops_rmdir(struct vfs_ops *ops, const char *path)
{
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	struct fsnotify_obj obj;
	int ret;

	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	fsnotify_prepare(path, &obj);
	vfs_fs_op_acquire();
	ret = ops->rmdir(backend);
	if (ret == 0)
	{
		vfs_dcache_invalidate(path);
	}
	vfs_fs_op_release();
	if (ret == 0)
		fsnotify_remove(path, &obj);
	return ret;
}

int vfs_ops_readdir(struct vfs_ops *ops, const char *path,
		    struct vfs_dirent *entries, int max)
{
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	int ret;

	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	vfs_fs_op_acquire();
	ret = ops->readdir(backend, entries, max);
	vfs_fs_op_release();
	return ret;
}

int vfs_ops_open(struct vfs_ops *ops, const char *path, int flags)
{
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	int ret;

	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	vfs_fs_op_acquire();
	ret = ops->open(backend, flags);
	vfs_fs_op_release();
	return ret;
}

int vfs_ops_link(struct vfs_ops *ops, const char *oldpath,
		 const char *newpath)
{
	char *old_backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!old_backend)
		return -ENOMEM;
	char *new_backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!new_backend)
		return -ENOMEM;
	int ret;

	ret = vfs_backend_path(ops, oldpath, old_backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	ret = vfs_backend_path(ops, newpath, new_backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	vfs_fs_op_acquire();
	ret = ops->link(old_backend, new_backend);
	if (ret == 0)
	{
		vfs_dcache_invalidate(newpath);
	}
	vfs_fs_op_release();
	if (ret == 0)
	{
		fsnotify_change(oldpath, NULL, IN_ATTRIB);
		fsnotify_create(newpath);
	}
	return ret;
}

int vfs_ops_mknod(struct vfs_ops *ops, const char *path, mode_t mode,
		  dev_t rdev)
{
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	int ret;

	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	vfs_fs_op_acquire();
	ret = ops->mknod(backend, mode, rdev);
	if (ret == 0)
	{
		vfs_dcache_invalidate(path);
	}
	vfs_fs_op_release();
	if (ret == 0)
		fsnotify_create(path);
	return ret;
}

int vfs_ops_symlink(struct vfs_ops *ops, const char *target,
		    const char *linkpath)
{
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	int ret;

	ret = vfs_backend_path(ops, linkpath, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	vfs_fs_op_acquire();
	ret = ops->symlink(target, backend);
	if (ret == 0)
	{
		vfs_dcache_invalidate(linkpath);
	}
	vfs_fs_op_release();
	if (ret == 0)
		fsnotify_create(linkpath);
	return ret;
}

int vfs_ops_readlink(struct vfs_ops *ops, const char *path, char *buf,
		     size_t buflen)
{
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	int ret;

	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	vfs_fs_op_acquire();
	ret = ops->readlink(backend, buf, buflen);
	vfs_fs_op_release();
	return ret;
}

int vfs_ops_rename(struct vfs_ops *ops, const char *oldpath,
		   const char *newpath)
{
	char *old_backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!old_backend)
		return -ENOMEM;
	char *new_backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!new_backend)
		return -ENOMEM;
	struct fsnotify_obj obj;
	struct fsnotify_obj old;
	int ret;

	ret = vfs_backend_path(ops, oldpath, old_backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	ret = vfs_backend_path(ops, newpath, new_backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	fsnotify_prepare(oldpath, &obj);
	fsnotify_prepare(newpath, &old);
	vfs_fs_op_acquire();
	ret = ops->rename(old_backend, new_backend);
	if (ret == 0)
	{
		vfs_dcache_invalidate(oldpath);
		vfs_dcache_invalidate(newpath);
	}
	vfs_fs_op_release();
	if (ret == 0)
		fsnotify_move(oldpath, newpath, &obj, &old);
	return ret;
}

void vfs_pagecache_lock(void)
{
	vfs_fs_op_acquire();
}

void vfs_pagecache_unlock(void)
{
	vfs_fs_op_release();
}

int vfs_ops_chown(struct vfs_ops *ops, const char *path, uid_t owner,
		  gid_t group)
{
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	int ret;

	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	vfs_fs_op_acquire();
	ret = ops->chown(backend, owner, group);
	vfs_fs_op_release();
	if (ret == 0)
		fsnotify_change(path, NULL, IN_ATTRIB);
	return ret;
}

int vfs_ops_chmod(struct vfs_ops *ops, const char *path, mode_t mode)
{
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	int ret;

	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	vfs_fs_op_acquire();
	ret = ops->chmod(backend, mode);
	vfs_fs_op_release();
	if (ret == 0)
		fsnotify_change(path, NULL, IN_ATTRIB);
	return ret;
}

int vfs_ops_truncate(struct vfs_ops *ops, const char *path, size_t length,
		     struct inode **cached)
{
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	int ret;

	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	vfs_fs_op_acquire();
	*cached = vfs_cached_inode(path, backend);
	ret = inode_text_busy(*cached) ? -ETXTBSY :
					 ops->truncate(backend, length);
	if (ret == 0)
		filemap_sync_truncate(*cached, length);
	vfs_fs_op_release();
	if (ret == 0)
		fsnotify_change(path, *cached, IN_MODIFY);
	return ret;
}

int vfs_ops_utimens(struct vfs_ops *ops, const char *path,
		    const struct timespec times[2])
{
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!backend)
		return -ENOMEM;
	int ret;

	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	vfs_fs_op_acquire();
	ret = ops->utimens(backend, times);
	vfs_fs_op_release();
	if (ret == 0)
		fsnotify_change(path, NULL, IN_ATTRIB);
	return ret;
}

/* ------------------------------------------------------------------ */
/*  Internal helpers                                                   */
/* ------------------------------------------------------------------ */

int vfs_validate_path(const char *path)
{
    if (!path)
        return -EINVAL;
    size_t len = strlen(path);
    if (len == 0)
        return -EINVAL;
    if (len >= VFS_PATH_MAX)
        return -ENAMETOOLONG;

    /*
     * A name may hold any byte but '/' and NUL (Linux path_resolution(7));
     * a filesystem with a narrower alphabet refuses the rest itself.
     */
    int comp = 0;
    for (const char *p = path; *p; p++) {
        if (*p == '/')
            comp = 0;
        else if (++comp > 255)
            return -ENAMETOOLONG;
    }
    return 0;
}

int vfs_backend_path(struct vfs_ops *ops, const char *path,
		     char *backend, size_t backend_size)
{
    struct vfs_mount *m;
    const char *suffix;
    size_t base_len;
    size_t suffix_len;

    if (!ops || !path || !backend || backend_size == 0)
        return -EINVAL;
    m = vfs_find_mount(path);
    if (!m || !m->fs || m->fs->ops != ops)
        return -ENODEV;

    if (strcmp(m->path, "/") == 0)
        suffix = path;
    else
        suffix = path + strlen(m->path);

    base_len = strlen(m->backend_path);
    suffix_len = strlen(suffix);
    if (strcmp(m->backend_path, "/") == 0)
    {
        if (suffix[0] == '\0')
            suffix = "/";
        else if (suffix[0] == '/')
            suffix++;
        suffix_len = strlen(suffix);
        if (suffix_len + 2 > backend_size)
            return -ENAMETOOLONG;
        backend[0] = '/';
        memcpy(backend + 1, suffix, suffix_len + 1);
        return 0;
    }

    if (base_len + suffix_len + 1 > backend_size)
        return -ENAMETOOLONG;
    memcpy(backend, m->backend_path, base_len);
    memcpy(backend + base_len, suffix, suffix_len + 1);
    return 0;
}

/**
 * Return the vfs_ops for the filesystem that owns @path, or NULL.
 */
struct vfs_ops *vfs_ops_for_path(const char *path)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    struct vfs_mount *m = vfs_find_mount(path);

    if (!m || !m->fs)
        return NULL;
    return m->fs->ops;
}

/**
 * Check that the current process has execute on every directory on the
 * way to the last component of @path, as the Linux path walk
 * (may_lookup()) does: a missing component is ENOENT, one that is not a
 * directory ENOTDIR, and a directory without search permission EACCES.
 * Symlinks on the way are followed and their targets checked too.
 */
int vfs_check_dir_traverse(const char *path)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    struct nameidata nd;
    int ret;

    if (!ir0_current_cred())
        return -EINVAL;
    /*
     * Root skips the search permission checks only: a missing or
     * non-directory component is still ENOENT or ENOTDIR.
     */
    ret = vfs_path_walk(path, LOOKUP_PARENT |
                        (ir0_cred_is_root() ? 0 : LOOKUP_PERM), &nd);
    vfs_path_release(&nd);
    return ret;
}

/**
 * Convenience: extract parent directory of @path into @out.
 * Returns 0 on success.
 */
int vfs_parent_dir(const char *path, char *out, size_t out_sz)
{
    const char *last = strrchr(path, '/');
    if (!last || last == path) {
        strncpy(out, "/", out_sz);
        out[out_sz - 1] = '\0';
        return 0;
    }
    size_t len = (size_t)(last - path);
    if (len >= out_sz)
        return -ENAMETOOLONG;
    strncpy(out, path, len);
    out[len] = '\0';
    return 0;
}

/*
 * vfs_init_owner - Linux inode_init_owner() for the entry just created at
 * @path. In a S_ISGID directory the entry takes the directory's group and
 * a new directory inherits S_ISGID; a group-executable S_ISGID file made
 * by a caller outside that group, without privilege, loses S_ISGID.
 */
int vfs_init_owner(struct vfs_ops *ops, const char *path)
{
    const struct ir0_task_cred *cred = ir0_current_cred();
    char *parent __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!parent)
        return -ENOMEM;
    stat_t dir;
    stat_t st;
    mode_t mode;
    mode_t want;
    int ret;

    if (!ops || !cred || vfs_parent_dir(path, parent, VFS_PATH_MAX) != 0 ||
        vfs_stat(parent, &dir) != 0 || !(dir.st_mode & S_ISGID) ||
        vfs_stat(path, &st) != 0)
        return 0;
    if (st.st_gid != dir.st_gid && ops->chown)
    {
        ret = vfs_ops_chown(ops, path, (uid_t)-1, dir.st_gid);
        if (ret != 0)
            return ret;
    }
    mode = st.st_mode & 07777;
    want = mode;
    if (S_ISDIR(st.st_mode))
        want |= S_ISGID;
    else if ((mode & (S_ISGID | S_IXGRP)) == (S_ISGID | S_IXGRP) &&
             !ir0_cred_is_root() && !cred_in_group(cred, dir.st_gid))
        want &= ~(mode_t)S_ISGID;
    if (want != mode && ops->chmod)
        return vfs_ops_chmod(ops, path, want);
    return 0;
}

/**
 * Look up the directory that will hold the new name @path, as Linux does
 * before it checks permissions: a missing parent is ENOENT and a parent
 * that is not a directory is ENOTDIR. The resolved parent path is left in
 * @out.
 */
int vfs_lookup_parent(const char *path, char *out, size_t out_sz)
{
    struct nameidata nd;
    int ret = vfs_path_walk(path, LOOKUP_PARENT, &nd);

    if (ret == 0 && strlen(nd.path) >= out_sz)
        ret = -ENAMETOOLONG;
    if (ret == 0)
        memcpy(out, nd.path, strlen(nd.path) + 1);
    if (ret == 0 && !S_ISDIR(nd.dentry->d_inode->i_mode))
    {
        ret = -ENOTDIR;
    }
    vfs_path_release(&nd);
    return ret;
}

int vfs_map_swap_extents(const char *path, struct ir0_swap_extents *out,
			 dev_t *dev)
{
	vfs_op_t op __free(vfs_op) = vfs_op_begin();
	char *backend __free(kfree) = kmalloc(VFS_PATH_MAX);
	struct vfs_ops *ops = vfs_ops_for_path(path);
	int ret;

	if (!backend)
		return -ENOMEM;
	if (!ops || !ops->map_swap_extents)
		return -EINVAL;
	ret = vfs_backend_path(ops, path, backend, VFS_PATH_MAX);
	return ret == 0 ? ops->map_swap_extents(backend, out, dev) : ret;
}

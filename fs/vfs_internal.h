/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: vfs_internal.h
 * Description: Internal facade shared by the fs/vfs*.c units (core, mount
 *              table, open files, path operations). Not a public API: other
 *              subsystems use fs/vfs.h and the ir0/ facades.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include "vfs.h"

#define MAX_PATH 256

/* One fs_ops critical section at a time; recursive for the owner (vfs.c). */
void vfs_fs_op_acquire(void);
void vfs_fs_op_release(void);

/* Path of @path inside the filesystem that owns it (vfs.c). */
int vfs_backend_path(struct vfs_ops *ops, const char *path,
		     char *backend, size_t backend_size);

/* Backend calls under the fs-op lock, on the backend path (vfs.c). */
int vfs_ops_stat(struct vfs_ops *ops, const char *path, stat_t *st);
int vfs_ops_read(struct vfs_ops *ops, const char *path, void *buf,
		 size_t count, size_t *done, off_t offset);
int vfs_ops_write(struct vfs_ops *ops, const char *path, const void *buf,
		  size_t count, size_t *done, off_t offset);
int vfs_ops_create(struct vfs_ops *ops, const char *path, mode_t mode);
int vfs_ops_mkdir(struct vfs_ops *ops, const char *path, mode_t mode);
int vfs_ops_unlink(struct vfs_ops *ops, const char *path);
int vfs_ops_rmdir(struct vfs_ops *ops, const char *path);
int vfs_ops_readdir(struct vfs_ops *ops, const char *path,
		    struct vfs_dirent *entries, int max);
int vfs_ops_open(struct vfs_ops *ops, const char *path, int flags);
int vfs_ops_link(struct vfs_ops *ops, const char *oldpath,
		 const char *newpath);
int vfs_ops_mknod(struct vfs_ops *ops, const char *path, mode_t mode,
		  dev_t rdev);
int vfs_ops_symlink(struct vfs_ops *ops, const char *target,
		    const char *linkpath);
int vfs_ops_readlink(struct vfs_ops *ops, const char *path, char *buf,
		     size_t buflen);
int vfs_ops_rename(struct vfs_ops *ops, const char *oldpath,
		   const char *newpath);
int vfs_ops_chown(struct vfs_ops *ops, const char *path, uid_t owner,
		  gid_t group);
int vfs_ops_chmod(struct vfs_ops *ops, const char *path, mode_t mode);
int vfs_ops_truncate(struct vfs_ops *ops, const char *path, size_t length);
int vfs_ops_utimens(struct vfs_ops *ops, const char *path,
		    const struct timespec times[2]);

/* Path helpers (vfs.c). */
int vfs_validate_path(const char *path);
struct vfs_ops *vfs_ops_for_path(const char *path);
int vfs_parent_dir(const char *path, char *out, size_t out_sz);
int vfs_lookup_parent(const char *path, char *out, size_t out_sz);
/* ENOENT or ENOTDIR for a failed lookup of name-routed @path (vfs.c). */
int vfs_lookup_error(const char *path);

/*
 * Path walk (Linux fs/namei.c), vfs_namei.c. vfs_path_walk() resolves the
 * absolute @path one component at a time through the dentry cache, under
 * the fs-op lock: ".", "..", mount points and symlinks (at most
 * VFS_MAXSYMLINKS per walk, then ELOOP). A filesystem without
 * vfs_inode_ops.lookup (proc, sysfs, heart) is reached by name: the walk
 * stops at its mount and leaves the rest of the path in @path, routed.
 */
#define LOOKUP_FOLLOW 1u /* follow a symlink in the last component */
#define LOOKUP_PARENT 2u /* stop at the directory of the last component */
#define LOOKUP_PERM   4u /* search (exec) on every directory, may_lookup() */
#define LOOKUP_CACHED 8u /* cached names only; -EAGAIN at the first miss */

#define NAMEI_DEPTH 48

struct dentry;

struct nameidata
{
	/* Resolved absolute path of the result (LOOKUP_PARENT: its parent). */
	char path[VFS_PATH_MAX];
	/* LOOKUP_PARENT: the last component, "" for "/". */
	char last[VFS_NAME_MAX + 1];
	/*
	 * The result with a reference: the file (NULL when it does not
	 * exist), or with LOOKUP_PARENT its directory. NULL when routed.
	 */
	struct dentry *dentry;
	int routed;
	/* Walk state. */
	unsigned int flags;
	unsigned int links;
	int depth;
	unsigned short plen[NAMEI_DEPTH];
	struct dentry *stack[NAMEI_DEPTH];
};

int vfs_path_walk(const char *path, unsigned int flags, struct nameidata *nd);
void vfs_path_release(struct nameidata *nd);
/* nd->path joined with nd->last (the full resolved name) into @out. */
int vfs_path_join_last(const struct nameidata *nd, char *out, size_t out_sz);
/*
 * @path with every directory resolved (symlinks, "..", mounts) and the
 * last component kept as is; @path itself when the walk fails, so the
 * caller reports the error the way it always has.
 */
void vfs_resolve_dirs(const char *path, char *out, size_t out_sz);
/* Forget the cached name @path: it was created, removed or renamed. */
void vfs_dcache_invalidate(const char *path);

/*
 * The filesystem types built into this kernel, NULL-terminated, in
 * registration order (fs/filesystems.c, from the build's selection).
 */
extern struct vfs_fstype *const vfs_builtin_filesystems[];

/* Mount table lookups (vfs_mount.c). */
struct vfs_mount *vfs_find_mount(const char *path);
/* The mount whose path is exactly @path (@len bytes), or NULL. */
struct vfs_mount *vfs_mount_at(const char *path, size_t len);
/* The super_block of the mount that holds @path, or NULL. */
struct super_block *vfs_sb_for_path(const char *path);
int vfs_mount_is_readonly(const char *path);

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
#include <ir0/cleanup.h>
#include "vfs.h"

/* The room propagate_umount() works in. */
#define PNODE_SCRATCH (2 * VFS_PATH_MAX)

/* One fs_ops critical section at a time; recursive for the owner (vfs.c). */
void vfs_fs_op_acquire(void);
void vfs_fs_op_release(void);

/*
 * "vfs_op_t op __free(vfs_op) = vfs_op_begin();" holds that section to the
 * end of the scope: a public call looks up, checks and acts as one step.
 */
typedef int vfs_op_t;
DEFINE_FREE(vfs_op, vfs_op_t, if (_T) vfs_fs_op_release())

static inline vfs_op_t vfs_op_begin(void)
{
	vfs_fs_op_acquire();
	return 1;
}

/*
 * Mount tables (vfs_mount.c) for fs/pnode.c; the fs-op lock is held.
 */
/* Every mount namespace. */
extern struct mnt_namespace *mnt_ns_list;
/* The mount of @ns whose path is the longest prefix of @path, @skip aside. */
struct vfs_mount *vfs_ns_find_mount(struct mnt_namespace *ns, const char *path,
				    const struct vfs_mount *skip);
/* Linux where_to_mount(): set @m->mnt_parent from @ns after @m is linked. */
void vfs_ns_reparent(struct mnt_namespace *ns, struct vfs_mount *m);
/* @m shows a mount namespace (Linux is_mnt_ns_file()). */
int vfs_mount_is_mnt_ns(const struct vfs_mount *m);
/* A copy of @m, not in any table: the same filesystem and view. */
struct vfs_mount *vfs_mount_copy(const struct vfs_mount *m);
/* Let go of @m, in no table any more: it goes once nothing holds it. */
void vfs_mount_drop(struct vfs_mount *m);
/*
 * Something a detached mount or its filesystem was held by is gone:
 * vfs_reap() looks at the end of this operation. fs-op lock held.
 */
void vfs_reap_later(void);
/* Free what nothing holds; for vfs_fs_op_release() alone. */
void vfs_reap(void);

/*
 * Mount propagation (fs/pnode.c, Linux fs/pnode.c); the fs-op lock is held.
 */
int vfs_new_group_id(void);
/*
 * Linux propagate_mnt(): @tree, @n new mounts of the caller's table, the
 * first one on a directory of @dest and the others below it, also goes on
 * every peer of @dest and every slave, with copies of their own. With a
 * shared @dest the new mounts are shared. 0, -ENOMEM or -ENAMETOOLONG,
 * and then nothing was copied.
 */
int propagate_mnt(struct vfs_mount *dest, struct vfs_mount *const *tree,
		  size_t n);
/*
 * Linux propagate_umount(): the mount just taken from @mountpoint, on a
 * directory of @parent, goes from the peers and slaves of @parent too,
 * where nothing is mounted below it. @scratch holds PNODE_SCRATCH bytes.
 */
void propagate_umount(struct vfs_mount *parent, const char *mountpoint,
		      char *scratch);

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
/* @cached: the inode, with a reference, when its file is mapped; else NULL. */
int vfs_ops_truncate(struct vfs_ops *ops, const char *path, size_t length,
		     struct inode **cached);
/*
 * vfs_truncate() without its last step, which wants no fs-op lock: the caller
 * passes @cached to filemap_unmap_truncated() and drops it.
 */
int vfs_truncate_file(const char *path, size_t length, struct inode **cached);
int vfs_ops_utimens(struct vfs_ops *ops, const char *path,
		    const struct timespec times[2]);

/* Path helpers (vfs.c). */
int vfs_validate_path(const char *path);
struct vfs_ops *vfs_ops_for_path(const char *path);
int vfs_parent_dir(const char *path, char *out, size_t out_sz);
/* Linux inode_init_owner() for the entry just created at @path. */
int vfs_init_owner(struct vfs_ops *ops, const char *path);
int vfs_lookup_parent(const char *path, char *out, size_t out_sz);

/*
 * Path walk (Linux fs/namei.c), vfs_namei.c. vfs_path_walk() resolves the
 * absolute @path one component at a time through the dentry cache, under
 * the fs-op lock: ".", "..", mount points and symlinks (at most
 * VFS_MAXSYMLINKS per walk, then ELOOP). Every mounted filesystem has
 * vfs_inode_ops.lookup and a root dentry.
 */
#define LOOKUP_FOLLOW 1u /* follow a symlink in the last component */
#define LOOKUP_PARENT 2u /* stop at the directory of the last component */
#define LOOKUP_PERM   4u /* search (exec) on every directory, may_lookup() */
#define LOOKUP_CACHED 8u /* cached names only; -EAGAIN at the first miss */

/* Directories one walk can stand in (the ".." stack). */
#define NAMEI_DEPTH 256

struct dentry;
struct nd_walk;

struct nameidata
{
	/*
	 * Resolved absolute path of the result (LOOKUP_PARENT: its parent),
	 * VFS_PATH_MAX bytes on the heap: valid until vfs_path_release(),
	 * NULL when the walk could not allocate it.
	 */
	char *path;
	/* LOOKUP_PARENT: the last component, "" for "/". */
	char last[VFS_NAME_MAX + 1];
	/*
	 * The result with a reference: the file (NULL when it does not
	 * exist), or with LOOKUP_PARENT its directory.
	 */
	struct dentry *dentry;
	/* Walk state. */
	unsigned int flags;
	unsigned int links;
	int depth;
	/* The path buffers and the directory stack (heap, PATH_MAX names). */
	struct nd_walk *w;
};

int vfs_path_walk(const char *path, unsigned int flags, struct nameidata *nd);
void vfs_path_release(struct nameidata *nd);
/* nd->path joined with nd->last (the full resolved name) into @out. */
int vfs_path_join_last(const struct nameidata *nd, char *out, size_t out_sz);
/* Forget the cached name @path: it was created, removed or renamed. */
void vfs_dcache_invalidate(const char *path);

/*
 * The filesystem types built into this kernel, NULL-terminated, in
 * registration order (fs/filesystems.c, from the build's selection).
 */
extern struct vfs_fstype *const vfs_builtin_filesystems[];

/*
 * copy_mnt_ns(): the root and cwd of @fs that are mounts of the table
 * @from now hold the mounts at the same place in @to, its copy.
 */
struct fs_struct;
void fs_struct_remap_mounts(struct fs_struct *fs, struct vfs_mount *from,
                            struct vfs_mount *to);

/* Mount table lookups (vfs_mount.c). */
struct vfs_mount *mntget(struct vfs_mount *m);
void mntput(struct vfs_mount *m);
struct vfs_mount *vfs_find_mount(const char *path);
/* The mount whose path is exactly @path (@len bytes), or NULL. */
struct vfs_mount *vfs_mount_at(const char *path, size_t len);
/* The super_block of the mount that holds @path, or NULL. */
struct super_block *vfs_sb_for_path(const char *path);
int vfs_mount_is_readonly(const char *path);

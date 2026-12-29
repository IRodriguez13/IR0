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

#include <stdbool.h>
#include <stddef.h>
#include <ir0/cleanup.h>
#include <ir0/fsnotify.h>
#include "vfs.h"

/* The room propagate_umount() works in. */
#define PNODE_SCRATCH (2 * VFS_PATH_MAX)

/*
 * The mount tables and namespaces change under it (Linux namespace_lock()):
 * one mount operation at a time, recursive for its owner. Before every lock of
 * a filesystem or a directory. The unlock frees what was let go.
 */
void namespace_lock(void);
void namespace_unlock(void);

/*
 * "namespace_t ns_held __free(namespace) = namespace_begin();" holds it to the
 * end of the scope: a public call looks up, checks and acts as one step.
 */
typedef int namespace_t;
DEFINE_FREE(namespace, namespace_t, if (_T) namespace_unlock())

static inline namespace_t namespace_begin(void)
{
	namespace_lock();
	return 1;
}

/*
 * Around the calls of a filesystem: its super_block.s_ops_lock, unless it has
 * its own locks. Recursive for its owner; before the locks of directories.
 */
void sb_ops_begin(struct super_block *sb);
void sb_ops_end(struct super_block *sb);

/*
 * Mount tables (vfs_mount.c) for fs/pnode.c; the namespace is locked.
 */
/* Every mount namespace. */
extern struct mnt_namespace *mnt_ns_list;
/* The mount of @ns whose path is the longest prefix of @path, @skip aside. */
struct vfs_mount *vfs_ns_find_mount(struct mnt_namespace *ns, const char *path,
				    const struct vfs_mount *skip);
/*
 * Around a change of the list, a path or a parent in the table of @ns, which
 * a lookup may be reading. Nothing in between sleeps.
 */
unsigned long mount_write_lock(void);
void mount_write_unlock(struct mnt_namespace *ns, unsigned long flags);
/*
 * lookup_mnt() for a walk without references, in an RCU reader. What it finds
 * stands while mount_seq_retry() says 0: asked after mntget() and smp_mb(),
 * the mount is held.
 */
unsigned int mount_seq_begin(void);
int mount_seq_retry(unsigned int seq);
struct vfs_mount *lookup_mnt_rcu(const char *path);
/*
 * Put the path of @m before the names that begin at @buf + @pos, "" or
 * "/...". Returns where the whole begins, or -ENAMETOOLONG.
 */
int mnt_path_prepend(const struct vfs_mount *m, char *buf, size_t pos);
/* Linux where_to_mount(): set @m->mnt_parent from @ns after @m is linked. */
void vfs_ns_reparent(struct mnt_namespace *ns, struct vfs_mount *m);
/* @m shows a mount namespace (Linux is_mnt_ns_file()). */
int vfs_mount_is_mnt_ns(const struct vfs_mount *m);
/* A copy of @m, not in any table: the same filesystem and view. */
struct vfs_mount *vfs_mount_copy(const struct vfs_mount *m);
/* Let go of @m, in no table any more: it goes once nothing holds it. */
void vfs_mount_drop(struct vfs_mount *m);
/*
 * Something a detached mount or its filesystem was held by is gone: they are
 * looked at again, now or by who has the namespace locked. Never waits.
 */
void vfs_reap_later(void);

/*
 * Mounts and user namespaces (fs/mnt_userns.c); the namespace is locked.
 */
/* Over which one mounting a @ft takes CAP_SYS_ADMIN. */
struct user_namespace *mount_user_ns(const struct file_system_type *ft);
/* May the caller change @sb itself, for every mount of it? */
bool sb_admin(const struct super_block *sb);
/* The flags of @m, a copy in a less privileged namespace, stay set. */
void lock_mnt_flags(struct vfs_mount *m);
/*
 * @ns is a copy for a user namespace with fewer privileges: its mounts get
 * what happens in the original and send nothing back (Linux CL_SLAVE), and
 * each stays on what it covers, with its flags (Linux lock_mnt_tree()).
 */
void lock_mnt_tree(struct mnt_namespace *ns);
/* May @m have @flags instead of its own? */
bool can_change_locked_flags(const struct vfs_mount *m, unsigned long flags);
/*
 * -EPERM when @new, of the type @ft, would show the caller what a mount in
 * its namespace hides; else 0, with @new as read-only as the one there.
 */
int mount_too_revealing(const struct file_system_type *ft,
			struct vfs_mount *new);
/*
 * Is the directory @rel, below @root in one filesystem, empty? What is
 * mounted there is not looked at (vfs_namei.c).
 */
bool vfs_dir_is_empty(struct dentry *root, const char *rel);

/*
 * Mount propagation (fs/pnode.c, Linux fs/pnode.c); the namespace is locked.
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

/* What @path, a mounted name, is called in its filesystem ("/" its root). */
int vfs_path_in_fs(const char *path, char *out, size_t size);

/* Change what @ia names of the file @path, a symlink itself, and say so. */
int vfs_setattr(const char *path, const struct iattr *ia);

/* Path helpers (vfs.c). */
int vfs_validate_path(const char *path);

/*
 * Path walk (Linux fs/namei.c), vfs_namei.c. vfs_path_walk() resolves the
 * absolute @path one component at a time through the dentry cache:
 * ".", "..", mount points and symlinks (at most
 * VFS_MAXSYMLINKS per walk, then ELOOP). Every mounted filesystem has
 * inode_operations.lookup and a root dentry.
 */
#define LOOKUP_FOLLOW 1u /* follow a symlink in the last component */
#define LOOKUP_PARENT 2u /* stop at the directory of the last component */
#define LOOKUP_PERM   4u /* search (exec) on every directory, may_lookup() */
#define LOOKUP_CACHED 8u /* cached names only; -EAGAIN at the first miss */
/*
 * vfs_name_get(): the caller goes on to vfs_name_lock(), so a last name that
 * is not cached is looked up there, once: @dentry is NULL until then.
 */
#define LOOKUP_LOCK   16u
/*
 * Without references or locks, in an RCU reader, as far as that goes; -ECHILD:
 * something changed meanwhile, walk again without it. For vfs_path_walk().
 */
#define LOOKUP_RCU    32u

/* Directories one walk can stand in (the ".." stack). */
#define NAMEI_DEPTH 256

struct dentry;
struct nd_walk;
struct vfs_mount;

/* What a name ends in (Linux LAST_*): a component, or no name of its own. */
enum last_type
{
	LAST_NORM,
	LAST_ROOT,
	LAST_DOT,
	LAST_DOTDOT,
};

struct nameidata
{
	/*
	 * Resolved absolute path of the result (LOOKUP_PARENT: its parent),
	 * VFS_PATH_MAX bytes on the heap: valid until vfs_path_release(),
	 * NULL when the walk could not allocate it.
	 */
	char *path;
	/* LOOKUP_PARENT: the last component, "" unless last_type is LAST_NORM. */
	char last[VFS_NAME_MAX + 1];
	/*
	 * The result with a reference: the file (NULL when it does not
	 * exist), or with LOOKUP_PARENT its directory.
	 */
	struct dentry *dentry;
	/* The mount @dentry was found in, with a reference (Linux path.mnt). */
	struct vfs_mount *mnt;
	enum last_type last_type;
	/* Walk state. */
	unsigned int flags;
	unsigned int links;
	int depth;
	/* Without references: what d_seq_retry() and mount_seq_retry() ask. */
	int rcu;
	unsigned int d_seq;
	unsigned int m_seq;
	/* The path buffers and the directory stack (heap, PATH_MAX names). */
	struct nd_walk *w;
};

int vfs_path_walk(const char *path, unsigned int flags, struct nameidata *nd);
void vfs_path_release(struct nameidata *nd);
/* nd->path joined with nd->last (the full resolved name) into @out. */
int vfs_path_join_last(const struct nameidata *nd, char *out, size_t out_sz);

/*
 * A name of a directory and what it refers to, found in one walk; every
 * operation that makes, removes or moves a name starts here.
 */
struct vfs_name
{
	struct nameidata nd;	/* LOOKUP_PARENT: the directory */
	struct dentry *dentry;	/* what is there; no d_inode: the name is free */
	const char *path;	/* the whole resolved name, in nd's buffers */
	struct vfs_mount *mounted; /* what covers it, with a reference */
	bool locked;		/* vfs_name_lock() */
	struct dentry *stale;	/* what @dentry was before that */
	bool made;		/* a new name, to be told of at the unlock */
	struct fsnotify_obj gone; /* the same for one removed */
	int slash;		/* written "name/": a directory is meant */
	struct vfs_mount *writes; /* vfs_name_want_write() */
};

/*
 * Find @path, a last symlink not followed. With LOOKUP_PERM in @flags it
 * takes search permission. 0 for a free name too; give back what it returns,
 * errors included, with vfs_name_put().
 */
int vfs_name_get(const char *path, unsigned int flags, struct vfs_name *n);
/* Unlocks it too. */
void vfs_name_put(struct vfs_name *n);
/*
 * Lock the names of the directory of @n, and look again: @n is what is there
 * until the unlock. -ENOENT for a directory that was removed.
 */
int vfs_name_lock(struct vfs_name *n);
/* mnt_want_write() for the directory of @n, until vfs_name_put(). */
int vfs_name_want_write(struct vfs_name *n);
/* Then who watches the directory hears of what was done. */
void vfs_name_unlock(struct vfs_name *n);
/* The next ones want @n locked. May the caller make @n (Linux filename_create(), may_create())? */
int vfs_name_may_make(struct vfs_name *n);
/*
 * Make @n, of the type and permissions in @mode, a symlink to @target or the
 * node @rdev; the caller did the checks. @n then refers to the new file.
 */
int vfs_name_make(struct vfs_name *n, mode_t mode, dev_t rdev, const char *target);
/* The new @n takes after its directory (Linux inode_init_owner()). */
int vfs_name_init_owner(const struct vfs_name *n);
/*
 * Cut the file @inode, called @path, at @length; the caller did the checks.
 * Pages mapped past the end stay: the caller lets its locks go and calls
 * filemap_unmap_truncated().
 */
int vfs_truncate_inode(const char *path, struct inode *inode, size_t length);

/*
 * The filesystem types built into this kernel, NULL-terminated, in
 * registration order (fs/filesystems.c, from the build's selection).
 */
extern struct file_system_type *const vfs_builtin_filesystems[];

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
/*
 * Linux mnt_want_write(): the caller changes something through @m, which
 * stays, and does not turn read-only, until mnt_drop_write(). -EROFS when it
 * is read-only already. It never sleeps.
 */
int mnt_want_write(struct vfs_mount *m);
void mnt_drop_write(struct vfs_mount *m);
/* vfs_lookup_inode() to change what @path names, and mnt_want_write(). */
int vfs_lookup_inode_write(const char *path, struct inode **out,
			   struct vfs_mount **mnt);
/*
 * The mount that holds @path, or the one mounted exactly there: with a
 * reference (mntput()), or NULL.
 */
struct vfs_mount *vfs_find_mount(const char *path);
struct vfs_mount *lookup_mnt(const char *path);

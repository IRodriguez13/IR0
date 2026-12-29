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
#include <ir0/fs_struct.h>
#include <ir0/cleanup.h>
#include <ir0/fsnotify.h>
#include "vfs.h"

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
/*
 * Around a change of a list or of the tree, which a lookup may be reading.
 * Nothing in between sleeps.
 */
unsigned long mount_write_lock(void);
void mount_write_unlock(unsigned long flags);
/*
 * @m joins the table of @ns, on @dentry as @parent shows it (NULL: @m is the
 * root). -ENOENT when @dentry was removed.
 */
int mnt_attach(struct mnt_namespace *ns, struct vfs_mount *m,
	       struct vfs_mount *parent, struct dentry *dentry);
/* The same place for an @m that is in no table yet. */
int mnt_place(struct vfs_mount *m, struct vfs_mount *parent,
	      struct dentry *dentry);
/* The @n mounts of @tree, which have their places, join the table of @ns. */
void mnt_join(struct mnt_namespace *ns, struct vfs_mount *const *tree, size_t n);
/* @m, which nothing is on, leaves @ns and goes once nothing holds it. */
void mnt_remove(struct mnt_namespace *ns, struct vfs_mount *m);
/* The same for one that is in no table. */
void mnt_discard(struct vfs_mount *m);
/*
 * lookup_mnt() for a walk without references, in an RCU reader. What it finds
 * stands while mount_seq_retry() says 0: asked after mntget() and smp_mb(),
 * the mount is held.
 */
unsigned int mount_seq_begin(void);
int mount_seq_retry(unsigned int seq);
struct vfs_mount *lookup_mnt_rcu(const struct vfs_mount *parent,
				 const struct dentry *dentry);
struct vfs_mount *root_mnt_rcu(void);
/*
 * Something is mounted on @dentry in the caller's namespace, whichever mount
 * shows it (Linux is_local_mountpoint()).
 */
int is_local_mountpoint(const struct dentry *dentry);
/*
 * @dentry was removed, and other namespaces had mounts on it: they go, with
 * what is on them (Linux __detach_mounts()). No directory is locked.
 */
void detach_mounts(const struct dentry *dentry);
/*
 * Put where @m is now, "" for the root, before the names that begin at
 * @buf + @pos. Returns where the whole begins, or -ENAMETOOLONG. For showing:
 * a name decides nothing.
 */
int mnt_path_prepend(const struct vfs_mount *m, char *buf, size_t pos);
/* @m shows a mount namespace (Linux is_mnt_ns_file()). */
int vfs_mount_is_mnt_ns(const struct vfs_mount *m);
/* A copy of @m, in no table and on nothing: the same filesystem and view. */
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
/* Is the directory @dir empty? What is mounted there is not looked at. */
bool vfs_dir_is_empty(struct dentry *dir);

/*
 * Mount propagation (fs/pnode.c, Linux fs/pnode.c); the namespace is locked.
 */
int vfs_new_group_id(void);
/*
 * Linux propagate_mnt(): @tree, @n new mounts of the caller's table, the
 * others below the first one and each after what it is on, also goes on every
 * peer and every slave of what the first is on, with copies of their own. If
 * that is shared the new mounts are too. 0, or -errno and then there may be
 * copies.
 */
int propagate_mnt(struct vfs_mount *const *tree, size_t n);
/*
 * Linux propagate_umount(): the mount just taken from @dentry of @parent goes
 * from the peers and slaves of @parent too, where nothing is on it.
 */
void propagate_umount(const struct vfs_mount *parent, const struct dentry *dentry);


/*
 * Path walk (Linux fs/namei.c), vfs_namei.c. vfs_path_walk() resolves a name
 * one component at a time through the dentry cache: ".", "..", mount points
 * and symlinks (at most VFS_MAXSYMLINKS per walk, then ELOOP). Where it stands
 * is a dentry and its mount, never a name. Every mounted filesystem has
 * inode_operations.lookup and a root dentry. <ir0/fs_struct.h> has the flags
 * for everybody.
 */
#define LOOKUP_PARENT 2u /* stop at the directory of the last component */
/* Cached names only; -EAGAIN at the first miss, or a link to be read. */
#define LOOKUP_CACHED 8u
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
/* For umount(2): not a use of the mount, MNT_EXPIRE (Linux mntput_no_expire()) */
#define LOOKUP_NO_EXPIRE 64u
/* mount_path() */
#define LOOKUP_DOWN 128u
/*
 * openat2(2) RESOLVE_*: no symlink, or no magic one, is followed (ELOOP); no
 * mount is entered or left (EXDEV); the walk does not leave the directory it
 * begins at (EXDEV), or takes that for its root.
 */
#define LOOKUP_NO_SYMLINKS   256u
#define LOOKUP_NO_MAGICLINKS 512u
#define LOOKUP_NO_XDEV       1024u
#define LOOKUP_BENEATH       2048u
#define LOOKUP_IN_ROOT       4096u
#define LOOKUP_IS_SCOPED     (LOOKUP_BENEATH | LOOKUP_IN_ROOT)

struct dentry;
struct nd_walk;
struct vfs_mount;

/* What a name ends in (Linux LAST_*): a component, or no name of its own. */
enum last_type
{
	LAST_NORM,
	LAST_ROOT, /* "/", or where a magic link led */
	LAST_DOT,
	LAST_DOTDOT,
};

struct nameidata
{
	/*
	 * Where the walk stands, then its result, with references: the file, a
	 * free name (no d_inode, -ENOENT), or with LOOKUP_PARENT the directory
	 * of the last component. NULL after another error.
	 */
	struct dentry *dentry;
	struct vfs_mount *mnt;
	/*
	 * A magic link at the end led to an open file that is nowhere in the
	 * tree, with a reference: @dentry and @mnt are where the link is.
	 */
	struct file *file;
	/*
	 * Walk state. The root of the task, or where a LOOKUP_IS_SCOPED walk
	 * begins; no dentry: the namespace's.
	 */
	struct path root;
	unsigned int flags;
	unsigned int links;
	int rcu; /* without references */
	/* Since the walk began: what d_seq_retry() and mount_seq_retry() ask. */
	unsigned int d_seq;
	unsigned int m_seq;
	/* Names, on the heap. */
	struct nd_walk *w;
	enum last_type last_type;
	/* LOOKUP_PARENT: the last component, "" unless last_type is LAST_NORM. */
	char last[VFS_NAME_MAX + 1];
	bool last_slash; /* it was written "last/": a directory is meant */
};

/* @name from @dir on, as filename_lookup(). */
int vfs_path_walk(const struct path *dir, const char *name, unsigned int flags,
		  struct nameidata *nd);
void vfs_path_release(struct nameidata *nd);

/*
 * A name of a directory and what it refers to, found in one walk; every
 * operation that makes, removes or moves a name starts here.
 */
struct vfs_name
{
	struct nameidata nd;	/* LOOKUP_PARENT: the directory */
	struct dentry *dentry;	/* what is there; no d_inode: the name is free */
	struct vfs_mount *mounted; /* what covers it, with a reference */
	bool locked;		/* vfs_name_lock() */
	struct dentry *stale;	/* what @dentry was before that */
	bool made;		/* a new name, to be told of at the unlock */
	struct fsnotify_obj gone; /* the same for one removed */
	bool slash;		/* written "name/": a directory is meant */
	struct vfs_mount *writes; /* vfs_name_want_write() */
};

/*
 * Find @name from @dir on, a last symlink not followed. With LOOKUP_PERM in
 * @flags it takes search permission. 0 for a free name too; give back what it
 * returns, errors included, with vfs_name_put().
 */
int vfs_name_get(const struct path *dir, const char *name, unsigned int flags,
		 struct vfs_name *n);
/*
 * @n, not locked, is a symlink: go on to the name it stands for, or to what a
 * magic link leads to, maybe @n->nd.file.
 */
int vfs_name_follow(struct vfs_name *n);
/* What @n is called now, for showing, until vfs_name_put(). Or an ERR_PTR(). */
const char *vfs_name_path(const struct vfs_name *n);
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
 * Cut the file @inode at @length; the caller did the checks.
 * Pages mapped past the end stay: the caller lets its locks go and calls
 * filemap_unmap_truncated().
 */
int vfs_truncate_inode(struct inode *inode, size_t length);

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
/*
 * The mount that shows @path, with a reference (mntput()), or NULL. For the
 * kernel's own name; who has the file open has its mount.
 */
struct vfs_mount *vfs_find_mount(const char *path);
/*
 * What is mounted on @dentry as @parent shows it, the last of several, with a
 * reference; NULL for most, and no lock to know. root_mnt(): on "/".
 */
struct vfs_mount *lookup_mnt(const struct vfs_mount *parent,
			     const struct dentry *dentry);
struct vfs_mount *root_mnt(void);

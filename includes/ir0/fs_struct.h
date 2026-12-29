/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fs_struct.h
 * Description: The root and the current directory of a task as path
 *              references (Linux include/linux/fs_struct.h, fs/fs_struct.c),
 *              shared by the tasks of one clone(CLONE_FS).
 */

#pragma once

#include <stddef.h>
#include <ir0/refcount.h>
#include <ir0/seqlock.h>

struct dentry;
struct process;
struct vfs_mount;

/*
 * A directory of the tree: a dentry and the mount it is seen through
 * (Linux struct path). Each member holds a reference. {NULL, NULL} is the
 * root of the tree before any reference was taken (boot, kernel threads).
 */
struct path
{
	struct vfs_mount *mnt;
	struct dentry *dentry;
};

/*
 * fs_struct_lock (fs/fs_struct.c) guards every task's ->fs and the root
 * and pwd of every fs_struct. The names come from the references, so the
 * current directory has no length of its own. A task reads those of its own
 * under RCU instead, whole when @seq did not move.
 */
struct fs_struct
{
	refcount_t users;
	seqcount_t seq;	/* changes of root and pwd */
	struct path root;
	struct path pwd;
};

/*
 * The directory a name begins at, where one is asked for: a reference the
 * caller has (a dirfd's), NULL for the root of the namespace (the kernel's own
 * names), or TASK_PATH: the root of the calling task for "/name", else its
 * cwd. A "/" at the start of a name from a directory means nothing, and ""
 * is the directory.
 */
extern const struct path task_path;
#define TASK_PATH (&task_path)

#define LOOKUP_FOLLOW 1u /* follow a symlink in the last component */
#define LOOKUP_PERM   4u /* search (exec) on every directory, may_lookup() */

/*
 * The file that @name from @dir on reaches, as a reference (fs/vfs_namei.c):
 * one walk (Linux filename_lookup()). kern_path(): from the root of the
 * namespace, a last symlink followed, and nobody's permission asked.
 */
int filename_lookup(const struct path *dir, const char *name,
		    unsigned int flags, struct path *out);
int kern_path(const char *path, struct path *out);
/*
 * The root and the cwd of the calling task, {NULL, NULL} without one: with
 * references, or in an RCU reader without.
 */
void task_fs_paths(struct path *root, struct path *pwd);
void task_fs_paths_rcu(struct path *root, struct path *pwd);
void path_get(const struct path *path);
/* Drop both references and clear @path. */
void path_put(struct path *path);

/*
 * fork/clone: share @parent's fs_struct (CLONE_FS) or give @child a copy;
 * no @parent: root and cwd at "/". 0 or -ENOMEM.
 */
int process_fs_clone(struct process *child, struct process *parent,
		     unsigned long clone_flags);
/*
 * unshare(2) of CLONE_FS (Linux unshare_fs()): @p, which shares its
 * fs_struct, gets a copy of its own. 0 or -ENOMEM.
 */
int unshare_fs(struct process *p);
/* Linux exit_fs(): @p drops its fs_struct. Idempotent. */
void exit_fs(struct process *p);

/*
 * @p's cwd or root with a reference ({NULL, NULL}: "/", the namespace
 * root). -ENOENT when @p has no fs_struct (it exited), else 0.
 */
int get_fs_pwd(struct process *p, struct path *pwd);
int get_fs_root(struct process *p, struct path *root);
/* The calling task's cwd or root becomes @path (takes its own reference). */
void set_fs_pwd(const struct path *path);
/* The caller's root is not that of its mount namespace. */
bool current_chrooted(void);
void set_fs_root(const struct path *path);
/*
 * Linux chroot_fs_refs(): every task whose root or cwd is @old_root
 * takes @new_root instead (pivot_root).
 */
void chroot_fs_refs(const struct path *old_root, const struct path *new_root);

/*
 * The name of @path in the mount table's tree (the walk's names, chroot
 * not applied): its length, or -ENAMETOOLONG when it needs @size or more.
 */
int d_absolute_path(const struct path *path, char *buf, size_t size);
/*
 * Linux d_path(): the name of @path as the calling task sees it, below
 * its root; a place outside that root keeps its absolute name. Length or
 * -ENAMETOOLONG.
 */
int d_path(const struct path *path, char *buf, size_t size);
/* d_absolute_path() of the calling task's root. */
int fs_root_name(char *buf, size_t size);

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
 * Linux kern_path(): the file the resolved absolute name @path reaches
 * (final symlink followed) as a reference (fs/vfs_namei.c).
 */
int kern_path(const char *path, struct path *out);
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
/* d_absolute_path() of the calling task's cwd or root. */
int fs_pwd_name(char *buf, size_t size);
int fs_root_name(char *buf, size_t size);

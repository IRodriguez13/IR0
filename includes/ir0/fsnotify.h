/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fsnotify.h
 * Description: inotify(7) (Linux fs/notify/inotify/): the VFS hooks and the
 *              syscalls.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>
#include <ir0/types.h>

struct inode;
struct super_block;

/* Linux uapi inotify event bits. */
#define IN_ACCESS        0x00000001u
#define IN_MODIFY        0x00000002u
#define IN_ATTRIB        0x00000004u
#define IN_CLOSE_WRITE   0x00000008u
#define IN_CLOSE_NOWRITE 0x00000010u
#define IN_OPEN          0x00000020u
#define IN_MOVED_FROM    0x00000040u
#define IN_MOVED_TO      0x00000080u
#define IN_CREATE        0x00000100u
#define IN_DELETE        0x00000200u
#define IN_DELETE_SELF   0x00000400u
#define IN_MOVE_SELF     0x00000800u
#define IN_ALL_EVENTS    0x00000fffu
#define IN_UNMOUNT       0x00002000u
#define IN_Q_OVERFLOW    0x00004000u
#define IN_IGNORED       0x00008000u
#define IN_ONLYDIR       0x01000000u
#define IN_DONT_FOLLOW   0x02000000u
#define IN_EXCL_UNLINK   0x04000000u
#define IN_MASK_CREATE   0x10000000u
#define IN_MASK_ADD      0x20000000u
#define IN_ISDIR         0x40000000u
#define IN_ONESHOT       0x80000000u

/* The object a name stands for, taken before an operation removes it. */
struct fsnotify_obj
{
	const void *sb;
	uint64_t ino;
	uint32_t nlink;
	int isdir;
	int valid;
};

/*
 * The hooks (Linux include/linux/fsnotify.h): the VFS calls them on
 * canonical paths once an operation succeeded. Each costs nothing while
 * no watch exists.
 */
/* @inode was made, @name of the directory @dir: IN_CREATE there. */
void fsnotify_create(struct inode *dir, const char *name, struct inode *inode);
/* An operation may take a name of @inode, NULL for none: remember it. */
void fsnotify_prepare(struct inode *inode, struct fsnotify_obj *obj);
/* @name of @dir, which stood for @obj, was removed: IN_DELETE and its own event. */
void fsnotify_remove(struct inode *dir, const char *name,
		     const struct fsnotify_obj *obj);
/* @obj moved from @from of @fromdir to @to of @todir, replacing @old if any. */
void fsnotify_move(struct inode *fromdir, const char *from, struct inode *todir,
		   const char *to, const struct fsnotify_obj *obj,
		   const struct fsnotify_obj *old);
struct dentry;
struct vfs_file;
/*
 * @event (IN_MODIFY, IN_ATTRIB, IN_OPEN, IN_ACCESS, IN_CLOSE_*) on the file
 * @dentry, and in the directory it is in now. The second: on an open file.
 */
void fsnotify_dentry(struct dentry *dentry, uint32_t event);
void fsnotify_file(const struct vfs_file *f, uint32_t event);
/* fsnotify_dentry() of what is at the kernel's own @path, if somebody watches. */
void fsnotify_path(const char *path, uint32_t event);
/*
 * The same for a file its filesystem changed by itself, by numbers: the file
 * @ino is @name in the directory @dir of @sb. It does not sleep, and may be
 * called under a subsystem lock.
 */
void fsnotify_ino(const struct super_block *sb, ino_t dir, const char *name,
		  ino_t ino, uint32_t event);

int64_t sys_inotify_init1(int flags);
int64_t sys_inotify_init(void);
int64_t sys_inotify_add_watch(int fd, const char *pathname, uint32_t mask);
int64_t sys_inotify_rm_watch(int fd, int wd);

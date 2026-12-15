/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: vfs_file.h
 * Description: Open-file description (Linux struct file / fd_install).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/types.h>
#include <stddef.h>
#include <ir0/refcount.h>

/* Linux PATH_MAX: a user path name with its NUL (uapi/linux/limits.h). */
#define IR0_PATH_MAX 4096
/*
 * A name inside the VFS: a user name joined to the name of the cwd or the
 * root (fs_struct references). The walk takes whole names, so a relative
 * name whose cwd and itself exceed this is ENAMETOOLONG (Linux walks from
 * the cwd reference and has no such limit).
 */
#define IR0_VFS_PATH_MAX (IR0_PATH_MAX + 256)

struct fd_resource_ops;
struct inode;

/*
 * Linux fd_install() stores a struct file *, not a path string.
 * IR0's open-file description is this object: path, cursor, flags, ref.
 * A regular file pins its inode (@inode, one reference, dropped with the
 * last reference to the file); its I/O goes through the inode, so it keeps
 * working after the file lost the name in @path.
 * https://www.kernel.org/doc/html/latest/filesystems/porting.html
 */
struct vfs_file
{
	off_t pos;
	int flags;
	refcount_t ref_count;
	struct inode *inode;
	/* The name it was opened by, sized to it (at most IR0_VFS_PATH_MAX). */
	char path[];
};

struct vfs_file *vfs_file_alloc(const char *path, int flags);
void vfs_file_acquire(struct vfs_file *f);
int vfs_file_put(struct vfs_file *f);
int vfs_file_put_last(struct vfs_file *f, void (*on_last)(struct vfs_file *f));

struct ir0_vfs_file_ops
{
	struct vfs_file *(*alloc)(const char *path, int flags);
	void (*acquire)(struct vfs_file *f);
	int (*put)(struct vfs_file *f);
};

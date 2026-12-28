/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: libfs.h
 * Description: inode operations shared by filesystems of generated files
 */

#pragma once

#include <ir0/inode.h>
#include <ir0/stat.h>
#include <ir0/vfs_backend.h>

/*
 * A filesystem whose files are named, not numbered (proc, sysfs, cgroup,
 * mqueue, heart): its inode keeps its path, s_root_name first, and its stat operation
 * leaves st_ino 0, so that every lookup makes an inode of its own (Linux
 * new_inode() in proc_pid_lookup()), numbered by its name. It takes these
 * three as they are.
 */
int simple_name_lookup(struct inode *dir, const char *name, stat_t *st);
int simple_name_open_inode(struct inode *inode, struct inode *dir,
			   const char *name);
void simple_name_release(struct inode *inode);

/* The path of such an inode. */
static inline const char *simple_name(const struct inode *inode)
{
	return inode->i_private;
}

/* That of @name in directory @dir, to kfree(), or NULL without memory. */
char *simple_name_child(const struct inode *dir, const char *name);

/* Whether the content of @inode is generated: no page cache, no mmap(2). */
static inline bool inode_is_generated(const struct inode *inode)
{
	return inode->i_sb->s_op->iops->open_inode == simple_name_open_inode;
}

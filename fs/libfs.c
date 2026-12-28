/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: libfs.c
 * Description: inode operations shared by filesystems of generated files
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/libfs.h>
#include <string.h>

int simple_name_open_inode(struct inode *inode, struct inode *dir,
			   const char *name)
{
	const char *root = inode->i_sb->s_root_name;
	size_t size;
	char *path;

	if (dir)
	{
		path = simple_name_child(dir, name);
	}
	else
	{
		root = root ? root : "";
		size = strlen(root) + 1;
		path = kmalloc(size);
		if (path)
			memcpy(path, root, size);
	}
	inode->i_private = path;
	return path ? 0 : -ENOMEM;
}

void simple_name_release(struct inode *inode)
{
	kfree(inode->i_private);
	inode->i_private = NULL;
}

char *simple_name_child(const struct inode *dir, const char *name)
{
	const char *base = simple_name(dir);
	size_t blen = strlen(base);
	size_t nlen = strlen(name);
	char *path = kmalloc(blen + 1 + nlen + 1);

	if (!path)
		return NULL;
	memcpy(path, base, blen);
	path[blen] = '/';
	memcpy(path + blen + 1, name, nlen + 1);
	return path;
}

int simple_name_lookup(struct inode *dir, const char *name, stat_t *st)
{
	struct inode inode = { .i_sb = dir->i_sb };
	int ret;

	inode.i_private = simple_name_child(dir, name);
	if (!inode.i_private)
		return -ENOMEM;
	ret = dir->i_sb->s_op->iops->stat(&inode, st);
	kfree(inode.i_private);
	return ret;
}

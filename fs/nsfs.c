/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: nsfs.c
 * Description: Linux fs/nsfs.c: the file a namespace is. Its inode holds a
 *              reference to the namespace; it is held by the open files of
 *              /proc/<pid>/ns/<kind>, which setns(2) joins, and by the
 *              mounts of it (mount --bind, "ip netns add"), so either keeps
 *              a namespace that has no task.
 */

#include <ir0/nsproxy.h>
#include <ir0/dcache.h>
#include <ir0/err.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/inode.h>
#include <ir0/process.h>
#include <ir0/stat.h>
#include <ir0/statfs.h>
#include <ir0/user_namespace.h>
#include <ir0/vfs_backend.h>
#include <string.h>
#include "vfs.h"
#include "vfs_internal.h"

/*
 * The device of the nsfs inodes: Linux mounts nsfs on an anonymous
 * device, the fourth one made at boot (0:4), so "dev and ino" names a
 * namespace.
 */
#define NSFS_DEV 4
#define NS_NAME_LEN 48

int ns_name(char *buf, size_t count, const struct ns_common *ns)
{
	return snprintf(buf, count, "%s:[%u]", ns->ops->name,
			(unsigned int)ns->inum);
}

/* Linux nsfs inodes: the namespace's inode number on the nsfs device. */
static void ns_fill_stat(const struct ns_common *ns, stat_t *st)
{
	memset(st, 0, sizeof(*st));
	st->st_mode = S_IFREG | 0444;
	st->st_nlink = 1;
	st->st_ino = (ino_t)ns->inum;
	st->st_dev = NSFS_DEV;
}

static int nsfs_stat(struct inode *inode, stat_t *st)
{
	ns_fill_stat(inode->i_private, st);
	return 0;
}

static void nsfs_release(struct inode *inode)
{
	struct ns_common *ns = inode->i_private;

	if (ns)
		ns->ops->put(ns);
}

static int nsfs_statfs(struct super_block *sb, struct ir0_statfs *buf)
{
	(void)sb;
	buf->f_type = IR0_NSFS_MAGIC;
	buf->f_bsize = 4096;
	buf->f_frsize = 4096;
	buf->f_namelen = 255;
	return 0;
}

static const struct inode_operations nsfs_inode_ops = {
	.own_locks = true,
	.stat = nsfs_stat,
};

static const struct inode_io_operations nsfs_io_ops = {
	.own_locks = true,
	.open_fd = ns_open_inode,
};

static const struct super_operations nsfs_super_ops = {
	.free_inode = nsfs_release,
	.statfs = nsfs_statfs,
};

/* Like Linux's, no type mount(2) knows: only binds of its files show it. */
static struct file_system_type nsfs_fs_type = {
	.name = "nsfs",
	.s_op = &nsfs_super_ops,
	.i_op = &nsfs_inode_ops,
	.io_op = &nsfs_io_ops,
};

/* The one instance, mounted nowhere, which never goes (s_count). */
static struct super_block nsfs_sb = {
	.s_op = &nsfs_super_ops,
	.i_op = &nsfs_inode_ops,
	.io_op = &nsfs_io_ops,
	.s_dev = NSFS_DEV,
	.s_count = 1,
	.s_vfs_rename_mutex = MUTEX_INIT,
	.s_ops_lock = MUTEX_INIT,
	.s_user_ns = &init_user_ns,
};

/* An inode is found, or made, with its namespace set. */
static DEFINE_MUTEX(nsfs_lock);

/* The inode of @ns, whose reference it takes over: 0 or -ENOMEM. */
static int ns_get_inode(struct ns_common *ns, struct inode **out)
{
	struct inode *inode;
	stat_t st;

	ns_fill_stat(ns, &st);
	mutex_lock(&nsfs_lock);
	inode = iget(&nsfs_sb, NULL, "", &st);
	if (inode && !inode->i_private)
	{
		inode->i_private = ns;
		ns = NULL;
	}
	mutex_unlock(&nsfs_lock);
	if (ns)
		ns->ops->put(ns);
	*out = inode;
	return inode ? 0 : -ENOMEM;
}

struct ns_common *ns_of_inode(const struct inode *inode)
{
	return inode && inode->i_sb == &nsfs_sb ? inode->i_private : NULL;
}

static void ns_file_release(struct file *f)
{
	iput(f->private_data);
}

static int ns_file_getattr(struct file *f, stat_t *st)
{
	return nsfs_stat(f->private_data, st);
}

static int ns_file_dname(struct file *f, char *buf, size_t count)
{
	return ns_name(buf, count, ns_of_inode(f->private_data));
}

static const struct file_operations ns_file_operations = {
	.type = FILE_NSFS,
	.name = "nsfs",
	.release = ns_file_release,
	.getattr = ns_file_getattr,
	.dname = ns_file_dname,
};

int ns_get_name(char *buf, size_t count, struct process *task,
		const struct proc_ns_operations *ops)
{
	struct ns_common *ns = ops->get(task);
	int len;

	if (!ns)
		return -ENOENT;
	len = ns_name(buf, count, ns);
	ops->put(ns);
	return len;
}

/* An open file of @inode, whose reference it takes over, or an ERR_PTR(). */
static struct file *ns_file_alloc(struct inode *inode, int flags)
{
	struct file *f = file_alloc(&ns_file_operations, inode, flags, NULL);

	if (IS_ERR(f))
		iput(inode);
	return f;
}

int ns_open_inode(struct inode *inode, int flags)
{
	struct file *f;
	int fd;

	ihold(inode);
	f = ns_file_alloc(inode, flags);
	if (IS_ERR(f))
		return (int)PTR_ERR(f);
	fd = fd_install_file(f, flags);
	if (fd < 0)
		fput(f);
	return fd;
}

int ns_task_file(struct process *task, const struct proc_ns_operations *ops,
		 struct file **out)
{
	struct ns_common *ns = ops->get(task);
	struct inode *inode;
	struct file *f;
	int ret = ns ? ns_get_inode(ns, &inode) : -ENOENT;

	if (ret != 0)
		return ret;
	f = ns_file_alloc(inode, 0);
	if (IS_ERR(f))
		return (int)PTR_ERR(f);
	*out = f;
	return 0;
}

int ns_bind_mount(struct inode *inode, const char *target)
{
	return vfs_bind_inode(&nsfs_fs_type, inode, target);
}

struct ns_common *ns_of_file(struct file *f)
{
	return f && f->op == &ns_file_operations ? ns_of_inode(f->private_data)
						 : NULL;
}

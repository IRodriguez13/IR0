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
 * Description: Linux fs/nsfs.c: what an open /proc/<pid>/ns/<kind> is.
 *              The file holds a reference to the namespace; fstat(2)
 *              reports its inode number, /proc/<pid>/fd shows
 *              "<kind>:[inum]", and setns(2) joins it.
 */

#include <ir0/nsproxy.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/inode.h>
#include <ir0/process.h>
#include <ir0/stat.h>
#include <string.h>

/*
 * The device of the nsfs inodes: Linux mounts nsfs on an anonymous
 * device, the fourth one made at boot (0:4), so "dev and ino" names a
 * namespace.
 */
#define NSFS_DEV 4

static int ns_name(char *buf, size_t count, const struct ns_common *ns)
{
	return snprintf(buf, count, "%s:[%u]", ns->ops->name,
			(unsigned int)ns->inum);
}

static void ns_file_release(struct file *f)
{
	struct ns_common *ns = f->private_data;

	ns->ops->put(ns);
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

static int ns_file_getattr(struct file *f, stat_t *st)
{
	ns_fill_stat(f->private_data, st);
	return 0;
}

static int ns_file_dname(struct file *f, char *buf, size_t count)
{
	return ns_name(buf, count, f->private_data);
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

int ns_open_task(struct process *task, const struct proc_ns_operations *ops,
		 int flags)
{
	struct ns_common *ns = ops->get(task);
	struct file *f;
	int fd;

	if (!ns)
		return -ENOENT;
	f = file_alloc(&ns_file_operations, ns, flags, NULL);
	if (!f)
	{
		ops->put(ns);
		return -ENOMEM;
	}
	fd = fd_install_file(f, flags);
	if (fd < 0)
		fput(f);
	return fd;
}

int ns_stat_task(struct process *task, const struct proc_ns_operations *ops,
		 stat_t *st)
{
	struct ns_common *ns = ops->get(task);

	if (!ns)
		return -ENOENT;
	ns_fill_stat(ns, st);
	ops->put(ns);
	return 0;
}

struct ns_common *ns_of_file(struct file *f)
{
	return f && f->op == &ns_file_operations ? f->private_data : NULL;
}

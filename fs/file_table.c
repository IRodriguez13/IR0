/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: file_table.c
 * Description: Open files: allocation, references and class dispatch.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/eventpoll.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/poll.h>
#include <ir0/vfs_file.h>
#include <string.h>

struct file *file_alloc(const struct file_operations *op, void *private_data,
			int flags, const char *path)
{
	size_t len = path ? strlen(path) : 0;
	struct file *f = kmalloc(sizeof(*f) + len + 1);

	if (!f)
		return NULL;
	memset(f, 0, sizeof(*f));
	refcount_set(&f->refs, 1);
	f->op = op;
	mutex_init(&f->f_pos_lock);
	f->private_data = private_data;
	f->flags = flags & ~O_CLOEXEC;
	if (len)
		memcpy(f->path, path, len);
	f->path[len] = '\0';
	return f;
}

struct file *get_file(struct file *f)
{
	refcount_inc(&f->refs);
	return f;
}

struct file *get_file_active(struct file *f)
{
	return refcount_inc_not_zero(&f->refs) ? f : NULL;
}

void fput(struct file *f)
{
	if (!refcount_dec_and_test(&f->refs))
		return;
	eventpoll_release(f);
	if (f->op->release)
	{
		f->op->release(f);
	}
	/* fget() may have seen it in a table just before. */
	kfree_rcu(f, rcu);
}

const char *file_path(const struct file *f)
{
	const struct vfs_file *vf = file_vfs(f);

	return vf ? vf->path : f->path;
}

unsigned int file_poll(struct file *f, poll_table *pt)
{
	if (!f->op->poll)
		return POLL_READABLE | POLL_WRITABLE;
	return f->op->poll(f, pt);
}

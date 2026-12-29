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

#include <ir0/capability.h>
#include <ir0/err.h>
#include <ir0/errno.h>
#include <ir0/eventpoll.h>
#include <ir0/file.h>
#include <ir0/fs_struct.h>
#include <ir0/klog.h>
#include <ir0/kmem.h>
#include <ir0/paging.h>
#include <ir0/percpu_counter.h>
#include <ir0/pmm.h>
#include <ir0/poll.h>
#include <ir0/vfs_file.h>
#include <string.h>

/* Linux NR_FILE: fs.file-max of a machine with little memory. */
#define NR_FILE 8192UL

unsigned long sysctl_max_files = NR_FILE;
static struct percpu_counter nr_files;

void files_maxfiles_init(void)
{
	size_t free_frames;
	unsigned long n;

	/* A file and its inode take about 1 KiB: a tenth of the memory. */
	pmm_stats(NULL, NULL, &free_frames);
	n = free_frames * (PAGE_SIZE_4KB / 1024) / 10;
	sysctl_max_files = n > NR_FILE ? n : NR_FILE;
}

int64_t get_nr_files(void)
{
	return percpu_counter_sum_positive(&nr_files);
}

/* Linux alloc_empty_file(): the exact count only when the fast one is over. */
static bool files_over_limit(void)
{
	static int64_t old_max;
	int64_t max = (int64_t)READ_ONCE(sysctl_max_files);
	int64_t n = percpu_counter_read_positive(&nr_files);

	if (n < max || capable(CAP_SYS_ADMIN) || get_nr_files() < max)
		return false;
	if (n > READ_ONCE(old_max))
	{
		klog_info_fmt("VFS", "file-max limit %lu reached", (unsigned long)max);
		WRITE_ONCE(old_max, n);
	}
	return true;
}

struct file *file_alloc(const struct file_operations *op, void *private_data,
			int flags, const char *path)
{
	size_t len = path ? strlen(path) : 0;
	struct file *f;

	if (files_over_limit())
		return ERR_PTR(-ENFILE);
	f = kmalloc(sizeof(*f) + len + 1);
	if (!f)
		return ERR_PTR(-ENOMEM);
	percpu_counter_add(&nr_files, 1);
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

void file_free(struct file *f)
{
	percpu_counter_add(&nr_files, -1);
	kfree(f);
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
	path_put(&(struct path){ .mnt = f->f_mnt, .dentry = f->f_dentry });
	percpu_counter_add(&nr_files, -1);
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

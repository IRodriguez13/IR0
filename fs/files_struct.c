/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: files_struct.c
 * Description: Descriptor tables: allocation, sharing, copy and teardown.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/files_struct.h>
#include <ir0/kmem.h>
#include <ir0/process.h>
#include <asm/pgtable.h>
#include <string.h>
#include "console_file.h"

int files_struct_live(const files_struct_t *f)
{
	uintptr_t p = (uintptr_t)f;
	uintptr_t end;

	if (!f)
		return 0;
	if (p < mm_kernel_heap_start())
		return 0;
	end = p + sizeof(*f);
	if (end < p || end > mm_kernel_heap_start() + mm_kernel_heap_size())
		return 0;
	if (f->magic != IR0_FILES_MAGIC || refcount_read(&f->refcount) <= 0)
		return 0;
	return 1;
}

files_struct_t *files_create(void)
{
	files_struct_t *f = kmalloc(sizeof(*f));
	fd_entry_t *table;

	if (!f)
		return NULL;
	table = kcalloc((size_t)IR0_FD_INITIAL, sizeof(*table));
	if (!table)
	{
		kfree(f);
		return NULL;
	}
	memset(f, 0, sizeof(*f));
	f->magic = IR0_FILES_MAGIC;
	refcount_set(&f->refcount, 1);
	f->lock = (ir0_spinlock_t)IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
	f->max_fds = IR0_FD_INITIAL;
	f->fd_table = table;
	return f;
}

int files_grow(files_struct_t *f, int min_span, int limit)
{
	int n;
	fd_entry_t *neu;
	fd_entry_t *stale;
	unsigned long flags;

	if (limit > IR0_NOFILE_CEILING)
		limit = IR0_NOFILE_CEILING;
	if (min_span > limit)
		return -EMFILE;
	if (f->max_fds >= min_span)
		return 0;

	for (n = IR0_FD_INITIAL; n < min_span; n *= 2)
		;
	if (n > limit)
		n = limit;
	neu = kcalloc((size_t)n, sizeof(*neu));
	if (!neu)
		return -ENOMEM;
	flags = ir0_spin_lock_irqsave(&f->lock);
	if (f->max_fds >= n)
	{
		/* Another thread grew it meanwhile. */
		stale = neu;
	}
	else
	{
		stale = f->fd_table;
		memcpy(neu, stale, sizeof(*neu) * (size_t)f->max_fds);
		f->fd_table = neu;
		f->max_fds = n;
	}
	ir0_spin_unlock_irqrestore(&f->lock, flags);
	kfree(stale);
	return 0;
}

files_struct_t *files_get(files_struct_t *f)
{
	if (!files_struct_live(f))
		return NULL;
	refcount_inc(&f->refcount);
	return f;
}

void files_put(files_struct_t *f)
{
	int fd;

	if (!files_struct_live(f))
		return;
	if (!refcount_dec_and_test(&f->refcount))
		return;
	for (fd = files_next_fd(f, 0); fd >= 0; fd = files_next_fd(f, fd + 1))
		(void)files_close_fd(f, fd);
	f->magic = IR0_FILES_MAGIC_DEAD;
	kfree(f->fd_table);
	f->fd_table = NULL;
	kfree(f);
}

void process_files_bind(process_t *p, files_struct_t *f)
{
	unsigned long flags;

	flags = task_lock(p);
	p->files = f;
	task_unlock(p, flags);
}

files_struct_t *get_files_struct(process_t *p)
{
	unsigned long flags = task_lock(p);
	files_struct_t *f = files_get(p->files);

	task_unlock(p, flags);
	return f;
}

void exit_files(process_t *p)
{
	files_struct_t *f = p->files;

	process_files_bind(p, NULL);
	files_put(f);
}

/* Descriptors 0, 1 and 2 of a task the kernel starts: the boot console. */
void process_init_fd_table(process_t *p)
{
	files_struct_t *f;
	struct file *console;

	if (p->files)
		return;
	f = files_create();
	if (!f)
		return;
	console = console_file_open(0);
	if (console)
	{
		f->fd_table[0].file = console;
		f->fd_table[1].file = get_file(console);
		f->fd_table[2].file = console_file_open(1);
	}
	process_files_bind(p, f);
}

int files_next_fd(files_struct_t *f, int from)
{
	unsigned long flags = ir0_spin_lock_irqsave(&f->lock);
	int fd;

	for (fd = from; fd < f->max_fds && !f->fd_table[fd].file; fd++)
		;
	if (fd >= f->max_fds)
		fd = -1;
	ir0_spin_unlock_irqrestore(&f->lock, flags);
	return fd;
}

void files_count(process_t *p, uint64_t *open, uint64_t *pipes)
{
	unsigned long task_flags = task_lock(p);
	files_struct_t *f = p->files;
	unsigned long flags;
	int fd;

	if (files_struct_live(f))
	{
		flags = ir0_spin_lock_irqsave(&f->lock);
		for (fd = 0; fd < f->max_fds; fd++)
		{
			*open += f->fd_table[fd].file != NULL;
			*pipes += file_is(f->fd_table[fd].file, FILE_PIPE);
		}
		ir0_spin_unlock_irqrestore(&f->lock, flags);
	}
	task_unlock(p, task_flags);
}

int32_t files_async_owner(process_t *p, uint32_t device_id)
{
	unsigned long task_flags = task_lock(p);
	files_struct_t *files = p->files;
	unsigned long flags;
	int32_t owner = 0;
	int fd;

	if (files)
	{
		flags = ir0_spin_lock_irqsave(&files->lock);
		for (fd = 0; fd < files->max_fds && !owner; fd++)
		{
			const struct file *f = files->fd_table[fd].file;

			if (file_is(f, FILE_DEVFS) && (f->flags & O_ASYNC) &&
			    f->dev_node->entry.device_id == device_id)
				owner = f->async_owner;
		}
		ir0_spin_unlock_irqrestore(&files->lock, flags);
	}
	task_unlock(p, task_flags);
	return owner;
}

int process_files_share(process_t *child, process_t *parent)
{
	files_struct_t *f = files_get(parent->files);

	if (!f)
		return -EINVAL;
	process_files_bind(child, f);
	return 0;
}

/*
 * Linux dup_fd(): a table that names the same open files. One reserved by a
 * thread that is still opening it is closed in the copy.
 */
static files_struct_t *dup_fd(files_struct_t *old)
{
	files_struct_t *f = files_create();
	unsigned long flags;
	int fd;

	if (!f)
		return NULL;
	for (;;)
	{
		if (files_grow(f, old->max_fds, IR0_NOFILE_CEILING) != 0)
		{
			files_put(f);
			return NULL;
		}
		flags = ir0_spin_lock_irqsave(&old->lock);
		if (old->max_fds <= f->max_fds)
			break;
		ir0_spin_unlock_irqrestore(&old->lock, flags);
	}
	for (fd = 0; fd < old->max_fds; fd++)
	{
		if (!old->fd_table[fd].file)
			continue;
		f->fd_table[fd].file = get_file(old->fd_table[fd].file);
		f->fd_table[fd].cloexec = old->fd_table[fd].cloexec;
	}
	ir0_spin_unlock_irqrestore(&old->lock, flags);
	return f;
}

int process_files_clone(process_t *child, process_t *parent)
{
	files_struct_t *f;

	if (!files_struct_live(parent->files))
		return -EINVAL;
	f = dup_fd(parent->files);
	if (!f)
		return -ENOMEM;
	process_files_bind(child, f);
	return 0;
}

int unshare_files(process_t *p)
{
	files_struct_t *old = p->files;
	files_struct_t *f;
	unsigned long flags;

	if (!old || refcount_read(&old->refcount) == 1)
		return 0;
	f = dup_fd(old);
	if (!f)
		return -ENOMEM;
	flags = task_lock(p);
	p->files = f;
	task_unlock(p, flags);
	files_put(old);
	return 0;
}

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: files_lifecycle.c
 * Description: files_struct allocation, validation and reference lifecycle.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/process.h>
#include <ir0/kmem.h>
#include <ir0/oops.h>
#include <ir0/files_struct.h>
#include <asm/pgtable.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/spinlock.h>
#include <string.h>

/*
 * Where the entries of a table are (Linux files->file_lock); which table a
 * task has is under its task_lock(). System calls are also serialized by the big lock; the
 * interrupt that looks for O_ASYNC owners is not.
 */
static ir0_spinlock_t files_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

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
	f->max_fds = IR0_FD_INITIAL;
	f->fd_table = table;
	return f;
}

int files_grow(files_struct_t *f, int min_span, int limit)
{
	int n;
	int old;
	fd_entry_t *neu;
	fd_entry_t *stale;
	unsigned long flags;

	if (!f || min_span <= 0)
		return -EINVAL;
	if (limit > IR0_NOFILE_CEILING)
		limit = IR0_NOFILE_CEILING;
	if (limit <= 0 || min_span > limit)
		return -EMFILE;
	if (f->max_fds >= min_span)
		return 0;

	n = f->max_fds > 0 ? f->max_fds : IR0_FD_INITIAL;
	while (n < min_span)
	{
		if (n > IR0_NOFILE_CEILING / 2)
		{
			n = min_span;
			break;
		}
		n *= 2;
	}
	if (n > limit)
		n = limit;
	if (n < min_span)
		return -EMFILE;

	neu = kcalloc((size_t)n, sizeof(*neu));
	if (!neu)
		return -ENOMEM;
	old = f->max_fds;
	if (f->fd_table && old > 0)
		memcpy(neu, f->fd_table, sizeof(*neu) * (size_t)old);
	flags = ir0_spin_lock_irqsave(&files_lock);
	stale = f->fd_table;
	f->fd_table = neu;
	f->max_fds = n;
	ir0_spin_unlock_irqrestore(&files_lock, flags);
	kfree(stale);
	return 0;
}

int files_ensure_fd(process_t *p, int fd)
{
	int limit;

	if (!p || !files_struct_live(p->files) || fd < 0)
		return -EBADF;
	limit = process_nofile_limit(p);
	if (fd >= limit)
		return -EBADF;
	return files_grow(p->files, fd + 1, limit);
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
	if (!files_struct_live(f))
		return;
	if (!refcount_dec_and_test(&f->refcount))
		return;
	f->magic = IR0_FILES_MAGIC_DEAD;
	if (f->fd_table && f->max_fds > 0)
	{
		memset(f->fd_table, 0xA5, sizeof(fd_entry_t) * (size_t)f->max_fds);
		kfree(f->fd_table);
		f->fd_table = NULL;
	}
	kfree(f);
}

void process_files_bind(process_t *p, files_struct_t *f)
{
	unsigned long flags;

	if (!p)
		return;
	flags = task_lock(p);
	p->files = f;
	task_unlock(p, flags);
}

files_struct_t *get_files_struct(process_t *p)
{
	unsigned long flags = task_lock(p);
	files_struct_t *f = p->files;

	f = files_struct_live(f) ? files_get(f) : NULL;
	task_unlock(p, flags);
	return f;
}

fd_entry_t *files_table_dup(files_struct_t *f, int *span)
{
	int size = f->max_fds;
	fd_entry_t *copy;
	unsigned long flags;

	*span = 0;
	if (size <= 0)
		return NULL;
	copy = kcalloc((size_t)size, sizeof(*copy));
	if (!copy)
		return NULL;
	/* A table only grows. */
	flags = ir0_spin_lock_irqsave(&files_lock);
	memcpy(copy, f->fd_table, sizeof(*copy) * (size_t)size);
	ir0_spin_unlock_irqrestore(&files_lock, flags);
	*span = size;
	return copy;
}

void exit_files(process_t *p)
{
	files_struct_t *f = p->files;

	process_files_bind(p, NULL);
	files_put(f);
}

int32_t files_async_owner(process_t *p, uint32_t device_id)
{
	unsigned long task_flags = task_lock(p);
	unsigned long flags = ir0_spin_lock_irqsave(&files_lock);
	files_struct_t *f = p->files;
	int32_t owner = 0;
	int fd;

	for (fd = 0; f && fd < f->max_fds && !owner; fd++)
	{
		const fd_entry_t *e = &f->fd_table[fd];

		if (e->in_use && e->is_devfs && e->dev_device_id == device_id &&
		    (e->flags & O_ASYNC) && e->async_owner > 0)
			owner = e->async_owner;
	}
	ir0_spin_unlock_irqrestore(&files_lock, flags);
	task_unlock(p, task_flags);
	return owner;
}

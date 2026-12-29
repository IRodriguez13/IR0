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
#include <ir0/clone.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/files_struct.h>
#include <ir0/kmem.h>
#include <ir0/process.h>
#include <ir0/tty.h>
#include <ir0/vmalloc.h>
#include <string.h>

/*
 * A table that is still in use: where kmalloc() put it is mm's business,
 * the magic and the reference count are this file's.
 */
int files_struct_live(const files_struct_t *f)
{
	if (!f)
		return 0;
	if (f->magic != IR0_FILES_MAGIC || refcount_read(&f->refcount) <= 0)
		return 0;
	return 1;
}

unsigned int sysctl_nr_open = 1024 * 1024;

/* An empty table of @nr slots, a power of two of at least a long of bits. */
static struct fdtable *alloc_fdtable(unsigned int nr)
{
	size_t words = nr / BITS_PER_LONG;
	size_t full = BITS_TO_LONGS(words);
	struct fdtable *fdt = kvzalloc(sizeof(*fdt) + nr * sizeof(*fdt->fd) +
				       (2 * words + full) * sizeof(long));

	if (!fdt)
		return NULL;
	fdt->max_fds = nr;
	fdt->fd = (struct file **)(fdt + 1);
	fdt->open_fds = (unsigned long *)(fdt->fd + nr);
	fdt->close_on_exec = fdt->open_fds + words;
	fdt->full_fds_bits = fdt->close_on_exec + words;
	return fdt;
}

/* The slots of a table that has @fd (Linux alloc_fdtable()). */
static unsigned int fdtable_size(unsigned int fd)
{
	unsigned int nr = BITS_PER_LONG;

	while (nr <= fd)
		nr *= 2;
	return nr;
}

files_struct_t *files_create(void)
{
	files_struct_t *f = kmalloc(sizeof(*f));

	if (!f)
		return NULL;
	memset(f, 0, sizeof(*f));
	f->fdt = alloc_fdtable(BITS_PER_LONG);
	if (!f->fdt)
	{
		kfree(f);
		return NULL;
	}
	f->magic = IR0_FILES_MAGIC;
	refcount_set(&f->refcount, 1);
	f->lock = (ir0_spinlock_t)IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
	return f;
}

/* Free @fdt, which fget() may still be reading. */
static void retire_fdtable(struct fdtable *fdt)
{
	if (!is_vmalloc_addr(fdt))
	{
		kfree_rcu(fdt, rcu);
		return;
	}
	/* What RCU calls back cannot unmap. So large a table seldom grows. */
	synchronize_rcu();
	kvfree(fdt);
}

/* Linux copy_fdtable(), with the lock of the table that has @from. */
static void copy_fdtable(struct fdtable *to, const struct fdtable *from)
{
	size_t words = from->max_fds / BITS_PER_LONG;

	memcpy(to->fd, from->fd, from->max_fds * sizeof(*to->fd));
	memcpy(to->open_fds, from->open_fds, words * sizeof(long));
	memcpy(to->close_on_exec, from->close_on_exec, words * sizeof(long));
	memcpy(to->full_fds_bits, from->full_fds_bits, BITS_TO_LONGS(words) * sizeof(long));
}

int expand_files(files_struct_t *f, unsigned int fd)
{
	unsigned int limit = READ_ONCE(sysctl_nr_open);
	struct fdtable *neu;
	struct fdtable *stale;
	unsigned long flags;
	unsigned int nr;

	/* Only grows: what is seen without the lock holds. */
	if (fd < files_max_fds(f))
		return 0;
	if (fd >= limit)
		return -EMFILE;
	nr = fdtable_size(fd);
	if (nr > limit)
		nr = limit & -(unsigned int)BITS_PER_LONG;
	if (fd >= nr)
		return -EMFILE;
	neu = alloc_fdtable(nr);
	if (!neu)
		return -ENOMEM;
	flags = ir0_spin_lock_irqsave(&f->lock);
	stale = f->fdt;
	if (stale->max_fds >= nr)
	{
		/* Another thread grew it meanwhile. */
		ir0_spin_unlock_irqrestore(&f->lock, flags);
		kvfree(neu);
		return 0;
	}
	copy_fdtable(neu, stale);
	rcu_assign_pointer(f->fdt, neu);
	ir0_spin_unlock_irqrestore(&f->lock, flags);
	retire_fdtable(stale);
	return 0;
}

unsigned int files_max_fds(files_struct_t *f)
{
	unsigned int nr;

	rcu_read_lock();
	nr = rcu_dereference(f->fdt)->max_fds;
	rcu_read_unlock();
	return nr;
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
	/* A reader of the table has a reference to @f. */
	kvfree(f->fdt);
	f->fdt = NULL;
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
	console = console_file_open();
	if (console)
	{
		f->fdt->fd[0] = console;
		f->fdt->fd[1] = get_file(console);
		f->fdt->fd[2] = get_file(console);
		f->fdt->open_fds[0] = 7;
		f->next_fd = 3;
	}
	process_files_bind(p, f);
}

/* With the lock: the first of @fdt with a file at @fd or after, or max_fds. */
static unsigned int next_open(const struct fdtable *fdt, unsigned int fd)
{
	do
		fd = (unsigned int)find_next_bit(fdt->open_fds, fdt->max_fds, fd);
	while (fd < fdt->max_fds && !fdt->fd[fd] && ++fd);
	return fd;
}

int files_next_fd(files_struct_t *f, int from)
{
	unsigned long flags = ir0_spin_lock_irqsave(&f->lock);
	unsigned int fd = next_open(f->fdt, (unsigned int)from);
	int ret = fd < f->fdt->max_fds ? (int)fd : -1;

	ir0_spin_unlock_irqrestore(&f->lock, flags);
	return ret;
}

void files_count(process_t *p, uint64_t *open, uint64_t *pipes)
{
	unsigned long task_flags = task_lock(p);
	files_struct_t *f = p->files;
	const struct fdtable *fdt;
	unsigned long flags;
	unsigned int fd;

	if (files_struct_live(f))
	{
		flags = ir0_spin_lock_irqsave(&f->lock);
		fdt = f->fdt;
		for (fd = next_open(fdt, 0); fd < fdt->max_fds; fd = next_open(fdt, fd + 1))
		{
			*open += 1;
			*pipes += file_is(fdt->fd[fd], FILE_PIPE);
		}
		ir0_spin_unlock_irqrestore(&f->lock, flags);
	}
	task_unlock(p, task_flags);
}

int32_t files_async_owner(process_t *p, uint32_t device_id)
{
	unsigned long task_flags = task_lock(p);
	files_struct_t *files = p->files;
	const struct fdtable *fdt;
	unsigned long flags;
	int32_t owner = 0;
	unsigned int fd;

	if (files)
	{
		flags = ir0_spin_lock_irqsave(&files->lock);
		fdt = files->fdt;
		for (fd = next_open(fdt, 0); fd < fdt->max_fds && !owner;
		     fd = next_open(fdt, fd + 1))
		{
			const struct file *f = fdt->fd[fd];

			if (file_is(f, FILE_DEVFS) && (f->flags & O_ASYNC) &&
			    f->dev_node->entry.device_id == device_id)
				owner = f->async_owner;
		}
		ir0_spin_unlock_irqrestore(&files->lock, flags);
	}
	task_unlock(p, task_flags);
	return owner;
}

/* The slots that a copy of @fdt needs (Linux sane_fdtable_size()). */
static unsigned int used_fdtable_size(const struct fdtable *fdt)
{
	size_t word = fdt->max_fds / BITS_PER_LONG;

	while (word > 1 && !fdt->open_fds[word - 1])
		word--;
	return fdtable_size((unsigned int)word * BITS_PER_LONG - 1);
}

/*
 * Linux dup_fd(): a table that names the same open files. One reserved by a
 * thread that is still opening it is closed in the copy.
 */
static files_struct_t *dup_fd(files_struct_t *old)
{
	files_struct_t *f = files_create();
	const struct fdtable *from;
	struct fdtable *to;
	unsigned long flags;
	unsigned int nr;
	unsigned int fd;

	if (!f)
		return NULL;
	for (;;)
	{
		flags = ir0_spin_lock_irqsave(&old->lock);
		nr = used_fdtable_size(old->fdt);
		if (nr <= f->fdt->max_fds)
			break;
		ir0_spin_unlock_irqrestore(&old->lock, flags);
		/* Nobody else has seen it. */
		kvfree(f->fdt);
		f->fdt = alloc_fdtable(nr);
		if (!f->fdt)
		{
			kfree(f);
			return NULL;
		}
	}
	from = old->fdt;
	to = f->fdt;
	for (fd = next_open(from, 0); fd < from->max_fds; fd = next_open(from, fd + 1))
	{
		to->fd[fd] = get_file(from->fd[fd]);
		fdtable_set_open(to, fd);
		if (test_bit(fd, from->close_on_exec))
			__set_bit(fd, to->close_on_exec);
	}
	ir0_spin_unlock_irqrestore(&old->lock, flags);
	return f;
}

int copy_files(unsigned long clone_flags, process_t *child, process_t *parent)
{
	files_struct_t *f;

	if (!files_struct_live(parent->files))
		return -EINVAL;
	f = clone_flags & CLONE_FILES ? files_get(parent->files) :
					dup_fd(parent->files);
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

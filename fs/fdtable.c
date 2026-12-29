/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fdtable.c
 * Description: Descriptors of the calling task: lookup, install, dup and close.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "io_syscalls.h"
#include <ir0/err.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/files_struct.h>
#include <ir0/process.h>
#include <stdint.h>

/* include/uapi/linux/close_range.h */
#define CLOSE_RANGE_UNSHARE (1U << 1)
#define CLOSE_RANGE_CLOEXEC (1U << 2)

/* The caller's own table: only the caller replaces it, so no task_lock(). */
static files_struct_t *current_files(void)
{
	process_t *p = process_get_current();

	return p && files_struct_live(p->files) ? p->files : NULL;
}

/* With the table lock held, or no other user: the file at @fd, or NULL. */
static struct file *files_lookup(files_struct_t *files, unsigned int fd)
{
	return fd < files->fdt->max_fds ? files->fdt->fd[fd] : NULL;
}

/* With the table lock held: @fd is free (Linux __put_unused_fd()). */
static void release_fd(files_struct_t *files, unsigned int fd)
{
	struct fdtable *fdt = files->fdt;

	__clear_bit(fd, fdt->open_fds);
	__clear_bit(fd / BITS_PER_LONG, fdt->full_fds_bits);
	__clear_bit(fd, fdt->close_on_exec);
	if (fd < files->next_fd)
		files->next_fd = fd;
}

static void set_close_on_exec(struct fdtable *fdt, unsigned int fd, bool set)
{
	if (set)
		__set_bit(fd, fdt->close_on_exec);
	else
		__clear_bit(fd, fdt->close_on_exec);
}

/* The first free one of @fdt at @fd or after, or max_fds. */
static unsigned int next_free(const struct fdtable *fdt, unsigned int fd)
{
	unsigned int words = fdt->max_fds / BITS_PER_LONG;
	unsigned int word = fd / BITS_PER_LONG;

	if (word >= words)
		return fd;
	/* This word, then only those that have one. */
	fd = (unsigned int)find_next_zero_bit(fdt->open_fds,
					      (word + 1UL) * BITS_PER_LONG, fd);
	if (fd < (word + 1) * BITS_PER_LONG)
		return fd;
	word = (unsigned int)find_next_zero_bit(fdt->full_fds_bits, words, word + 1);
	return (unsigned int)find_next_zero_bit(fdt->open_fds, fdt->max_fds,
						(unsigned long)word * BITS_PER_LONG);
}

/*
 * No lock: another thread may close @fd, or grow the table, at any moment.
 * The file seen in the slot stays allocated until rcu_read_unlock(); when its
 * last reference is gone the slot has another by now, or none.
 */
static struct file *files_fget(files_struct_t *files, int fd)
{
	const struct fdtable *fdt;
	struct file *f;

	rcu_read_lock();
	do
	{
		fdt = rcu_dereference(files->fdt);
		f = (unsigned int)fd < fdt->max_fds ? rcu_dereference(fdt->fd[fd]) : NULL;
	} while (f && !get_file_active(f));
	rcu_read_unlock();
	return f;
}

struct file *fget(int fd)
{
	files_struct_t *files = current_files();

	return files ? files_fget(files, fd) : NULL;
}

struct fd fdget(int fd)
{
	files_struct_t *files = current_files();
	struct file *f;

	if (!files)
		return (struct fd){ 0 };
	/* Whoever left the table had closed what it closed. */
	if (refcount_read_acquire(&files->refcount) == 1)
		return (struct fd){ (uintptr_t)files_lookup(files, (unsigned int)fd) };
	f = files_fget(files, fd);
	return (struct fd){ f ? (uintptr_t)f | 1 : 0 };
}

struct file *fget_task(process_t *p, int fd)
{
	files_struct_t *files = get_files_struct(p);
	struct file *f;

	if (!files)
		return NULL;
	f = files_fget(files, fd);
	files_put(files);
	return f;
}

int get_unused_fd_flags(int from, int flags)
{
	process_t *p = process_get_current();
	files_struct_t *files = current_files();
	unsigned long irqf;
	unsigned int limit;
	unsigned int fd;
	int rc;

	if (!files)
		return -ESRCH;
	limit = (unsigned int)process_nofile_limit(p);
	for (;;)
	{
		irqf = ir0_spin_lock_irqsave(&files->lock);
		fd = (unsigned int)from;
		if (fd < files->next_fd)
			fd = files->next_fd;
		fd = next_free(files->fdt, fd);
		if (fd >= limit || fd >= files->fdt->max_fds)
		{
			ir0_spin_unlock_irqrestore(&files->lock, irqf);
			if (fd >= limit)
				return -EMFILE;
			rc = expand_files(files, fd);
			if (rc < 0)
				return rc;
			continue;
		}
		if ((unsigned int)from <= files->next_fd)
			files->next_fd = fd + 1;
		fdtable_set_open(files->fdt, fd);
		set_close_on_exec(files->fdt, fd, (flags & O_CLOEXEC) != 0);
		ir0_spin_unlock_irqrestore(&files->lock, irqf);
		return (int)fd;
	}
}

void put_unused_fd(int fd)
{
	files_struct_t *files = current_files();
	unsigned long flags = ir0_spin_lock_irqsave(&files->lock);

	release_fd(files, (unsigned int)fd);
	ir0_spin_unlock_irqrestore(&files->lock, flags);
}

void fd_install(int fd, struct file *f)
{
	files_struct_t *files = current_files();
	unsigned long flags = ir0_spin_lock_irqsave(&files->lock);

	rcu_assign_pointer(files->fdt->fd[fd], f);
	ir0_spin_unlock_irqrestore(&files->lock, flags);
}

int fd_install_file(struct file *f, int flags)
{
	int fd = get_unused_fd_flags(0, flags);

	if (fd >= 0)
		fd_install(fd, f);
	return fd;
}

int anon_file_getfd(const struct file_operations *op, void *private_data,
		    int flags)
{
	int fd = get_unused_fd_flags(0, flags);
	struct file *f;

	if (fd < 0)
		return fd;
	f = file_alloc(op, private_data, flags, NULL);
	if (IS_ERR(f))
	{
		put_unused_fd(fd);
		return (int)PTR_ERR(f);
	}
	fd_install(fd, f);
	return fd;
}

/*
 * Linux filp_close(): a descriptor of @files stopped naming @f. POSIX record
 * locks go with any close; the object with the last one.
 */
static void filp_close(struct file *f, files_struct_t *files)
{
	if (f->op->flush)
	{
		f->op->flush(f, files);
	}
	fput(f);
}

int files_close_fd(files_struct_t *files, int fd)
{
	unsigned long flags = ir0_spin_lock_irqsave(&files->lock);
	struct file *f = files_lookup(files, (unsigned int)fd);

	if (f)
	{
		rcu_assign_pointer(files->fdt->fd[fd], NULL);
		release_fd(files, (unsigned int)fd);
	}
	ir0_spin_unlock_irqrestore(&files->lock, flags);
	if (!f)
		return -EBADF;
	filp_close(f, files);
	return 0;
}

void do_close_on_exec(files_struct_t *files)
{
	const struct fdtable *fdt;
	unsigned long flags;
	unsigned int fd = 0;
	bool more;

	for (;; fd++)
	{
		flags = ir0_spin_lock_irqsave(&files->lock);
		fdt = files->fdt;
		fd = (unsigned int)find_next_bit(fdt->close_on_exec, fdt->max_fds, fd);
		more = fd < fdt->max_fds;
		ir0_spin_unlock_irqrestore(&files->lock, flags);
		if (!more)
			return;
		(void)files_close_fd(files, (int)fd);
	}
}

int files_fd_cloexec(files_struct_t *files, int fd)
{
	unsigned long flags;
	int ret = -EBADF;

	if (!files)
		return -EBADF;
	flags = ir0_spin_lock_irqsave(&files->lock);
	if (files_lookup(files, (unsigned int)fd))
		ret = test_bit((unsigned int)fd, files->fdt->close_on_exec) != 0;
	ir0_spin_unlock_irqrestore(&files->lock, flags);
	return ret;
}

int fd_get_cloexec(int fd)
{
	return files_fd_cloexec(current_files(), fd);
}

int fd_set_cloexec(int fd, int cloexec)
{
	files_struct_t *files = current_files();
	unsigned long flags;
	int ret = -EBADF;

	if (!files)
		return -EBADF;
	flags = ir0_spin_lock_irqsave(&files->lock);
	if (files_lookup(files, (unsigned int)fd))
	{
		set_close_on_exec(files->fdt, (unsigned int)fd, cloexec != 0);
		ret = 0;
	}
	ir0_spin_unlock_irqrestore(&files->lock, flags);
	return ret;
}

int64_t fd_dup_from(int oldfd, int from, int flags)
{
	struct file *f = fget(oldfd);
	int fd;

	if (!f)
		return -EBADF;
	fd = get_unused_fd_flags(from, flags);
	if (fd < 0)
	{
		fput(f);
		return fd;
	}
	fd_install(fd, f);
	return fd;
}

int64_t sys_dup(int oldfd)
{
	return fd_dup_from(oldfd, 0, 0);
}

/*
 * Linux do_dup2(): @newfd stops naming its old file and names that of @oldfd
 * in one step. A descriptor another thread is still opening is EBUSY.
 */
static int64_t do_dup2(int oldfd, int newfd, int flags)
{
	process_t *p = process_get_current();
	files_struct_t *files = current_files();
	struct file *old;
	struct file *f;
	struct fdtable *fdt;
	unsigned long irqf;
	int rc;

	if (!files)
		return -ESRCH;
	if (newfd < 0 || newfd >= process_nofile_limit(p))
		return -EBADF;
	rc = expand_files(files, (unsigned int)newfd);
	if (rc < 0)
		return rc == -EMFILE ? -EBADF : rc;

	irqf = ir0_spin_lock_irqsave(&files->lock);
	fdt = files->fdt;
	f = files_lookup(files, (unsigned int)oldfd);
	old = fdt->fd[newfd];
	if (!f || (!old && test_bit((unsigned int)newfd, fdt->open_fds)))
	{
		ir0_spin_unlock_irqrestore(&files->lock, irqf);
		return f ? -EBUSY : -EBADF;
	}
	rcu_assign_pointer(fdt->fd[newfd], get_file(f));
	fdtable_set_open(fdt, (unsigned int)newfd);
	set_close_on_exec(fdt, (unsigned int)newfd, (flags & O_CLOEXEC) != 0);
	ir0_spin_unlock_irqrestore(&files->lock, irqf);
	if (old)
		filp_close(old, files);
	return newfd;
}

int64_t sys_dup2(int oldfd, int newfd)
{
	if (oldfd == newfd)
		return fd_get_cloexec(oldfd) < 0 ? -EBADF : newfd;
	return do_dup2(oldfd, newfd, 0);
}

int64_t sys_dup3(int oldfd, int newfd, int flags)
{
	if (flags & ~O_CLOEXEC)
		return -EINVAL;
	if (oldfd == newfd)
		return -EINVAL;
	return do_dup2(oldfd, newfd, flags);
}

int64_t sys_close(int fd)
{
	files_struct_t *files = current_files();

	return files ? files_close_fd(files, fd) : -EBADF;
}

/*
 * close_range(2) (Linux __close_range()): close every descriptor in
 * [@fd, @max_fd], or with CLOSE_RANGE_CLOEXEC mark them close-on-exec.
 * CLOSE_RANGE_UNSHARE first gives the caller a private copy of a table it
 * shares (CLONE_FILES), so the others keep theirs.
 */
int64_t sys_close_range(unsigned int fd, unsigned int max_fd,
			unsigned int flags)
{
	files_struct_t *files;
	int64_t ret = 0;
	int last;
	int i;

	if (flags & ~(CLOSE_RANGE_UNSHARE | CLOSE_RANGE_CLOEXEC))
		return -EINVAL;
	if (fd > max_fd)
		return -EINVAL;
	if ((flags & CLOSE_RANGE_UNSHARE) &&
	    unshare_files(process_get_current()) != 0)
		return -ENOMEM;
	files = current_files();
	if (!files || fd > (unsigned int)INT32_MAX)
		return 0;
	last = max_fd > (unsigned int)INT32_MAX ? INT32_MAX : (int)max_fd;
	for (i = files_next_fd(files, (int)fd); i >= 0 && i <= last;
	     i = i < last ? files_next_fd(files, i + 1) : -1)
	{
		if (flags & CLOSE_RANGE_CLOEXEC)
			ret = fd_set_cloexec(i, 1);
		else
			ret = files_close_fd(files, i);
		/* A sibling thread may close it first: that is not an error. */
		if (ret == -EBADF)
			ret = 0;
	}
	return ret;
}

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

/* With the table lock held: the slot @fd of @files, or NULL. */
static fd_entry_t *fd_slot(files_struct_t *files, int fd)
{
	return fd >= 0 && fd < files->max_fds ? &files->fd_table[fd] : NULL;
}

static struct file *files_fget(files_struct_t *files, int fd)
{
	unsigned long flags = ir0_spin_lock_irqsave(&files->lock);
	fd_entry_t *e = fd_slot(files, fd);
	struct file *f = e && e->file ? get_file(e->file) : NULL;

	ir0_spin_unlock_irqrestore(&files->lock, flags);
	return f;
}

struct file *fget(int fd)
{
	files_struct_t *files = current_files();

	return files ? files_fget(files, fd) : NULL;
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
	int limit;
	int rc;
	int fd;

	if (!files)
		return -ESRCH;
	limit = process_nofile_limit(p);
	for (;;)
	{
		irqf = ir0_spin_lock_irqsave(&files->lock);
		for (fd = from; fd < files->max_fds && fd < limit; fd++)
		{
			fd_entry_t *e = &files->fd_table[fd];

			if (e->file || e->reserved)
				continue;
			e->reserved = true;
			e->cloexec = (flags & O_CLOEXEC) != 0;
			ir0_spin_unlock_irqrestore(&files->lock, irqf);
			return fd;
		}
		ir0_spin_unlock_irqrestore(&files->lock, irqf);
		if (fd >= limit)
			return -EMFILE;
		rc = files_grow(files, fd + 1, limit);
		if (rc < 0)
			return rc;
	}
}

void put_unused_fd(int fd)
{
	files_struct_t *files = current_files();
	unsigned long flags = ir0_spin_lock_irqsave(&files->lock);

	files->fd_table[fd].reserved = false;
	files->fd_table[fd].cloexec = false;
	ir0_spin_unlock_irqrestore(&files->lock, flags);
}

void fd_install(int fd, struct file *f)
{
	files_struct_t *files = current_files();
	unsigned long flags = ir0_spin_lock_irqsave(&files->lock);

	files->fd_table[fd].file = f;
	files->fd_table[fd].reserved = false;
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
	if (!f)
	{
		put_unused_fd(fd);
		return -ENOMEM;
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
	fd_entry_t *e = fd_slot(files, fd);
	struct file *f = e ? e->file : NULL;

	if (f)
	{
		e->file = NULL;
		e->cloexec = false;
	}
	ir0_spin_unlock_irqrestore(&files->lock, flags);
	if (!f)
		return -EBADF;
	filp_close(f, files);
	return 0;
}

void do_close_on_exec(files_struct_t *files)
{
	unsigned long flags;
	bool cloexec;
	int fd;

	for (fd = files_next_fd(files, 0); fd >= 0;
	     fd = files_next_fd(files, fd + 1))
	{
		flags = ir0_spin_lock_irqsave(&files->lock);
		cloexec = files->fd_table[fd].cloexec;
		ir0_spin_unlock_irqrestore(&files->lock, flags);
		if (cloexec)
			(void)files_close_fd(files, fd);
	}
}

int files_fd_cloexec(files_struct_t *files, int fd)
{
	unsigned long flags;
	fd_entry_t *e;
	int ret;

	if (!files)
		return -EBADF;
	flags = ir0_spin_lock_irqsave(&files->lock);
	e = fd_slot(files, fd);
	ret = e && e->file ? e->cloexec : -EBADF;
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
	fd_entry_t *e;
	int ret = -EBADF;

	if (!files)
		return -EBADF;
	flags = ir0_spin_lock_irqsave(&files->lock);
	e = fd_slot(files, fd);
	if (e && e->file)
	{
		e->cloexec = cloexec != 0;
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
	unsigned long irqf;
	fd_entry_t *e;
	int limit;
	int rc;

	if (!files)
		return -ESRCH;
	limit = process_nofile_limit(p);
	if (newfd < 0 || newfd >= limit)
		return -EBADF;
	rc = files_grow(files, newfd + 1, limit);
	if (rc < 0)
		return rc;

	irqf = ir0_spin_lock_irqsave(&files->lock);
	e = fd_slot(files, oldfd);
	f = e ? e->file : NULL;
	e = &files->fd_table[newfd];
	if (!f || e->reserved)
	{
		ir0_spin_unlock_irqrestore(&files->lock, irqf);
		return f ? -EBUSY : -EBADF;
	}
	old = e->file;
	e->file = get_file(f);
	e->cloexec = (flags & O_CLOEXEC) != 0;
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

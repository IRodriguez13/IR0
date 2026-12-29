/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: pidfd.c
 * Description: Linux pidfd_fops (kernel/fork.c), pidfd_open(2) and
 *              pidfd_getfd(2) (kernel/pid.c). A pidfd holds a reference to
 *              its task, so it keeps naming it after the task is reaped
 *              and its number is given to another.
 */

#include <ir0/err.h>
#include <ir0/pidfd.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/pid_namespace.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/ptrace.h>
#include <ir0/wait.h>
#include <string.h>
#include "process_syscalls.h"

/* The flags pidfd_open(2) takes. */
#define PIDFD_OPEN_FLAGS (PIDFD_NONBLOCK | PIDFD_THREAD)

static int pidfd_reaped(const process_t *p)
{
	return p->lifecycle == PROCESS_LIFECYCLE_DEAD;
}

/*
 * Linux pidfd_poll(): readable once a thread pidfd's thread exited, or a
 * process pidfd's whole thread group; hung up once it is reaped.
 */
static unsigned int pidfd_poll(struct file *f, poll_table *pt)
{
	process_t *p = f->private_data;
	unsigned int mask = 0;
	uint64_t flags;

	poll_wait(f, &p->wait_pidfd, pt);
	flags = process_registry_lock();
	if (pidfd_reaped(p))
		mask = POLL_READABLE | POLLHUP;
	else if ((f->flags & O_EXCL) ? process_is_zombie(p)
				     : process_lifecycle_exit_reportable(p))
		mask = POLL_READABLE;
	process_registry_unlock(flags);
	return mask;
}

/* snprintf() at @len of @buf, which holds @count bytes. */
static int pidfd_append(char *buf, size_t count, int len, const char *fmt,
			pid_t nr)
{
	size_t at = (size_t)len < count ? (size_t)len : count;

	return len + snprintf(buf + at, count - at, fmt, (int)nr);
}

/*
 * Linux pidfd_show_fdinfo(): the task's number in the reader's pid
 * namespace, 0 when that does not see it, -1 once it is reaped; then its
 * numbers in that namespace and each one below it down to its own.
 */
static int pidfd_show_fdinfo(struct file *f, char *buf, size_t count)
{
	const process_t *p = f->private_data;
	const struct pid_namespace *ns =
		task_active_pid_ns(process_get_current());
	unsigned int level;
	uint64_t flags;
	pid_t nr = -1;
	int len;

	flags = process_registry_lock();
	if (!pidfd_reaped(p))
		nr = task_pid_nr_ns(p, ns);
	len = pidfd_append(buf, count, 0, "Pid:\t%d\n", nr);
	len = pidfd_append(buf, count, len, "NSpid:\t%d", nr);
	if (nr > 0)
	{
		for (level = ns->level + 1;
		     level <= task_active_pid_ns(p)->level; level++)
			len = pidfd_append(buf, count, len, "\t%d",
					   p->pid_nrs[level - 1]);
	}
	process_registry_unlock(flags);
	return pidfd_append(buf, count, len, "\n", 0);
}

static void pidfd_release(struct file *f)
{
	put_task_struct(f->private_data);
}

static const struct file_operations pidfd_fops = {
	.type = FILE_PIDFD,
	.name = "[pidfd]",
	.poll = pidfd_poll,
	.show_fdinfo = pidfd_show_fdinfo,
	.release = pidfd_release,
};

int pidfd_prepare(unsigned int flags, struct file **out)
{
	int fd = get_unused_fd_flags(0, O_CLOEXEC);

	if (fd < 0)
		return fd;
	*out = file_alloc(&pidfd_fops, NULL,
			  O_RDWR | ((flags & PIDFD_NONBLOCK) ? O_NONBLOCK : 0) |
				  ((flags & PIDFD_THREAD) ? O_EXCL : 0),
			  NULL);
	if (IS_ERR(*out))
	{
		put_unused_fd(fd);
		return (int)PTR_ERR(*out);
	}
	return fd;
}

void pidfd_bind(struct file *f, process_t *p)
{
	get_task_struct(p);
	f->private_data = p;
}

process_t *pidfd_task(struct file *f, int *thread)
{
	if (!f || f->op != &pidfd_fops)
		return NULL;
	if (thread)
		*thread = (f->flags & O_EXCL) != 0;
	return f->private_data;
}

/*
 * pidfd_open(2): a pidfd on the process @pid names in the caller's pid
 * namespace or, with PIDFD_THREAD, on that thread. A zombie has one; a
 * thread that leads no group has none without PIDFD_THREAD.
 */
int64_t sys_pidfd_open(pid_t pid, unsigned int flags)
{
	process_t *p __free(put_task) = NULL;
	struct file *f;
	int fd;

	if ((flags & ~PIDFD_OPEN_FLAGS) || pid <= 0)
		return -EINVAL;
	p = find_get_task_by_vpid(pid);
	if (!p)
		return -ESRCH;
	if (!(flags & PIDFD_THREAD) && p->task.pid != p->tgid)
		return -EINVAL;
	fd = pidfd_prepare(flags, &f);
	if (fd < 0)
		return fd;
	pidfd_bind(f, p);
	fd_install(fd, f);
	return fd;
}

/*
 * pidfd_getfd(2): a copy, close-on-exec, of the descriptor @fd of the
 * process @pidfd names, which the caller must be allowed to trace.
 */
int64_t sys_pidfd_getfd(int pidfd, int fd, unsigned int flags)
{
	process_t *self = process_get_current();
	struct file *pf __free(fput) = NULL;
	struct file *f;
	process_t *p;
	int ret;

	if (!self)
		return -ESRCH;
	if (flags)
		return -EINVAL;
	pf = fget(pidfd);
	p = pidfd_task(pf, NULL);
	if (!p)
		return -EBADF;
	if (pidfd_reaped(p))
		return -ESRCH;
	if (!ptrace_may_access(p, PTRACE_MODE_REALCREDS))
		return -EPERM;
	f = fget_task(p, fd);
	if (!f)
		return -EBADF;
	ret = fd_install_file(f, O_CLOEXEC);
	if (ret < 0)
		fput(f);
	return ret;
}

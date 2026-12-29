/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: pipe_file.c
 * Description: pipe(2), and the ends of a pipe as open files.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "io_syscalls.h"
#include "pipe_file.h"
#include <ir0/console.h>
#include <ir0/copy_user.h>
#include <ir0/err.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/inode.h>
#include <ir0/paging.h>
#include <ir0/open_flags.h>
#include <ir0/pipe.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/uio.h>
#include <ir0/wait.h>
#include <config.h>
#include <string.h>

/* Readers find bytes, or no writer left to send any. */
static int pipe_read_ready(const pipe_t *pipe, size_t need)
{
	(void)need;
	return pipe->count > 0 || pipe->writers <= 0;
}

/*
 * Room for @need bytes, or no reader left. An atomic write asks for all its
 * bytes: waking it for any free byte would make it spin.
 */
static int pipe_write_ready(const pipe_t *pipe, size_t need)
{
	if (need > pipe->size)
		need = pipe->size;
	return pipe->readers <= 0 || pipe_room(pipe) >= need;
}

/*
 * Sleep on @wq, a queue of @pipe, until @ready. The caller's reference to the
 * open file keeps the pipe. Returns 0, or -ERESTARTSYS for a signal.
 */
static int pipe_wait(pipe_t *pipe, wait_queue_head_t *wq,
		     int (*ready)(const pipe_t *pipe, size_t need), size_t need)
{
	process_t *self = process_get_current();
	struct wait_queue_entry entry;
	int ret = 0;

	init_waitqueue_entry(&entry, self);
	add_wait_queue(wq, &entry);
	for (;;)
	{
		/* BLOCKED before the test: a wake in between is not lost. */
		set_current_state(PROCESS_BLOCKED);
		if (ready(pipe, need))
			break;
		if (signal_pending(self))
		{
			ret = -ERESTARTSYS;
			break;
		}
		schedule();
	}
	__set_current_state(PROCESS_RUNNING);
	remove_wait_queue(wq, &entry);
	process_restore_user_task_segments(self);
	return ret;
}

static int pipe_writer_came(const pipe_t *pipe, size_t seen)
{
	return pipe->w_counter != seen;
}

static int pipe_reader_came(const pipe_t *pipe, size_t seen)
{
	return pipe->r_counter != seen;
}

int pipe_wait_for_partner(pipe_t *pipe, int end, unsigned int seen)
{
	if (end == 0)
		return pipe_wait(pipe, &pipe->rd_wait, pipe_writer_came, seen);
	return pipe_wait(pipe, &pipe->wr_wait, pipe_reader_came, seen);
}

void pipe_wake_all(pipe_t *pipe)
{
	wake_up(&pipe->rd_wait);
	wake_up(&pipe->wr_wait);
}

/*
 * Linux pipe_read(): take what is queued, up to the room in @to, and block only
 * while nothing was read. A packet pipe returns one packet.
 */
static int64_t pipe_file_read(struct file *f, struct iov_iter *to)
{
	pipe_t *pipe = f->private_data;
	size_t count = iov_iter_count(to);
	char kbuf[PAGE_SIZE_4KB];
	size_t total = 0;
	int ret;

	if (count == 0)
		return 0;
	for (;;)
	{
		size_t n = count - total;

		if (n > sizeof(kbuf))
			n = sizeof(kbuf);
		ret = pipe_read(pipe, kbuf, n);
		if (ret > 0)
		{
			pipe_wake_all(pipe);
			if (copy_to_iter(kbuf, (size_t)ret, to) != (size_t)ret)
			{
				/*
				 * The bytes left the ring before the copy:
				 * put them back, as Linux advances the ring
				 * only after it.
				 */
				pipe_unread(pipe, kbuf, (size_t)ret);
				return total > 0 ? (int64_t)total : -EFAULT;
			}
			total += (size_t)ret;
			if (total < count && (size_t)ret == n && !pipe->packet)
				continue;
			return (int64_t)total;
		}
		if (total > 0)
			return (int64_t)total;
		if (ret != -EAGAIN)
			return ret;
		if (file_nonblock(f))
			return -EAGAIN;
		/*
		 * Only pipe_read() decides end of file, under the pipe lock:
		 * a writer may have queued bytes and exited since it looked.
		 */
		pipe_ktm_note_read_sleep(pipe);
		ret = pipe_wait(pipe, &pipe->rd_wait, pipe_read_ready, 0);
		if (ret != 0)
			return ret;
		pipe_ktm_note_read_wake(pipe);
	}
}

/* Linux pipe_write() with no reader left: SIGPIPE and EPIPE. */
static int64_t pipe_write_broken(size_t total)
{
	send_signal(process_get_current()->task.pid, SIGPIPE);
	return total > 0 ? (int64_t)total : -EPIPE;
}

/*
 * Linux pipe(7): a blocking write completes the whole count, atomically up
 * to PIPE_BUF bytes; a non-blocking one may stop after any progress.
 */
static int64_t pipe_file_write(struct file *f, struct iov_iter *from)
{
	pipe_t *pipe = f->private_data;
	size_t count = iov_iter_count(from);
	char kbuf[PAGE_SIZE_4KB];
	size_t total = 0;
	int ret;

	while (total < count)
	{
		size_t chunk = count - total;
		size_t off = 0;

		if (chunk > sizeof(kbuf))
			chunk = sizeof(kbuf);
		if (copy_from_iter(kbuf, chunk, from) != chunk)
			return total > 0 ? (int64_t)total : -EFAULT;
		while (off < chunk)
		{
			ret = pipe_write(pipe, kbuf + off, chunk - off, count);
			if (ret > 0)
			{
				off += (size_t)ret;
				total += (size_t)ret;
				pipe_wake_all(pipe);
				continue;
			}
			if (ret == -EPIPE)
				return pipe_write_broken(total);
			if (ret == -EAGAIN && !file_nonblock(f))
			{
				/* An atomic write waits for room for all. */
				ret = pipe_wait(pipe, &pipe->wr_wait,
						pipe_write_ready,
						count <= PIPE_BUF ? chunk - off
								  : 1);
				if (ret == 0)
				{
					pipe_ktm_note_write_wake(pipe);
					continue;
				}
			}
			return total > 0 ? (int64_t)total : ret;
		}
	}
	return (int64_t)total;
}

/*
 * Linux pipe_poll(): the read side is readable with bytes queued and hung
 * up once every writer is gone (a FIFO that never had a writer is not);
 * the write side is writable with room, and an error once no reader is
 * left. An O_RDWR FIFO end is both sides.
 */
static unsigned int pipe_file_poll(struct file *f, poll_table *pt)
{
	pipe_t *pipe = f->private_data;
	unsigned int mask = 0;

	/* Linux pipe_poll(): both queues, whichever end this is. */
	poll_wait(f, &pipe->rd_wait, pt);
	poll_wait(f, &pipe->wr_wait, pt);
	if (file_readable(f))
	{
		if (pipe->count > 0)
			mask |= POLL_READABLE;
		if (pipe->writers <= 0 && pipe->w_counter > 0)
			mask |= POLLHUP;
	}
	if (file_writable(f))
	{
		if (pipe_room(pipe) > 0)
			mask |= POLL_WRITABLE;
		if (pipe->readers <= 0)
			mask |= POLLERR;
	}
	return mask;
}

/* Linux pipe_ioctl(): FIONREAD is the bytes queued, on either end. */
static int64_t pipe_file_ioctl(struct file *f, uint32_t request, void *arg)
{
	const pipe_t *pipe = f->private_data;
	int queued = (int)pipe->count;

	if (request != IR0_CONSOLE_FIONREAD)
		return -ENOTTY;
	return copy_to_user(arg, &queued, sizeof(queued)) != 0 ? -EFAULT : 0;
}

static void pipe_put_ends(pipe_t *pipe, int flags)
{
	int accmode = flags & O_ACCMODE;

	/* The last close frees the pipe: an O_RDWR end drops one at a time. */
	if (accmode != O_RDONLY)
		pipe_close_end(pipe, 1);
	if (accmode != O_WRONLY)
		pipe_close_end(pipe, 0);
}

static void pipe_file_release(struct file *f)
{
	pipe_put_ends(f->private_data, f->flags);
}

/* A FIFO answers for its inode; a pipe(2) is an inode of Linux pipefs. */
static int pipe_file_getattr(struct file *f, stat_t *st)
{
	pipe_t *pipe = f->private_data;
	int rc = pipe->inode ? inode_stat(pipe->inode, st) : -ENOENT;
	mode_t perm = rc == 0 ? st->st_mode & 07777 : 0600;

	if (rc == 0 && S_ISFIFO(st->st_mode))
		return 0;
	memset(st, 0, sizeof(*st));
	st->st_mode = S_IFIFO | perm;
	st->st_nlink = 1;
	st->st_ino = (ino_t)pipe->pipe_id;
	st->st_blksize = PAGE_SIZE_4KB;
	return 0;
}

/* A FIFO is named by its path. */
static int pipe_file_dname(struct file *f, char *buf, size_t count)
{
	pipe_t *pipe = f->private_data;

	if (pipe->inode)
		return -ENOENT;
	return snprintf(buf, count, "pipe:[%llu]",
			(unsigned long long)pipe->pipe_id);
}

static const struct file_operations pipe_fops = {
	.type = FILE_PIPE,
	.name = "pipe",
	.read_iter = pipe_file_read,
	.write_iter = pipe_file_write,
	.poll = pipe_file_poll,
	.ioctl = pipe_file_ioctl,
	.release = pipe_file_release,
	.getattr = pipe_file_getattr,
	.dname = pipe_file_dname,
};

struct file *pipe_file_alloc(pipe_t *pipe, int flags, const char *path)
{
	int accmode = flags & O_ACCMODE;
	struct file *f;

	if (accmode != O_WRONLY)
		pipe_acquire_end(pipe, 0);
	if (accmode != O_RDONLY)
		pipe_acquire_end(pipe, 1);
	f = file_alloc(&pipe_fops, pipe, flags, path);
	if (IS_ERR(f))
		pipe_put_ends(pipe, flags);
	return f;
}

/* Both ends of a new pipe, or -errno (Linux create_pipe_files()). */
static int create_pipe_files(struct file **res, int flags)
{
	pipe_t *pipe = pipe_create();

	/* No pipe is ENFILE (pipe-user-pages-hard). */
	if (!pipe)
		return -ENFILE;
	if ((flags & IR0_O_DIRECT) && pipe_set_packet(pipe) != 0)
	{
		pipe_abort_unopened(pipe);
		return -ENOMEM;
	}
	/* Both allocations may fail: hold the pipe over the first. */
	pipe_wait_enter(pipe);
	res[0] = pipe_file_alloc(pipe, flags | O_RDONLY, NULL);
	res[1] = IS_ERR(res[0]) ? res[0]
				: pipe_file_alloc(pipe, flags | O_WRONLY, NULL);
	if (!IS_ERR(res[0]) && IS_ERR(res[1]))
		fput(res[0]);
	pipe_wait_leave(pipe);
	return IS_ERR(res[1]) ? (int)PTR_ERR(res[1]) : 0;
}

int64_t sys_pipe2(int pipefd[2], int flags)
{
	struct file *files[2];
	int fds[2];
	int fl = 0;
	int ret;

	/*
	 * Linux do_pipe2(): flags first; @pipefd is checked by the copy-out
	 * below, before either descriptor names its end.
	 */
	if (flags & ~(O_NONBLOCK | O_CLOEXEC | (int)LINUX_O_DIRECT))
		return -EINVAL;
	if (flags & (int)LINUX_O_DIRECT)
		fl |= IR0_O_DIRECT;
	fl |= flags & O_NONBLOCK;

	ret = create_pipe_files(files, fl);
	if (ret != 0)
		return ret;
	fds[0] = get_unused_fd_flags(0, flags);
	fds[1] = fds[0] < 0 ? fds[0] : get_unused_fd_flags(0, flags);
	if (fds[1] >= 0)
	{
		if (copy_to_user(pipefd, fds, sizeof(fds)) == 0)
		{
			fd_install(fds[0], files[0]);
			fd_install(fds[1], files[1]);
			return 0;
		}
		put_unused_fd(fds[1]);
		fds[1] = -EFAULT;
	}
	if (fds[0] >= 0)
		put_unused_fd(fds[0]);
	fput(files[0]);
	fput(files[1]);
	return fds[1];
}

int64_t sys_pipe(int pipefd[2])
{
	return sys_pipe2(pipefd, 0);
}

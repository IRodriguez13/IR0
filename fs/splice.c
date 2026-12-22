/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: splice.c
 * Description: splice(2), tee(2) and vmsplice(2) (Linux fs/splice.c),
 *              through a kernel buffer: the bytes are copied, not the
 *              pipe's pages moved.
 */

#include "fs_syscalls.h"
#include "vfs.h"
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/inode.h>
#include <ir0/kmem.h>
#include <ir0/paging.h>
#include <ir0/pipe.h>
#include <ir0/poll.h>
#include <ir0/uio.h>
#include <ir0/copy_user.h>

#define SPLICE_F_MOVE 0x1
#define SPLICE_F_NONBLOCK 0x2
#define SPLICE_F_MORE 0x4
#define SPLICE_F_GIFT 0x8
#define SPLICE_F_ALL (SPLICE_F_MOVE | SPLICE_F_NONBLOCK | SPLICE_F_MORE | \
		      SPLICE_F_GIFT)
/* What one call moves at most. */
#define SPLICE_CHUNK (16 * PAGE_SIZE_4KB)

static pipe_t *file_pipe(struct file *f)
{
	return f && file_is(f, FILE_PIPE) ? f->private_data : NULL;
}

static int pipe_has_data(void *arg, int *busy)
{
	(void)busy;
	return (file_poll(arg) & (POLLIN | POLLHUP)) != 0;
}

/*
 * Linux wait_for_space()/ipipe_prep(): wait until the read end @f has bytes
 * or no writer; EAGAIN instead when either side asked not to block.
 */
static int pipe_wait_data(struct file *f, unsigned int flags)
{
	int ret;

	if (pipe_has_data(f, NULL))
		return 0;
	if ((flags & SPLICE_F_NONBLOCK) || file_nonblock(f))
		return -EAGAIN;
	ret = poll_wait_until(pipe_has_data, f, (uint64_t)-1);
	return ret < 0 ? ret : 0;
}

/* Write all of @buf to @out: at *@pos of a regular file, or its writer. */
static int64_t splice_write(struct file *out, off_t *pos, char *buf,
			    size_t len)
{
	struct vfs_file *vf = file_vfs(out);
	struct iov_iter it;
	struct iovec iov;
	int64_t ret;

	if (pos && vf)
	{
		inode_lock(vf->inode);
		ret = vfs_pwrite(vf, buf, len, *pos);
		inode_unlock(vf->inode);
		if (ret > 0)
			*pos += ret;
		return ret;
	}
	iov_iter_kvec(&it, &iov, buf, len);
	return out->op->write_iter(out, &it);
}

/* Read up to @len from @in: at *@pos of a regular file, or its reader. */
static int64_t splice_read(struct file *in, off_t *pos, char *buf, size_t len)
{
	struct vfs_file *vf = file_vfs(in);
	struct iov_iter it;
	struct iovec iov;
	int64_t ret;

	if (pos && vf)
	{
		ret = vfs_pread(vf, buf, len, *pos);
		if (ret > 0)
			*pos += ret;
		return ret;
	}
	iov_iter_kvec(&it, &iov, buf, len);
	return in->op->read_iter(in, &it);
}

/* Bytes out of the pipe @in into @out; what @out did not take goes back. */
static int64_t splice_from_pipe(struct file *in, struct file *out,
				off_t *opos, char *buf, size_t len,
				unsigned int flags)
{
	int64_t got;
	int64_t put;
	int ret = pipe_wait_data(in, flags);

	if (ret != 0)
		return ret;
	got = splice_read(in, NULL, buf, len);
	if (got <= 0)
		return got;
	put = splice_write(out, opos, buf, (size_t)got);
	if (put < got)
	{
		size_t off = put > 0 ? (size_t)put : 0;

		pipe_unread(file_pipe(in), buf + off, (size_t)got - off);
		pipe_wake_all(file_pipe(in));
	}
	return put;
}

/* Bytes from @in into the pipe @out, no more than it holds when asked. */
static int64_t splice_to_pipe(struct file *in, off_t *ipos, struct file *out,
			      char *buf, size_t len, unsigned int flags)
{
	size_t room = pipe_room(file_pipe(out));
	int64_t got;

	if ((flags & SPLICE_F_NONBLOCK) || file_nonblock(out))
	{
		if (room == 0)
			return -EAGAIN;
		if (len > room)
			len = room;
	}
	else if (room > 0 && len > room)
		len = room;
	got = splice_read(in, ipos, buf, len);
	if (got <= 0)
		return got;
	return splice_write(out, NULL, buf, (size_t)got);
}

/* *@uoff, or the position of @f (@ufile 0), for an end that is no pipe. */
static int splice_pos(struct file *f, const off_t *uoff, off_t *pos,
		      int *own)
{
	struct vfs_file *vf = file_vfs(f);

	*own = 0;
	if (uoff)
	{
		if (!vf)
			return -ESPIPE;
		if (copy_from_user(pos, uoff, sizeof(*pos)) != 0)
			return -EFAULT;
		return *pos < 0 ? -EINVAL : 0;
	}
	if (!vf)
		return 0;
	mutex_lock(&f->f_pos_lock);
	*pos = vf->pos;
	mutex_unlock(&f->f_pos_lock);
	*own = 1;
	return 0;
}

static int splice_pos_done(struct file *f, off_t *uoff, off_t pos, int own)
{
	if (uoff)
		return copy_to_user(uoff, &pos, sizeof(pos)) != 0 ? -EFAULT : 0;
	if (own)
	{
		mutex_lock(&f->f_pos_lock);
		file_vfs(f)->pos = pos;
		mutex_unlock(&f->f_pos_lock);
	}
	return 0;
}

static int64_t do_splice(struct file *in, off_t *off_in, struct file *out,
			 off_t *off_out, size_t len, unsigned int flags)
{
	pipe_t *ipipe = file_pipe(in);
	pipe_t *opipe = file_pipe(out);
	off_t pos = 0;
	int own = 0;
	char *buf;
	int64_t ret;
	int rc;

	if ((ipipe && off_in) || (opipe && off_out))
		return -ESPIPE;
	if (!ipipe && !opipe)
		return -EINVAL;
	if (ipipe && ipipe == opipe)
		return -EINVAL;
	if ((!opipe && !out->op->write_iter && !file_vfs(out)) ||
	    (!ipipe && !in->op->read_iter && !file_vfs(in)) ||
	    (out->flags & O_APPEND))
		return -EINVAL;
	if (len == 0)
		return 0;
	if (len > SPLICE_CHUNK)
		len = SPLICE_CHUNK;
	rc = ipipe ? splice_pos(out, off_out, &pos, &own)
		   : splice_pos(in, off_in, &pos, &own);
	if (rc != 0)
		return rc;
	buf = kmalloc(len);
	if (!buf)
		return -ENOMEM;
	if (ipipe)
		ret = splice_from_pipe(in, out, (off_out || own) ? &pos : NULL,
				       buf, len, flags);
	else
		ret = splice_to_pipe(in, (off_in || own) ? &pos : NULL, out,
				     buf, len, flags);
	kfree(buf);
	if (ret > 0)
	{
		rc = ipipe ? splice_pos_done(out, off_out, pos, own)
			   : splice_pos_done(in, off_in, pos, own);
		if (rc != 0)
			return rc;
	}
	return ret;
}

int64_t sys_splice(int fd_in, off_t *off_in, int fd_out, off_t *off_out,
		   size_t len, unsigned int flags)
{
	struct file *in __free(fput) = fget(fd_in);
	struct file *out __free(fput) = fget(fd_out);

	if (flags & ~SPLICE_F_ALL)
		return -EINVAL;
	if (!in || !out || !file_readable(in) || !file_writable(out))
		return -EBADF;
	return do_splice(in, off_in, out, off_out, len, flags);
}

/*
 * tee(2): copy what the pipe @fd_in holds into the pipe @fd_out and leave
 * it there. The bytes are read and put back at once.
 */
int64_t sys_tee(int fd_in, int fd_out, size_t len, unsigned int flags)
{
	struct file *in __free(fput) = fget(fd_in);
	struct file *out __free(fput) = fget(fd_out);
	pipe_t *ipipe;
	pipe_t *opipe;
	size_t room;
	int64_t got;
	int64_t ret;
	char *buf;

	if (flags & ~SPLICE_F_ALL)
		return -EINVAL;
	if (!in || !out || !file_readable(in) || !file_writable(out))
		return -EBADF;
	ipipe = file_pipe(in);
	opipe = file_pipe(out);
	if (!ipipe || !opipe || ipipe == opipe)
		return -EINVAL;
	if (len == 0)
		return 0;
	ret = pipe_wait_data(in, flags);
	if (ret != 0)
		return ret;
	room = pipe_room(opipe);
	if (room == 0)
		return -EAGAIN;
	if (len > room)
		len = room;
	if (len > SPLICE_CHUNK)
		len = SPLICE_CHUNK;
	buf = kmalloc(len);
	if (!buf)
		return -ENOMEM;
	got = pipe_read(ipipe, buf, len);
	if (got > 0)
	{
		pipe_unread(ipipe, buf, (size_t)got);
		ret = splice_write(out, NULL, buf, (size_t)got);
	}
	else
		ret = got == -EAGAIN ? 0 : got;
	kfree(buf);
	return ret;
}

/*
 * vmsplice(2): the user buffers @uvec into the write end of a pipe, or
 * out of its read end, as writev(2) and readv(2) of it.
 */
int64_t sys_vmsplice(int fd, const struct iovec *uvec, unsigned long nr_segs,
		     unsigned int flags)
{
	struct file *f __free(fput) = fget(fd);

	if (flags & ~SPLICE_F_ALL)
		return -EINVAL;
	if (!file_pipe(f))
		return -EBADF;
	if (file_writable(f))
		return sys_writev(fd, uvec, (int)nr_segs);
	if (file_readable(f))
		return sys_readv(fd, uvec, (int)nr_segs);
	return -EBADF;
}

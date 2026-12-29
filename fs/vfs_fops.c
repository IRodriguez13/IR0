/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: vfs_fops.c
 * Description: Files of a file system as open files: read, write and close.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/paging.h>
#include <ir0/file_lock.h>
#include <ir0/filemap.h>
#include <ir0/inode.h>
#include <ir0/uio.h>
#include <ir0/vfs.h>
#include <ir0/vfs_file.h>
#include <config.h>

static int64_t vfs_read_user(struct file *f, struct iov_iter *to)
{
	struct vfs_file *vf = f->private_data;
	size_t count = iov_iter_count(to);
	char kbuf[PAGE_SIZE_4KB];
	size_t total = 0;
	off_t pos;
	int ret;

	if (f->flags & O_DIRECTORY)
		return -EISDIR;
	ret = vfs_read_iter(vf, to, vf->pos, &total);
	vf->pos += (off_t)total;
	if (ret != -EAGAIN)
		return total > 0 ? (int64_t)total : ret;
	while (total < count)
	{
		size_t chunk = count - total;

		if (chunk > sizeof(kbuf))
			chunk = sizeof(kbuf);
		/* What did not reach @to was not read: the position goes back. */
		pos = vf->pos;
		ret = vfs_read(vf, kbuf, chunk);
		if (ret < 0)
			return total > 0 ? (int64_t)total : ret;
		if (ret == 0)
			break;
		if (copy_to_iter(kbuf, (size_t)ret, to) != (size_t)ret)
		{
			vf->pos = pos;
			return total > 0 ? (int64_t)total : -EFAULT;
		}
		total += (size_t)ret;
		if ((size_t)ret < chunk)
			break;
	}
	return (int64_t)total;
}

static int64_t vfs_write_user(struct file *f, struct iov_iter *from)
{
	struct vfs_file *vf = f->private_data;
	size_t count = iov_iter_count(from);
	char kbuf[PAGE_SIZE_4KB];
	size_t total = 0;
	int ret;

	while (total < count)
	{
		size_t chunk = count - total;

		if (chunk > sizeof(kbuf))
			chunk = sizeof(kbuf);
		if (copy_from_iter(kbuf, chunk, from) != chunk)
			return total > 0 ? (int64_t)total : -EFAULT;
		ret = vfs_write(vf, kbuf, chunk);
		if (ret < 0)
			return total > 0 ? (int64_t)total : ret;
		if (ret == 0)
			break;
		total += (size_t)ret;
		if ((size_t)ret < chunk)
			break;
	}
	return (int64_t)total;
}

static int64_t vfs_fops_read(struct file *f, struct iov_iter *to)
{
	int64_t ret;

	mutex_lock(&f->f_pos_lock);
	ret = vfs_read_user(f, to);
	mutex_unlock(&f->f_pos_lock);
	return ret;
}

static int64_t vfs_fops_write(struct file *f, struct iov_iter *from)
{
	struct vfs_file *vf = f->private_data;
	int64_t ret;

	mutex_lock(&f->f_pos_lock);
	inode_lock(vf->inode);
	ret = vfs_write_user(f, from);
	inode_unlock(vf->inode);
	mutex_unlock(&f->f_pos_lock);
	return ret;
}

static int64_t vfs_fops_llseek(struct file *f, off_t offset, int whence)
{
	int64_t ret;

	mutex_lock(&f->f_pos_lock);
	ret = vfs_lseek(f->private_data, offset, whence);
	mutex_unlock(&f->f_pos_lock);
	return ret;
}

/* POSIX: any close of a file drops the process's record locks on it. */
static void vfs_fops_flush(struct file *f, struct files_struct *files)
{
	locks_remove_posix(f->private_data, files);
}

static void vfs_fops_release(struct file *f)
{
	vfs_close(f->private_data);
}

static int vfs_fops_fsync(struct file *f)
{
	return vfs_fsync(f->private_data);
}

static unsigned int vfs_fops_poll(struct file *f, poll_table *pt)
{
	struct vfs_file *vf = f->private_data;

	if (vf && vf->inode && !vf->f_dentry && vf->inode->i_sb->io_op->poll)
		return vf->inode->i_sb->io_op->poll(vf->inode, f, vf, pt);
	return POLL_READABLE | POLL_WRITABLE;
}

static const struct file_operations vfs_fops = {
	.type = FILE_VFS,
	.name = "file",
	.read_iter = vfs_fops_read,
	.write_iter = vfs_fops_write,
	.llseek = vfs_fops_llseek,
	.mmap = generic_file_mmap,
	.poll = vfs_fops_poll,
	.fsync = vfs_fops_fsync,
	.flush = vfs_fops_flush,
	.release = vfs_fops_release,
};

struct file *alloc_empty_file(int flags)
{
	return file_alloc(&vfs_fops, NULL, flags, NULL);
}

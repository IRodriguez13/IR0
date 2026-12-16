/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: devfs_file.c
 * Description: Device nodes as open files.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "devfs_file.h"
#include "io_syscalls.h"
#include <ir0/copy_user.h>
#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/paging.h>
#include <ir0/kmem.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/pty_devfs.h>
#include <ir0/signals.h>
#include <ir0/vfs.h>
#include <config.h>
#include <d1_12_read_diag.h>

static uint32_t file_device_id(const struct file *f)
{
	return f->dev_node->entry.device_id;
}

/*
 * One attempt to read device @f into @kbuf. -EAGAIN when it has nothing yet;
 * 0 is end of file.
 */
static int64_t devfs_file_try_read(struct file *f, void *kbuf, size_t n)
{
	devfs_node_t *node = f->dev_node;
	int64_t ret;

	if (devfs_is_ptmx_device(file_device_id(f)))
		return devfs_pty_master_read(f->private_data, kbuf, n);
	if (f->private_data && devfs_node_wants_text_snap(file_device_id(f)))
		return devfs_text_snap_read(f->private_data, kbuf, n,
					    (off_t)f->offset);
	if (node->fops)
		return node->fops->read
			? node->fops->read(f->private_data, kbuf, n,
					   file_nonblock(f))
			: -EINVAL;
	if (!node->ops || !node->ops->read)
		return -EINVAL;
	devfs_set_read_nonblock(file_nonblock(f));
	ret = node->ops->read(&node->entry, kbuf, n, (off_t)f->offset);
	devfs_set_read_nonblock(0);
	if (ret == 0 && node->ops->can_read &&
	    !node->ops->can_read(&node->entry, process_get_current()->task.pid))
		return -EAGAIN;
	return ret;
}

static int64_t devfs_file_read(struct file *f, void *buf, size_t count)
{
	char kbuf[PAGE_SIZE_4KB];
	size_t n = count < sizeof(kbuf) ? count : sizeof(kbuf);
	int64_t ret;

	if (n == 0)
		return 0;
	for (;;)
	{
		ret = devfs_file_try_read(f, kbuf, n);
		if (ret != -EAGAIN || file_nonblock(f))
			break;
		if (signal_pending(process_get_current()))
			return -ERESTARTSYS;
		ret = file_wait_event(f, POLLIN, 0);
		if (ret < 0)
			return ret;
	}
	if (ret <= 0)
		return ret;
	d1_12_read_diag_kcopy(ret, count, kbuf, (size_t)ret);
	if (copy_to_user(buf, kbuf, (size_t)ret) != 0)
		return -EFAULT;
	f->offset += (uint64_t)ret;
	return ret;
}

static int64_t devfs_file_write(struct file *f, const void *buf, size_t count)
{
	devfs_node_t *node = f->dev_node;
	char kbuf[PAGE_SIZE_4KB];
	size_t n = count < sizeof(kbuf) ? count : sizeof(kbuf);

	if (n == 0)
		return 0;
	if (node->fops ? !node->fops->write : !node->ops || !node->ops->write)
		return -EINVAL;
	if (copy_from_user(kbuf, buf, n) != 0)
		return -EFAULT;
	if (node->fops)
		return node->fops->write(f->private_data, kbuf, n);
	if (devfs_is_ptmx_device(file_device_id(f)))
		return devfs_pty_master_write(f->private_data, kbuf, n);
	return node->ops->write(&node->entry, kbuf, n, 0);
}

static unsigned int devfs_file_poll(struct file *f)
{
	devfs_node_t *node = f->dev_node;
	unsigned int mask = 0;

	if (devfs_is_ptmx_device(file_device_id(f)))
		return devfs_pty_master_poll(f->private_data);
	if (node->fops && node->fops->poll)
	{
		if (node->fops->poll(f->private_data))
			mask |= POLL_READABLE;
	}
	else
	{
		/* A node without a poll of its own has no wake: poll it per tick. */
		mask |= POLL_BUSY_LOOP;
		if (!node->ops || !node->ops->can_read ||
		    node->ops->can_read(&node->entry,
					process_get_current()->task.pid))
			mask |= POLL_READABLE;
	}
	if (file_writable(f))
		mask |= POLL_WRITABLE;
	return mask;
}

/* Handlers copy @arg with its own size (copy_*_user()). */
static int64_t devfs_file_ioctl(struct file *f, uint32_t request, void *arg)
{
	devfs_node_t *node = f->dev_node;

	if (devfs_is_ptmx_device(file_device_id(f)))
		return devfs_pty_master_ioctl(f->private_data, request, arg);
	if (node->fops)
		return node->fops->ioctl
			? node->fops->ioctl(f->private_data, request, arg)
			: -ENOTTY;
	return node->ops && node->ops->ioctl
		? node->ops->ioctl(&node->entry, request, arg) : -ENOTTY;
}

/* Terminals and event streams have no position. */
static int64_t devfs_file_llseek(struct file *f, off_t offset, int whence)
{
	const devfs_text_snap_t *snap = f->private_data;
	uint32_t id = file_device_id(f);
	stat_t st;

	if (f->dev_node->fops || devfs_is_ptmx_device(id) ||
	    devfs_is_pts_device(id))
		return -ESPIPE;
	if (devfs_node_wants_text_snap(id))
		return file_seek(f, snap ? (off_t)snap->len : 0, offset, whence);
	if (vfs_stat(f->path, &st) != 0)
		st.st_size = 0;
	return file_seek(f, st.st_size, offset, whence);
}

static void devfs_file_release(struct file *f)
{
	devfs_node_t *node = f->dev_node;

	if (devfs_is_ptmx_device(file_device_id(f)))
		devfs_pty_master_release(f->private_data);
	else if (devfs_node_wants_text_snap(file_device_id(f)))
		devfs_text_snap_release(f->private_data);
	else if (node->fops && node->fops->release)
		node->fops->release(f->private_data);
	devfs_close_node(node);
}

static const struct file_operations devfs_fops = {
	.type = FILE_DEVFS,
	.name = "dev",
	.read = devfs_file_read,
	.write = devfs_file_write,
	.poll = devfs_file_poll,
	.ioctl = devfs_file_ioctl,
	.llseek = devfs_file_llseek,
	.release = devfs_file_release,
};

int devfs_file_open(const char *path, devfs_node_t *node, int flags,
		    struct file **out)
{
	struct file *f = file_alloc(node->file_ops ? node->file_ops : &devfs_fops,
				    NULL, flags, path);
	int ret;

	if (!f)
		return -ENOMEM;
	f->dev_node = node;
	if (node->file_ops)
	{
		ret = f->op->open ? f->op->open(f) : 0;
		if (ret < 0)
			goto fail;
		*out = f;
		return 0;
	}
	ret = (int)devfs_open_node(node, flags);
	if (ret < 0)
		goto fail;
	if (devfs_is_ptmx_device(file_device_id(f)))
	{
		int slot = devfs_pty_take_pending_master_slot();

		ret = slot < 0 ? -EIO : 0;
		f->private_data = devfs_pty_vfs_mark(slot);
	}
	else if (devfs_node_wants_text_snap(file_device_id(f)))
		/* Text made at open: a reader gets one whole version of it. */
		f->private_data = devfs_text_snap_capture(file_device_id(f));
	else if (node->fops && node->fops->open)
		ret = node->fops->open(node, flags, &f->private_data);
	if (ret < 0)
	{
		devfs_close_node(node);
		goto fail;
	}
	*out = f;
	return 0;

fail:
	/* The node is not open: nothing to release but the file. */
	kfree(f);
	return ret;
}

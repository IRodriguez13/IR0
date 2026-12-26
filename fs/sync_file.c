/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sync_file.c
 * Description: Linux sync_file (drivers/dma-buf/sync_file.c) for a fence
 *              that is already signaled. virtio-gpu waits for the host
 *              before EXECBUFFER returns, so every out-fence is of this kind.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/sync_file.h>
#include <ir0/copy_user.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/timekeeping.h>
#include <linux/sync_file.h>
#include <string.h>

struct ir0_sync_file
{
	wait_queue_head_t wait;
	uint64_t timestamp_ns;
	char name[32];
};

static const struct file_operations sync_file_fops;

static void sync_file_set_name(struct ir0_sync_file *s, const char *name)
{
	size_t i;

	if (!name)
		name = "sync_file";
	for (i = 0; i < sizeof(s->name) - 1 && name[i]; i++)
		s->name[i] = name[i];
	s->name[i] = '\0';
}

static struct ir0_sync_file *sync_file_alloc(const char *name)
{
	struct ir0_sync_file *s = kmalloc(sizeof(*s));

	if (!s)
		return NULL;
	init_waitqueue_head(&s->wait);
	s->timestamp_ns = ktime_get_ns();
	sync_file_set_name(s, name);
	return s;
}

static unsigned int sync_file_poll(struct file *f, poll_table *pt)
{
	struct ir0_sync_file *s = f->private_data;

	poll_wait(f, &s->wait, pt);
	return POLL_READABLE;
}

static void sync_file_release(struct file *f)
{
	kfree(f->private_data);
}

/*
 * Install @s on reserved descriptor @fd. The descriptor keeps the file's
 * only reference (Linux fd_install). @s is freed on failure.
 */
static int64_t sync_file_install(struct ir0_sync_file *s, int fd)
{
	struct file *f = file_alloc(&sync_file_fops, s, O_RDWR, NULL);

	if (!f)
	{
		put_unused_fd(fd);
		kfree(s);
		return -ENOMEM;
	}
	fd_install(fd, f);
	return fd;
}

static int64_t sync_file_do_merge(struct ir0_sync_file *s, void *arg)
{
	struct sync_merge_data data;
	struct file *other;
	struct ir0_sync_file *merged;
	int fd;
	int64_t nfd;

	if (copy_from_user(&data, arg, sizeof(data)) != 0)
		return -EFAULT;
	if (data.flags || data.pad)
		return -EINVAL;
	data.name[sizeof(data.name) - 1] = '\0';
	other = fget(data.fd2);
	if (!other)
		return -ENOENT;
	if (!file_is(other, FILE_SYNC_FILE))
	{
		fput(other);
		return -ENOENT;
	}
	fput(other);

	fd = get_unused_fd_flags(0, O_CLOEXEC);
	if (fd < 0)
		return fd;
	merged = sync_file_alloc(data.name[0] ? data.name : s->name);
	if (!merged)
	{
		put_unused_fd(fd);
		return -ENOMEM;
	}
	nfd = sync_file_install(merged, fd);
	if (nfd < 0)
		return nfd;
	data.fence = (int)nfd;
	if (copy_to_user(arg, &data, sizeof(data)) != 0)
		return -EFAULT;
	return 0;
}

static int64_t sync_file_do_info(struct ir0_sync_file *s, void *arg)
{
	struct sync_file_info info;
	struct sync_fence_info fence;

	if (copy_from_user(&info, arg, sizeof(info)) != 0)
		return -EFAULT;
	if (info.flags || info.pad)
		return -EINVAL;

	memset(&fence, 0, sizeof(fence));
	strncpy(fence.obj_name, s->name, sizeof(fence.obj_name) - 1);
	strncpy(fence.driver_name, "virtio_gpu", sizeof(fence.driver_name) - 1);
	fence.status = 1;
	fence.timestamp_ns = s->timestamp_ns;

	if (info.num_fences)
	{
		if (copy_to_user((void *)(uintptr_t)info.sync_fence_info, &fence,
				 sizeof(fence)) != 0)
			return -EFAULT;
	}
	memset(info.name, 0, sizeof(info.name));
	strncpy(info.name, s->name, sizeof(info.name) - 1);
	info.status = 1;
	info.num_fences = 1;
	if (copy_to_user(arg, &info, sizeof(info)) != 0)
		return -EFAULT;
	return 0;
}

static int64_t sync_file_do_deadline(void *arg)
{
	struct sync_set_deadline ts;

	if (copy_from_user(&ts, arg, sizeof(ts)) != 0)
		return -EFAULT;
	if (ts.pad)
		return -EINVAL;
	return 0;
}

static int64_t sync_file_ioctl(struct file *f, uint32_t request, void *arg)
{
	struct ir0_sync_file *s = f->private_data;

	switch (request)
	{
	case SYNC_IOC_MERGE:
		return sync_file_do_merge(s, arg);
	case SYNC_IOC_FILE_INFO:
		return sync_file_do_info(s, arg);
	case SYNC_IOC_SET_DEADLINE:
		return sync_file_do_deadline(arg);
	default:
		return -ENOTTY;
	}
}

static const struct file_operations sync_file_fops = {
	.type = FILE_SYNC_FILE,
	.name = "sync_file",
	.poll = sync_file_poll,
	.ioctl = sync_file_ioctl,
	.release = sync_file_release,
};

int sync_file_install_signaled(const char *name)
{
	struct ir0_sync_file *s = sync_file_alloc(name);
	int fd;

	if (!s)
		return -ENOMEM;
	fd = anon_file_getfd(&sync_file_fops, s, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		kfree(s);
	return fd;
}

int sync_file_wait_fd(int fd)
{
	struct file *f = fget(fd);

	if (!f)
		return -EINVAL;
	if (!file_is(f, FILE_SYNC_FILE))
	{
		fput(f);
		return -EINVAL;
	}
	fput(f);
	return 0;
}

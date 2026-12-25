/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: userdev.c
 * Description: /dev/ktm control plane — ioctl / read / poll.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ktm_internal.h>
#include <config.h>
#include <ir0/copy_user.h>
#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/ktm/control.h>
#include <ir0/ktm/uapi.h>
#include <ir0/ktm/userdev.h>
#include <ir0/paging.h>
#include <ir0/poll.h>
#include <ir0/serial_io.h>
#include <string.h>
#include <ir0/ktm/klog.h>

#if defined(CONFIG_KTM_USERDEV) && CONFIG_KTM_USERDEV

static int g_registered;

/* Whole events; -EAGAIN or a wait while there is none. */
static int64_t ktm_dev_read(struct file *f, void *buf, size_t count)
{
	ktm_event_t local[16];
	size_t max = count / sizeof(local[0]);
	int ret;
	int n;

	if (max == 0)
		return -EINVAL;
	if (max > sizeof(local) / sizeof(local[0]))
		max = sizeof(local) / sizeof(local[0]);
	while ((n = ktm_control_take(local, max)) <= 0)
	{
		if (file_nonblock(f))
			return -EAGAIN;
		ret = file_wait_event(f, POLLIN, 0);
		if (ret < 0)
			return ret;
	}
	if (copy_to_user(buf, local, (size_t)n * sizeof(local[0])) != 0)
		return -EFAULT;
	return (int64_t)((size_t)n * sizeof(local[0]));
}

/* An event is emitted from any context and wakes nobody: look each tick. */
static unsigned int ktm_dev_poll(struct file *f, poll_table *pt)
{
	(void)pt;
	(void)f;
	return POLL_BUSY_LOOP | (ktm_event_pending() ? POLL_READABLE : 0);
}

static int64_t ktm_dev_ioctl(struct file *f, uint32_t request, void *arg)
{
	union
	{
		ktm_user_scenario_t scenario;
		ktm_user_event_t event;
		ktm_ioc_snapshot_t snapshot;
		ktm_user_fault_t fault;
	} data;
	uint64_t packed = (uint64_t)(uintptr_t)arg;
	int64_t ret;
	int size;

	(void)f;
	/*
	 * @arg is a packed scalar, not a user pointer: a failing test asks for
	 * the dump from its own error path, where copying a struct in is extra
	 * surface for no gain.
	 */
	if (request == KTM_IOC_DUMP_EVENTS)
	{
		ktm_event_ring_dump((size_t)(uint32_t)packed,
				    (uint32_t)(packed >> 32));
		return 0;
	}
	size = ktm_control_size(request);
	if (size < 0)
		return size;
	if (size && !arg)
		return -EINVAL;
	if ((size_t)size > sizeof(data) ||
	    (size && copy_from_user(&data, arg, (size_t)size) != 0))
		return -EFAULT;
	ret = ktm_control(request, &data);
	if (size && copy_to_user(arg, &data, (size_t)size) != 0)
		return -EFAULT;
	return ret;
}

static const struct file_operations ktm_fops = {
	.type = FILE_DEVFS,
	.name = "ktm",
	.read = ktm_dev_read,
	.poll = ktm_dev_poll,
	.ioctl = ktm_dev_ioctl,
};

static devfs_node_t dev_ktm = {
	.entry = { .name = "ktm", .mode = 0600, .device_id = DEVFS_KTM_DEVICE_ID },
	.file_ops = &ktm_fops,
};

void ktm_userdev_register(void)
{
	if (g_registered)
		return;
	if (devfs_register_node(&dev_ktm) != 0)
	{
		klog_error("KTM", "KTM_USERDEV_REGISTER_FAIL");
		return;
	}
	g_registered = 1;
}

#else /* !CONFIG_KTM_USERDEV */

void ktm_userdev_register(void)
{
}

#endif

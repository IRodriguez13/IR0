/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026 Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: bluetooth_iface.c
 * Description: Bluetooth facade implementation for fs/dev callsites.
 */

#include <ir0/bluetooth.h>
#include "bluetooth_init.h"
#include "bt_device.h"
#include "bt_sysfs.h"
#include "hci_core.h"
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/mutex.h>
#include <ir0/paging.h>
#include <string.h>

#define HCI_TEXT_MAX 256

/*
 * The controller and all that is known of it: one request at a time, from
 * the calls below or from the idle task's poll.
 */
static DEFINE_MUTEX(bt_lock);

typedef int (*bt_show_t)(char *buf, size_t count);

static int bt_show_locked(bt_show_t show, char *buf, size_t count)
{
	int ret;

	mutex_lock(&bt_lock);
	ret = show(buf, count);
	mutex_unlock(&bt_lock);
	return ret;
}

int ir0_bluetooth_register_driver(void)
{
	return bluetooth_register_driver();
}

int ir0_bt_proc_devices_read(char *buffer, size_t count)
{
	return bt_show_locked(bt_proc_devices_read, buffer, count);
}

int ir0_bt_proc_scan_read(char *buffer, size_t count)
{
	return bt_show_locked(bt_proc_scan_read, buffer, count);
}

int ir0_bt_sysfs_hci0_address_read(char *buf, size_t count)
{
	return bt_show_locked(bt_sysfs_hci0_address_read, buf, count);
}

int ir0_bt_sysfs_hci0_state_read(char *buf, size_t count)
{
	return bt_show_locked(bt_sysfs_hci0_state_read, buf, count);
}

int ir0_bt_sysfs_topology_neighbors_read(char *buf, size_t count)
{
	return bt_show_locked(bt_sysfs_topology_neighbors_read, buf, count);
}

int ir0_bt_sysfs_sessions_read(char *buf, size_t count)
{
	return bt_show_locked(bt_sysfs_sessions_read, buf, count);
}

int ir0_bt_hci_controller_open(void)
{
	struct hci_device *dev;
	int ret;

	mutex_lock(&bt_lock);
	ret = bt_hci_open();
	dev = hci_get_device();
	if (ret == 0 && (!dev || !dev->initialized))
		ret = -ENODEV;
	mutex_unlock(&bt_lock);
	return ret;
}

int ir0_bt_hci_inquiry_start(void)
{
	int ret;

	mutex_lock(&bt_lock);
	ret = hci_inquiry(8, 0);
	mutex_unlock(&bt_lock);
	return ret;
}

/* The idle task must not sleep: whoever holds the lock polls anyway. */
void ir0_bluetooth_poll(void)
{
	if (!mutex_trylock(&bt_lock))
		return;
	bluetooth_poll();
	mutex_unlock(&bt_lock);
}

static int hci_chr_open(struct file *f)
{
	int ret;

	(void)f;
	mutex_lock(&bt_lock);
	ret = bt_hci_open();
	mutex_unlock(&bt_lock);
	return ret;
}

static void hci_chr_release(struct file *f)
{
	(void)f;
	mutex_lock(&bt_lock);
	bt_hci_close();
	mutex_unlock(&bt_lock);
}

static int64_t hci_chr_pread(struct file *f, void *buf, size_t count,
			     uint64_t pos)
{
	char text[HCI_TEXT_MAX];
	int len = bt_show_locked(bt_hci_read, text, sizeof(text));

	(void)f;
	if (len < 0)
		return len;
	if (pos >= (uint64_t)len)
		return 0;
	if (count > (uint64_t)len - pos)
		count = (size_t)((uint64_t)len - pos);
	return copy_to_user(buf, text + pos, count) ? -EFAULT : (int64_t)count;
}

static int64_t hci_chr_write(struct file *f, const void *buf, size_t count)
{
	char cmd[HCI_TEXT_MAX];
	size_t n = count < sizeof(cmd) ? count : sizeof(cmd);
	int ret;

	(void)f;
	if (n == 0)
		return 0;
	if (copy_from_user(cmd, buf, n) != 0)
		return -EFAULT;
	mutex_lock(&bt_lock);
	ret = bt_hci_write(cmd, n);
	mutex_unlock(&bt_lock);
	return ret < 0 ? ret : (int64_t)count;
}

static int64_t hci_chr_ioctl(struct file *f, uint32_t request, void *arg)
{
	struct bt_inquiry_params inquiry = { .duration = 8 };
	uint8_t addr[6];
	int ret;

	(void)f;
	if (request == BT_IOCTL_START_INQUIRY && arg &&
	    copy_from_user(&inquiry, arg, sizeof(inquiry)) != 0)
		return -EFAULT;
	mutex_lock(&bt_lock);
	switch (request)
	{
	case BT_IOCTL_READ_BD_ADDR:
		ret = bt_hci_read_addr(addr);
		break;
	case BT_IOCTL_START_INQUIRY:
		ret = bt_hci_start_inquiry(&inquiry);
		break;
	default:
		ret = bt_hci_command(request);
		break;
	}
	mutex_unlock(&bt_lock);
	if (ret < 0)
		return ret;
	if (request == BT_IOCTL_READ_BD_ADDR)
		return copy_to_user(arg, addr, sizeof(addr)) ? -EFAULT : 0;
	if (request == BT_IOCTL_GET_DEVICE_COUNT && arg &&
	    copy_to_user(arg, &ret, sizeof(ret)) != 0)
		return -EFAULT;
	return ret;
}

const struct file_operations hci_fops = {
	.type = FILE_DEVFS,
	.name = "hci",
	.open = hci_chr_open,
	.read = file_pos_read,
	.pread = hci_chr_pread,
	.write = hci_chr_write,
	.ioctl = hci_chr_ioctl,
	.llseek = noop_llseek,
	.release = hci_chr_release,
};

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
#include "bluetooth.h"
#include <ir0/copy_user.h>
#include <ir0/device.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/paging.h>
#include <string.h>

#define HCI_TEXT_MAX 256

/* ioctl(2) requests of the node. */
#define BT_IOCTL_RESET            0x1000
#define BT_IOCTL_READ_BD_ADDR     0x1001
#define BT_IOCTL_START_INQUIRY    0x1002
#define BT_IOCTL_STOP_INQUIRY     0x1003
#define BT_IOCTL_CLEAR_DEVICES    0x1004
#define BT_IOCTL_GET_DEVICE_COUNT 0x1005

/* BT_IOCTL_START_INQUIRY argument. */
struct bt_inquiry_params
{
	uint8_t duration;
	uint8_t max_responses;
};

static int hci_chr_open(struct file *f)
{
	(void)f;
	return bt_open();
}

static void hci_chr_release(struct file *f)
{
	(void)f;
	bt_close();
}

static int64_t hci_chr_pread(struct file *f, void *buf, size_t count,
			     uint64_t pos)
{
	char text[HCI_TEXT_MAX];
	int len = bt_status_show(text, sizeof(text));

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
	ret = bt_command(cmd, n);
	return ret < 0 ? ret : (int64_t)count;
}

static int hci_ioctl_inquiry(const void *arg)
{
	struct bt_inquiry_params params = { .duration = 0 };

	if (arg && copy_from_user(&params, arg, sizeof(params)) != 0)
		return -EFAULT;
	return bt_inquiry_start(params.duration, params.max_responses);
}

static int hci_ioctl_address(void *arg)
{
	uint8_t address[6];
	int ret = bt_read_address(address);

	if (ret < 0)
		return ret;
	return copy_to_user(arg, address, sizeof(address)) ? -EFAULT : 0;
}

static int hci_ioctl_count(void *arg)
{
	int count = bt_devices_count();

	if (arg && copy_to_user(arg, &count, sizeof(count)) != 0)
		return -EFAULT;
	return count;
}

static int64_t hci_chr_ioctl(struct file *f, uint32_t request, void *arg)
{
	(void)f;
	switch (request)
	{
	case BT_IOCTL_RESET:
		return bt_reset();
	case BT_IOCTL_READ_BD_ADDR:
		return hci_ioctl_address(arg);
	case BT_IOCTL_START_INQUIRY:
		return hci_ioctl_inquiry(arg);
	case BT_IOCTL_STOP_INQUIRY:
		return bt_inquiry_stop();
	case BT_IOCTL_CLEAR_DEVICES:
		bt_devices_clear();
		return 0;
	case BT_IOCTL_GET_DEVICE_COUNT:
		return hci_ioctl_count(arg);
	default:
		return -ENOTTY;
	}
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

struct bt_attribute
{
	struct attribute attr;
	int (*read)(char *buf, size_t count);
};

static ssize_t bt_attr_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	(void)kobj;
	return ((const struct bt_attribute *)attr)->read(buf, SYSFS_ATTR_SIZE);
}

static const struct bt_attribute bt_attr_address = {
	.attr = { .name = "address", .mode = 0444, .show = bt_attr_show },
	.read = ir0_bt_sysfs_hci0_address_read,
};

static const struct bt_attribute bt_attr_state = {
	.attr = { .name = "state", .mode = 0444, .show = bt_attr_show },
	.read = ir0_bt_sysfs_hci0_state_read,
};

static const struct attribute *const bt_attrs[] = {
	&bt_attr_address.attr, &bt_attr_state.attr, NULL,
};

static const struct attribute_group bt_group = { .attrs = bt_attrs };
static const struct attribute_group *const bt_groups[] = { &bt_group, NULL };
static struct class bt_class = { .name = "bluetooth" };

static struct device hci0_dev = {
	.init_name = "hci0",
	.class = &bt_class,
	.groups = bt_groups,
};

int bt_sysfs_register(void)
{
	return device_register(&hci0_dev);
}

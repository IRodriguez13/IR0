/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — The device model that the Rust drivers see on the host
 *
 * File: rust_devmodel.c
 * Description: /sys devices, /dev nodes and input devices as lists, which
 *              notice what is taken out twice, too late or never.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <ir0/devfs.h>
#include <ir0/device.h>
#include <ir0/file.h>

#include "rust_usb.h"

#define DEVICES_MAX 64
#define FILES_MAX 4

static int failures;

#define CHECK(cond)                                                      \
	do                                                               \
	{                                                                \
		if (!(cond))                                             \
		{                                                        \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__,   \
			       #cond);                                   \
			failures++;                                      \
		}                                                        \
	} while (0)

static struct device *devices[DEVICES_MAX];
static devfs_node_t *nodes[DEVICES_MAX];
static struct file files[FILES_MAX];
static int files_count;

int rust_devmodel_failures(void)
{
	return failures;
}

static struct device **device_slot(const struct device *dev)
{
	for (int i = 0; i < DEVICES_MAX; i++)
	{
		if (devices[i] == dev)
			return &devices[i];
	}
	return NULL;
}

static devfs_node_t **node_slot(const devfs_node_t *node)
{
	for (int i = 0; i < DEVICES_MAX; i++)
	{
		if (nodes[i] == node)
			return &nodes[i];
	}
	return NULL;
}

int rust_devices(void)
{
	int n = 0;

	for (int i = 0; i < DEVICES_MAX; i++)
		n += (devices[i] != NULL) + (nodes[i] != NULL);
	return n;
}

static struct device *device_named(const char *name)
{
	for (int i = 0; i < DEVICES_MAX; i++)
	{
		if (devices[i] && strcmp(devices[i]->init_name, name) == 0)
			return devices[i];
	}
	return NULL;
}

bool rust_device_there(const char *name)
{
	return device_named(name) != NULL;
}

const char *rust_device_file(const char *name, const char *file)
{
	static char page[SYSFS_ATTR_SIZE];
	struct device *dev = device_named(name);

	page[0] = '\0';
	if (!dev)
		return "no device";
	if (strcmp(file, "uevent") == 0)
	{
		CHECK(dev->bus->uevent(dev, page, sizeof(page)) > 0);
		return page;
	}
	for (int g = 0; dev->groups[g]; g++)
	{
		const struct attribute_group *group = dev->groups[g];

		for (int i = 0; group->attrs[i]; i++)
		{
			if (strcmp(group->attrs[i]->name, file) != 0)
				continue;
			if (!group->is_visible(&dev->kobj, group->attrs[i]))
				return "no file";
			CHECK(group->attrs[i]->show(&dev->kobj, group->attrs[i], page) >= 0);
			return page;
		}
	}
	return "no file";
}

int bus_register(struct bus_type *bus)
{
	static struct kobject dir;

	bus->devices_kobj = &dir;
	return 0;
}

int device_register(struct device *dev)
{
	static char page[SYSFS_ATTR_SIZE];

	if (rust_alloc_fails())
		return -ENOMEM;
	CHECK(!device_slot(dev) && !device_named(dev->init_name));
	CHECK(dev->parent);
	*device_slot(NULL) = dev;
	/* Who hears of it reads it at once. */
	CHECK(dev->bus->uevent(dev, page, sizeof(page)) > 0);
	for (int g = 0; dev->groups[g]; g++)
	{
		const struct attribute_group *group = dev->groups[g];

		for (int i = 0; group->attrs[i]; i++)
		{
			if (group->is_visible(&dev->kobj, group->attrs[i]))
				CHECK(group->attrs[i]->show(&dev->kobj, group->attrs[i], page) > 0);
		}
	}
	return 0;
}

void device_unregister(struct device *dev)
{
	struct device **slot = device_slot(dev);

	CHECK(slot);
	if (!slot)
		return;
	for (int i = 0; i < DEVICES_MAX; i++)
		CHECK(!devices[i] || devices[i]->parent != dev);
	*slot = NULL;
}

int devfs_register_node(devfs_node_t *node)
{
	if (rust_alloc_fails())
		return -ENOMEM;
	CHECK(!node_slot(node));
	*node_slot(NULL) = node;
	return 0;
}

void devfs_unregister_node(devfs_node_t *node)
{
	devfs_node_t **slot = node_slot(node);

	CHECK(slot);
	if (slot)
		*slot = NULL;
}

int rust_node_open(const char *name)
{
	for (int i = 0; i < DEVICES_MAX; i++)
	{
		struct file *file = &files[files_count % FILES_MAX];
		int ret;

		if (!nodes[i] || strcmp(nodes[i]->entry.name, name) != 0)
			continue;
		file->op = nodes[i]->file_ops;
		file->dev_node = nodes[i];
		file->offset = 0;
		ret = file->op->open(file);
		return ret ? ret : files_count++ % FILES_MAX;
	}
	return -ENOENT;
}

int64_t rust_node_read(int fd, void *buf, size_t count)
{
	return files[fd].op->read(&files[fd], buf, count);
}

int64_t rust_node_pread(int fd, void *buf, size_t count, uint64_t pos)
{
	return files[fd].op->pread(&files[fd], buf, count, pos);
}

int64_t file_pos_read(struct file *f, void *buf, size_t count)
{
	int64_t ret = f->op->pread(f, buf, count, f->offset);

	if (ret > 0)
		f->offset += (uint64_t)ret;
	return ret;
}

int copy_to_user(void *dst, const void *src, size_t n)
{
	memcpy(dst, src, n);
	return 0;
}

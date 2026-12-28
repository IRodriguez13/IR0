/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: drm_drv.c
 * Description: DRM device registration and its character device (Linux
 * drm_drv.c, drm_file.c): /dev/dri/cardN on major 226 and
 * /sys/class/drm/cardN.
 */

#include "drm_internal.h"

#include <ir0/devfs.h>
#include <ir0/drm/virtgpu.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/device.h>
#include <string.h>

static int drm_is_virtgpu(const struct drm_device *dev)
{
	return dev->driver && dev->driver->name &&
	       strcmp(dev->driver->name, "virtio_gpu") == 0;
}

#define DRM_MAJOR 226
#define DRM_MAX_CARDS 4
/* Internal devfs handles of /dev/dri/card0..3 and renderD128..131. */
#define DRM_DEVICE_ID_BASE 0x140u
#define DRM_RENDER_DEVICE_ID_BASE (DRM_DEVICE_ID_BASE + DRM_MAX_CARDS)
/* Linux DRM_MINOR_RENDER: renderD<N> is minor 128 + N. */
#define DRM_RENDER_MINOR_BASE 128

static devfs_node_t drm_nodes[DRM_MAX_CARDS];
static devfs_node_t drm_render_nodes[DRM_MAX_CARDS];
static char drm_names[DRM_MAX_CARDS][16];
static char drm_render_names[DRM_MAX_CARDS][20];
static struct drm_device *drm_cards[DRM_MAX_CARDS];

static int drm_open(struct file *f)
{
	struct drm_device *dev = f->dev_node->entry.driver_data;
	struct drm_file *file;

	if (!dev)
		return -ENODEV;
	file = kmalloc(sizeof(*file));
	if (!file)
		return -ENOMEM;
	file->dev = dev;
	drm_file_events_init(file);
	mutex_init(&file->prime_lock);
	if (drm_is_virtgpu(dev))
	{
		int ret = virtgpu_file_open(file);

		if (ret)
		{
			kfree(file);
			return ret;
		}
	}
	f->private_data = file;
	dev->open_count++;
	return 0;
}

/* The first open of a card's primary node is its master (Linux drm_master_open()). */
static int drm_primary_open(struct file *f)
{
	int ret = drm_open(f);
	struct drm_file *file;

	if (ret)
		return ret;
	file = f->private_data;
	mutex_lock(&drm_modeset_lock);
	if (!file->dev->master)
	{
		file->dev->master = file;
		file->was_master = true;
	}
	mutex_unlock(&drm_modeset_lock);
	return 0;
}

/* A render node: buffers and their sharing, no display (Linux DRM_MINOR_RENDER). */
static int drm_render_open(struct file *f)
{
	int ret = drm_open(f);

	if (!ret)
		((struct drm_file *)f->private_data)->render = true;
	return ret;
}

static void drm_release(struct file *f)
{
	struct drm_device *dev = ((struct drm_file *)f->private_data)->dev;

	mutex_lock(&drm_modeset_lock);
	if (dev->master == f->private_data)
		dev->master = NULL;
	mutex_unlock(&drm_modeset_lock);

	/* Framebuffers first: they hold GEM objects (Linux drm_file_free()). */
	drm_events_release(f->private_data);
	drm_fb_release(f->private_data);
	drm_property_release(f->private_data);
	drm_gem_release(f->private_data);
	if (drm_is_virtgpu(dev))
		virtgpu_file_close(f->private_data);
	kfree(f->private_data);
	f->private_data = NULL;
	/* The last close gives the screen back to the console (Linux lastclose). */
	if (--dev->open_count == 0)
		drm_client_restore(dev);
}

static int64_t drm_chr_ioctl(struct file *f, uint32_t cmd, void *arg)
{
	return drm_ioctl(f->private_data, cmd, arg);
}

static int drm_chr_mmap(struct file *f, struct mmap_region *vma)
{
	return drm_gem_mmap(f->private_data, vma);
}

static const struct file_operations drm_fops = {
	.type = FILE_DEVFS,
	.name = "drm",
	.open = drm_primary_open,
	.release = drm_release,
	.read = drm_read,
	.poll = drm_poll,
	.ioctl = drm_chr_ioctl,
	.mmap = drm_chr_mmap,
};

static const struct file_operations drm_render_fops = {
	.type = FILE_DEVFS,
	.name = "drm",
	.open = drm_render_open,
	.release = drm_release,
	.read = drm_read,
	.poll = drm_poll,
	.ioctl = drm_chr_ioctl,
	.mmap = drm_chr_mmap,
};

/* Linux's drm_minor device type, by which udev's listeners find cards. */
static ssize_t drm_uevent(struct device *dev, char *buf, size_t size)
{
	(void)dev;
	return snprintf(buf, size, "DEVTYPE=drm_minor\n");
}

static struct class drm_class = { .name = "drm", .dev_uevent = drm_uevent };

int drm_sysfs_hotplug_event(struct drm_device *dev)
{
	static const char *const envp[] = { "HOTPLUG=1", NULL };

	if (!dev->kdev)
		return -ENODEV;
	return kobject_uevent_env(&dev->kdev->kobj, KOBJ_CHANGE, envp);
}

/* /dev/dri/renderD<128 + @i>; a card works without it. */
static void drm_render_register(struct drm_device *dev, int i)
{
	devfs_node_t *node = &drm_render_nodes[i];
	unsigned int minor = DRM_RENDER_MINOR_BASE + (unsigned int)i;
	struct device *kdev;

	snprintf(drm_render_names[i], sizeof(drm_render_names[i]), "dri/renderD%u", minor);
	node->entry.name = drm_render_names[i];
	node->entry.mode = 0666;
	node->entry.device_id = DRM_RENDER_DEVICE_ID_BASE + (uint32_t)i;
	node->entry.rdev = IR0_MKDEV(DRM_MAJOR, minor);
	node->entry.driver_data = dev;
	node->file_ops = &drm_render_fops;
	if (devfs_register_node(node) != 0)
		return;
	kdev = device_create(&drm_class, dev->dev, IR0_MKDEV(DRM_MAJOR, minor), dev,
			     drm_render_names[i] + 4);
	if (kdev)
		kdev->devname = drm_render_names[i];
}

int drm_dev_register(struct drm_device *dev)
{
	devfs_node_t *node;
	int i;
	int ret;

	if (!dev || !dev->driver)
		return -EINVAL;
	for (i = 0; i < DRM_MAX_CARDS && drm_cards[i]; i++)
		;
	if (i == DRM_MAX_CARDS)
		return -ENOSPC;
	if (drm_core_check_feature(dev, DRIVER_MODESET))
	{
		ret = drm_mode_config_props_init(dev);
		if (ret)
			return ret;
	}
	node = &drm_nodes[i];
	snprintf(drm_names[i], sizeof(drm_names[i]), "dri/card%d", i);
	node->entry.name = drm_names[i];
	node->entry.mode = 0660;
	node->entry.device_id = DRM_DEVICE_ID_BASE + (uint32_t)i;
	node->entry.rdev = IR0_MKDEV(DRM_MAJOR, i);
	node->entry.driver_data = dev;
	node->file_ops = &drm_fops;
	ret = devfs_register_node(node);
	if (ret != 0)
		return ret;
	dev->index = i;
	drm_cards[i] = dev;
	dev->kdev = device_create(&drm_class, dev->dev, IR0_MKDEV(DRM_MAJOR, i), dev,
				  drm_names[i] + 4);
	if (dev->kdev)
		dev->kdev->devname = drm_names[i];
	if (drm_core_check_feature(dev, DRIVER_RENDER))
		drm_render_register(dev, i);
	return 0;
}

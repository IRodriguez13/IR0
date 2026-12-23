/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: virtio.c
 * Description: The virtio bus in /sys (Linux drivers/virtio/virtio.c):
 * one virtioN device per virtio function, below the PCI function that
 * carries it, with its device and vendor ids and modalias. The Rust
 * virtio bus adds each device before its driver probes it.
 */

#include <ir0/device.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/virtio.h>
#include <string.h>

struct virtio_device
{
	struct device dev;
	char name[16];
	uint32_t device_id;
	uint32_t vendor_id;
};

static unsigned int virtio_index;

static struct virtio_device *to_virtio(struct kobject *kobj)
{
	return (struct virtio_device *)((char *)kobj_to_dev(kobj) -
					offsetof(struct virtio_device, dev));
}

static ssize_t virtio_attr_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	const struct virtio_device *v = to_virtio(kobj);

	if (!strcmp(attr->name, "device"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "0x%04x\n", v->device_id);
	if (!strcmp(attr->name, "vendor"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "0x%04x\n", v->vendor_id);
	return snprintf(buf, SYSFS_ATTR_SIZE, "virtio:d%08Xv%08X\n", v->device_id, v->vendor_id);
}

static const struct attribute virtio_attr_device = {
	.name = "device", .mode = 0444, .show = virtio_attr_show,
};
static const struct attribute virtio_attr_vendor = {
	.name = "vendor", .mode = 0444, .show = virtio_attr_show,
};
static const struct attribute virtio_attr_modalias = {
	.name = "modalias", .mode = 0444, .show = virtio_attr_show,
};

static const struct attribute *const virtio_attrs[] = {
	&virtio_attr_device, &virtio_attr_vendor, &virtio_attr_modalias, NULL,
};

static const struct attribute_group virtio_group = { .attrs = virtio_attrs };
static const struct attribute_group *const virtio_groups[] = { &virtio_group, NULL };

static ssize_t virtio_uevent(struct device *dev, char *buf, size_t size)
{
	const struct virtio_device *v = to_virtio(&dev->kobj);

	return snprintf(buf, size, "MODALIAS=virtio:d%08Xv%08X\n", v->device_id, v->vendor_id);
}

static struct bus_type virtio_bus = { .name = "virtio", .uevent = virtio_uevent };

struct device *virtio_device_register(struct device *parent, uint32_t device_id,
				      uint32_t vendor_id, const char *transport)
{
	struct virtio_device *v = kmalloc(sizeof(*v));

	if (!v)
		return NULL;
	memset(v, 0, sizeof(*v));
	snprintf(v->name, sizeof(v->name), "virtio%u", virtio_index++);
	v->device_id = device_id;
	v->vendor_id = vendor_id;
	v->dev.init_name = v->name;
	v->dev.parent = parent;
	v->dev.bus = &virtio_bus;
	v->dev.groups = virtio_groups;
	if (device_register(&v->dev))
	{
		kfree(v);
		return NULL;
	}
	/* The function carrying it is driven by the transport's driver. */
	if (parent && transport)
		(void)device_bind_driver(parent, transport);
	return &v->dev;
}

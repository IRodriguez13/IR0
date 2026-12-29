/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: core.c
 * Description: The device model in /sys (Linux drivers/base/core.c, bus.c,
 * class.c and platform.c): device directories with their dev and uevent
 * attributes and their subsystem, device and driver links, the bus and
 * class directories, and /sys/dev; and the events of their devices on
 * NETLINK_KOBJECT_UEVENT (Linux lib/kobject_uevent.c).
 */

#include <ir0/device.h>
#include <ir0/dmi.h>
#include <ir0/ktm/klog.h>
#include <ir0/of.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/rtnetlink.h>
#include <ir0/types.h>
#include <string.h>

#include "base.h"

#define DEV_NAME_MAX 64
/* Linux UEVENT_BUFFER_SIZE: the event, its variables and their values. */
#define UEVENT_BUFFER_SIZE 2048
/* Linux's group of the kernel's events. */
#define UEVENT_GROUP_KERNEL 1

/* device_create()'s devices, for device_destroy(). */
struct created_device
{
	struct device dev;
	char name[DEV_NAME_MAX];
	struct created_device *next;
};

static DEFINE_MUTEX(device_lock);
static DEFINE_MUTEX(uevent_lock);	/* uevent_seqnum, the order of the events */
static uint64_t uevent_seqnum;
static struct created_device *created;
static struct kobject *virtual_kobj;
static struct kobject *devnum_kobj[2];	/* /sys/dev/char, /sys/dev/block */

static struct bus_type platform_bus_type = { .name = "platform" };
static struct device platform_bus = { .init_name = "platform" };

static ssize_t dev_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	struct device *dev = kobj_to_dev(kobj);

	(void)attr;
	return snprintf(buf, SYSFS_ATTR_SIZE, "%u:%u\n", IR0_MAJOR(dev->devt),
			IR0_MINOR(dev->devt));
}

static ssize_t uevent_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	struct device *dev = kobj_to_dev(kobj);
	ssize_t len = 0;
	ssize_t more;

	(void)attr;
	if (dev->devt)
		len = snprintf(buf, SYSFS_ATTR_SIZE, "MAJOR=%u\nMINOR=%u\nDEVNAME=%s\n",
			       IR0_MAJOR(dev->devt), IR0_MINOR(dev->devt),
			       dev->devname ? dev->devname : dev_name(dev));
	if (dev->bus && dev->bus->uevent)
		more = dev->bus->uevent(dev, buf + len, SYSFS_ATTR_SIZE - (size_t)len);
	else if (dev->class && dev->class->dev_uevent)
		more = dev->class->dev_uevent(dev, buf + len, SYSFS_ATTR_SIZE - (size_t)len);
	else
		more = 0;
	return more < 0 ? more : len + more;
}

/* The path of @kobj below /sys, "/devices/..." (Linux kobject_get_path()). */
static int kobject_path(struct kobject *kobj, char *buf, size_t size)
{
	struct kobject *k;
	size_t len = 0;
	size_t n;

	for (k = kobj; k; k = k->parent)
		len += strlen(k->name) + 1;
	if (len >= size)
		return -ENAMETOOLONG;
	buf[len] = '\0';
	for (k = kobj; k; k = k->parent)
	{
		n = strlen(k->name);
		len -= n;
		memcpy(buf + len, k->name, n);
		buf[--len] = '/';
	}
	return 0;
}

/* Linux dev_uevent_name(): the bus of @dev, else its class. */
static const char *dev_subsystem(const struct device *dev)
{
	if (dev->bus)
		return dev->bus->name;
	return dev->class ? dev->class->name : NULL;
}

/* The network namespace @dev is seen from, or NULL. */
static struct net *device_net(const struct device *dev)
{
	return dev->class && dev->class->namespace ? dev->class->namespace(dev) : NULL;
}

/*
 * Linux kobject_uevent_env(): tell NETLINK_KOBJECT_UEVENT's kernel group
 * that @action happened to @dev: "<action>@<devpath>", then ACTION,
 * DEVPATH, SUBSYSTEM, the variables of its uevent file, those of @envp
 * (NULL, or "NAME=value" strings up to a NULL) and SEQNUM, each ending in
 * a NUL. The listeners of every network namespace hear it, or those of the
 * device's.
 */
static int device_uevent(struct device *dev, const char *action, const char *const envp[])
{
	const char *subsystem = dev_subsystem(dev);
	char *buf;
	char *path;
	ssize_t vars;
	size_t len;
	ssize_t i;
	int ret;

	/* A device of no subsystem has no events (Linux kobject_uevent_env()). */
	if (!subsystem)
		return 0;
	buf = kmalloc(UEVENT_BUFFER_SIZE + SYSFS_ATTR_SIZE);
	if (!buf)
		return -ENOMEM;
	path = buf + UEVENT_BUFFER_SIZE;
	ret = kobject_path(&dev->kobj, path, SYSFS_ATTR_SIZE);
	if (ret)
		goto out;
	len = (size_t)snprintf(buf, UEVENT_BUFFER_SIZE, "%s@%s", action, path) + 1;
	if (len < UEVENT_BUFFER_SIZE)
		len += (size_t)snprintf(buf + len, UEVENT_BUFFER_SIZE - len, "ACTION=%s", action) + 1;
	if (len < UEVENT_BUFFER_SIZE)
		len += (size_t)snprintf(buf + len, UEVENT_BUFFER_SIZE - len, "DEVPATH=%s", path) + 1;
	if (len < UEVENT_BUFFER_SIZE)
		len += (size_t)snprintf(buf + len, UEVENT_BUFFER_SIZE - len, "SUBSYSTEM=%s",
					subsystem) + 1;
	/* The uevent file's lines, each newline a NUL. */
	vars = uevent_show(&dev->kobj, NULL, path);
	ret = vars < 0 ? (int)vars : 0;
	if (!ret && len + (size_t)vars >= UEVENT_BUFFER_SIZE)
		ret = -ENOMEM;
	if (ret)
		goto out;
	for (i = 0; i < vars; i++)
		buf[len++] = path[i] == '\n' ? '\0' : path[i];
	for (; envp && *envp && len < UEVENT_BUFFER_SIZE; envp++)
		len += (size_t)snprintf(buf + len, UEVENT_BUFFER_SIZE - len, "%s", *envp) + 1;
	mutex_lock(&uevent_lock);
	if (len < UEVENT_BUFFER_SIZE)
		len += (size_t)snprintf(buf + len, UEVENT_BUFFER_SIZE - len, "SEQNUM=%llu",
					(unsigned long long)++uevent_seqnum) + 1;
	if (len < UEVENT_BUFFER_SIZE)
		netlink_broadcast(device_net(dev), NETLINK_KOBJECT_UEVENT, UEVENT_GROUP_KERNEL,
				  (uint8_t *)buf, len);
	else
		ret = -ENOMEM;
	mutex_unlock(&uevent_lock);
out:
	kfree(buf);
	return ret;
}

int kobject_uevent_env(struct kobject *kobj, enum kobject_action action, const char *const envp[])
{
	static const char *const names[] = {
		[KOBJ_ADD] = "add", [KOBJ_REMOVE] = "remove", [KOBJ_CHANGE] = "change",
	};

	return device_uevent(kobj_to_dev(kobj), names[action], envp);
}

int kobject_uevent(struct kobject *kobj, enum kobject_action action)
{
	return kobject_uevent_env(kobj, action, NULL);
}

/*
 * Linux kobject_synth_uevent(): a write of an action ("add", "change"...)
 * to uevent sends that event again, as udevadm trigger asks. An action
 * with no UUID after it is marked SYNTH_UUID=0.
 */
static ssize_t uevent_store(struct kobject *kobj, const struct attribute *attr, const char *buf,
			    size_t count)
{
	static const char *const actions[] = {
		"add", "remove", "change", "move", "online", "offline", "bind", "unbind",
	};
	static const char *const synth[] = { "SYNTH_UUID=0", NULL };
	size_t n = 0;
	size_t i;
	int ret;

	(void)attr;
	while (n < count && buf[n] != '\n' && buf[n] != ' ' && buf[n] != '\0')
		n++;
	for (i = 0; i < sizeof(actions) / sizeof(actions[0]); i++)
	{
		if (strlen(actions[i]) == n && memcmp(buf, actions[i], n) == 0)
			break;
	}
	if (i == sizeof(actions) / sizeof(actions[0]))
		return -EINVAL;
	/* An UUID and variables after the action are not taken. */
	while (n < count && (buf[n] == '\n' || buf[n] == '\0'))
		n++;
	if (n < count)
		return -EINVAL;
	ret = device_uevent(kobj_to_dev(kobj), actions[i], synth);
	return ret ? ret : (ssize_t)count;
}

static const struct attribute dev_attr_dev = { .name = "dev", .mode = 0444, .show = dev_show };
static const struct attribute dev_attr_uevent = {
	.name = "uevent", .mode = 0644, .show = uevent_show, .store = uevent_store,
};

/* Linux has it in kernel/ksysfs.c; the count is only known here. */
static ssize_t uevent_seqnum_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	uint64_t last;

	(void)kobj;
	(void)attr;
	mutex_lock(&uevent_lock);
	last = uevent_seqnum;
	mutex_unlock(&uevent_lock);
	return snprintf(buf, SYSFS_ATTR_SIZE, "%llu\n", (unsigned long long)last);
}

static const struct attribute uevent_seqnum_attr = {
	.name = "uevent_seqnum", .mode = 0444, .show = uevent_seqnum_show,
};

void driver_init(void)
{
	if (sysfs_create_file(kernel_kobj, &uevent_seqnum_attr) != 0)
		klog_warn("DEVICE", "no /sys/kernel/uevent_seqnum");
	(void)cpu_dev_init();
	if (dmi_init() != 0)
		klog_warn("DMI", "SMBIOS tables unreadable");
	if (of_init() != 0)
		klog_warn("OF", "device tree unreadable");
}

int bus_register(struct bus_type *bus)
{
	struct kobject *dir;

	if (!bus || !bus->name)
		return -EINVAL;
	dir = kobject_create_and_add(bus->name, bus_kobj);
	if (dir)
	{
		bus->devices_kobj = kobject_create_and_add("devices", dir);
		bus->drivers_kobj = kobject_create_and_add("drivers", dir);
	}
	return bus->devices_kobj && bus->drivers_kobj ? 0 : -ENOMEM;
}

int class_register(struct class *cls)
{
	if (!cls || !cls->name)
		return -EINVAL;
	cls->kobj = kobject_create_and_add(cls->name, class_kobj);
	return cls->kobj ? 0 : -ENOMEM;
}

/* The directory @dev goes in. */
static struct kobject *device_dir(struct device *dev)
{
	struct kobject *base;

	if (dev->class)
	{
		/*
		 * Below a class device it goes straight in (a partition in its
		 * disk, nvme0n1 in nvme0), as Linux get_device_parent() does.
		 */
		if (dev->parent && dev->parent->class)
			return &dev->parent->kobj;
		if (dev->parent)
			base = &dev->parent->kobj;
		else
		{
			if (!virtual_kobj)
				virtual_kobj = kobject_create_and_add("virtual", devices_kobj);
			base = virtual_kobj;
		}
		/* The class glue directory, made once per parent and class. */
		return base ? kobject_create_and_add(dev->class->name, base) : NULL;
	}
	return dev->parent ? &dev->parent->kobj : devices_kobj;
}

static int device_add_devnum(struct device *dev)
{
	struct kobject **dir = &devnum_kobj[dev->block ? 1 : 0];
	char num[24];

	if (!*dir)
		*dir = kobject_create_and_add(dev->block ? "block" : "char", dev_kobj);
	if (!*dir)
		return -ENOMEM;
	snprintf(num, sizeof(num), "%u:%u", IR0_MAJOR(dev->devt), IR0_MINOR(dev->devt));
	return sysfs_create_link(*dir, &dev->kobj, num);
}

static int device_add_links(struct device *dev)
{
	int ret = 0;

	if (dev->class)
	{
		ret = sysfs_create_link(&dev->kobj, dev->class->kobj, "subsystem");
		if (!ret)
			ret = sysfs_create_link(dev->class->kobj, &dev->kobj, dev_name(dev));
	}
	else if (dev->bus)
	{
		/* bus/<b> itself is the parent of its devices directory. */
		ret = sysfs_create_link(&dev->kobj, dev->bus->devices_kobj->parent, "subsystem");
		if (!ret)
			ret = sysfs_create_link(dev->bus->devices_kobj, &dev->kobj, dev_name(dev));
	}
	if (!ret && dev->parent && dev->class)
		ret = sysfs_create_link(&dev->kobj, &dev->parent->kobj, "device");
	return ret;
}

int device_register(struct device *dev)
{
	unsigned int i;
	int ret;

	if (!dev || !dev->init_name)
		return -EINVAL;
	if (dev->class && !dev->class->kobj && class_register(dev->class))
		return -ENOMEM;
	if (dev->bus && !dev->bus->devices_kobj && bus_register(dev->bus))
		return -ENOMEM;
	dev->kobj.ns = device_net(dev);
	mutex_lock(&device_lock);
	ret = kobject_add(&dev->kobj, device_dir(dev), dev->init_name);
	mutex_unlock(&device_lock);
	if (ret)
		return ret;
	ret = sysfs_create_file(&dev->kobj, &dev_attr_uevent);
	if (!ret && dev->devt)
		ret = sysfs_create_file(&dev->kobj, &dev_attr_dev);
	if (!ret)
		ret = device_add_links(dev);
	if (!ret && dev->devt)
		ret = device_add_devnum(dev);
	for (i = 0; !ret && dev->groups && dev->groups[i]; i++)
		ret = sysfs_create_group(&dev->kobj, dev->groups[i]);
	if (ret)
		kobject_del(&dev->kobj);
	else
		(void)kobject_uevent(&dev->kobj, KOBJ_ADD);
	return ret;
}

int device_rename(struct device *dev, const char *name)
{
	char *old = kmalloc(SYSFS_ATTR_SIZE);
	size_t len;
	int ret;

	if (!old)
		return -ENOMEM;
	len = (size_t)snprintf(old, SYSFS_ATTR_SIZE, "DEVPATH_OLD=");
	ret = kobject_path(&dev->kobj, old + len, SYSFS_ATTR_SIZE - len);
	if (!ret)
		ret = kobject_rename(&dev->kobj, name);
	if (!ret)
	{
		const char *const envp[] = { old, NULL };

		(void)device_uevent(dev, "move", envp);
	}
	kfree(old);
	return ret;
}

/* Every link to the directory goes with it (kobject_del()). */
void device_unregister(struct device *dev)
{
	if (!dev)
		return;
	(void)kobject_uevent(&dev->kobj, KOBJ_REMOVE);
	kobject_del(&dev->kobj);
}

struct device *device_create(struct class *cls, struct device *parent, uint32_t devt,
			     void *drvdata, const char *name)
{
	struct created_device *cd;

	if (!cls || !name || strlen(name) >= DEV_NAME_MAX)
		return NULL;
	cd = kmalloc(sizeof(*cd));
	if (!cd)
		return NULL;
	memset(cd, 0, sizeof(*cd));
	strcpy(cd->name, name);
	cd->dev.init_name = cd->name;
	cd->dev.class = cls;
	cd->dev.parent = parent;
	cd->dev.devt = devt;
	cd->dev.driver_data = drvdata;
	if (device_register(&cd->dev))
	{
		kfree(cd);
		return NULL;
	}
	mutex_lock(&device_lock);
	cd->next = created;
	created = cd;
	mutex_unlock(&device_lock);
	return &cd->dev;
}

void device_destroy(struct class *cls, uint32_t devt)
{
	struct created_device **link;
	struct created_device *gone = NULL;

	mutex_lock(&device_lock);
	for (link = &created; *link; link = &(*link)->next)
	{
		if ((*link)->dev.class == cls && (*link)->dev.devt == devt)
		{
			gone = *link;
			*link = gone->next;
			break;
		}
	}
	mutex_unlock(&device_lock);
	if (gone)
	{
		device_unregister(&gone->dev);
		kfree(gone);
	}
}

int device_bind_driver(struct device *dev, const char *driver)
{
	struct kobject *drv;
	int ret;

	if (!dev || !dev->bus || !dev->bus->drivers_kobj || !driver)
		return -EINVAL;
	drv = kobject_create_and_add(driver, dev->bus->drivers_kobj);
	if (!drv)
		return -ENOMEM;
	ret = sysfs_create_link(&dev->kobj, drv, "driver");
	if (!ret)
		ret = sysfs_create_link(drv, &dev->kobj, dev_name(dev));
	return ret;
}

int platform_device_register(struct platform_device *pdev)
{
	char *name;
	size_t len;
	int ret;

	if (!pdev || !pdev->name)
		return -EINVAL;
	if (!platform_bus.kobj.kn)
	{
		ret = device_register(&platform_bus);
		if (ret && ret != -EEXIST)
			return ret;
	}
	len = strlen(pdev->name) + 12;
	name = kmalloc(len);
	if (!name)
		return -ENOMEM;
	if (pdev->id < 0)
		snprintf(name, len, "%s", pdev->name);
	else
		snprintf(name, len, "%s.%d", pdev->name, pdev->id);
	pdev->dev.init_name = name;
	pdev->dev.parent = &platform_bus;
	pdev->dev.bus = &platform_bus_type;
	ret = device_register(&pdev->dev);
	/* The kobject keeps its own copy of the name. */
	pdev->dev.init_name = NULL;
	kfree(name);
	return ret;
}

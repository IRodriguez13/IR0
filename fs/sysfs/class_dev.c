/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: class_dev.c
 * Description: class devices in sysfs, as Linux's device_add(): the device
 *              directory /sys/devices/<parent>/<class>/<name> with dev,
 *              uevent, subsystem and device links, the links
 *              /sys/class/<class>/<name> and /sys/dev/char/<maj>:<min>, and
 *              the parent's subsystem link and /sys/bus/<bus>/devices entry.
 *              Drivers register; sysfs.c asks this file about paths.
 */
/* SPDX-License-Identifier: GPL-3.0-only */
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/sysfs.h>
#include <string.h>
#include "sysfs_internal.h"

#define CLASS_DEV_NAME_MAX 32
#define CLASS_DEV_PARENT_MAX 96
#define CLASS_DEV_PATH_MAX 256

/* The leaves of one device: every other path of it is a directory. */
enum
{
	LEAF_CLASS_LINK,
	LEAF_DEVNUM_LINK,
	LEAF_DEV,
	LEAF_UEVENT,
	LEAF_SUBSYSTEM,
	LEAF_DEVICE,		/* the rest exist only for a parent on a bus */
	LEAF_PARENT_SUBSYSTEM,
	LEAF_BUS_DEVICE,
	LEAF_COUNT
};

struct class_dev
{
	struct class_dev *next;
	char cls[CLASS_DEV_NAME_MAX];
	char name[CLASS_DEV_NAME_MAX];
	char devname[CLASS_DEV_NAME_MAX];
	char parent[CLASS_DEV_PARENT_MAX];
	char bus[CLASS_DEV_NAME_MAX];	/* "" for a virtual device */
	unsigned int major;
	unsigned int minor;
};

/* Registered devices; drivers add and remove them in process context. */
static DEFINE_MUTEX(class_dev_lock);
static struct class_dev *class_devs;

static int copy_name(char *dst, size_t cap, const char *src)
{
	size_t len = strlen(src);

	if (len == 0 || len >= cap)
		return -EINVAL;
	memcpy(dst, src, len + 1);
	return 0;
}

int sysfs_class_device_add(const struct sysfs_class_device *info)
{
	struct class_dev *dev;
	int bad;

	if (!info || !info->cls || !info->name || strchr(info->cls, '/') ||
	    strchr(info->name, '/') || (info->bus && !info->parent) ||
	    (info->bus && strchr(info->bus, '/')))
		return -EINVAL;
	dev = kmalloc(sizeof(*dev));
	if (!dev)
		return -ENOMEM;
	memset(dev, 0, sizeof(*dev));
	/* A device without a parent on a bus is virtual, as on Linux. */
	bad = copy_name(dev->cls, sizeof(dev->cls), info->cls) != 0 ||
	      copy_name(dev->name, sizeof(dev->name), info->name) != 0 ||
	      copy_name(dev->devname, sizeof(dev->devname),
			info->devname ? info->devname : info->name) != 0 ||
	      copy_name(dev->parent, sizeof(dev->parent),
			info->bus ? info->parent : "virtual") != 0 ||
	      (info->bus &&
	       copy_name(dev->bus, sizeof(dev->bus), info->bus) != 0);
	if (bad)
	{
		kfree(dev);
		return -EINVAL;
	}
	dev->major = info->major;
	dev->minor = info->minor;
	mutex_lock(&class_dev_lock);
	dev->next = class_devs;
	class_devs = dev;
	mutex_unlock(&class_dev_lock);
	return 0;
}

void sysfs_class_device_remove(const char *cls, const char *name)
{
	struct class_dev **link;
	struct class_dev *gone = NULL;

	if (!cls || !name)
		return;
	mutex_lock(&class_dev_lock);
	for (link = &class_devs; *link; link = &(*link)->next)
	{
		if (strcmp((*link)->cls, cls) == 0 &&
		    strcmp((*link)->name, name) == 0)
		{
			gone = *link;
			*link = gone->next;
			break;
		}
	}
	mutex_unlock(&class_dev_lock);
	kfree(gone);
}

/* The device directory, below /sys. */
static int dev_dir(const struct class_dev *dev, char *out, size_t cap)
{
	int n = snprintf(out, cap, "devices/%s/%s/%s", dev->parent, dev->cls,
			 dev->name);

	return n < 0 || (size_t)n >= cap ? -ENAMETOOLONG : n;
}

/* The parent's own name: the last component of its path. */
static const char *parent_name(const struct class_dev *dev)
{
	const char *slash = strrchr(dev->parent, '/');

	return slash ? slash + 1 : dev->parent;
}

/* "../" @count times into @out; the length, or -ENAMETOOLONG. */
static int up_dirs(char *out, size_t cap, int count)
{
	int used = 0;

	while (count-- > 0)
	{
		if ((size_t)used + 3 >= cap)
			return -ENAMETOOLONG;
		memcpy(out + used, "../", 3);
		used += 3;
	}
	out[used] = '\0';
	return used;
}

/* Directories between /sys and @path (a path below /sys). */
static int depth(const char *path)
{
	int n = 1;

	while ((path = strchr(path, '/')) != NULL)
	{
		n++;
		path++;
	}
	return n;
}

/*
 * Path of leaf @leaf below /sys and its d_type; -ENOENT for a leaf this
 * device has not (a virtual device has no parent links).
 */
static int leaf_path(const struct class_dev *dev, int leaf, char *out,
		     size_t cap, unsigned char *type)
{
	static const char *const attrs[] = {
		[LEAF_DEV] = "dev",
		[LEAF_UEVENT] = "uevent",
		[LEAF_SUBSYSTEM] = "subsystem",
		[LEAF_DEVICE] = "device",
	};
	char dir[CLASS_DEV_PATH_MAX];
	int n;

	*type = leaf == LEAF_DEV || leaf == LEAF_UEVENT ? DT_REG : DT_LNK;
	if (leaf >= LEAF_DEVICE && !dev->bus[0])
		return -ENOENT;
	if (leaf == LEAF_PARENT_SUBSYSTEM)
		n = snprintf(out, cap, "devices/%s/subsystem", dev->parent);
	else if (leaf == LEAF_BUS_DEVICE)
		n = snprintf(out, cap, "bus/%s/devices/%s", dev->bus,
			     parent_name(dev));
	else if (leaf == LEAF_CLASS_LINK)
		n = snprintf(out, cap, "class/%s/%s", dev->cls, dev->name);
	else if (leaf == LEAF_DEVNUM_LINK)
		n = snprintf(out, cap, "dev/char/%u:%u", dev->major, dev->minor);
	else if (dev_dir(dev, dir, sizeof(dir)) < 0)
		return -ENAMETOOLONG;
	else
		n = snprintf(out, cap, "%s/%s", dir, attrs[leaf]);
	return n < 0 || (size_t)n >= cap ? -ENAMETOOLONG : 0;
}

/* What leaf @leaf reads as: a link target or the attribute text. */
static int leaf_text(const struct class_dev *dev, int leaf, char *out,
		     size_t cap)
{
	char dir[CLASS_DEV_PATH_MAX];
	int used;
	int n;

	if (dev_dir(dev, dir, sizeof(dir)) < 0)
		return -ENAMETOOLONG;
	switch (leaf)
	{
	case LEAF_CLASS_LINK:
	case LEAF_DEVNUM_LINK:
		/* Both links sit two levels below /sys. */
		n = snprintf(out, cap, "../../%s", dir);
		break;
	case LEAF_DEV:
		n = snprintf(out, cap, "%u:%u\n", dev->major, dev->minor);
		break;
	case LEAF_UEVENT:
		n = snprintf(out, cap, "MAJOR=%u\nMINOR=%u\nDEVNAME=%s\n",
			     dev->major, dev->minor, dev->devname);
		break;
	case LEAF_DEVICE:
		/* From <parent>/<cls>/<name> up past the parent and back in. */
		n = snprintf(out, cap, "../../../%s", parent_name(dev));
		break;
	case LEAF_BUS_DEVICE:
		/* bus/<bus>/devices/<x> sits three levels below /sys. */
		n = snprintf(out, cap, "../../../devices/%s", dev->parent);
		break;
	default:
		/* A subsystem link: up from its directory to /sys. */
		used = up_dirs(out, cap, leaf == LEAF_SUBSYSTEM ? depth(dir) :
				 depth(dev->parent) + 1);
		if (used < 0)
			return used;
		if (leaf == LEAF_SUBSYSTEM)
			n = snprintf(out + used, cap - used, "class/%s", dev->cls);
		else
			n = snprintf(out + used, cap - used, "bus/%s", dev->bus);
		if (n >= 0)
			n += used;
		break;
	}
	return n < 0 || (size_t)n >= cap ? -ENAMETOOLONG : n;
}

/*
 * When @rel is a directory above @path, the component of @path just below
 * it; *last tells whether that component ends @path.
 */
static int below(const char *path, const char *rel, const char **next,
		 size_t *len, int *last)
{
	size_t rlen = strlen(rel);
	const char *p;
	const char *slash;

	if (rlen == 0)
		p = path;
	else if (strncmp(path, rel, rlen) == 0 && path[rlen] == '/')
		p = path + rlen + 1;
	else
		return 0;
	slash = strchr(p, '/');
	*next = p;
	*len = slash ? (size_t)(slash - p) : strlen(p);
	*last = !slash;
	return 1;
}

int sysfs_class_lookup(const char *rel, struct sysfs_class_hit *hit)
{
	const struct class_dev *dev;
	char path[CLASS_DEV_PATH_MAX];
	unsigned char type;
	int leaf;
	int ret = -ENOENT;

	mutex_lock(&class_dev_lock);
	for (dev = class_devs; dev && ret == -ENOENT; dev = dev->next)
	{
		for (leaf = 0; leaf < LEAF_COUNT; leaf++)
		{
			if (leaf_path(dev, leaf, path, sizeof(path), &type) != 0 ||
			    strcmp(path, rel) != 0)
				continue;
			hit->link = type == DT_LNK;
			ret = leaf_text(dev, leaf, hit->text, sizeof(hit->text));
			if (ret >= 0)
			{
				hit->len = (size_t)ret;
				ret = 0;
			}
			break;
		}
	}
	mutex_unlock(&class_dev_lock);
	return ret;
}

int sysfs_class_has_children(const char *rel)
{
	const struct class_dev *dev;
	char path[CLASS_DEV_PATH_MAX];
	const char *next;
	unsigned char type;
	size_t len;
	int last;
	int leaf;
	int found = 0;

	mutex_lock(&class_dev_lock);
	for (dev = class_devs; dev && !found; dev = dev->next)
	{
		for (leaf = 0; leaf < LEAF_COUNT && !found; leaf++)
		{
			if (leaf_path(dev, leaf, path, sizeof(path), &type) == 0)
				found = below(path, rel, &next, &len, &last);
		}
	}
	mutex_unlock(&class_dev_lock);
	return found;
}

int sysfs_class_collect(const char *rel, struct vfs_dirent *entries, int max,
			int n)
{
	const struct class_dev *dev;
	char path[CLASS_DEV_PATH_MAX];
	const char *next;
	unsigned char type;
	size_t len;
	int last;
	int leaf;

	mutex_lock(&class_dev_lock);
	for (dev = class_devs; dev; dev = dev->next)
	{
		for (leaf = 0; leaf < LEAF_COUNT; leaf++)
		{
			if (leaf_path(dev, leaf, path, sizeof(path), &type) != 0 ||
			    !below(path, rel, &next, &len, &last))
				continue;
			n = sysfs_add_dirent(entries, max, n, next, len,
					     last ? type : DT_DIR);
		}
	}
	mutex_unlock(&class_dev_lock);
	return n;
}

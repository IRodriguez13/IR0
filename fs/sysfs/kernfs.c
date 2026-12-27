/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: kernfs.c
 * Description: The /sys tree (Linux kernfs, kobject_add() and the sysfs
 * file and link calls): directories for kobjects and attribute groups,
 * text and binary attribute files, and links. Subsystems build it in
 * process context; sysfs serves it by path.
 */

#include "kernfs.h"

#include <fs/vfs.h>
#include <ir0/atomic.h>
#include <ir0/errno.h>
#include <ir0/fsnotify.h>
#include <ir0/kmem.h>
#include <ir0/kobject.h>
#include <ir0/mutex.h>
#include <ir0/net_namespace.h>
#include <ir0/poll.h>
#include <ir0/pseudo_fs.h>
#include <ir0/vfs_file.h>
#include <ir0/wait.h>
#include <string.h>

/* Links followed while resolving one path (Linux's MAXSYMLINKS is 40). */
#define KERNFS_MAX_LINKS 16
#define KERNFS_MAX_DEPTH 32

enum kernfs_type
{
	KERNFS_DIR,
	KERNFS_FILE,
	KERNFS_BIN,
	KERNFS_LINK,
};

struct kernfs_node
{
	char *name;
	enum kernfs_type type;
	uint16_t mode;
	struct kernfs_node *parent;
	struct kernfs_node *children;	/* in creation order */
	struct kernfs_node *next;
	/* A directory's kobject, or the kobject a file or group belongs to. */
	struct kobject *kobj;
	const struct attribute *attr;
	const struct bin_attribute *bin;
	struct kernfs_node *target;	/* a link's */
	const void *ns;			/* seen from this namespace; NULL: from any */
	atomic_t event;			/* sysfs_notify() bumps this (Linux kernfs) */
	wait_queue_head_t poll;		/* pollers of that event */
};

static DEFINE_MUTEX(kernfs_lock);
static struct kernfs_node kernfs_root = { .name = "", .type = KERNFS_DIR, .mode = 0555 };

static int kernfs_resolve(const char *rel, const void *ns, bool follow,
			  struct kernfs_node **out);

static struct kobject top_kernel, top_firmware, top_devices, top_bus, top_class, top_dev,
	top_block, top_fs;
struct kobject *const kernel_kobj = &top_kernel;
struct kobject *const firmware_kobj = &top_firmware;
struct kobject *const devices_kobj = &top_devices;
struct kobject *const bus_kobj = &top_bus;
struct kobject *const class_kobj = &top_class;
struct kobject *const dev_kobj = &top_dev;
struct kobject *const block_kobj = &top_block;
struct kobject *const fs_kobj = &top_fs;

/* Is @kn there for who looks from namespace @ns? */
static bool kernfs_visible(const struct kernfs_node *kn, const void *ns)
{
	return !kn->ns || kn->ns == ns;
}

static struct kernfs_node *kernfs_child(const struct kernfs_node *dir, const char *name,
					size_t len, const void *ns)
{
	struct kernfs_node *kn;

	for (kn = dir->children; kn; kn = kn->next)
	{
		if (kernfs_visible(kn, ns) && strncmp(kn->name, name, len) == 0 &&
		    kn->name[len] == '\0')
			return kn;
	}
	return NULL;
}

static char *kernfs_name_dup(const char *name)
{
	size_t len = strlen(name) + 1;
	char *copy = kmalloc(len);

	return copy ? memcpy(copy, name, len) : NULL;
}

/*
 * A new node @name in @dir, seen from @ns (NULL: from any); NULL if the
 * name is taken or memory is short.
 */
static struct kernfs_node *kernfs_new(struct kernfs_node *dir, const char *name,
				      enum kernfs_type type, uint16_t mode, const void *ns)
{
	struct kernfs_node *kn;
	struct kernfs_node **link;
	size_t len = strlen(name);

	if (!len || strchr(name, '/') || kernfs_child(dir, name, len, ns))
		return NULL;
	kn = kmalloc(sizeof(*kn));
	if (!kn)
		return NULL;
	kn->name = kernfs_name_dup(name);
	if (!kn->name)
	{
		kfree(kn);
		return NULL;
	}
	kn->type = type;
	kn->mode = mode;
	kn->parent = dir;
	kn->ns = ns;
	init_waitqueue_head(&kn->poll);
	for (link = &dir->children; *link; link = &(*link)->next)
		;
	*link = kn;
	return kn;
}

static bool kernfs_within(const struct kernfs_node *kn, const struct kernfs_node *top)
{
	for (; kn; kn = kn->parent)
	{
		if (kn == top)
			return true;
	}
	return false;
}

static void kernfs_unlink(struct kernfs_node *kn)
{
	struct kernfs_node **link;

	for (link = &kn->parent->children; *link; link = &(*link)->next)
	{
		if (*link == kn)
		{
			*link = kn->next;
			return;
		}
	}
}

static void kernfs_free(struct kernfs_node *kn)
{
	while (kn->children)
	{
		struct kernfs_node *child = kn->children;

		kn->children = child->next;
		kernfs_free(child);
	}
	if (kn->type == KERNFS_DIR && kn->kobj && kn->kobj->kn == kn)
		kn->kobj->kn = NULL;
	wake_up_pollfree(&kn->poll);
	kfree(kn->name);
	kfree(kn);
}

/* Remove every link below @dir that points into @gone. */
static void kernfs_drop_links(struct kernfs_node *dir, const struct kernfs_node *gone)
{
	struct kernfs_node *kn = dir->children;

	while (kn)
	{
		struct kernfs_node *next = kn->next;

		if (kn->type == KERNFS_LINK && kernfs_within(kn->target, gone))
		{
			kernfs_unlink(kn);
			kernfs_free(kn);
		}
		else if (kn->type == KERNFS_DIR && kn != gone)
			kernfs_drop_links(kn, gone);
		kn = next;
	}
}

static void kernfs_remove_locked(struct kernfs_node *kn)
{
	kernfs_unlink(kn);
	kernfs_drop_links(&kernfs_root, kn);
	kernfs_free(kn);
}

static int kobject_add_locked(struct kobject *kobj, struct kobject *parent, const char *name);

/* The top directories exist before anything is added below them. */
static void kernfs_roots_locked(void)
{
	static bool done;

	if (done)
		return;
	done = true;
	(void)kobject_add_locked(&top_block, NULL, "block");
	(void)kobject_add_locked(&top_bus, NULL, "bus");
	(void)kobject_add_locked(&top_class, NULL, "class");
	(void)kobject_add_locked(&top_dev, NULL, "dev");
	(void)kobject_add_locked(&top_devices, NULL, "devices");
	(void)kobject_add_locked(&top_firmware, NULL, "firmware");
	(void)kobject_add_locked(&top_fs, NULL, "fs");
	(void)kobject_add_locked(&top_kernel, NULL, "kernel");
}

static int kobject_add_locked(struct kobject *kobj, struct kobject *parent, const char *name)
{
	struct kernfs_node *dir = parent ? parent->kn : &kernfs_root;
	struct kernfs_node *kn;

	if (!kobj || !name || kobj->kn || !dir)
		return -EINVAL;
	kn = kernfs_new(dir, name, KERNFS_DIR, 0755, kobj->ns);
	if (!kn)
		return kernfs_child(dir, name, strlen(name), kobj->ns) ? -EEXIST : -ENOMEM;
	kn->kobj = kobj;
	kobj->kn = kn;
	kobj->name = kn->name;
	kobj->parent = parent;
	return 0;
}

int kobject_add(struct kobject *kobj, struct kobject *parent, const char *name)
{
	int ret;

	mutex_lock(&kernfs_lock);
	kernfs_roots_locked();
	ret = kobject_add_locked(kobj, parent, name);
	mutex_unlock(&kernfs_lock);
	return ret;
}

struct kobject *kobject_create_and_add(const char *name, struct kobject *parent)
{
	struct kernfs_node *dir;
	struct kernfs_node *kn;
	struct kobject *kobj;

	mutex_lock(&kernfs_lock);
	kernfs_roots_locked();
	dir = parent ? parent->kn : &kernfs_root;
	kn = dir && name ? kernfs_child(dir, name, strlen(name), NULL) : NULL;
	if (kn)
	{
		kobj = kn->type == KERNFS_DIR && kn->kobj && kn->kobj->kn == kn ? kn->kobj : NULL;
		mutex_unlock(&kernfs_lock);
		return kobj;
	}
	kobj = kmalloc(sizeof(*kobj));
	if (kobj && kobject_add_locked(kobj, parent, name))
	{
		kfree(kobj);
		kobj = NULL;
	}
	mutex_unlock(&kernfs_lock);
	return kobj;
}

void kobject_del(struct kobject *kobj)
{
	if (!kobj)
		return;
	mutex_lock(&kernfs_lock);
	if (kobj->kn)
		kernfs_remove_locked(kobj->kn);
	kobj->kn = NULL;
	mutex_unlock(&kernfs_lock);
}

/* The nodes below @dir that link to @target and are named @old. */
static int kernfs_rename_links(struct kernfs_node *dir, const struct kernfs_node *target,
			       const char *old, const char *name)
{
	struct kernfs_node *kn;
	char *copy;
	int ret = 0;

	for (kn = dir->children; kn && !ret; kn = kn->next)
	{
		if (kn->type == KERNFS_DIR)
			ret = kernfs_rename_links(kn, target, old, name);
		if (kn->type != KERNFS_LINK || kn->target != target ||
		    strcmp(kn->name, old) != 0)
			continue;
		copy = kernfs_name_dup(name);
		if (!copy)
			return -ENOMEM;
		kfree(kn->name);
		kn->name = copy;
	}
	return ret;
}

int kobject_rename(struct kobject *kobj, const char *name)
{
	struct kernfs_node *kn;
	char *copy;
	char *old;
	int ret = 0;

	if (!kobj || !name || !name[0] || strchr(name, '/'))
		return -EINVAL;
	copy = kernfs_name_dup(name);
	if (!copy)
		return -ENOMEM;
	mutex_lock(&kernfs_lock);
	kn = kobj->kn;
	if (!kn)
		ret = -ENOENT;
	else if (kernfs_child(kn->parent, name, strlen(name), kobj->ns))
		ret = -EEXIST;
	if (ret)
	{
		mutex_unlock(&kernfs_lock);
		kfree(copy);
		return ret;
	}
	old = kn->name;
	kn->name = copy;
	kobj->name = copy;
	ret = kernfs_rename_links(&kernfs_root, kn, old, name);
	mutex_unlock(&kernfs_lock);
	kfree(old);
	return ret;
}

static int kernfs_add_file(struct kernfs_node *dir, struct kobject *owner,
			   const struct attribute *attr, const struct bin_attribute *bin,
			   uint16_t mode)
{
	struct kernfs_node *kn = kernfs_new(dir, attr ? attr->name : bin->name,
					    attr ? KERNFS_FILE : KERNFS_BIN, mode, NULL);

	if (!kn)
		return -EEXIST;
	kn->kobj = owner;
	kn->attr = attr;
	kn->bin = bin;
	return 0;
}

int sysfs_create_file(struct kobject *kobj, const struct attribute *attr)
{
	int ret;

	if (!kobj || !attr)
		return -EINVAL;
	mutex_lock(&kernfs_lock);
	kernfs_roots_locked();
	ret = kobj->kn ? kernfs_add_file(kobj->kn, kobj, attr, NULL, attr->mode) : -ENOENT;
	mutex_unlock(&kernfs_lock);
	return ret;
}

int sysfs_create_bin_file(struct kobject *kobj, const struct bin_attribute *attr)
{
	int ret;

	if (!kobj || !attr)
		return -EINVAL;
	mutex_lock(&kernfs_lock);
	kernfs_roots_locked();
	ret = kobj->kn ? kernfs_add_file(kobj->kn, kobj, NULL, attr, attr->mode) : -ENOENT;
	mutex_unlock(&kernfs_lock);
	return ret;
}

int sysfs_create_group(struct kobject *kobj, const struct attribute_group *grp)
{
	struct kernfs_node *dir;
	unsigned int i;
	int ret = 0;

	if (!kobj || !grp)
		return -EINVAL;
	mutex_lock(&kernfs_lock);
	kernfs_roots_locked();
	dir = kobj->kn;
	if (dir && grp->name)
	{
		dir = kernfs_new(kobj->kn, grp->name, KERNFS_DIR, 0755, NULL);
		if (dir)
			dir->kobj = kobj;
	}
	if (!dir)
		ret = kobj->kn ? -EEXIST : -ENOENT;
	for (i = 0; !ret && grp->attrs && grp->attrs[i]; i++)
	{
		const struct attribute *attr = grp->attrs[i];
		uint16_t mode = grp->is_visible ? grp->is_visible(kobj, attr) : attr->mode;

		if (mode)
			ret = kernfs_add_file(dir, kobj, attr, NULL, mode);
	}
	for (i = 0; !ret && grp->bin_attrs && grp->bin_attrs[i]; i++)
		ret = kernfs_add_file(dir, kobj, NULL, grp->bin_attrs[i], grp->bin_attrs[i]->mode);
	mutex_unlock(&kernfs_lock);
	return ret;
}

int sysfs_create_link(struct kobject *kobj, struct kobject *target, const char *name)
{
	struct kernfs_node *kn;
	int ret = 0;

	if (!kobj || !target || !name)
		return -EINVAL;
	mutex_lock(&kernfs_lock);
	kernfs_roots_locked();
	if (!kobj->kn || !target->kn)
		ret = -ENOENT;
	/* Who sees the target sees the link. */
	else if (!(kn = kernfs_new(kobj->kn, name, KERNFS_LINK, 0777, target->ns)))
		ret = -EEXIST;
	else
		kn->target = target->kn;
	mutex_unlock(&kernfs_lock);
	return ret;
}

/*
 * The absolute /sys path of @kn, for inotify. Links are not followed:
 * the node already is the target. Under the lock.
 */
static int kernfs_abs_path(const struct kernfs_node *kn, char *buf, size_t sz)
{
	const struct kernfs_node *chain[KERNFS_MAX_DEPTH];
	int n = 0;
	int i;
	size_t used = 4;

	if (sz < 5)
		return -ENAMETOOLONG;
	memcpy(buf, "/sys", 4);
	for (; kn && kn != &kernfs_root; kn = kn->parent)
	{
		if (n == KERNFS_MAX_DEPTH)
			return -ENAMETOOLONG;
		chain[n++] = kn;
	}
	for (i = n - 1; i >= 0; i--)
	{
		size_t len = strlen(chain[i]->name);

		if (used + 1 + len >= sz)
			return -ENAMETOOLONG;
		buf[used++] = '/';
		memcpy(buf + used, chain[i]->name, len);
		used += len;
	}
	buf[used] = '\0';
	return 0;
}

/*
 * Linux sysfs_notify(): bump the attribute's event, wake pollers, and
 * report IN_MODIFY. @dir NULL: @attr sits in @kobj's directory.
 */
void sysfs_notify(struct kobject *kobj, const char *dir, const char *attr)
{
	struct kernfs_node *kn;
	char *path;
	int ret;

	if (!kobj || !attr)
		return;
	path = kmalloc(IR0_VFS_PATH_MAX);
	mutex_lock(&kernfs_lock);
	kn = kobj->kn;
	if (kn && dir)
		kn = kernfs_child(kn, dir, strlen(dir), NULL);
	if (kn && kn->type == KERNFS_DIR)
		kn = kernfs_child(kn, attr, strlen(attr), NULL);
	else
		kn = NULL;
	if (!kn || (kn->type != KERNFS_FILE && kn->type != KERNFS_BIN))
	{
		mutex_unlock(&kernfs_lock);
		kfree(path);
		return;
	}
	atomic_add(1, &kn->event);
	wake_up_poll(&kn->poll, POLLPRI | POLLERR);
	ret = path ? kernfs_abs_path(kn, path, IR0_VFS_PATH_MAX) : -ENOMEM;
	mutex_unlock(&kernfs_lock);
	if (ret == 0)
		fsnotify_change(path, NULL, IN_MODIFY);
	kfree(path);
}

/* Path below /sys. 0 and @rel filled, or -ENOENT. */
static int kernfs_sys_rel(const char *path, char *rel, size_t rel_sz)
{
	size_t len;

	if (!path || strncmp(path, "/sys", 4) != 0)
		return -ENOENT;
	if (path[4] != '\0' && path[4] != '/')
		return -ENOENT;
	path += 4;
	while (path[0] == '/')
		path++;
	len = strlen(path);
	while (len > 0 && path[len - 1] == '/')
		len--;
	if (len >= rel_sz)
		return -ENAMETOOLONG;
	memcpy(rel, path, len);
	rel[len] = '\0';
	return 0;
}

int vfs_sysfs_attr_file(const char *path)
{
	char rel[256];
	struct kernfs_node *kn;
	int ret;

	if (kernfs_sys_rel(path, rel, sizeof(rel)) != 0 || !rel[0])
		return 0;
	mutex_lock(&kernfs_lock);
	ret = kernfs_resolve(rel, current_net(), true, &kn);
	ret = ret == 0 && (kn->type == KERNFS_FILE || kn->type == KERNFS_BIN);
	mutex_unlock(&kernfs_lock);
	return ret;
}

void vfs_sysfs_file_opened(struct vfs_file *vf)
{
	char rel[256];
	struct kernfs_node *kn;

	if (!vf || kernfs_sys_rel(vf->path, rel, sizeof(rel)) != 0 || !rel[0])
		return;
	mutex_lock(&kernfs_lock);
	if (kernfs_resolve(rel, current_net(), true, &kn) == 0 &&
	    (kn->type == KERNFS_FILE || kn->type == KERNFS_BIN))
		vf->poll_event = (unsigned long)atomic_read(&kn->event);
	mutex_unlock(&kernfs_lock);
}

void vfs_sysfs_file_read(struct vfs_file *vf)
{
	vfs_sysfs_file_opened(vf);
}

unsigned int vfs_sysfs_poll(struct file *f, struct vfs_file *vf,
			    struct poll_table_struct *pt)
{
	char rel[256];
	struct kernfs_node *kn;
	unsigned int mask = POLL_READABLE | POLL_WRITABLE;
	unsigned long event;

	if (!vf || kernfs_sys_rel(vf->path, rel, sizeof(rel)) != 0 || !rel[0])
		return mask;
	mutex_lock(&kernfs_lock);
	if (kernfs_resolve(rel, current_net(), true, &kn) != 0 ||
	    (kn->type != KERNFS_FILE && kn->type != KERNFS_BIN))
	{
		mutex_unlock(&kernfs_lock);
		return mask;
	}
	poll_wait(f, &kn->poll, pt);
	event = (unsigned long)atomic_read(&kn->event);
	mutex_unlock(&kernfs_lock);
	if (vf->poll_event != event)
		mask |= POLLERR | POLLPRI;
	return mask;
}

void sysfs_remove_link(struct kobject *kobj, const char *name)
{
	struct kernfs_node *kn;

	if (!kobj || !name)
		return;
	mutex_lock(&kernfs_lock);
	kn = kobj->kn ? kernfs_child(kobj->kn, name, strlen(name), NULL) : NULL;
	if (kn && kn->type == KERNFS_LINK)
		kernfs_remove_locked(kn);
	mutex_unlock(&kernfs_lock);
}

/* --- by path, for sysfs's file operations --- */

/*
 * The node at @rel, following links on the way and, with @follow, at the
 * end too, as seen from namespace @ns. Under the lock.
 */
static int kernfs_resolve(const char *rel, const void *ns, bool follow,
			  struct kernfs_node **out)
{
	struct kernfs_node *kn = &kernfs_root;
	unsigned int links = 0;

	kernfs_roots_locked();
	while (*rel)
	{
		const char *slash = strchr(rel, '/');
		size_t len = slash ? (size_t)(slash - rel) : strlen(rel);
		bool last;

		while (slash && slash[1] == '/')
			slash++;
		last = !slash || !slash[1];
		if (len == 0 || (len == 1 && rel[0] == '.'))
			;
		else if (len == 2 && rel[0] == '.' && rel[1] == '.')
			kn = kn->parent ? kn->parent : kn;
		else
		{
			if (kn->type != KERNFS_DIR)
				return -ENOTDIR;
			kn = kernfs_child(kn, rel, len, ns);
			if (!kn)
				return -ENOENT;
			while (kn->type == KERNFS_LINK && (!last || follow))
			{
				if (++links > KERNFS_MAX_LINKS)
					return -ELOOP;
				kn = kn->target;
			}
		}
		if (!slash)
			break;
		rel = slash + 1;
	}
	*out = kn;
	return 0;
}

int kernfs_path_stat(const char *rel, const void *ns, stat_t *st)
{
	struct kernfs_node *kn;
	int ret;

	mutex_lock(&kernfs_lock);
	ret = kernfs_resolve(rel, ns, false, &kn);
	if (!ret)
	{
		memset(st, 0, sizeof(*st));
		switch (kn->type)
		{
		case KERNFS_DIR:
			st->st_mode = S_IFDIR | kn->mode;
			st->st_nlink = 2;
			break;
		case KERNFS_LINK:
			st->st_mode = S_IFLNK | 0777;
			st->st_nlink = 1;
			break;
		case KERNFS_FILE:
			/* Linux reports a page for every text attribute. */
			st->st_mode = S_IFREG | kn->mode;
			st->st_nlink = 1;
			st->st_size = SYSFS_ATTR_SIZE;
			break;
		case KERNFS_BIN:
			st->st_mode = S_IFREG | kn->mode;
			st->st_nlink = 1;
			st->st_size = (off_t)kn->bin->size;
			break;
		}
		pseudo_fs_stat_now(st);
	}
	mutex_unlock(&kernfs_lock);
	return ret;
}

int kernfs_path_readdir(const char *rel, const void *ns, struct vfs_dirent *entries, int max)
{
	struct kernfs_node *kn;
	int n = 0;
	int ret;

	mutex_lock(&kernfs_lock);
	ret = kernfs_resolve(rel, ns, true, &kn);
	if (!ret && kn->type != KERNFS_DIR)
		ret = -ENOTDIR;
	if (!ret)
	{
		for (kn = kn->children; kn && n < max; kn = kn->next)
		{
			size_t len = strlen(kn->name);

			if (len >= sizeof(entries[n].name) || !kernfs_visible(kn, ns))
				continue;
			memcpy(entries[n].name, kn->name, len + 1);
			entries[n].type = kn->type == KERNFS_DIR ? DT_DIR :
					  kn->type == KERNFS_LINK ? DT_LNK : DT_REG;
			n++;
		}
	}
	mutex_unlock(&kernfs_lock);
	return ret ? ret : n;
}

int kernfs_path_read(const char *rel, const void *ns, void *buf, size_t count, size_t *done, off_t offset)
{
	struct kernfs_node *kn;
	char *page = NULL;
	ssize_t len;
	int ret;

	*done = 0;
	if (offset < 0)
		return -EINVAL;
	mutex_lock(&kernfs_lock);
	ret = kernfs_resolve(rel, ns, true, &kn);
	if (!ret && kn->type == KERNFS_DIR)
		ret = -EISDIR;
	if (!ret && kn->type == KERNFS_BIN)
	{
		len = kn->bin->read ? kn->bin->read(kn->kobj, kn->bin, buf, offset, count) : -EIO;
		if (len < 0)
			ret = (int)len;
		else
			*done = (size_t)len;
		mutex_unlock(&kernfs_lock);
		return ret;
	}
	if (!ret && (!kn->attr->show || !(kn->mode & 0444)))
		ret = -EACCES;
	if (!ret && !(page = kmalloc(SYSFS_ATTR_SIZE)))
		ret = -ENOMEM;
	if (!ret)
	{
		/* Like Linux, the whole text is made again for each read. */
		len = kn->attr->show(kn->kobj, kn->attr, page);
		if (len < 0)
			ret = (int)len;
		else if (len > SYSFS_ATTR_SIZE)
			ret = -EIO;
		else if ((size_t)offset < (size_t)len)
		{
			*done = (size_t)len - (size_t)offset < count ? (size_t)len - (size_t)offset : count;
			memcpy(buf, page + offset, *done);
		}
	}
	mutex_unlock(&kernfs_lock);
	kfree(page);
	return ret;
}

int kernfs_path_write(const char *rel, const void *ns, const void *buf, size_t count, size_t *done,
		      off_t offset)
{
	struct kernfs_node *kn;
	ssize_t len;
	int ret;

	*done = 0;
	mutex_lock(&kernfs_lock);
	ret = kernfs_resolve(rel, ns, true, &kn);
	if (!ret && kn->type == KERNFS_DIR)
		ret = -EISDIR;
	else if (!ret && (kn->type != KERNFS_FILE || !kn->attr->store || !(kn->mode & 0222)))
		ret = -EACCES;
	/* Linux takes a whole value in one write from the start. */
	else if (!ret && (offset != 0 || count >= SYSFS_ATTR_SIZE))
		ret = -EINVAL;
	if (!ret)
	{
		len = kn->attr->store(kn->kobj, kn->attr, buf, count);
		if (len < 0)
			ret = (int)len;
		else
			*done = (size_t)len;
	}
	mutex_unlock(&kernfs_lock);
	return ret;
}

/* The names from /sys down to @kn, root first. */
static int kernfs_chain(struct kernfs_node *kn, struct kernfs_node **chain)
{
	int n = 0;
	int i;

	for (; kn && kn != &kernfs_root; kn = kn->parent)
	{
		if (n == KERNFS_MAX_DEPTH)
			return -ENAMETOOLONG;
		chain[n++] = kn;
	}
	for (i = 0; i < n / 2; i++)
	{
		struct kernfs_node *t = chain[i];

		chain[i] = chain[n - 1 - i];
		chain[n - 1 - i] = t;
	}
	return n;
}

/* The link's target relative to its directory, as Linux writes it. */
int kernfs_path_readlink(const char *rel, const void *ns, char *buf, size_t buflen)
{
	struct kernfs_node *from[KERNFS_MAX_DEPTH];
	struct kernfs_node *to[KERNFS_MAX_DEPTH];
	char text[512];
	struct kernfs_node *kn;
	size_t used = 0;
	int nf;
	int nt;
	int common = 0;
	int i;
	int ret;

	if (!buflen)
		return -EINVAL;
	mutex_lock(&kernfs_lock);
	ret = kernfs_resolve(rel, ns, false, &kn);
	if (!ret && kn->type != KERNFS_LINK)
		ret = -EINVAL;
	if (!ret)
	{
		nf = kernfs_chain(kn->parent, from);
		nt = kernfs_chain(kn->target, to);
		if (nf < 0 || nt < 0)
			ret = -ENAMETOOLONG;
		/* As Linux, the common ancestor is above the target: its name shows. */
		while (!ret && common < nf && common + 1 < nt && from[common] == to[common])
			common++;
		for (i = common; !ret && i < nf; i++)
		{
			if (used + 3 >= sizeof(text))
				ret = -ENAMETOOLONG;
			else
			{
				memcpy(text + used, "../", 3);
				used += 3;
			}
		}
		for (i = common; !ret && i < nt; i++)
		{
			size_t len = strlen(to[i]->name);

			if (used + len + 1 >= sizeof(text))
				ret = -ENAMETOOLONG;
			else
			{
				memcpy(text + used, to[i]->name, len);
				used += len;
				if (i + 1 < nt)
					text[used++] = '/';
			}
		}
		if (!ret && used && text[used - 1] == '/')
			used--;
	}
	mutex_unlock(&kernfs_lock);
	if (ret)
		return ret;
	/* NUL-terminated, truncated to @buflen; the full length returns. */
	memcpy(buf, text, used < buflen - 1 ? used : buflen - 1);
	buf[used < buflen - 1 ? used : buflen - 1] = '\0';
	return (int)used;
}

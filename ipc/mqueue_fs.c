/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: mqueue_fs.c
 * Description: The mqueue filesystem (Linux mqueue_fs_type), usually at
 *              /dev/mqueue: one file per POSIX message queue of the IPC
 *              namespace of the task that mounted it. Reading a file
 *              gives the queue's status; open(O_CREAT) makes a queue with
 *              the default limits and unlink(2) is mq_unlink(3).
 */

#include <fs/vfs.h>
#include "mqueue.h"
#include "util.h"
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/libfs.h>
#include <ir0/statfs.h>
#include <string.h>

/* One mount: its backend key and the namespace it shows, referenced. */
struct mqueue_mount
{
	struct mqueue_mount *next;
	struct ipc_namespace *ns;
	char key[];
};

/* Every mount; the VFS calls in here under its fs-op lock. */
static struct mqueue_mount *mqueue_mounts;

/*
 * The mount @path is in and the queue name in it ("" for the root):
 * NULL for no mount, or *@name NULL below the root, where nothing is.
 */
static struct mqueue_mount *mqueue_resolve(const char *path, const char **name)
{
	struct mqueue_mount *m;
	size_t len;

	for (m = mqueue_mounts; m; m = m->next)
	{
		len = strlen(m->key);
		if (strncmp(path, m->key, len) != 0 ||
		    (path[len] && path[len] != '/'))
			continue;
		*name = path[len] ? path + len + 1 : path + len;
		if (strchr(*name, '/'))
			*name = NULL;
		return m;
	}
	return NULL;
}

static int mqueue_stat(struct inode *inode, stat_t *buf)
{
	const char *path = simple_name(inode);
	const char *name;
	struct mqueue_mount *m = mqueue_resolve(path, &name);

	if (!m || !name)
		return -ENOENT;
	return mq_ns_stat(m->ns, name, buf);
}

/* The queues are all in the root: @dir is it. */
static int mqueue_create(struct inode *dir, const char *name, mode_t mode)
{
	const char *root;
	struct mqueue_mount *m = mqueue_resolve(simple_name(dir), &root);

	return m ? mq_ns_create(m->ns, name, mode) : -ENOENT;
}

static int mqueue_unlink(struct inode *dir, const char *name)
{
	const char *root;
	struct mqueue_mount *m = mqueue_resolve(simple_name(dir), &root);

	return m ? mq_ns_unlink(m->ns, name) : -ENOENT;
}

struct mqueue_dir
{
	struct vfs_dirent *entries;
	int max;
	int n;
};

static int mqueue_emit(void *ctx, const char *name)
{
	struct mqueue_dir *d = ctx;
	struct vfs_dirent *e;

	if (d->n >= d->max)
		return 1;
	e = &d->entries[d->n++];
	memset(e, 0, sizeof(*e));
	strncpy(e->name, name, sizeof(e->name) - 1);
	e->type = DT_REG;
	return 0;
}

static int mqueue_readdir(struct inode *inode, struct vfs_dirent *entries,
			  int max)
{
	const char *path = simple_name(inode);
	struct mqueue_dir d = { .entries = entries, .max = max, .n = 0 };
	const char *name;
	struct mqueue_mount *m = mqueue_resolve(path, &name);

	if (!m || !name)
		return -ENOENT;
	if (name[0])
		return -ENOTDIR;
	(void)mq_ns_list(m->ns, mqueue_emit, &d);
	return d.n;
}

static int mqueue_read(struct inode *inode, void *buf, size_t count,
		       size_t *bytes_read, off_t offset)
{
	const char *path = simple_name(inode);
	const char *name;
	struct mqueue_mount *m = mqueue_resolve(path, &name);

	*bytes_read = 0;
	if (!m || !name)
		return -ENOENT;
	if (!name[0])
		return -EISDIR;
	return mq_ns_read(m->ns, name, buf, count, bytes_read, offset);
}

static int mqueue_setattr(struct inode *inode, const struct iattr *ia)
{
	const char *name;
	struct mqueue_mount *m = mqueue_resolve(simple_name(inode), &name);
	int ret = 0;

	if (!m || !name)
		return -ENOENT;
	if (ia->ia_valid & (ATTR_ATIME | ATTR_MTIME))
		return -ENOSYS;
	if (!name[0])
		return -EPERM;
	if (ia->ia_valid & (ATTR_UID | ATTR_GID))
		ret = mq_ns_chown(m->ns, name,
				  ia->ia_valid & ATTR_UID ? ia->ia_uid : (uid_t)-1,
				  ia->ia_valid & ATTR_GID ? ia->ia_gid : (gid_t)-1);
	if (ret == 0 && (ia->ia_valid & ATTR_MODE))
		ret = mq_ns_chmod(m->ns, name, ia->ia_mode);
	return ret;
}

static const struct vfs_inode_ops mqueue_inode_ops = {
	.lookup = simple_name_lookup,
	.open_inode = simple_name_open_inode,
	.release = simple_name_release,
	.stat = mqueue_stat,
	.setattr = mqueue_setattr,
	.create = mqueue_create,
	.unlink = mqueue_unlink,
	.readdir = mqueue_readdir,
	.read = mqueue_read,
};

static struct vfs_ops mqueue_ops = {
	.iops = &mqueue_inode_ops,
};

/* Linux mq_get_tree(): a mount shows the mounter's IPC namespace. */
static int mqueue_mount(const char *dev, const char *dir)
{
	struct mqueue_mount *m = kmalloc(sizeof(*m) + strlen(dir) + 1);

	(void)dev;
	if (!m)
		return -ENOMEM;
	strcpy(m->key, dir);
	m->ns = current_ipc_ns();
	get_ipc_ns(m->ns);
	m->next = mqueue_mounts;
	mqueue_mounts = m;
	return 0;
}

static int mqueue_umount(const char *dir)
{
	struct mqueue_mount **link = &mqueue_mounts;
	struct mqueue_mount *m;

	while (*link && strcmp((*link)->key, dir) != 0)
		link = &(*link)->next;
	m = *link;
	if (!m)
		return -EINVAL;
	*link = m->next;
	put_ipc_ns(m->ns);
	kfree(m);
	return 0;
}

static int mqueue_statfs(const char *path, struct ir0_statfs *buf)
{
	(void)path;
	buf->f_type = IR0_MQUEUE_MAGIC;
	buf->f_bsize = 4096;
	buf->f_frsize = 4096;
	buf->f_namelen = 255;
	return 0;
}

struct vfs_fstype mqueue_fs_type = {
	.name = "mqueue",
	.fs_flags = FS_NO_DCACHE,
	.ops = &mqueue_ops,
	.mount = mqueue_mount,
	.umount = mqueue_umount,
	.statfs = mqueue_statfs,
};

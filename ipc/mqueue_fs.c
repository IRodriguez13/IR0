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

/* The queue @inode is, "" for the root: they are all in it. */
static const char *mqueue_name(const struct inode *inode)
{
	const char *path = simple_name(inode);

	return *path ? path + 1 : path;
}

static int mqueue_stat(struct inode *inode, stat_t *buf)
{
	const char *name = mqueue_name(inode);

	return mq_ns_stat(inode->i_sb->s_fs_info, name, buf);
}

static int mqueue_create(struct inode *dir, const char *name, mode_t mode)
{
	return mq_ns_create(dir->i_sb->s_fs_info, name, mode);
}

static int mqueue_unlink(struct inode *dir, const char *name)
{
	return mq_ns_unlink(dir->i_sb->s_fs_info, name);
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
	struct mqueue_dir d = { .entries = entries, .max = max, .n = 0 };
	const char *name = mqueue_name(inode);

	if (name[0])
		return -ENOTDIR;
	(void)mq_ns_list(inode->i_sb->s_fs_info, mqueue_emit, &d);
	return d.n;
}

static int mqueue_read(struct inode *inode, void *buf, size_t count,
		       size_t *bytes_read, off_t offset)
{
	const char *name = mqueue_name(inode);

	*bytes_read = 0;
	if (!name[0])
		return -EISDIR;
	return mq_ns_read(inode->i_sb->s_fs_info, name, buf, count, bytes_read, offset);
}

static int mqueue_setattr(struct inode *inode, const struct iattr *ia)
{
	const char *name = mqueue_name(inode);
	int ret = 0;

	if (ia->ia_valid & (ATTR_ATIME | ATTR_MTIME))
		return -ENOSYS;
	if (!name[0])
		return -EPERM;
	if (ia->ia_valid & (ATTR_UID | ATTR_GID))
		ret = mq_ns_chown(inode->i_sb->s_fs_info, name,
				  ia->ia_valid & ATTR_UID ? ia->ia_uid : (uid_t)-1,
				  ia->ia_valid & ATTR_GID ? ia->ia_gid : (gid_t)-1);
	if (ret == 0 && (ia->ia_valid & ATTR_MODE))
		ret = mq_ns_chmod(inode->i_sb->s_fs_info, name, ia->ia_mode);
	return ret;
}

static const struct inode_operations mqueue_inode_ops = {
	.own_locks = true,
	.lookup = simple_name_lookup,
	.stat = mqueue_stat,
	.setattr = mqueue_setattr,
	.create = mqueue_create,
	.unlink = mqueue_unlink,
	.readdir = mqueue_readdir,
};

static const struct inode_io_operations mqueue_io_ops = {
	.own_locks = true,
	.read = mqueue_read,
};

/* Linux mq_get_tree(): a mount shows the mounter's IPC namespace. */
static int mqueue_fill_super(struct super_block *sb, const struct fs_context *fc)
{
	(void)fc;
	sb->s_fs_info = current_ipc_ns();
	get_ipc_ns(sb->s_fs_info);
	return 0;
}

static void mqueue_kill_sb(struct super_block *sb)
{
	put_ipc_ns(sb->s_fs_info);
}

static int mqueue_statfs(struct super_block *sb, struct ir0_statfs *buf)
{
	(void)sb;
	buf->f_type = IR0_MQUEUE_MAGIC;
	buf->f_bsize = 4096;
	buf->f_frsize = 4096;
	buf->f_namelen = 255;
	return 0;
}

static const struct super_operations mqueue_super_ops = {
	.open_inode = simple_name_open_inode,
	.free_inode = simple_name_release,
	.statfs = mqueue_statfs,
};

static struct user_namespace *mqueue_mount_user_ns(void)
{
	return current_ipc_ns()->ns.user_ns;
}

struct file_system_type mqueue_fs_type = {
	.name = "mqueue",
	.fs_flags = FS_NOSUID_DEFAULT | FS_NO_DCACHE,
	.s_op = &mqueue_super_ops,
	.i_op = &mqueue_inode_ops,
	.io_op = &mqueue_io_ops,
	.fill_super = mqueue_fill_super,
	.kill_sb = mqueue_kill_sb,
	.mount_user_ns = mqueue_mount_user_ns,
};

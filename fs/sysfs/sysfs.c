/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sysfs.c
 * Description: sysfs file operations over the tree subsystems build
 *              with <ir0/kobject.h> (kernfs.c). The tree is named /sys
 *              even when the mount is on another directory.
 */

#include <fs/vfs.h>
#include <ir0/errno.h>
#include <ir0/libfs.h>
#include <ir0/poll.h>
#include <ir0/net_namespace.h>
#include <ir0/open_flags.h>
#include <ir0/stat.h>
#include <ir0/statfs.h>
#include <string.h>

#include "kernfs.h"
#include "../vfs_internal.h"

#define SYS_ROOT "/sys"
#define SYS_ROOT_LEN (sizeof(SYS_ROOT) - 1)
#define SYS_PATH_MAX 256

/*
 * Linux sysfs_fs_context: a mount of sysfs shows the devices of the network
 * namespace of the task that mounted it, whoever reads it.
 */
static const void *sysfs_ns(void)
{
	struct vfs_mount *m = vfs_find_mount(SYS_ROOT);

	if (m && strcmp(m->path, SYS_ROOT) == 0 && m->sb && m->sb->s_fs_info &&
	    m->fs && strcmp(m->fs->name, "sysfs") == 0)
		return m->sb->s_fs_info;
	return current_net();
}

/* Path below /sys, trailing slashes stripped. "" is /sys itself. */
static int sysfs_rel(const char *path, char *rel, size_t rel_sz)
{
	size_t len;

	if (!path || strncmp(path, SYS_ROOT, SYS_ROOT_LEN) != 0)
		return -ENOENT;
	if (path[SYS_ROOT_LEN] != '\0' && path[SYS_ROOT_LEN] != '/')
		return -ENOENT;
	path += SYS_ROOT_LEN;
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

static int sysfs_stat(struct inode *inode, stat_t *st)
{
	const char *path = simple_name(inode);
	char rel[SYS_PATH_MAX];
	int ret;

	if (!st)
		return -EINVAL;
	ret = sysfs_rel(path, rel, sizeof(rel));
	return ret ? ret : kernfs_path_stat(rel, sysfs_ns(), st);
}

static int sysfs_readdir(struct inode *inode, struct vfs_dirent *entries, int max)
{
	const char *path = simple_name(inode);
	char rel[SYS_PATH_MAX];
	int ret = sysfs_rel(path, rel, sizeof(rel));

	return ret ? ret : kernfs_path_readdir(rel, sysfs_ns(), entries, max);
}

static int sysfs_file_read(struct inode *inode, void *buf, size_t count, size_t *done, off_t offset)
{
	const char *path = simple_name(inode);
	char rel[SYS_PATH_MAX];
	int ret = sysfs_rel(path, rel, sizeof(rel));

	*done = 0;
	return ret ? ret : kernfs_path_read(rel, sysfs_ns(), buf, count, done, offset);
}

static int sysfs_file_write(struct inode *inode, const void *buf, size_t count, size_t *done,
		       off_t offset)
{
	const char *path = simple_name(inode);
	char rel[SYS_PATH_MAX];
	int ret = sysfs_rel(path, rel, sizeof(rel));

	*done = 0;
	return ret ? ret : kernfs_path_write(rel, sysfs_ns(), buf, count, done, offset);
}

/* Attributes have no stored size; O_TRUNC is accepted and changes nothing. */
static int sysfs_truncate(struct inode *inode, size_t length)
{
	stat_t st;
	int ret = sysfs_stat(inode, &st);

	(void)length;
	if (ret)
		return ret;
	return S_ISDIR(st.st_mode) ? -EISDIR : 0;
}

static int sysfs_readlink(struct inode *inode, char *buf, size_t buflen)
{
	const char *path = simple_name(inode);
	char rel[SYS_PATH_MAX];
	int ret = sysfs_rel(path, rel, sizeof(rel));

	return ret ? ret : kernfs_path_readlink(rel, sysfs_ns(), buf, buflen);
}

static void sysfs_read_done(struct inode *inode, struct vfs_file *f)
{
	char rel[SYS_PATH_MAX];

	if (sysfs_rel(simple_name(inode), rel, sizeof(rel)) == 0)
		kernfs_file_seen(rel, sysfs_ns(), f);
}

static int sysfs_file_open(struct inode *inode, struct vfs_file *f)
{
	sysfs_read_done(inode, f);
	return 0;
}

static unsigned int sysfs_poll(struct inode *inode, struct file *file,
			       struct vfs_file *f, struct poll_table_struct *pt)
{
	char rel[SYS_PATH_MAX];

	if (sysfs_rel(simple_name(inode), rel, sizeof(rel)) != 0)
		return POLL_READABLE | POLL_WRITABLE;
	return kernfs_file_poll(rel, sysfs_ns(), file, f, pt);
}

static const struct vfs_inode_ops sysfs_inode_ops = {
	.unlocked_read = true,
	.lookup = simple_name_lookup,
	.open_inode = simple_name_open_inode,
	.release = simple_name_release,
	.stat = sysfs_stat,
	.readdir = sysfs_readdir,
	.readlink = sysfs_readlink,
	.open = sysfs_file_open,
	.poll = sysfs_poll,
	.read = sysfs_file_read,
	.read_done = sysfs_read_done,
	.write = sysfs_file_write,
	.truncate = sysfs_truncate,
};

static struct vfs_ops sysfs_ops = {
	.iops = &sysfs_inode_ops,
};

static int sysfs_mount(const char *dev, const char *dir)
{
	(void)dev;
	/* Linux mounts sysfs on any directory, not only /sys. */
	if (!dir || dir[0] != '/')
		return -EINVAL;
	return 0;
}

static int sysfs_umount(const char *dir)
{
	(void)dir;
	return -EBUSY;
}

static int sysfs_statfs(const char *path, struct ir0_statfs *buf)
{
	(void)path;
	buf->f_type = IR0_SYSFS_MAGIC;
	buf->f_bsize = 4096;
	buf->f_frsize = 4096;
	buf->f_namelen = 255;
	return 0;
}

static int sysfs_fill_super(struct super_block *sb, const char *dir)
{
	struct net *net = current_net();

	(void)dir;
	get_net(net);
	sb->s_fs_info = net;
	return 0;
}

/* The sysfs at /sys already is of the mounter's namespace: nothing is new. */
static int sysfs_test_super(struct super_block *sb)
{
	return sb->s_fs_info == current_net();
}

static void sysfs_kill_sb(struct super_block *sb)
{
	put_net(sb->s_fs_info);
	sb->s_fs_info = NULL;
}

struct vfs_fstype sysfs_fs_type = {
	.name = "sysfs",
	.fs_flags = FS_NOSUID_DEFAULT | FS_SINGLE_INSTANCE | FS_NO_DCACHE,
	.ops = &sysfs_ops,
	.mount = sysfs_mount,
	.umount = sysfs_umount,
	.statfs = sysfs_statfs,
	.fill_super = sysfs_fill_super,
	.test_super = sysfs_test_super,
	.kill_sb = sysfs_kill_sb,
};

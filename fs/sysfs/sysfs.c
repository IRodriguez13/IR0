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
 * Description: sysfs mounted at /sys: the file operations over the tree
 *              subsystems build with <ir0/kobject.h> (kernfs.c).
 */

#include <fs/vfs.h>
#include <ir0/errno.h>
#include <ir0/open_flags.h>
#include <ir0/stat.h>
#include <ir0/statfs.h>
#include <string.h>

#include "kernfs.h"

#define SYS_ROOT "/sys"
#define SYS_ROOT_LEN (sizeof(SYS_ROOT) - 1)
#define SYS_PATH_MAX 256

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

static int sysfs_stat(const char *path, stat_t *st)
{
	char rel[SYS_PATH_MAX];
	int ret;

	if (!st)
		return -EINVAL;
	ret = sysfs_rel(path, rel, sizeof(rel));
	return ret ? ret : kernfs_path_stat(rel, st);
}

static int sysfs_readdir(const char *path, struct vfs_dirent *entries, int max)
{
	char rel[SYS_PATH_MAX];
	int ret = sysfs_rel(path, rel, sizeof(rel));

	return ret ? ret : kernfs_path_readdir(rel, entries, max);
}

static int sysfs_file_open(const char *path, int flags)
{
	stat_t st;
	int ret = sysfs_stat(path, &st);

	if (ret)
		return ret;
	if (S_ISDIR(st.st_mode))
		return flags & IR0_O_DIRECTORY ? 0 : -EISDIR;
	if (flags & IR0_O_DIRECTORY)
		return -ENOTDIR;
	return 0;
}

static int sysfs_file_read(const char *path, void *buf, size_t count, size_t *done, off_t offset)
{
	char rel[SYS_PATH_MAX];
	int ret = sysfs_rel(path, rel, sizeof(rel));

	*done = 0;
	return ret ? ret : kernfs_path_read(rel, buf, count, done, offset);
}

static int sysfs_file_write(const char *path, const void *buf, size_t count, size_t *done,
		       off_t offset)
{
	char rel[SYS_PATH_MAX];
	int ret = sysfs_rel(path, rel, sizeof(rel));

	*done = 0;
	return ret ? ret : kernfs_path_write(rel, buf, count, done, offset);
}

/* Attributes have no stored size; O_TRUNC is accepted and changes nothing. */
static int sysfs_truncate(const char *path, size_t length)
{
	stat_t st;
	int ret = sysfs_stat(path, &st);

	(void)length;
	if (ret)
		return ret;
	return S_ISDIR(st.st_mode) ? -EISDIR : 0;
}

static int sysfs_readlink(const char *path, char *buf, size_t buflen)
{
	char rel[SYS_PATH_MAX];
	int ret = sysfs_rel(path, rel, sizeof(rel));

	return ret ? ret : kernfs_path_readlink(rel, buf, buflen);
}

/* Missing sysfs paths stay ENOENT, including open(O_CREAT). */
static int sysfs_create(const char *path, mode_t mode)
{
	(void)path;
	(void)mode;
	return -ENOENT;
}

static struct vfs_ops sysfs_ops = {
	.unlocked_read = true,
	.stat = sysfs_stat,
	.create = sysfs_create,
	.readdir = sysfs_readdir,
	.readlink = sysfs_readlink,
	.open = sysfs_file_open,
	.read = sysfs_file_read,
	.write = sysfs_file_write,
	.truncate = sysfs_truncate,
	.iops = &simple_name_iops,
};

static int sysfs_mount(const char *dev, const char *dir)
{
	(void)dev;
	if (!dir || strcmp(dir, SYS_ROOT) != 0)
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

struct vfs_fstype sysfs_fs_type = {
	.name = "sysfs",
	.fs_flags = FS_NOSUID_DEFAULT | FS_SINGLE_INSTANCE | FS_NO_DCACHE,
	.ops = &sysfs_ops,
	.mount = sysfs_mount,
	.umount = sysfs_umount,
	.statfs = sysfs_statfs,
};

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: cgroup.c
 * Description: The cgroup2 filesystem (Linux cgroup2_fs_type): the paths of
 *              a mount become paths of the one hierarchy that
 *              kernel/cgroup/cgroup.rs keeps. Every mount shows that same
 *              hierarchy.
 */

#include <fs/vfs.h>
#include <ir0/cgroup.h>
#include <ir0/cred.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/open_flags.h>
#include <ir0/process.h>
#include <ir0/pseudo_fs.h>
#include <ir0/stat.h>
#include <ir0/statfs.h>
#include <string.h>

#define CGROUP_MOUNTS_MAX 8
/* The longest text of a file: cgroup.procs of a full group. */
#define CGROUP_SHOW_MAX 16384

/* Where the hierarchy is mounted (the VFS lock serializes every use). */
static char cgroup_mounts[CGROUP_MOUNTS_MAX][VFS_PATH_MAX];

/*
 * @path below the mount it is in, without leading or trailing slashes;
 * the longest mount directory that holds it wins.
 */
static int cgroup_rel(const char *path, const char **rel, size_t *len)
{
	size_t best = 0;
	int found = 0;

	if (!path)
		return -ENOENT;
	for (int i = 0; i < CGROUP_MOUNTS_MAX; i++)
	{
		size_t n = strlen(cgroup_mounts[i]);

		if (n == 0 || strncmp(path, cgroup_mounts[i], n) != 0)
			continue;
		if (n > 1 && path[n] != '\0' && path[n] != '/')
			continue;
		if (!found || n > best)
			best = n;
		found = 1;
	}
	if (!found)
		return -ENOENT;
	path += best;
	while (*path == '/')
		path++;
	*len = strlen(path);
	while (*len > 0 && path[*len - 1] == '/')
		(*len)--;
	*rel = path;
	return 0;
}

static int cgroup_stat(const char *path, stat_t *st)
{
	const char *rel;
	size_t len;
	int ret = cgroup_rel(path, &rel, &len);

	if (ret == 0)
		ret = cgroup_node_stat(rel, len);
	if (ret < 0)
		return ret;
	memset(st, 0, sizeof(*st));
	st->st_mode = (mode_t)ret;
	st->st_nlink = S_ISDIR(st->st_mode) ? 2 : 1;
	pseudo_fs_stat_now(st);
	return 0;
}

static int cgroup_mkdir(const char *path, mode_t mode)
{
	const char *rel;
	size_t len;
	int ret = cgroup_rel(path, &rel, &len);

	(void)mode;
	return ret ? ret : cgroup_node_mkdir(rel, len);
}

static int cgroup_rmdir(const char *path)
{
	const char *rel;
	size_t len;
	int ret = cgroup_rel(path, &rel, &len);

	return ret ? ret : cgroup_node_rmdir(rel, len);
}

static int cgroup_readdir(const char *path, struct vfs_dirent *entries, int max)
{
	const char *rel;
	size_t len;
	int n = 0;
	int ret = cgroup_rel(path, &rel, &len);

	while (ret == 0 && n < max)
	{
		int is_dir = 0;

		ret = cgroup_node_readdir(rel, len, (unsigned int)n, entries[n].name,
					  sizeof(entries[n].name), &is_dir);
		if (ret <= 0)
			break;
		entries[n].type = is_dir ? DT_DIR : DT_REG;
		n++;
		ret = 0;
	}
	return ret < 0 ? ret : n;
}

/* Linux kernfs_fop_open(): a file nobody can write is EACCES to open so. */
static int cgroup_open(const char *path, int flags)
{
	stat_t st;
	int ret = cgroup_stat(path, &st);

	if (ret)
		return ret;
	if ((flags & IR0_O_ACCMODE) != 0 && S_ISREG(st.st_mode) && !(st.st_mode & 0222))
		return -EACCES;
	return 0;
}

static int cgroup_read(const char *path, void *buf, size_t count, size_t *done, off_t offset)
{
	const char *rel;
	size_t len;
	char *text;
	int ret = cgroup_rel(path, &rel, &len);

	*done = 0;
	if (ret)
		return ret;
	if (offset < 0)
		return -EINVAL;
	text = kmalloc(CGROUP_SHOW_MAX);
	if (!text)
		return -ENOMEM;
	ret = cgroup_node_show(rel, len, text, CGROUP_SHOW_MAX);
	if (ret > 0 && (size_t)offset < (size_t)ret)
	{
		*done = (size_t)ret - (size_t)offset;
		if (*done > count)
			*done = count;
		memcpy(buf, text + offset, *done);
	}
	kfree(text);
	return ret < 0 ? ret : 0;
}

static int cgroup_write(const char *path, const void *buf, size_t count, size_t *done,
			off_t offset)
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	const char *rel;
	size_t len;
	int ret = cgroup_rel(path, &rel, &len);

	(void)offset;
	*done = 0;
	if (ret)
		return ret;
	ret = cgroup_node_store(rel, len, buf, count, cred ? cred->pid : 0,
				cred ? cred->euid : ROOT_UID);
	if (ret == 0)
		*done = count;
	return ret;
}

/* The files hold no data: O_TRUNC, as from `echo pid > cgroup.procs`, is a no-op. */
static int cgroup_truncate(const char *path, size_t length)
{
	stat_t st;
	int ret = cgroup_stat(path, &st);

	(void)length;
	if (ret)
		return ret;
	return S_ISDIR(st.st_mode) ? -EISDIR : 0;
}

static struct vfs_ops cgroup_ops = {
	.stat = cgroup_stat,
	.mkdir = cgroup_mkdir,
	.rmdir = cgroup_rmdir,
	.readdir = cgroup_readdir,
	.open = cgroup_open,
	.read = cgroup_read,
	.write = cgroup_write,
	.truncate = cgroup_truncate,
	.iops = &simple_name_iops,
};

static int cgroup_mount(const char *dev, const char *dir)
{
	(void)dev;
	if (!dir || strlen(dir) >= VFS_PATH_MAX)
		return -EINVAL;
	for (int i = 0; i < CGROUP_MOUNTS_MAX; i++)
	{
		if (cgroup_mounts[i][0] == '\0')
		{
			strcpy(cgroup_mounts[i], dir);
			return 0;
		}
	}
	return -ENOSPC;
}

static int cgroup_umount(const char *dir)
{
	for (int i = 0; dir && i < CGROUP_MOUNTS_MAX; i++)
	{
		if (strcmp(cgroup_mounts[i], dir) == 0)
		{
			cgroup_mounts[i][0] = '\0';
			return 0;
		}
	}
	return -EINVAL;
}

static int cgroup_statfs(const char *path, struct ir0_statfs *buf)
{
	(void)path;
	buf->f_type = IR0_CGROUP2_SUPER_MAGIC;
	buf->f_bsize = 4096;
	buf->f_frsize = 4096;
	buf->f_namelen = 255;
	return 0;
}

struct vfs_fstype cgroup2_fs_type = {
	.name = "cgroup2",
	.fs_flags = FS_NOSUID_DEFAULT | FS_SINGLE_INSTANCE | FS_NO_DCACHE,
	.ops = &cgroup_ops,
	.mount = cgroup_mount,
	.umount = cgroup_umount,
	.statfs = cgroup_statfs,
};

int cgroup_task_lookup(pid_t pid, pid_t *tgid, uid_t *euid)
{
	process_t *p = find_get_task_by_vpid(pid);

	if (!p)
		return -ESRCH;
	*tgid = p->tgid;
	*euid = p->euid;
	put_task_struct(p);
	return 0;
}

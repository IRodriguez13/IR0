/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: root.c
 * Description: The proc filesystem type (Linux fs/proc/root.c). /proc is an
 *              ordinary VFS mount: every path operation reaches procfs
 *              through its inodes, so no syscall tests a path prefix.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <fs/vfs.h>
#include <ir0/errno.h>
#include <ir0/libfs.h>
#include <ir0/poll.h>
#include <ir0/open_flags.h>
#include <ir0/pid_namespace.h>
#include <ir0/process.h>
#include <ir0/procfs.h>
#include <ir0/pseudo_fs.h>
#include <ir0/stat.h>
#include <ir0/statfs.h>
#include <string.h>

#define PROC_SYS_PREFIX "/proc/sys/"

static int proc_is_dir(const char *path)
{
	stat_t st;

	return proc_stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int procfs_stat(struct inode *inode, stat_t *st)
{
	return proc_stat(simple_name(inode), st);
}

/*
 * Directories with a fixed layout (the root, a pid, its fd/ and task/)
 * come from proc_readdir(); the others (bluetooth/, sys/kernel/) are the
 * prefixes of registered nodes.
 */
static int procfs_readdir(struct inode *inode, struct vfs_dirent *entries,
			  int max)
{
	const char *path = simple_name(inode);
	int n;

	n = proc_readdir(path, entries, max);
	if (n != -ENOTDIR && n != -ENOENT)
		return n;
	if (pseudo_fs_path_has_children(path))
		return pseudo_fs_collect_registry_children(path, entries, max, 0);
	return proc_stat(path, &(stat_t){ 0 }) == 0 ? -ENOTDIR : -ENOENT;
}

/* The fd and exe links of another user's task are not readable (Linux). */
static int procfs_readlink(struct inode *inode, char *buf, size_t buflen)
{
	const char *path = simple_name(inode);
	int ret;

	ret = proc_access_path(path);
	if (ret != 0)
		return ret;
	return proc_readlink(path, buf, buflen);
}

static int procfs_jump_link(struct inode *link, struct path *to,
			    struct file **file)
{
	return proc_jump_link(simple_name(link), to, file);
}

/*
 * The node behind @path for one operation; release it with
 * pseudo_fs_release_ops(). Directories have none: they are EISDIR.
 */
static int procfs_acquire(const char *path, int flags,
			  const pseudo_fs_ops_t **ops, void **ctx, int *dynamic)
{
	if (proc_is_dir(path))
		return -EISDIR;
	return (int)pseudo_fs_acquire_path(path, flags, ops, ctx, dynamic);
}

/*
 * Linux proc_pid_permission() and friends: environ, mem-like files and
 * the fd links of another user's task are refused even where the mode
 * bits the VFS already checked would allow them.
 */
static int procfs_open(struct inode *inode, struct vfs_file *f)
{
	const char *path = simple_name(inode);
	const pseudo_fs_ops_t *ops;
	void *ctx;
	int dynamic;
	int ret;

	ret = proc_access_path(path);
	if (ret != 0)
		return ret;
	ret = procfs_acquire(path, f->flags, &ops, &ctx, &dynamic);
	if (ret != 0)
		return ret;
	if (vfs_mount_table_file(path))
		vfs_mount_file_opened(f);
	/* Not even root writes a value that is only to be read (proc_sys_permission()). */
	if ((f->flags & IR0_O_ACCMODE) != IR0_O_RDONLY && !ops->write &&
	    !proc_judges_opener(path) &&
	    strncmp(path, PROC_SYS_PREFIX, sizeof(PROC_SYS_PREFIX) - 1) == 0)
		ret = -EACCES;
	(void)pseudo_fs_release_ops(ops, ctx, dynamic);
	return ret;
}

static unsigned int procfs_poll(struct inode *inode, struct file *file,
				struct vfs_file *f, struct poll_table_struct *pt)
{
	if (vfs_mount_table_file(simple_name(inode)))
		return vfs_mountinfo_poll(file, f, pt);
	return POLL_READABLE | POLL_WRITABLE;
}

static int procfs_read(struct inode *inode, void *buf, size_t count,
		       size_t *bytes_read, off_t offset)
{
	const char *path = simple_name(inode);
	const pseudo_fs_ops_t *ops;
	void *ctx;
	int dynamic;
	int64_t n;
	int ret;

	*bytes_read = 0;
	if (offset < 0)
		return -EINVAL;
	ret = procfs_acquire(path, IR0_O_RDONLY, &ops, &ctx, &dynamic);
	if (ret != 0)
		return ret;
	n = pseudo_fs_ops_read(ops, ctx, (char *)buf, count, &offset);
	(void)pseudo_fs_release_ops(ops, ctx, dynamic);
	if (n < 0)
		return (int)n;
	*bytes_read = (size_t)n;
	return 0;
}

/*
 * proc files take a write as a whole, without an offset (Linux simple attrs),
 * but for those that judge it by who opened the file.
 */
static int procfs_write(struct inode *inode, const struct ns_cred *opener,
			const void *buf, size_t count,
			size_t *bytes_written, off_t offset)
{
	const char *path = simple_name(inode);
	const pseudo_fs_ops_t *ops;
	void *ctx;
	int dynamic;
	int64_t n;
	int ret;

	*bytes_written = 0;
	if (proc_judges_opener(path))
	{
		ret = proc_write_opened(path, opener, buf, count, offset);
		if (ret == 0)
			*bytes_written = count;
		return ret;
	}
	ret = procfs_acquire(path, IR0_O_WRONLY, &ops, &ctx, &dynamic);
	if (ret != 0)
		return ret;
	n = pseudo_fs_ops_write(ops, ctx, (const char *)buf, count);
	(void)pseudo_fs_release_ops(ops, ctx, dynamic);
	if (n < 0)
		return (int)n;
	*bytes_written = (size_t)n;
	return 0;
}

/* Generated files have no stored size; O_TRUNC is accepted and changes nothing. */
static int procfs_truncate(struct inode *inode, size_t length)
{
	const char *path = simple_name(inode);
	stat_t st;
	int ret;

	(void)length;
	ret = proc_stat(path, &st);
	if (ret != 0)
		return ret;
	return S_ISDIR(st.st_mode) ? -EISDIR : 0;
}

static const struct inode_operations procfs_inode_ops = {
	.own_locks = true,
	.lookup = simple_name_lookup,
	.stat = procfs_stat,
	.readdir = procfs_readdir,
	.readlink = procfs_readlink,
	.jump_link = procfs_jump_link,
};

static const struct inode_io_operations procfs_io_ops = {
	.own_locks = true,
	.unlocked_read = true,
	.open = procfs_open,
	.poll = procfs_poll,
	.read = procfs_read,
	.write_opened = procfs_write,
	.truncate = procfs_truncate,
};

/*
 * Linux proc_fill_super(): a proc mount shows the pid namespace of the
 * task that mounted it (proc_fs_info.pid_ns), whoever reads it.
 */
static int procfs_fill_super(struct super_block *sb, const struct fs_context *fc)
{
	struct pid_namespace *ns = task_active_pid_ns(process_get_current());

	(void)fc;
	pseudo_fs_nodes_register_all();
	sb->s_root_name = "/proc";
	get_pid_ns(ns);
	sb->s_fs_info = ns;
	return 0;
}

static void procfs_kill_sb(struct super_block *sb)
{
	put_pid_ns(sb->s_fs_info);
	sb->s_fs_info = NULL;
}

static int procfs_statfs(struct super_block *sb, struct ir0_statfs *buf)
{
	(void)sb;
	buf->f_type = IR0_PROC_SUPER_MAGIC;
	buf->f_bsize = 4096;
	buf->f_frsize = 4096;
	buf->f_namelen = 255;
	return 0;
}

static const struct super_operations procfs_super_ops = {
	.open_inode = simple_name_open_inode,
	.free_inode = simple_name_release,
	.statfs = procfs_statfs,
};

static struct user_namespace *proc_mount_user_ns(void)
{
	return task_active_pid_ns(process_get_current())->ns.user_ns;
}

struct file_system_type proc_fs_type = {
	.name = "proc",
	/* Not FS_SINGLE_INSTANCE: libselinux mounts another and detaches it. */
	.fs_flags = FS_NOSUID_DEFAULT | FS_NO_DCACHE |
			FS_USERNS_VISIBLE,
	.s_op = &procfs_super_ops,
	.i_op = &procfs_inode_ops,
	.io_op = &procfs_io_ops,
	.fill_super = procfs_fill_super,
	.kill_sb = procfs_kill_sb,
	.mount_user_ns = proc_mount_user_ns,
};

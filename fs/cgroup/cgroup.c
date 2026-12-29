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
#include <ir0/dcache.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/fsnotify.h>
#include <ir0/kmem.h>
#include <ir0/libfs.h>
#include <ir0/open_flags.h>
#include <ir0/path_user.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/process_limits.h>
#include <ir0/pseudo_fs.h>
#include <ir0/stat.h>
#include <ir0/statfs.h>
#include <ir0/wait.h>
#include <string.h>

/* The longest text of a file: cgroup.procs of a full group. */
#define CGROUP_SHOW_MAX 16384

/* Room for one pid and its newline in a list of tasks. */
#define CGROUP_PID_TEXT 12

/* The one instance, as a name for the watches: it is not followed. */
static const struct super_block *cgroup_sb;

/* Who polls some cgroup.events; each looks at the count of its own. */
static wait_queue_head_t cgroup_events_wait = WAIT_QUEUE_HEAD_INIT;

static int cgroup_may_write(const char *group);
static int cgroup_attach_permissions(unsigned int src, unsigned int dst);

/* The path of a node as fs/cgroup takes it: without its first slash. */
static const char *cgroup_rel(const char *path, size_t *len)
{
	path += *path == '/';
	*len = strlen(path);
	return path;
}

static int cgroup_path_stat(const char *path, stat_t *st)
{
	uid_t uid;
	gid_t gid;
	size_t len;
	const char *rel = cgroup_rel(path, &len);
	int ret = cgroup_node_stat(rel, len);

	if (ret < 0)
		return ret;
	memset(st, 0, sizeof(*st));
	st->st_mode = (mode_t)ret;
	st->st_nlink = S_ISDIR(st->st_mode) ? 2 : 1;
	ret = cgroup_node_ids(rel, len, &uid, &gid);
	if (ret < 0)
		return ret;
	st->st_uid = uid;
	st->st_gid = gid;
	st->st_ino = cgroup_node_ino(rel, len);
	pseudo_fs_stat_now(st);
	return 0;
}

static int cgroup_stat(struct inode *inode, stat_t *st)
{
	return cgroup_path_stat(simple_name(inode), st);
}

/* Linux kernfs_setattr(): systemd --user chmods and chowns the delegated tree. */
static int cgroup_setattr(struct inode *inode, const struct iattr *ia)
{
	size_t len;
	const char *rel = cgroup_rel(simple_name(inode), &len);
	int ret = 0;

	if (ret == 0 && (ia->ia_valid & (ATTR_ATIME | ATTR_MTIME)))
		ret = -ENOSYS;
	if (ret == 0 && (ia->ia_valid & (ATTR_UID | ATTR_GID)))
		ret = cgroup_node_chown(rel, len,
					ia->ia_valid & ATTR_UID ? ia->ia_uid : (uid_t)-1,
					ia->ia_valid & ATTR_GID ? ia->ia_gid : (gid_t)-1);
	if (ret == 0 && (ia->ia_valid & ATTR_MODE))
		ret = cgroup_node_chmod(rel, len, ia->ia_mode);
	return ret;
}

static int cgroup_mkdir(struct inode *dir, const char *name, mode_t mode)
{
	char *path __free(kfree) = simple_name_child(dir, name);
	const char *rel;
	size_t len;

	(void)mode;
	if (!path)
		return -ENOMEM;
	rel = cgroup_rel(path, &len);
	return cgroup_node_mkdir(rel, len);
}

static int cgroup_rmdir(struct inode *dir, const char *name)
{
	char *path __free(kfree) = simple_name_child(dir, name);
	const char *rel;
	size_t len;

	if (!path)
		return -ENOMEM;
	rel = cgroup_rel(path, &len);
	return cgroup_node_rmdir(rel, len);
}

static int cgroup_readdir(struct inode *inode, struct vfs_dirent *entries, int max)
{
	size_t len;
	const char *rel = cgroup_rel(simple_name(inode), &len);
	int n = 0;
	int ret = 0;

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

void cgroup_events_notify(unsigned int dir, unsigned int file)
{
	fsnotify_ino(cgroup_sb, dir, "cgroup.events", file, IN_MODIFY);
	wake_up_poll(&cgroup_events_wait, POLLPRI | POLLERR);
}

/* What poll(2) compares with: the changes up to the last open or read. */
static void cgroup_read_done(struct inode *inode, struct vfs_file *f)
{
	size_t len;
	const char *rel = cgroup_rel(simple_name(inode), &len);

	f->poll_event = (unsigned long)cgroup_node_events(rel, len);
}

/* Linux kernfs_generic_poll(). */
static unsigned int cgroup_poll(struct inode *inode, struct file *file,
				struct vfs_file *f, struct poll_table_struct *pt)
{
	unsigned int mask = POLL_READABLE | POLL_WRITABLE;
	size_t len;
	const char *rel = cgroup_rel(simple_name(inode), &len);

	poll_wait(file, &cgroup_events_wait, pt);
	if (f->poll_event != (unsigned long)cgroup_node_events(rel, len))
		mask |= POLLERR | POLLPRI;
	return mask;
}

/* Linux kernfs_fop_open(): a file nobody can write is EACCES to open so. */
static int cgroup_open(struct inode *inode, struct vfs_file *f)
{
	stat_t st;
	int ret = cgroup_stat(inode, &st);

	if (ret)
		return ret;
	cgroup_read_done(inode, f);
	return (f->flags & IR0_O_ACCMODE) != IR0_O_RDONLY && !(st.st_mode & 0222)
		       ? -EACCES : 0;
}

/*
 * cgroup.procs (each process once, by its leader) or cgroup.threads (each
 * task) of @group: a list as long as the registry, re-sized if it grew.
 */
static int cgroup_tasks_show(unsigned int group, int threads, char **text)
{
	size_t cap = ((size_t)process_live_count() + 16) * CGROUP_PID_TEXT;

	for (;;)
	{
		char *out = kmalloc(cap);
		size_t len = 0;
		int full = 0;
		uint64_t flags;
		process_t *p;

		if (!out)
			return -ENOMEM;
		flags = process_registry_lock();
		for (p = process_list; p; p = p->next)
		{
			if (p->cgroup != group || !p->cgroup_counted ||
			    (!threads && p->task.pid != p->tgid))
				continue;
			if (cap - len < CGROUP_PID_TEXT)
			{
				full = 1;
				break;
			}
			len += (size_t)snprintf(out + len, cap - len, "%d\n",
						(int)p->task.pid);
		}
		process_registry_unlock(flags);
		if (!full)
		{
			*text = out;
			return (int)len;
		}
		kfree(out);
		cap *= 2;
	}
}

/* Linux kstrtoint(): a decimal int, then at most a newline. */
static int cgroup_parse_pid(const char *data, size_t len, pid_t *pid)
{
	long v = 0;
	size_t i = 0;
	int neg = 0;

	while (i < len && (data[i] == ' ' || data[i] == '\t'))
		i++;
	if (i < len && (data[i] == '-' || data[i] == '+'))
		neg = data[i++] == '-';
	if (i == len || data[i] < '0' || data[i] > '9')
		return -EINVAL;
	for (; i < len && data[i] >= '0' && data[i] <= '9'; i++)
	{
		v = v * 10 + (data[i] - '0');
		if (v > INT32_MAX)
			return -ERANGE;
	}
	while (i < len && (data[i] == '\n' || data[i] == ' ' || data[i] == '\0'))
		i++;
	if (i != len)
		return -EINVAL;
	*pid = neg ? (pid_t)-v : (pid_t)v;
	return 0;
}

/*
 * Linux __cgroup_procs_write(): the process of @pid (0: the writer) moves to
 * @group whole. The destination file takes MAY_WRITE (the VFS already checked
 * that at open; the write checks it again, with the credentials of who writes
 * and not, as Linux, of who opened). Then cgroup_attach_permissions() takes MAY_WRITE on
 * the common ancestor of the target's cgroup and @group
 * (cgroup_procs_write_permission()). cgroup.threads moves no task: one can
 * only "move" to the domain it is in (Linux EOPNOTSUPP between domain groups).
 */
static int cgroup_tasks_store(struct inode *inode, unsigned int group, int threads,
			      const char *data, size_t len)
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	process_t *target;
	process_t *p;
	uint64_t flags;
	pid_t pid;
	pid_t tgid;
	stat_t st;
	int ret = cgroup_parse_pid(data, len, &pid);

	if (ret)
		return ret;
	if (pid == 0)
		pid = cred ? cred->pid : 0;
	target = pid > 0 ? find_get_task_by_vpid(pid) : NULL;
	if (!target)
		return -ESRCH;
	tgid = target->tgid;
	if (!cred)
		ret = -ESRCH;
	else
		ret = cgroup_stat(inode, &st);
	if (ret == 0)
		ret = generic_permission(cred, &st, ACCESS_WRITE);
	if (ret == 0)
		ret = cgroup_attach_permissions(target->cgroup, group);
	if (ret == 0 && threads)
		ret = target->cgroup == group ? 0 : -EOPNOTSUPP;
	put_task_struct(target);
	if (ret || threads)
		return ret;
	flags = process_registry_lock();
	for (p = process_list; p && ret == 0; p = p->next)
	{
		if (p->tgid != tgid || p->cgroup == group)
			continue;
		if (p->cgroup_counted)
			ret = cgroup_migrate(p->cgroup, group);
		if (ret == 0)
			p->cgroup = (uint16_t)group;
	}
	process_registry_unlock(flags);
	return ret;
}

static int cgroup_read(struct inode *inode, void *buf, size_t count, size_t *done, off_t offset)
{
	size_t len;
	const char *rel = cgroup_rel(simple_name(inode), &len);
	char *text;
	int threads;
	int ret = 0;

	*done = 0;
	if (ret)
		return ret;
	if (offset < 0)
		return -EINVAL;
	threads = 0;
	ret = cgroup_node_tasks(rel, len, &threads);
	if (ret >= 0)
	{
		ret = cgroup_tasks_show((unsigned int)ret, threads, &text);
		if (ret < 0)
			return ret;
	}
	else if (ret == -ENOMSG)
	{
		text = kmalloc(CGROUP_SHOW_MAX);
		if (!text)
			return -ENOMEM;
		ret = cgroup_node_show(rel, len, text, CGROUP_SHOW_MAX);
	}
	else
	{
		return ret;
	}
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

static int cgroup_write(struct inode *inode, const void *buf, size_t count, size_t *done,
			off_t offset)
{
	size_t len;
	const char *rel = cgroup_rel(simple_name(inode), &len);
	int threads = 0;
	int ret = 0;

	(void)offset;
	*done = 0;
	if (ret)
		return ret;
	ret = cgroup_node_tasks(rel, len, &threads);
	if (ret >= 0)
		ret = cgroup_tasks_store(inode, (unsigned int)ret, threads, buf,
					 count);
	else if (ret == -ENOMSG)
		ret = cgroup_node_store(rel, len, buf, count);
	if (ret == 0)
		*done = count;
	return ret;
}

/* The files hold no data: O_TRUNC, as from `echo pid > cgroup.procs`, is a no-op. */
static int cgroup_truncate(struct inode *inode, size_t length)
{
	stat_t st;
	int ret = cgroup_stat(inode, &st);

	(void)length;
	if (ret)
		return ret;
	return S_ISDIR(st.st_mode) ? -EISDIR : 0;
}

static const struct inode_operations cgroup_inode_ops = {
	.own_locks = true,
	.lookup = simple_name_lookup,
	.stat = cgroup_stat,
	.setattr = cgroup_setattr,
	.mkdir = cgroup_mkdir,
	.rmdir = cgroup_rmdir,
	.readdir = cgroup_readdir,
};

static const struct inode_io_operations cgroup_io_ops = {
	.own_locks = true,
	.open = cgroup_open,
	.poll = cgroup_poll,
	.read = cgroup_read,
	.read_done = cgroup_read_done,
	.write = cgroup_write,
	.truncate = cgroup_truncate,
};

static int cgroup_fill_super(struct super_block *sb, const struct fs_context *fc)
{
	(void)fc;
	sb->s_root_ino = cgroup_node_ino("", 0);
	cgroup_sb = sb;
	return 0;
}

static int cgroup_statfs(struct super_block *sb, struct ir0_statfs *buf)
{
	(void)sb;
	buf->f_type = IR0_CGROUP2_SUPER_MAGIC;
	buf->f_bsize = 4096;
	buf->f_frsize = 4096;
	buf->f_namelen = 255;
	return 0;
}

static const struct super_operations cgroup_super_ops = {
	.open_inode = simple_name_open_inode,
	.free_inode = simple_name_release,
	.statfs = cgroup_statfs,
};

struct file_system_type cgroup2_fs_type = {
	.name = "cgroup2",
	.fs_flags = FS_NOSUID_DEFAULT | FS_SINGLE_INSTANCE | FS_NO_DCACHE,
	.s_op = &cgroup_super_ops,
	.i_op = &cgroup_inode_ops,
	.io_op = &cgroup_io_ops,
	.fill_super = cgroup_fill_super,
};

void cgroup_task_link(struct process *p)
{
	if (p->cgroup_counted)
		return;
	p->cgroup = (uint16_t)cgroup_charge(p->cgroup);
	p->cgroup_counted = 1;
}

void cgroup_task_unlink(struct process *p)
{
	if (!p->cgroup_counted)
		return;
	cgroup_uncharge(p->cgroup);
	p->cgroup_counted = 0;
}

int cgroup_proc_show(pid_t pid, char *buf, size_t cap)
{
	process_t *p = find_get_task_by_vpid(pid);
	unsigned int group;

	if (!p)
		return -ESRCH;
	group = p->cgroup;
	put_task_struct(p);
	return cgroup_group_show(group, buf, cap);
}

/* Linux cgroup_may_write(): MAY_WRITE on cgroup.procs of @group, "" or "/a/b". */
static int cgroup_may_write(const char *group)
{
	static const char file[] = "/cgroup.procs";
	const struct ir0_task_cred *cred = ir0_current_cred();
	size_t len = strlen(group);
	char *procs __free(kfree) = kmalloc(len + sizeof(file));
	stat_t st;
	int ret;

	if (!procs)
		return -ENOMEM;
	if (!cred)
		return -ESRCH;
	memcpy(procs, group, len);
	memcpy(procs + len, file, sizeof(file));
	ret = cgroup_path_stat(procs, &st);
	return ret ? ret : generic_permission(cred, &st, ACCESS_WRITE);
}

/* The path of group @group into @out, VFS_PATH_MAX bytes: "" or "/a/b". */
static int cgroup_group_path(unsigned int group, char *out)
{
	int n = cgroup_group_show(group, out, VFS_PATH_MAX);

	/* "0::/a/b\n" */
	if (n < 0)
		return n;
	if (n < 5 || n >= VFS_PATH_MAX || strncmp(out, "0::/", 4) != 0)
		return -EINVAL;
	n -= 4;
	memmove(out, out + 3, (size_t)n);
	out[n == 1 ? 0 : n] = '\0';
	return 0;
}

/*
 * Linux cgroup_attach_permissions(): MAY_WRITE on the common ancestor of
 * @src and @dst. IR0 has one hierarchy and no ns-delegate. The write of
 * cgroup.procs uses the target task's cgroup as @src; CLONE_INTO_CGROUP
 * uses the caller's.
 */
static int cgroup_attach_permissions(unsigned int src, unsigned int dst)
{
	char *a __free(kfree) = kmalloc(VFS_PATH_MAX);
	char *b __free(kfree) = kmalloc(VFS_PATH_MAX);
	size_t last = 0;
	size_t i;
	int ret;

	if (!a || !b)
		return -ENOMEM;
	ret = cgroup_group_path(src, a);
	if (ret == 0)
		ret = cgroup_group_path(dst, b);
	if (ret)
		return ret;
	/* The whole components they share. */
	for (i = 0; ; i++)
	{
		if ((!a[i] || a[i] == '/') && (!b[i] || b[i] == '/'))
			last = i;
		if (!a[i] || a[i] != b[i])
			break;
	}
	a[last] = '\0';
	return cgroup_may_write(a);
}

int cgroup_clone_into_begin(int fd)
{
	process_t *cur = process_get_current();
	struct inode *inode = NULL;
	const char *rel;
	struct path dir;
	struct file *f;
	size_t len;
	int group;
	int ret;

	if (!cur)
		return -ESRCH;
	f = fd < 0 ? NULL : fget(fd);
	if (!f)
		return -EBADF;
	ret = file_get_path(f, &dir);
	fput(f);
	if (ret != 0)
		return -EBADF;
	inode = dir.dentry->d_inode;
	ihold(inode);
	path_put(&dir);
	if (inode->i_sb->s_op != &cgroup_super_ops)
	{
		iput(inode);
		return -EBADF;
	}
	rel = cgroup_rel(simple_name(inode), &len);
	group = cgroup_node_dir(rel, len);
	/* Linux cgroup_css_set_fork(): may_write(dst) then attach_permissions. */
	ret = group < 0 ? -EBADF : cgroup_may_write(simple_name(inode));
	iput(inode);
	if (ret == 0)
		ret = cgroup_attach_permissions(cur->cgroup, (unsigned int)group);
	if (ret)
		return ret;
	cur->cgroup_into = (uint16_t)(group + 1);
	return 0;
}

void cgroup_clone_into_end(void)
{
	process_t *cur = process_get_current();

	if (cur)
		cur->cgroup_into = 0;
}

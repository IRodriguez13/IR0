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
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/libfs.h>
#include <ir0/open_flags.h>
#include <ir0/process.h>
#include <ir0/process_limits.h>
#include <ir0/pseudo_fs.h>
#include <ir0/stat.h>
#include <ir0/statfs.h>
#include <string.h>

#define CGROUP_MOUNTS_MAX 8
/* The longest text of a file: cgroup.procs of a full group. */
#define CGROUP_SHOW_MAX 16384

/* Room for one pid and its newline in a list of tasks. */
#define CGROUP_PID_TEXT 12

static int cgroup_may_write(const char *dir);
static int cgroup_attach_permissions(const char *dst_path, unsigned int src,
				     unsigned int dst);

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

static int cgroup_stat(struct inode *inode, stat_t *st)
{
	const char *path = simple_name(inode);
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
	{
		uid_t uid;
		gid_t gid;
		int ids = cgroup_node_ids(rel, len, &uid, &gid);

		if (ids < 0)
			return ids;
		st->st_uid = uid;
		st->st_gid = gid;
	}
	pseudo_fs_stat_now(st);
	return 0;
}

/* Linux kernfs_setattr(): systemd --user chmods and chowns the delegated tree. */
static int cgroup_setattr(struct inode *inode, const struct iattr *ia)
{
	const char *rel;
	size_t len;
	int ret = cgroup_rel(simple_name(inode), &rel, &len);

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
	int ret = path ? cgroup_rel(path, &rel, &len) : -ENOMEM;

	(void)mode;
	return ret ? ret : cgroup_node_mkdir(rel, len);
}

static int cgroup_rmdir(struct inode *dir, const char *name)
{
	char *path __free(kfree) = simple_name_child(dir, name);
	const char *rel;
	size_t len;
	int ret = path ? cgroup_rel(path, &rel, &len) : -ENOMEM;

	return ret ? ret : cgroup_node_rmdir(rel, len);
}

static int cgroup_readdir(struct inode *inode, struct vfs_dirent *entries, int max)
{
	const char *path = simple_name(inode);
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
static int cgroup_open(struct inode *inode, struct vfs_file *f)
{
	stat_t st;
	int ret = cgroup_stat(inode, &st);

	if (ret)
		return ret;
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
 * that at open; IR0 has no f_cred, so the write checks it again with the
 * current credentials). Then cgroup_attach_permissions() takes MAY_WRITE on
 * the common ancestor of the target's cgroup and @group
 * (cgroup_procs_write_permission()). cgroup.threads moves no task: one can
 * only "move" to the domain it is in (Linux EOPNOTSUPP between domain groups).
 */
static int cgroup_tasks_store(const char *path, unsigned int group, int threads,
			      const char *data, size_t len)
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	process_t *target;
	process_t *p;
	uint64_t flags;
	pid_t pid;
	pid_t tgid;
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
		ret = vfs_permission(path, ACCESS_WRITE, cred);
	if (ret == 0)
		ret = cgroup_attach_permissions(path, target->cgroup, group);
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
	const char *path = simple_name(inode);
	const char *rel;
	size_t len;
	char *text;
	int threads;
	int ret = cgroup_rel(path, &rel, &len);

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
	const char *path = simple_name(inode);
	const char *rel;
	size_t len;
	int threads = 0;
	int ret = cgroup_rel(path, &rel, &len);

	(void)offset;
	*done = 0;
	if (ret)
		return ret;
	ret = cgroup_node_tasks(rel, len, &threads);
	if (ret >= 0)
		ret = cgroup_tasks_store(path, (unsigned int)ret, threads, buf,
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

static const struct vfs_inode_ops cgroup_inode_ops = {
	.lookup = simple_name_lookup,
	.open_inode = simple_name_open_inode,
	.release = simple_name_release,
	.stat = cgroup_stat,
	.setattr = cgroup_setattr,
	.mkdir = cgroup_mkdir,
	.rmdir = cgroup_rmdir,
	.readdir = cgroup_readdir,
	.open = cgroup_open,
	.read = cgroup_read,
	.write = cgroup_write,
	.truncate = cgroup_truncate,
};

static struct vfs_ops cgroup_ops = {
	.iops = &cgroup_inode_ops,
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

/* Join @a and @b with one slash into @out. */
static int cgroup_join(char *out, size_t cap, const char *a, const char *b)
{
	size_t na = strlen(a);
	size_t nb = strlen(b);
	int slash = na > 0 && a[na - 1] != '/' && (nb == 0 || b[0] != '/');

	if (na + (size_t)slash + nb + 1 > cap)
		return -ENAMETOOLONG;
	memcpy(out, a, na);
	if (slash)
		out[na++] = '/';
	memcpy(out + na, b, nb + 1);
	return 0;
}

/*
 * Linux cgroup_may_write(): MAY_WRITE on @dir/cgroup.procs. The fd of
 * CLONE_INTO_CGROUP names the directory, not that file.
 */
static int cgroup_may_write(const char *dir)
{
	char *procs;
	const struct ir0_task_cred *cred = ir0_current_cred();
	int ret;

	procs = kmalloc(VFS_PATH_MAX);
	if (!procs)
		return -ENOMEM;
	ret = cgroup_join(procs, VFS_PATH_MAX, dir, "cgroup.procs");
	if (ret == 0 && !cred)
		ret = -ESRCH;
	if (ret == 0)
		ret = vfs_permission(procs, ACCESS_WRITE, cred);
	kfree(procs);
	return ret;
}

/* Directory of group @group under the mount of @dst_path, into @out. */
static int cgroup_group_dir(const char *dst_path, unsigned int group, char *out,
			    size_t cap)
{
	const char *rel;
	size_t len;
	char *show;
	char *gpath;
	size_t prefix;
	int n;
	int ret;

	if (cgroup_rel(dst_path, &rel, &len))
		return -EBADF;
	prefix = (size_t)(rel - dst_path);
	if (prefix >= cap)
		return -ENAMETOOLONG;
	memcpy(out, dst_path, prefix);
	out[prefix] = '\0';
	while (prefix > 1 && out[prefix - 1] == '/')
		out[--prefix] = '\0';
	show = kmalloc(VFS_PATH_MAX);
	if (!show)
		return -ENOMEM;
	n = cgroup_group_show(group, show, VFS_PATH_MAX);
	if (n < 0)
	{
		kfree(show);
		return n;
	}
	if (n < 4 || show[0] != '0' || show[1] != ':' || show[2] != ':')
	{
		kfree(show);
		return -EINVAL;
	}
	gpath = show + 3;
	if (gpath[0] == '/' && gpath[1] == '\n')
	{
		kfree(show);
		return 0;
	}
	/* "0::/a/b\n" -> "a/b" under the mount. */
	if (gpath[0] == '/')
		gpath++;
	len = strlen(gpath);
	if (len > 0 && gpath[len - 1] == '\n')
		len--;
	if (len == 0)
	{
		kfree(show);
		return 0;
	}
	if (len >= VFS_PATH_MAX)
	{
		kfree(show);
		return -ENAMETOOLONG;
	}
	gpath[len] = '\0';
	ret = cgroup_join(out, cap, out, gpath);
	kfree(show);
	return ret;
}

/*
 * Linux cgroup_attach_permissions(): MAY_WRITE on the common ancestor of
 * @src and @dst. IR0 has one hierarchy and no ns-delegate. The write of
 * cgroup.procs uses the target task's cgroup as @src; CLONE_INTO_CGROUP
 * uses the caller's.
 */
static int cgroup_attach_permissions(const char *dst_path, unsigned int src,
				     unsigned int dst)
{
	char *src_dir;
	char *dst_dir;
	char *com;
	const char *a;
	const char *b;
	size_t i = 0;
	size_t last = 0;
	int ret;

	src_dir = kmalloc(VFS_PATH_MAX);
	dst_dir = kmalloc(VFS_PATH_MAX);
	com = kmalloc(VFS_PATH_MAX);
	if (!src_dir || !dst_dir || !com)
	{
		ret = -ENOMEM;
		goto out;
	}
	ret = cgroup_group_dir(dst_path, src, src_dir, VFS_PATH_MAX);
	if (ret)
		goto out;
	ret = cgroup_group_dir(dst_path, dst, dst_dir, VFS_PATH_MAX);
	if (ret)
		goto out;
	a = src_dir;
	b = dst_dir;
	while (a[i] && a[i] == b[i])
	{
		if (a[i] == '/')
			last = i;
		i++;
	}
	if ((!a[i] && (!b[i] || b[i] == '/')) ||
	    (!b[i] && (!a[i] || a[i] == '/')))
		last = i;
	if (last >= VFS_PATH_MAX)
	{
		ret = -ENAMETOOLONG;
		goto out;
	}
	memcpy(com, a, last);
	com[last] = '\0';
	if (com[0] == '\0')
		ret = cgroup_may_write(dst_dir);
	else
		ret = cgroup_may_write(com);
out:
	kfree(src_dir);
	kfree(dst_dir);
	kfree(com);
	return ret;
}

int cgroup_clone_into_begin(int fd)
{
	struct file *f;
	const char *path;
	const char *rel;
	size_t len;
	process_t *cur = process_get_current();
	char *dir;
	int ret;
	int group;

	if (!cur)
		return -ESRCH;
	if (fd < 0)
		return -EBADF;
	f = fget(fd);
	if (!f)
		return -EBADF;
	path = file_path(f);
	ret = cgroup_rel(path, &rel, &len);
	if (ret)
	{
		fput(f);
		return -EBADF;
	}
	group = cgroup_node_dir(rel, len);
	if (group < 0)
	{
		fput(f);
		return -EBADF;
	}
	if (!path || strlen(path) >= VFS_PATH_MAX)
	{
		fput(f);
		return -ENAMETOOLONG;
	}
	dir = kmalloc(VFS_PATH_MAX);
	if (!dir)
	{
		fput(f);
		return -ENOMEM;
	}
	strcpy(dir, path);
	fput(f);
	/* Linux cgroup_css_set_fork(): may_write(dst) then attach_permissions. */
	ret = cgroup_may_write(dir);
	if (ret == 0)
		ret = cgroup_attach_permissions(dir, cur->cgroup,
						(unsigned int)group);
	kfree(dir);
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

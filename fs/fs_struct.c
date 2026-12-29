/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fs_struct.c
 * Description: The root and the current directory of a task as path
 *              references, shared under CLONE_FS (Linux fs/fs_struct.c),
 *              and their names (Linux fs/d_path.c).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/fs_struct.h>
#include <ir0/clone.h>
#include <ir0/dcache.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/path_user.h>
#include <ir0/process.h>
#include <ir0/rcupdate.h>
#include <ir0/spinlock.h>
#include <ir0/mnt_namespace.h>
#include <string.h>
#include "vfs.h"
#include "vfs_internal.h"

/*
 * Guards every task's ->fs and the root and pwd of every fs_struct.
 * dget() nests inside it; dput() never does (it may free an inode).
 */
static ir0_spinlock_t fs_struct_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_OUTER);

const struct path task_path;

void path_get(const struct path *path)
{
	dget(path->dentry);
	mntget(path->mnt);
}

void path_put(struct path *path)
{
	dput(path->dentry);
	mntput(path->mnt);
	path->dentry = NULL;
	path->mnt = NULL;
}

static void fs_put(struct fs_struct *fs)
{
	if (!fs || !refcount_dec_and_test(&fs->users))
		return;
	path_put(&fs->root);
	path_put(&fs->pwd);
	kfree(fs);
}

int process_fs_clone(process_t *child, process_t *parent,
		     unsigned long clone_flags)
{
	struct fs_struct *fs = NULL;
	unsigned long flags;

	if (!child)
		return -EINVAL;
	if (clone_flags & CLONE_FS)
	{
		flags = ir0_spin_lock_irqsave(&fs_struct_lock);
		if (parent && parent->fs)
		{
			fs = parent->fs;
			refcount_inc(&fs->users);
		}
		ir0_spin_unlock_irqrestore(&fs_struct_lock, flags);
		if (fs)
		{
			child->fs = fs;
			return 0;
		}
	}

	/* Linux copy_fs_struct(). */
	fs = kcalloc(1, sizeof(*fs));
	if (!fs)
		return -ENOMEM;
	refcount_set(&fs->users, 1);
	flags = ir0_spin_lock_irqsave(&fs_struct_lock);
	if (parent && parent->fs)
	{
		fs->root = parent->fs->root;
		fs->pwd = parent->fs->pwd;
		path_get(&fs->root);
		path_get(&fs->pwd);
	}
	ir0_spin_unlock_irqrestore(&fs_struct_lock, flags);
	child->fs = fs;
	return 0;
}

int unshare_fs(process_t *p)
{
	struct fs_struct *old;
	struct fs_struct *fs;
	unsigned long flags;

	if (!p->fs || refcount_read(&p->fs->users) == 1)
		return 0;
	fs = kcalloc(1, sizeof(*fs));
	if (!fs)
		return -ENOMEM;
	refcount_set(&fs->users, 1);
	flags = ir0_spin_lock_irqsave(&fs_struct_lock);
	old = p->fs;
	fs->root = old->root;
	fs->pwd = old->pwd;
	path_get(&fs->root);
	path_get(&fs->pwd);
	p->fs = fs;
	ir0_spin_unlock_irqrestore(&fs_struct_lock, flags);
	fs_put(old);
	return 0;
}

/* @path's mount, from the table @from, becomes its copy in @to. */
static void fs_path_remap(struct path *path, struct vfs_mount *from,
                          struct vfs_mount *to)
{
	for (; from && to; from = from->next, to = to->next)
	{
		if (path->mnt != from)
			continue;
		path->mnt = mntget(to);
		mntput(from);
		return;
	}
}

void fs_struct_remap_mounts(struct fs_struct *fs, struct vfs_mount *from,
			    struct vfs_mount *to)
{
	unsigned long flags = ir0_spin_lock_irqsave(&fs_struct_lock);

	write_seqcount_begin(&fs->seq);
	fs_path_remap(&fs->root, from, to);
	fs_path_remap(&fs->pwd, from, to);
	write_seqcount_end(&fs->seq);
	ir0_spin_unlock_irqrestore(&fs_struct_lock, flags);
}

void exit_fs(process_t *p)
{
	struct fs_struct *fs;
	unsigned long flags;

	if (!p)
		return;
	flags = ir0_spin_lock_irqsave(&fs_struct_lock);
	fs = p->fs;
	p->fs = NULL;
	ir0_spin_unlock_irqrestore(&fs_struct_lock, flags);
	fs_put(fs);
}

static int get_fs_path(process_t *p, int pwd, struct path *out)
{
	unsigned long flags;
	int ret = -ENOENT;

	out->mnt = NULL;
	out->dentry = NULL;
	flags = ir0_spin_lock_irqsave(&fs_struct_lock);
	if (p && p->fs)
	{
		*out = pwd ? p->fs->pwd : p->fs->root;
		path_get(out);
		ret = 0;
	}
	ir0_spin_unlock_irqrestore(&fs_struct_lock, flags);
	return ret;
}

int get_fs_pwd(process_t *p, struct path *pwd)
{
	return get_fs_path(p, 1, pwd);
}

int get_fs_root(process_t *p, struct path *root)
{
	return get_fs_path(p, 0, root);
}

static void set_fs_path(int pwd, const struct path *path)
{
	process_t *p = process_get_current();
	struct path old = *path;
	unsigned long flags;

	path_get(path);
	flags = ir0_spin_lock_irqsave(&fs_struct_lock);
	if (p && p->fs)
	{
		struct path *slot = pwd ? &p->fs->pwd : &p->fs->root;

		old = *slot;
		write_seqcount_begin(&p->fs->seq);
		*slot = *path;
		write_seqcount_end(&p->fs->seq);
	}
	ir0_spin_unlock_irqrestore(&fs_struct_lock, flags);
	path_put(&old);
}

void set_fs_pwd(const struct path *path)
{
	set_fs_path(1, path);
}

void set_fs_root(const struct path *path)
{
	set_fs_path(0, path);
}

/* Linux replace_path(): @p becomes @neu when it is @old. Hits, 0 or 1. */
static int replace_path(struct path *p, const struct path *old,
			const struct path *neu)
{
	if (p->dentry != old->dentry || p->mnt != old->mnt)
		return 0;
	path_get(neu);
	path_put(p);
	*p = *neu;
	return 1;
}

void chroot_fs_refs(const struct path *old_root, const struct path *new_root)
{
	pid_t pid = 0;
	process_t *p;
	struct mnt_namespace *ns = current_mnt_ns();

	if (!old_root || !new_root)
		return;
	while ((p = find_get_next_task(pid)) != NULL)
	{
		struct mnt_namespace *pns = task_get_mnt_ns(p);
		unsigned long flags;

		pid = p->task.pid;
		if (pns == ns)
		{
			flags = ir0_spin_lock_irqsave(&fs_struct_lock);
			/* It may be exiting: exit_fs() takes it away. */
			if (p->fs)
			{
				write_seqcount_begin(&p->fs->seq);
				(void)replace_path(&p->fs->root, old_root, new_root);
				(void)replace_path(&p->fs->pwd, old_root, new_root);
				write_seqcount_end(&p->fs->seq);
			}
			ir0_spin_unlock_irqrestore(&fs_struct_lock, flags);
		}
		if (pns)
			put_mnt_ns(pns);
		put_task_struct(p);
	}
}

/*
 * Built from the end of @buf: the names from @path up to the root of its
 * mount, then the mount's place in the tree.
 */
int d_absolute_path(const struct path *path, char *buf, size_t size)
{
	int pos;

	if (!buf || size < 2)
		return -ENAMETOOLONG;
	if (!path->mnt || !path->dentry)
	{
		memcpy(buf, "/", 2);
		return 1;
	}
	buf[size - 1] = '\0';
	pos = dentry_path(path->dentry, path->mnt->mnt_root, buf, size - 1);
	if (pos >= 0)
		pos = mnt_path_prepend(path->mnt, buf, (size_t)pos);
	if (pos < 0)
		return pos;
	if ((size_t)pos == size - 1)
		buf[--pos] = '/';
	memmove(buf, buf + pos, size - (size_t)pos);
	return (int)(size - (size_t)pos - 1);
}

void task_fs_paths_rcu(struct path *root, struct path *pwd)
{
	const process_t *p = process_get_current();
	const struct fs_struct *fs = p ? p->fs : NULL;
	unsigned int seq;

	memset(root, 0, sizeof(*root));
	memset(pwd, 0, sizeof(*pwd));
	if (!fs)
		return;
	do
	{
		seq = read_seqcount_begin(&fs->seq);
		*root = fs->root;
		*pwd = fs->pwd;
	} while (read_seqcount_retry(&fs->seq, seq));
}

void task_fs_paths(struct path *root, struct path *pwd)
{
	(void)get_fs_root(process_get_current(), root);
	(void)get_fs_pwd(process_get_current(), pwd);
}

/* RCU keeps the dentry, those above it and the mount, whoever changes them. */
int fs_root_name(char *buf, size_t size)
{
	struct path root;
	struct path pwd;
	int ret;

	rcu_read_lock();
	task_fs_paths_rcu(&root, &pwd);
	ret = d_absolute_path(&root, buf, size);
	rcu_read_unlock();
	return ret;
}

int d_path(const struct path *path, char *buf, size_t size)
{
	char *root __free(putname) = __getname();
	int len;
	int rlen;

	if (!root)
		return -ENOMEM;
	len = d_absolute_path(path, buf, size);
	if (len < 0)
		return len;
	rlen = fs_root_name(root, VFS_PATH_MAX);
	if (rlen <= 1)
		return len;
	if (len == rlen && memcmp(buf, root, (size_t)rlen) == 0)
	{
		buf[1] = '\0';
		return 1;
	}
	if (len > rlen && memcmp(buf, root, (size_t)rlen) == 0 &&
	    buf[rlen] == '/')
	{
		memmove(buf, buf + rlen, (size_t)(len - rlen) + 1);
		return len - rlen;
	}
	return len;
}

/* Linux current_chrooted(): what is mounted over the root is the root too. */
bool current_chrooted(void)
{
	process_t *p = process_get_current();
	const struct vfs_mount *m;
	struct path root;
	bool ret;

	/* A root with no mount is the namespace's, never changed. */
	if (!p || get_fs_root(p, &root) != 0 || !root.mnt)
		return false;
	namespace_lock();
	m = root.mnt;
	ret = root.dentry != m->mnt_root;
	while (m->mnt_parent && m->mnt_mountpoint == m->mnt_parent->mnt_root)
		m = m->mnt_parent;
	ret |= m->mnt_parent != NULL;
	namespace_unlock();
	path_put(&root);
	return ret;
}

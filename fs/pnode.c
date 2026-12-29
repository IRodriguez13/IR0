/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: pnode.c
 * Description: Mount propagation (Linux fs/pnode.c): a mount or umount on
 *              a directory of a shared mount happens on its peers and its
 *              slaves too, in every mount namespace.
 *
 * A mount names the directory of its filesystem it shows by its backend
 * path, and the mounts of a peer group or of a slave share one filesystem:
 * the same directory of it is the same backend path under each of them.
 * The tables are lists of paths, so a mount does not stack on another nor
 * hide under one: a peer where the place is taken or covered by a mount
 * below it gets no copy (Linux would put one there, under the other).
 */

#include "vfs.h"
#include "vfs_internal.h"
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <string.h>

/* A copy made for a peer or a slave, linked once all of them are made. */
struct pnode_copy
{
	struct pnode_copy *next;
	struct mnt_namespace *ns;
	struct vfs_mount *m;
};

/* One propagate_mnt(). */
struct pnode_event
{
	const struct vfs_mount *dest;
	char *bp;    /* the mountpoint, in the filesystem of dest */
	char *where; /* the mountpoint under one peer or slave */
	struct vfs_mount *const *tree;
	size_t n;
	struct pnode_copy *copies;
	struct pnode_copy **tail;
};

static int last_group_id; /* namespace_lock() */

int vfs_new_group_id(void)
{
	return ++last_group_id;
}

/*
 * The part of @path below @top: "" for @top itself, "/x/y" below it, NULL
 * when @path is not there.
 */
static const char *pnode_below(const char *top, const char *path)
{
	size_t n = strlen(top);

	if (strcmp(top, "/") == 0)
		return strcmp(path, "/") == 0 ? "" : path;
	if (strncmp(path, top, n) != 0)
		return NULL;
	return path[n] == '\0' || path[n] == '/' ? path + n : NULL;
}

/* @top and @rel ("" or "/x/y") into @out, VFS_PATH_MAX bytes. */
static int pnode_join(char *out, const char *top, const char *rel)
{
	int n;

	if (rel[0] == '\0')
		n = snprintf(out, VFS_PATH_MAX, "%s", top);
	else if (strcmp(top, "/") == 0)
		n = snprintf(out, VFS_PATH_MAX, "%s", rel);
	else
		n = snprintf(out, VFS_PATH_MAX, "%s%s", top, rel);
	return n < 0 || n >= VFS_PATH_MAX ? -ENAMETOOLONG : 0;
}

/*
 * Where the directory @bp (a path of the filesystem of @sb) is
 * under @t, into @where: 0, or -ENOENT when @t does not show it.
 */
static int pnode_where(const char *bp, const struct super_block *sb,
		       const struct vfs_mount *t, char *where)
{
	const char *rel;

	if (t->sb != sb)
		return -ENOENT;
	rel = pnode_below(t->root_path, bp);
	/* Its root is no mountpoint of a mount of it. */
	if (!rel || rel[0] == '\0')
		return -ENOENT;
	return pnode_join(where, t->path, rel);
}

/* @m is one of the new mounts of @ev, which take no copy. */
static int pnode_in_tree(const struct pnode_event *ev,
			 const struct vfs_mount *m)
{
	size_t i;

	for (i = 0; i < ev->n; i++)
		if (ev->tree[i] == m)
			return 1;
	return 0;
}

/*
 * @t of @ns is the first mount of the namespaces with master @master and
 * the peer group of @t: the one that stands for that group.
 */
static int pnode_first_of_group(int master, const struct vfs_mount *t)
{
	const struct mnt_namespace *ns;
	const struct vfs_mount *m;

	for (ns = mnt_ns_list; ns; ns = ns->next_ns)
		for (m = ns->mounts; m; m = m->next)
		{
			if (m == t)
				return 1;
			if (m->mnt_master == master &&
			    m->mnt_group_id == t->mnt_group_id)
				return 0;
		}
	return 0;
}

/*
 * Copies of the new mounts for @t of @ns, the i-th in peer group
 * @groups[i] (NULL: none) and a slave of @masters[i] (NULL: of none).
 */
static int pnode_copy_on(struct pnode_event *ev, struct mnt_namespace *ns,
			 const struct vfs_mount *t, const int *groups,
			 const int *masters)
{
	size_t i;
	int ret;

	if (t == ev->dest || pnode_in_tree(ev, t))
		return 0;
	ret = pnode_where(ev->bp, ev->dest->sb, t, ev->where);
	if (ret == -ENOENT)
		return 0;
	if (ret != 0)
		return ret;
	/* The place is taken, or a mount below @t covers it. */
	if (vfs_ns_find_mount(ns, ev->where, NULL) != t)
		return 0;
	for (i = 0; i < ev->n; i++)
	{
		const char *rel = pnode_below(ev->tree[0]->path,
					      ev->tree[i]->path);
		struct pnode_copy *pc;
		struct vfs_mount *c;

		/* Linux copy_tree(): a mount namespace is mounted once. */
		if (vfs_mount_is_mnt_ns(ev->tree[i]))
			return -EINVAL;
		pc = kmalloc(sizeof(*pc));
		c = pc ? vfs_mount_copy(ev->tree[i]) : NULL;
		if (!c)
		{
			kfree(pc);
			return -ENOMEM;
		}
		pc->ns = ns;
		pc->m = c;
		pc->next = NULL;
		*ev->tail = pc;
		ev->tail = &pc->next;
		ret = pnode_join(c->path, ev->where, rel ? rel : "");
		if (ret != 0)
			return ret;
		c->mnt_group_id = groups ? groups[i] : 0;
		c->mnt_master = masters ? masters[i] : 0;
		c->mnt_unbindable = 0;
		/* Linux attach_recursive_mnt(): the tree is kept whole there. */
		if (ns->ns.user_ns != current_mnt_ns()->ns.user_ns)
		{
			lock_mnt_flags(c);
			c->mnt_locked |= MNT_LOCKED;
		}
		if (i == 0)
			c->mnt_locked &= ~MNT_LOCKED;
	}
	return 0;
}

/*
 * The new mounts go on every mount of peer group @group (Linux
 * propagate_one() along next_peer()), their copies in groups @groups and
 * slaves of @masters; then on the slaves of @group, whose copies are
 * slaves of those (next_group()).
 */
static int pnode_group(struct pnode_event *ev, int group, const int *groups,
		       const int *masters)
{
	struct mnt_namespace *ns;
	struct vfs_mount *t;
	size_t i;
	int ret;

	for (ns = mnt_ns_list; ns; ns = ns->next_ns)
		for (t = ns->mounts; t; t = t->next)
		{
			if (t->mnt_group_id != group)
				continue;
			ret = pnode_copy_on(ev, ns, t, groups, masters);
			if (ret != 0)
				return ret;
		}
	/* Slaves that are not shared. */
	for (ns = mnt_ns_list; ns; ns = ns->next_ns)
		for (t = ns->mounts; t; t = t->next)
		{
			if (t->mnt_master != group || t->mnt_group_id)
				continue;
			ret = pnode_copy_on(ev, ns, t, NULL, groups);
			if (ret != 0)
				return ret;
		}
	/* Shared slaves: each of their groups gets copies in a new group. */
	for (ns = mnt_ns_list; ns; ns = ns->next_ns)
		for (t = ns->mounts; t; t = t->next)
		{
			int *sub;

			if (t->mnt_master != group || !t->mnt_group_id ||
			    pnode_in_tree(ev, t) || !pnode_first_of_group(group, t))
				continue;
			sub = kmalloc(ev->n * sizeof(*sub));
			if (!sub)
				return -ENOMEM;
			for (i = 0; i < ev->n; i++)
				sub[i] = vfs_new_group_id();
			ret = pnode_group(ev, t->mnt_group_id, sub, groups);
			kfree(sub);
			if (ret != 0)
				return ret;
		}
	return 0;
}

int propagate_mnt(struct vfs_mount *dest, struct vfs_mount *const *tree,
		  size_t n)
{
	struct pnode_event ev;
	struct pnode_copy *pc;
	int *groups = NULL;
	int *masters = NULL;
	size_t i;
	int ret = -ENOMEM;

	/* Linux attach_recursive_mnt(): only a shared mount propagates. */
	if (!dest || !dest->mnt_group_id || n == 0)
		return 0;
	memset(&ev, 0, sizeof(ev));
	ev.dest = dest;
	ev.tree = tree;
	ev.n = n;
	ev.tail = &ev.copies;
	ev.bp = kmalloc(VFS_PATH_MAX);
	ev.where = kmalloc(VFS_PATH_MAX);
	groups = kmalloc(n * sizeof(*groups));
	masters = kmalloc(n * sizeof(*masters));
	if (ev.bp && ev.where && groups && masters)
	{
		const char *rel = pnode_below(dest->path, tree[0]->path);

		ret = rel ? pnode_join(ev.bp, dest->root_path, rel) : -EINVAL;
	}
	if (ret == 0)
	{
		/* Linux invent_group_ids(): under a shared mount all are shared. */
		for (i = 0; i < n; i++)
		{
			if (!tree[i]->mnt_group_id)
				tree[i]->mnt_group_id = vfs_new_group_id();
			groups[i] = tree[i]->mnt_group_id;
			masters[i] = tree[i]->mnt_master;
		}
		ret = pnode_group(&ev, dest->mnt_group_id, groups, masters);
	}
	{
		struct pnode_copy *linked = NULL;
		unsigned long flags;

		while ((pc = ev.copies) != NULL)
		{
			ev.copies = pc->next;
			if (ret == 0)
			{
				flags = mount_write_lock();
				pc->m->next = pc->ns->mounts;
				pc->ns->mounts = pc->m;
				vfs_ns_reparent(pc->ns, pc->m);
				mount_write_unlock(pc->ns, flags);
				pc->next = linked;
				linked = pc;
			}
			else
			{
				vfs_mount_drop(pc->m);
				kfree(pc);
			}
		}
		while ((pc = linked) != NULL)
		{
			linked = pc->next;
			flags = mount_write_lock();
			vfs_ns_reparent(pc->ns, pc->m);
			mount_write_unlock(pc->ns, flags);
			kfree(pc);
		}
	}
	kfree(masters);
	kfree(groups);
	kfree(ev.where);
	kfree(ev.bp);
	return ret;
}

/*
 * Linux __propagate_umount() on @t of @ns: the mount at @bp under it, on a
 * directory of @t, goes unless something is mounted below it.
 */
static void pnode_umount_on(struct mnt_namespace *ns,
			    const struct vfs_mount *t, const char *bp,
			    char *where)
{
	struct vfs_mount *c;
	struct vfs_mount *m;

	if (pnode_where(bp, t->sb, t, where) != 0)
		return;
	for (c = ns->mounts; c; c = c->next)
		if (strcmp(c->path, where) == 0)
			break;
	/* A locked one goes only with what it is on. */
	if (!c || (c->mnt_locked & MNT_LOCKED) ||
	    vfs_ns_find_mount(ns, where, c) != t)
		return;
	for (m = ns->mounts; m; m = m->next)
		if (m != c && pnode_below(c->path, m->path))
			return;
	c->mnt_umount = 1;
}

/* The peers of @group but @origin, its slaves and theirs. */
static void pnode_umount_group(const struct vfs_mount *origin, int group,
			       const char *bp, char *where)
{
	struct mnt_namespace *ns;
	struct vfs_mount *t;

	for (ns = mnt_ns_list; ns; ns = ns->next_ns)
		for (t = ns->mounts; t; t = t->next)
			if (t != origin &&
			    (t->mnt_group_id == group ||
			     (t->mnt_master == group && !t->mnt_group_id)))
				pnode_umount_on(ns, t, bp, where);
	for (ns = mnt_ns_list; ns; ns = ns->next_ns)
		for (t = ns->mounts; t; t = t->next)
			if (t->mnt_master == group && t->mnt_group_id &&
			    pnode_first_of_group(group, t))
				pnode_umount_group(origin, t->mnt_group_id, bp,
						   where);
}

void propagate_umount(struct vfs_mount *parent, const char *mountpoint,
		      char *scratch)
{
	char *bp = scratch;
	char *where = scratch + VFS_PATH_MAX;
	struct mnt_namespace *ns;
	const char *rel;

	if (!parent || !parent->mnt_group_id)
		return;
	rel = pnode_below(parent->path, mountpoint);
	/* Too long a path for a copy under @parent: no copy has it. */
	if (!rel || pnode_join(bp, parent->root_path, rel))
		return;
	pnode_umount_group(parent, parent->mnt_group_id, bp, where);
	for (ns = mnt_ns_list; ns; ns = ns->next_ns)
	{
		struct vfs_mount **link = &ns->mounts;
		struct vfs_mount *m;
		unsigned long flags;

		while ((m = *link) != NULL)
		{
			if (!m->mnt_umount)
			{
				link = &m->next;
				continue;
			}
			flags = mount_write_lock();
			*link = m->next;
			mount_write_unlock(ns, flags);
			m->mnt_umount = 0;
			vfs_mount_drop(m);
		}
	}
}

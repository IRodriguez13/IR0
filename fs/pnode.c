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
 * The mounts of a peer group or of a slave share one filesystem, so a
 * directory of it is the same dentry whichever of them shows it. A peer that
 * has something on that directory already gets no copy (Linux would put one
 * there, under the other), nor one that has the directory for its root.
 */

#include "vfs.h"
#include "vfs_internal.h"
#include <ir0/dcache.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <string.h>

/* A copy made for a peer or a slave, linked once all of them are made. */
struct pnode_copy
{
	struct pnode_copy *next;
	struct mnt_namespace *ns;
	struct vfs_mount *m;
	struct vfs_mount *on;
	struct dentry *dentry;
};

/* One propagate_mnt(). */
struct pnode_event
{
	const struct vfs_mount *dest;
	struct dentry *dentry; /* the mountpoint, under each of them */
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

/* Does @t show @dentry of the filesystem @sb, and not for its own root? */
static bool pnode_shows(const struct vfs_mount *t, const struct super_block *sb,
			const struct dentry *dentry)
{
	return t->sb == sb && t->mnt_root != dentry &&
	       d_is_below(dentry, t->mnt_root);
}

/* The mount on @dentry as @t shows it; the namespace is locked. */
static struct vfs_mount *pnode_child(const struct vfs_mount *t,
				     const struct dentry *dentry)
{
	struct vfs_mount *m = t->mnt_mounts;

	while (m && m->mnt_mountpoint != dentry)
		m = m->mnt_child;
	return m;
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
			 struct vfs_mount *t, const int *groups,
			 const int *masters)
{
	struct vfs_mount **copies __free(kfree) = NULL;
	size_t i;
	size_t j;

	if (t == ev->dest || pnode_in_tree(ev, t) ||
	    !pnode_shows(t, ev->dest->sb, ev->dentry) ||
	    pnode_child(t, ev->dentry))
		return 0;
	copies = kmalloc(ev->n * sizeof(*copies));
	if (!copies)
		return -ENOMEM;
	for (i = 0; i < ev->n; i++)
	{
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
		/* On the copy of what the original is on, which came before. */
		for (j = 0; j < i && ev->tree[j] != ev->tree[i]->mnt_parent; j++)
			;
		copies[i] = c;
		pc->ns = ns;
		pc->m = c;
		pc->on = i == 0 ? t : copies[j];
		pc->dentry = ev->tree[i]->mnt_mountpoint;
		pc->next = NULL;
		*ev->tail = pc;
		ev->tail = &pc->next;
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

int propagate_mnt(struct vfs_mount *const *tree, size_t n)
{
	const struct vfs_mount *dest = tree[0]->mnt_parent;
	int *groups __free(kfree) = NULL;
	int *masters __free(kfree) = NULL;
	struct pnode_event ev;
	struct pnode_copy *pc;
	size_t i;
	int ret;

	/* Linux attach_recursive_mnt(): only a shared mount propagates. */
	if (!dest || !dest->mnt_group_id)
		return 0;
	memset(&ev, 0, sizeof(ev));
	ev.dest = dest;
	ev.dentry = tree[0]->mnt_mountpoint;
	ev.tree = tree;
	ev.n = n;
	ev.tail = &ev.copies;
	groups = kmalloc(n * sizeof(*groups));
	masters = kmalloc(n * sizeof(*masters));
	if (!groups || !masters)
		return -ENOMEM;
	/* Linux invent_group_ids(): under a shared mount all are shared. */
	for (i = 0; i < n; i++)
	{
		if (!tree[i]->mnt_group_id)
			tree[i]->mnt_group_id = vfs_new_group_id();
		groups[i] = tree[i]->mnt_group_id;
		masters[i] = tree[i]->mnt_master;
	}
	ret = pnode_group(&ev, dest->mnt_group_id, groups, masters);
	while ((pc = ev.copies) != NULL)
	{
		ev.copies = pc->next;
		if (ret == 0)
			ret = mnt_attach(pc->ns, pc->m, pc->on, pc->dentry);
		if (ret != 0)
			mnt_discard(pc->m);
		kfree(pc);
	}
	return ret;
}

/*
 * Linux __propagate_umount() on @t: the mount on @dentry under it goes unless
 * something is mounted on that one.
 */
static void pnode_umount_on(const struct vfs_mount *t,
			    const struct dentry *dentry)
{
	struct vfs_mount *c = pnode_child(t, dentry);

	/* A locked one goes only with what it is on. */
	if (c && !(c->mnt_locked & MNT_LOCKED) && !c->mnt_mounts)
		c->mnt_umount = 1;
}

/* The peers of @group but @origin, its slaves and theirs. */
static void pnode_umount_group(const struct vfs_mount *origin, int group,
			       const struct dentry *dentry)
{
	struct mnt_namespace *ns;
	struct vfs_mount *t;

	for (ns = mnt_ns_list; ns; ns = ns->next_ns)
		for (t = ns->mounts; t; t = t->next)
			if (t != origin &&
			    (t->mnt_group_id == group ||
			     (t->mnt_master == group && !t->mnt_group_id)))
				pnode_umount_on(t, dentry);
	for (ns = mnt_ns_list; ns; ns = ns->next_ns)
		for (t = ns->mounts; t; t = t->next)
			if (t->mnt_master == group && t->mnt_group_id &&
			    pnode_first_of_group(group, t))
				pnode_umount_group(origin, t->mnt_group_id, dentry);
}

void propagate_umount(const struct vfs_mount *parent, const struct dentry *dentry)
{
	struct mnt_namespace *ns;
	struct vfs_mount *next;
	struct vfs_mount *m;

	if (!parent || !parent->mnt_group_id)
		return;
	pnode_umount_group(parent, parent->mnt_group_id, dentry);
	for (ns = mnt_ns_list; ns; ns = ns->next_ns)
	{
		for (m = ns->mounts; m; m = next)
		{
			next = m->next;
			if (!m->mnt_umount)
				continue;
			m->mnt_umount = 0;
			mnt_remove(ns, m);
		}
	}
}

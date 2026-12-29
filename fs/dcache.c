/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: dcache.c
 * Description: The dentry cache (Linux fs/dcache.c): names hashed by
 *              (parent, name), positive or negative, kept on an LRU and
 *              dropped when the name changes or the filesystem goes.
 */

#include <ir0/dcache.h>
#include <ir0/errno.h>
#include <ir0/inode.h>
#include <ir0/kmem.h>
#include <ir0/spinlock.h>
#include <stdint.h>
#include <string.h>

#define DCACHE_BUCKETS 1024
/* Hashed dentries kept before the least recently used unused one goes. */
#define DCACHE_MAX 8192
/* How far from the LRU tail d_trim() looks for an unused dentry. */
#define DCACHE_SCAN 32

/*
 * The hash chains, the LRU of hashed dentries (head: most recently used)
 * and their count. dcache_lock guards them and every d_count and d_flags;
 * it is never held across backend calls, iput() or kmalloc().
 */
static struct dentry *dcache[DCACHE_BUCKETS];
static struct dentry *dcache_lru_head;
static struct dentry *dcache_lru_tail;
static unsigned int dcache_nr;
static ir0_spinlock_t dcache_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

static unsigned int d_hash_of(const struct dentry *parent, const char *name,
			      size_t len)
{
	uint32_t h = 2166136261u ^ (uint32_t)((uintptr_t)parent >> 4);
	size_t i;

	for (i = 0; i < len; i++)
	{
		h ^= (uint8_t)name[i];
		h *= 16777619u;
	}
	return h;
}

/* dcache_lock held. */
static void d_lru_del(struct dentry *d)
{
	if (d->d_lru_prev)
		d->d_lru_prev->d_lru_next = d->d_lru_next;
	else
		dcache_lru_head = d->d_lru_next;
	if (d->d_lru_next)
		d->d_lru_next->d_lru_prev = d->d_lru_prev;
	else
		dcache_lru_tail = d->d_lru_prev;
	d->d_lru_prev = NULL;
	d->d_lru_next = NULL;
}

/* dcache_lock held. */
static void d_lru_add(struct dentry *d)
{
	d->d_lru_prev = NULL;
	d->d_lru_next = dcache_lru_head;
	if (dcache_lru_head)
		dcache_lru_head->d_lru_prev = d;
	else
		dcache_lru_tail = d;
	dcache_lru_head = d;
}

/*
 * dcache_lock held. Take @d out of the hash and the LRU and drop the
 * hash's reference. Returns nonzero when that was the last one: the caller
 * frees @d with d_kill() once the lock is released.
 */
static int d_unhash(struct dentry *d)
{
	struct dentry **link;

	if (!(d->d_flags & DCACHE_HASHED))
		return 0;
	for (link = &dcache[d->d_hash % DCACHE_BUCKETS]; *link;
	     link = &(*link)->d_hnext)
	{
		if (*link == d)
		{
			*link = d->d_hnext;
			break;
		}
	}
	d->d_hnext = NULL;
	d_lru_del(d);
	d->d_flags &= ~DCACHE_HASHED;
	dcache_nr--;
	return --d->d_count == 0;
}

static void d_free(struct dentry *d)
{
	if (d->d_name != d->d_iname)
		kfree(d->d_name);
	kfree(d);
}

/* A dentry of no directory yet, or NULL. */
static struct dentry *d_alloc(struct super_block *sb, const char *name,
			      size_t len)
{
	struct dentry *d = kcalloc(1, sizeof(*d));

	if (!d)
		return NULL;
	d->d_name = len < DNAME_INLINE_LEN ? d->d_iname : kmalloc(len + 1);
	if (!d->d_name)
	{
		kfree(d);
		return NULL;
	}
	memcpy(d->d_name, name, len);
	d->d_name[len] = '\0';
	d->d_namelen = len;
	d->d_sb = sb;
	d->d_count = 1;
	return d;
}

/* Free @d, whose last reference went, then drop its parent's. No lock held. */
static void d_kill(struct dentry *d)
{
	while (d)
	{
		struct dentry *parent = d->d_parent;
		unsigned long flags;

		iput(d->d_inode);
		d_free(d);
		if (!parent)
			return;
		flags = ir0_spin_lock_irqsave(&dcache_lock);
		parent->d_children--;
		d = --parent->d_count == 0 ? parent : NULL;
		ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	}
}

/* Free a list of unhashed dentries linked by d_hnext. No lock held. */
static void d_kill_list(struct dentry *list)
{
	while (list)
	{
		struct dentry *next = list->d_hnext;

		d_kill(list);
		list = next;
	}
}

struct dentry *d_alloc_root(struct inode *inode)
{
	struct dentry *d;

	if (!inode)
		return NULL;
	d = d_alloc(inode->i_sb, "", 0);
	if (d)
		d->d_inode = inode;
	return d;
}

struct dentry *dget(struct dentry *dentry)
{
	unsigned long flags;

	if (!dentry)
		return NULL;
	flags = ir0_spin_lock_irqsave(&dcache_lock);
	dentry->d_count++;
	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	return dentry;
}

void dput(struct dentry *dentry)
{
	unsigned long flags;
	int last;

	if (!dentry)
		return;
	flags = ir0_spin_lock_irqsave(&dcache_lock);
	last = --dentry->d_count == 0;
	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	if (last)
		d_kill(dentry);
}

/* dcache_lock held. */
static struct dentry *d_find(struct dentry *parent, const char *name,
			     size_t len, unsigned int hash)
{
	struct dentry *d;

	for (d = dcache[hash % DCACHE_BUCKETS]; d; d = d->d_hnext)
	{
		if (d->d_hash == hash && d->d_parent == parent &&
		    d->d_namelen == len && memcmp(d->d_name, name, len) == 0)
			return d;
	}
	return NULL;
}

struct dentry *d_lookup(struct dentry *parent, const char *name, size_t len)
{
	unsigned int hash = d_hash_of(parent, name, len);
	unsigned long flags;
	struct dentry *d;

	if (!parent)
		return NULL;
	flags = ir0_spin_lock_irqsave(&dcache_lock);
	d = d_find(parent, name, len, hash);
	if (d)
	{
		d->d_count++;
		d_lru_del(d);
		d_lru_add(d);
	}
	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	return d;
}

/*
 * dcache_lock held. The least recently used dentry that nothing but the
 * hash holds, unhashed, or NULL; at most DCACHE_SCAN are looked at.
 */
static struct dentry *d_evict_one(void)
{
	struct dentry *d = dcache_lru_tail;
	int n;

	for (n = 0; d && n < DCACHE_SCAN; n++, d = d->d_lru_prev)
	{
		if (d->d_count == 1)
		{
			(void)d_unhash(d);
			return d;
		}
	}
	return NULL;
}

void d_trim(void)
{
	struct dentry *victim;
	unsigned long flags;

	do
	{
		flags = ir0_spin_lock_irqsave(&dcache_lock);
		victim = dcache_nr > DCACHE_MAX ? d_evict_one() : NULL;
		ir0_spin_unlock_irqrestore(&dcache_lock, flags);
		d_kill_list(victim);
	} while (victim);
}

/*
 * dcache_lock held. Put @d where d_lookup() finds it, if its filesystem is
 * cached: only a name under a reachable parent is worth keeping.
 */
static void d_rehash(struct dentry *d)
{
	unsigned int b = d->d_hash % DCACHE_BUCKETS;

	if ((d->d_sb->s_flags & SB_NOCACHE) ||
	    (!(d->d_parent->d_flags & DCACHE_HASHED) && d->d_parent->d_parent))
		return;
	d->d_hnext = dcache[b];
	dcache[b] = d;
	d->d_flags |= DCACHE_HASHED;
	d->d_count++;
	d_lru_add(d);
	dcache_nr++;
}

struct dentry *d_add(struct dentry *parent, const char *name, size_t len,
		     struct inode *inode)
{
	unsigned int hash = d_hash_of(parent, name, len);
	struct dentry *found;
	unsigned long flags;
	struct dentry *d;

	if (!parent || !name)
	{
		iput(inode);
		return NULL;
	}
	d = d_alloc(parent->d_sb, name, len);
	if (!d)
	{
		iput(inode);
		return NULL;
	}
	d->d_parent = parent;
	d->d_inode = inode;
	d->d_hash = hash;

	flags = ir0_spin_lock_irqsave(&dcache_lock);
	found = d_find(parent, name, len, hash);
	if (found)
	{
		/* Another lookup cached the name first: use that one. */
		found->d_count++;
		ir0_spin_unlock_irqrestore(&dcache_lock, flags);
		iput(inode);
		d_free(d);
		return found;
	}
	parent->d_count++;
	parent->d_children++;
	d_rehash(d);
	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	return d;
}

/* dcache_lock held. Nonzero when @d is @ancestor or below it. */
static int d_below(const struct dentry *d, const struct dentry *ancestor)
{
	for (; d; d = d->d_parent)
	{
		if (d == ancestor)
			return 1;
	}
	return 0;
}

/* dcache_lock held. Unhash @top and what is below; returns what to kill. */
static struct dentry *d_unhash_tree(struct dentry *top)
{
	struct dentry *kill = NULL;
	struct dentry *next;
	struct dentry *d;

	/* Most names have nothing below them. */
	if (top->d_children == 0)
		return d_unhash(top) ? top : NULL;
	for (d = dcache_lru_head; d; d = next)
	{
		next = d->d_lru_next;
		if (d_below(d, top) && d_unhash(d))
		{
			d->d_hnext = kill;
			kill = d;
		}
	}
	return kill;
}

int d_is_below(const struct dentry *d, const struct dentry *ancestor)
{
	unsigned long flags = ir0_spin_lock_irqsave(&dcache_lock);
	int ret = 0;

	/* By inode: a filesystem that is not cached has several of one. */
	for (; d && !ret; d = d->d_parent)
		ret = d == ancestor ||
		      (d->d_inode && d->d_inode == ancestor->d_inode);
	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	return ret;
}

int d_depth(const struct dentry *d)
{
	unsigned long flags = ir0_spin_lock_irqsave(&dcache_lock);
	int n = 0;

	for (; d; d = d->d_parent)
		n++;
	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	return n;
}

int d_is_dead(const struct dentry *d)
{
	unsigned long flags = ir0_spin_lock_irqsave(&dcache_lock);
	int dead = d->d_parent && !(d->d_flags & DCACHE_HASHED) &&
		   !(d->d_sb->s_flags & SB_NOCACHE);

	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	return dead;
}

void d_drop_tree(struct dentry *dentry)
{
	struct dentry *kill;
	unsigned long flags;

	if (!dentry)
		return;
	flags = ir0_spin_lock_irqsave(&dcache_lock);
	kill = d_unhash_tree(dentry);
	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	d_kill_list(kill);
}

/* dcache_lock held. Each of @a and @b has the name of the other. */
static void d_swap_names(struct dentry *a, struct dentry *b)
{
	char iname[DNAME_INLINE_LEN];
	char *a_name = a->d_name == a->d_iname ? b->d_iname : a->d_name;
	char *b_name = b->d_name == b->d_iname ? a->d_iname : b->d_name;
	size_t len = a->d_namelen;

	memcpy(iname, a->d_iname, sizeof(iname));
	memcpy(a->d_iname, b->d_iname, sizeof(iname));
	memcpy(b->d_iname, iname, sizeof(iname));
	a->d_name = b_name;
	b->d_name = a_name;
	a->d_namelen = b->d_namelen;
	b->d_namelen = len;
}

void d_move(struct dentry *dentry, struct dentry *target)
{
	struct dentry *parent;
	struct dentry *kill;
	unsigned long flags;

	flags = ir0_spin_lock_irqsave(&dcache_lock);
	kill = d_unhash_tree(target);
	/* The caller holds both: neither goes here. */
	(void)d_unhash(dentry);
	d_swap_names(dentry, target);
	parent = dentry->d_parent;
	dentry->d_parent = target->d_parent;
	target->d_parent = parent;
	dentry->d_hash = d_hash_of(dentry->d_parent, dentry->d_name,
				   dentry->d_namelen);
	d_rehash(dentry);
	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	d_kill_list(kill);
}

int dentry_path(const struct dentry *dentry, const struct dentry *root,
		char *buf, size_t size)
{
	const struct dentry *d;
	unsigned long flags;
	size_t pos = size;
	int ret = 0;

	flags = ir0_spin_lock_irqsave(&dcache_lock);
	for (d = dentry; d != root && d->d_parent; d = d->d_parent)
	{
		if (pos < d->d_namelen + 1)
		{
			ret = -ENAMETOOLONG;
			break;
		}
		pos -= d->d_namelen;
		memcpy(buf + pos, d->d_name, d->d_namelen);
		buf[--pos] = '/';
	}
	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	return ret != 0 ? ret : (int)pos;
}

void d_prune_sb(struct super_block *sb)
{
	struct dentry *kill;
	struct dentry *d;
	struct dentry *next;
	unsigned long flags;

	if (!sb)
		return;
	/* A directory is free once the names in it went: one level a turn. */
	do
	{
		kill = NULL;
		flags = ir0_spin_lock_irqsave(&dcache_lock);
		for (d = dcache_lru_head; d; d = next)
		{
			next = d->d_lru_next;
			if (d->d_sb == sb && d->d_count == 1)
			{
				(void)d_unhash(d);
				d->d_hnext = kill;
				kill = d;
			}
		}
		ir0_spin_unlock_irqrestore(&dcache_lock, flags);
		d_kill_list(kill);
	} while (kill);
}

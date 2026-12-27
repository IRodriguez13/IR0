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
#include <ir0/inode.h>
#include <ir0/kmem.h>
#include <ir0/spinlock.h>
#include <stdint.h>
#include <string.h>

#define DCACHE_BUCKETS 1024
/* Hashed dentries kept before the least recently used unused one goes. */
#define DCACHE_MAX 8192
/* How far from the LRU tail d_add() looks for an unused dentry. */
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

/* Free @d, whose last reference went, then drop its parent's. No lock held. */
static void d_kill(struct dentry *d)
{
	while (d)
	{
		struct dentry *parent = d->d_parent;
		unsigned long flags;

		iput(d->d_inode);
		kfree(d);
		if (!parent)
			return;
		flags = ir0_spin_lock_irqsave(&dcache_lock);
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
	d = kcalloc(1, sizeof(*d) + 1);
	if (!d)
		return NULL;
	d->d_sb = inode->i_sb;
	d->d_inode = inode;
	d->d_count = 1;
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
static struct dentry *d_evict_one(const struct dentry *keep)
{
	struct dentry *d = dcache_lru_tail;
	int n;

	for (n = 0; d && n < DCACHE_SCAN; n++, d = d->d_lru_prev)
	{
		if (d != keep && d->d_count == 1)
		{
			(void)d_unhash(d);
			return d;
		}
	}
	return NULL;
}

struct dentry *d_add(struct dentry *parent, const char *name, size_t len,
		     struct inode *inode)
{
	unsigned int hash = d_hash_of(parent, name, len);
	struct dentry *victim = NULL;
	struct dentry *found;
	unsigned long flags;
	struct dentry *d;

	if (!parent || !name)
	{
		iput(inode);
		return NULL;
	}
	d = kcalloc(1, sizeof(*d) + len + 1);
	if (!d)
	{
		iput(inode);
		return NULL;
	}
	d->d_parent = parent;
	d->d_sb = parent->d_sb;
	d->d_inode = inode;
	d->d_count = 1;
	d->d_hash = hash;
	d->d_namelen = len;
	memcpy(d->d_name, name, len);

	flags = ir0_spin_lock_irqsave(&dcache_lock);
	found = d_find(parent, name, len, hash);
	if (found)
	{
		/* Another lookup cached the name first: use that one. */
		found->d_count++;
		ir0_spin_unlock_irqrestore(&dcache_lock, flags);
		iput(inode);
		kfree(d);
		return found;
	}
	parent->d_count++;
	/* Only a name under a reachable parent is worth keeping. */
	if (!(d->d_sb->s_flags & SB_NOCACHE) &&
	    ((parent->d_flags & DCACHE_HASHED) || !parent->d_parent))
	{
		unsigned int b = hash % DCACHE_BUCKETS;

		d->d_hnext = dcache[b];
		dcache[b] = d;
		d->d_flags |= DCACHE_HASHED;
		d->d_count++;
		d_lru_add(d);
		dcache_nr++;
		if (dcache_nr > DCACHE_MAX)
			victim = d_evict_one(d);
	}
	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	d_kill_list(victim);
	return d;
}

/* dcache_lock held. Nonzero when @d is @ancestor or below it. */
static int d_is_below(const struct dentry *d, const struct dentry *ancestor)
{
	for (; d; d = d->d_parent)
	{
		if (d == ancestor)
			return 1;
	}
	return 0;
}

void d_drop_tree(struct dentry *dentry)
{
	struct dentry *kill = NULL;
	struct dentry *d;
	struct dentry *next;
	unsigned long flags;

	if (!dentry)
		return;
	flags = ir0_spin_lock_irqsave(&dcache_lock);
	for (d = dcache_lru_head; d; d = next)
	{
		next = d->d_lru_next;
		if (d_is_below(d, dentry) && d_unhash(d))
		{
			d->d_hnext = kill;
			kill = d;
		}
	}
	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	d_kill_list(kill);
}

void d_prune_sb(struct super_block *sb)
{
	struct dentry *kill = NULL;
	struct dentry *d;
	struct dentry *next;
	unsigned long flags;

	if (!sb)
		return;
	flags = ir0_spin_lock_irqsave(&dcache_lock);
	for (d = dcache_lru_head; d; d = next)
	{
		next = d->d_lru_next;
		if (d->d_sb == sb && d_unhash(d))
		{
			d->d_hnext = kill;
			kill = d;
		}
	}
	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	d_kill_list(kill);
}

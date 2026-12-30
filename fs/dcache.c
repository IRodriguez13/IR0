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
#include <ir0/rcupdate.h>
#include <ir0/seqlock.h>
#include <ir0/spinlock.h>
#include <stdint.h>
#include <string.h>

#define DCACHE_BUCKETS 1024
/* Hashed dentries kept before the least recently used unused one goes. */
#define DCACHE_MAX 8192
/* How far from the LRU tail d_trim() looks for an unused dentry. */
#define DCACHE_SCAN 32

/*
 * The hash chains, the LRU of hashed dentries (head: added or seen used last)
 * and their count. dcache_lock guards them and every d_flags; it is never held
 * across backend calls, iput() or kmalloc(). A reader of the chains has only
 * RCU: a dentry out of them still leads to the rest of its chain.
 */
static struct dentry *dcache[DCACHE_BUCKETS];
static struct dentry *dcache_lru_head;
static struct dentry *dcache_lru_tail;
static unsigned int dcache_nr;
/* Odd while a rename changes names and chains, with dcache_lock held. */
static seqcount_t dcache_seq = SEQCNT_ZERO;
static ir0_spinlock_t dcache_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

static unsigned int d_hash_of(const struct dentry *parent, const char *name,
			      size_t len)
{
	const struct dentry_operations *op = parent->d_sb->s_d_op;
	uint32_t h = 2166136261u ^ (uint32_t)((uintptr_t)parent >> 4);
	size_t i;

	if (op)
		return (h ^ op->d_hash(name, len)) * 16777619u;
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

/* dcache_lock held. Take hashed @d out of the hash and the LRU. */
static void __d_unhash(struct dentry *d)
{
	struct dentry **link;

	for (link = &dcache[d->d_hash % DCACHE_BUCKETS]; *link;
	     link = &(*link)->d_hnext)
	{
		if (*link == d)
		{
			rcu_assign_pointer(*link, d->d_hnext);
			break;
		}
	}
	d_lru_del(d);
	WRITE_ONCE(d->d_flags, d->d_flags & ~DCACHE_HASHED);
	dcache_nr--;
}

/*
 * dcache_lock held. The same if @d is there, and drop the hash's reference.
 * Nonzero when that was the last one: the caller frees @d with d_kill() once
 * the lock is released.
 */
static int d_unhash(struct dentry *d)
{
	if (!(d->d_flags & DCACHE_HASHED))
		return 0;
	__d_unhash(d);
	return refcount_dec_and_test(&d->d_count);
}

static void d_free(struct dentry *d)
{
	if (d->d_name != d->d_iname)
		kfree(d->d_name);
	kfree(d);
}

static void d_free_rcu(struct rcu_head *head)
{
	d_free((struct dentry *)((char *)head - offsetof(struct dentry, d_rcu)));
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
	refcount_set(&d->d_count, 1);
	return d;
}

/* Free @d, whose last reference went, then drop its parent's. No lock held. */
static void d_kill(struct dentry *d)
{
	while (d)
	{
		struct dentry *parent = d->d_parent;

		iput(d->d_inode);
		call_rcu(&d->d_rcu, d_free_rcu);
		if (!parent)
			return;
		atomic_sub(1, &parent->d_children);
		d = refcount_dec_and_test(&parent->d_count) ? parent : NULL;
	}
}

/* Free a list of unhashed dentries linked by d_lru_next. No lock held. */
static void d_kill_list(struct dentry *list)
{
	while (list)
	{
		struct dentry *next = list->d_lru_next;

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
	if (dentry)
		refcount_inc(&dentry->d_count);
	return dentry;
}

void dput(struct dentry *dentry)
{
	if (dentry && refcount_dec_and_test(&dentry->d_count))
		d_kill(dentry);
}

/* Are the two one name for the filesystem of @sb? */
static bool d_same_name(const struct super_block *sb, const char *a,
			size_t alen, const char *b, size_t blen)
{
	if (sb->s_d_op)
		return sb->s_d_op->d_compare(a, alen, b, blen);
	return alen == blen && memcmp(a, b, alen) == 0;
}

/* dcache_lock held. */
static struct dentry *d_find(struct dentry *parent, const char *name,
			     size_t len, unsigned int hash)
{
	struct dentry *d;

	for (d = dcache[hash % DCACHE_BUCKETS]; d; d = d->d_hnext)
	{
		if (d->d_hash == hash && d->d_parent == parent &&
		    d_same_name(d->d_sb, d->d_name, d->d_namelen, name, len))
			return d;
	}
	return NULL;
}

/*
 * d_find() in an RCU reader. A rename may change what it looks at; it follows
 * a name only with its own length, and the caller asks @seq for the rest.
 */
struct dentry *d_lookup_rcu(struct dentry *parent, const char *name, size_t len,
			    unsigned int seq)
{
	const unsigned int hash = d_hash_of(parent, name, len);
	struct dentry *d;

	/* The filesystem is asked each time; then d_add(). */
	if (parent->d_sb->s_flags & SB_NOCACHE)
		return NULL;
	for (d = rcu_dereference(dcache[hash % DCACHE_BUCKETS]); d;
	     d = rcu_dereference(d->d_hnext))
	{
		const char *d_name;
		size_t d_len;

		if (READ_ONCE(d->d_hash) != hash ||
		    READ_ONCE(d->d_parent) != parent)
			continue;
		d_len = READ_ONCE(d->d_namelen);
		d_name = READ_ONCE(d->d_name);
		if (read_seqcount_retry(&dcache_seq, seq))
			return NULL;
		if (!d_same_name(d->d_sb, d_name, d_len, name, len))
			continue;
		if (!READ_ONCE(d->d_referenced))
			WRITE_ONCE(d->d_referenced, 1);
		return d;
	}
	return NULL;
}

unsigned int d_seq_begin(void)
{
	return read_seqcount_begin(&dcache_seq);
}

int d_seq_retry(unsigned int seq)
{
	return read_seqcount_retry(&dcache_seq, seq);
}

bool dget_rcu(struct dentry *dentry)
{
	return refcount_inc_not_zero(&dentry->d_count);
}

struct dentry *d_lookup(struct dentry *parent, const char *name, size_t len)
{
	unsigned int seq;
	struct dentry *d;

	if (!parent)
		return NULL;
	rcu_read_lock();
	do
	{
		seq = read_seqcount_begin(&dcache_seq);
		d = d_lookup_rcu(parent, name, len, seq);
	} while (read_seqcount_retry(&dcache_seq, seq));
	/* One that nothing holds is on its way out: not cached. */
	if (d && !dget_rcu(d))
		d = NULL;
	rcu_read_unlock();
	return d;
}

/*
 * dcache_lock held. Unhash @d if nothing but the hash holds it: nonzero, and
 * the caller frees it. d_lookup() cannot take it any more.
 */
static int d_evict(struct dentry *d)
{
	if (!refcount_dec_if_one(&d->d_count))
		return 0;
	__d_unhash(d);
	return 1;
}

/*
 * dcache_lock held. A dentry of the end of the LRU that was not looked up
 * since it came by there and that only the hash holds, unhashed, or NULL; at
 * most DCACHE_SCAN are looked at. The others go to the head.
 */
static struct dentry *d_evict_one(void)
{
	struct dentry *d;
	int n;

	for (n = 0; n < DCACHE_SCAN && (d = dcache_lru_tail) != NULL; n++)
	{
		if (!READ_ONCE(d->d_referenced) && d_evict(d))
			return d;
		WRITE_ONCE(d->d_referenced, 0);
		d_lru_del(d);
		d_lru_add(d);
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

/* dcache_lock held. Put @d in the hash, which holds it, and in the LRU. */
static void __d_rehash(struct dentry *d)
{
	unsigned int b = d->d_hash % DCACHE_BUCKETS;

	WRITE_ONCE(d->d_flags, d->d_flags | DCACHE_HASHED);
	refcount_inc(&d->d_count);
	d->d_hnext = dcache[b];
	rcu_assign_pointer(dcache[b], d);
	d_lru_add(d);
	dcache_nr++;
}

/*
 * The same if its filesystem is cached: only a name under a reachable parent
 * is worth keeping.
 */
static void d_rehash(struct dentry *d)
{
	if ((d->d_sb->s_flags & SB_NOCACHE) ||
	    (!(d->d_parent->d_flags & DCACHE_HASHED) && d->d_parent->d_parent))
		return;
	__d_rehash(d);
}

int d_set_mounted(struct dentry *dentry)
{
	unsigned long flags = ir0_spin_lock_irqsave(&dcache_lock);
	struct dentry *d;
	int ret = 0;

	if (dentry->d_sb->s_flags & SB_NOCACHE)
	{
		/* Found by d_add() only: every name on the way has to be. */
		for (d = dentry; d->d_parent; d = d->d_parent)
			if (!(d->d_flags & DCACHE_HASHED))
				__d_rehash(d);
	}
	else if (dentry->d_parent && !(dentry->d_flags & DCACHE_HASHED))
	{
		ret = -ENOENT;
	}
	if (ret == 0)
		atomic_add(1, &dentry->d_mounted);
	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	return ret;
}

void d_clear_mounted(struct dentry *dentry)
{
	atomic_sub(1, &dentry->d_mounted);
}

/*
 * dcache_lock held. @d, in the hash for a mount, is still what a filesystem
 * that is not cached calls @inode.
 */
static bool d_still_mounted(const struct dentry *d, const struct inode *inode)
{
	return inode && d->d_inode && inode->i_ino == d->d_inode->i_ino &&
	       ((inode->i_mode ^ d->d_inode->i_mode) & S_IFMT) == 0 &&
	       (d_mountpoint(d) || atomic_read(&d->d_children) != 0);
}

struct dentry *d_add(struct dentry *parent, const char *name, size_t len,
		     struct inode *inode)
{
	unsigned int hash = d_hash_of(parent, name, len);
	struct dentry *stale = NULL;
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
	if (found && (d->d_sb->s_flags & SB_NOCACHE) &&
	    !d_still_mounted(found, inode))
	{
		stale = d_unhash(found) ? found : NULL;
		found = NULL;
	}
	if (found)
	{
		/* Another lookup cached the name first: use that one. */
		refcount_inc(&found->d_count);
		ir0_spin_unlock_irqrestore(&dcache_lock, flags);
		iput(inode);
		d_free(d);
		return found;
	}
	refcount_inc(&parent->d_count);
	atomic_add(1, &parent->d_children);
	d_rehash(d);
	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	d_kill_list(stale);
	return d;
}

struct dentry *d_tmpfile(struct dentry *parent, struct inode *inode)
{
	char name[24];
	size_t len = (size_t)snprintf(name, sizeof(name), "#%llu",
				      (unsigned long long)inode->i_ino);
	struct dentry *d = d_alloc(parent->d_sb, name, len);

	if (!d)
	{
		iput(inode);
		return NULL;
	}
	d->d_parent = dget(parent);
	d->d_inode = inode;
	d->d_hash = d_hash_of(parent, name, len);
	atomic_add(1, &parent->d_children);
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
	if (atomic_read(&top->d_children) == 0)
		return d_unhash(top) ? top : NULL;
	for (d = dcache_lru_head; d; d = next)
	{
		next = d->d_lru_next;
		if (d_below(d, top) && d_unhash(d))
		{
			d->d_lru_next = kill;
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
	unsigned int seq;
	int dead;

	do
	{
		seq = read_seqcount_begin(&dcache_seq);
		dead = READ_ONCE(d->d_parent) &&
		       !(READ_ONCE(d->d_flags) & DCACHE_HASHED) &&
		       !(d->d_sb->s_flags & SB_NOCACHE);
	} while (read_seqcount_retry(&dcache_seq, seq));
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
	write_seqcount_begin(&dcache_seq);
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
	write_seqcount_end(&dcache_seq);
	ir0_spin_unlock_irqrestore(&dcache_lock, flags);
	d_kill_list(kill);
}

/* dentry_path() of the moment of @seq: what it returns is of no use after. */
static int dentry_path_rcu(const struct dentry *d, const struct dentry *root,
			   char *buf, size_t size, unsigned int seq)
{
	const struct dentry *parent;
	size_t pos = size;

	for (; d != root && (parent = READ_ONCE(d->d_parent)) != NULL; d = parent)
	{
		const size_t len = READ_ONCE(d->d_namelen);
		const char *name = READ_ONCE(d->d_name);

		/* The length is of that name only if no rename came. */
		if (read_seqcount_retry(&dcache_seq, seq) || pos < len + 1)
			return -ENAMETOOLONG;
		pos -= len;
		memcpy(buf + pos, name, len);
		buf[--pos] = '/';
	}
	return (int)pos;
}

int dentry_path(const struct dentry *dentry, const struct dentry *root,
		char *buf, size_t size)
{
	unsigned int seq;
	int ret;

	rcu_read_lock();
	do
	{
		seq = read_seqcount_begin(&dcache_seq);
		ret = dentry_path_rcu(dentry, root, buf, size, seq);
	} while (read_seqcount_retry(&dcache_seq, seq));
	rcu_read_unlock();
	return ret;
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
			if (d->d_sb == sb && d_evict(d))
			{
				d->d_lru_next = kill;
				kill = d;
			}
		}
		ir0_spin_unlock_irqrestore(&dcache_lock, flags);
		d_kill_list(kill);
	} while (kill);
}

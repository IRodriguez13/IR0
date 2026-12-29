/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: dcache.h
 * Description: Directory entries and the dentry cache (Linux fs/dcache.c).
 *              Design: Documentation/ai_driven_dev/vfs-inodes.md.
 */

#pragma once

#include <ir0/cleanup.h>
#include <stddef.h>
#include <ir0/rcupdate.h>
#include <ir0/refcount.h>
#include <ir0/types.h>

struct inode;
struct super_block;

/* d_flags */
#define DCACHE_HASHED 1u /* reachable by d_lookup(); the hash holds a ref */

/* Names up to this long, with their NUL, live in the dentry itself. */
#define DNAME_INLINE_LEN 40

/*
 * One name in one directory of a filesystem with inode operations. A
 * positive dentry holds a reference on its inode; a negative one
 * (d_inode == NULL) records that the name does not exist. A dentry holds
 * a reference on its parent, so the chain to the root of its filesystem
 * stays valid while it lives. A mount root has no parent.
 *
 * A directory has one dentry while anything holds it: a rename moves it, with
 * all that is below.
 *
 * dcache_lock (fs/dcache.c) guards everything but d_sb and d_inode, which are
 * fixed for the dentry's life, and the counts. d_lookup() reads the chains and
 * the names without it: under RCU, checked against dcache_seq, which a rename
 * moves.
 */
struct dentry
{
	struct dentry *d_parent;
	struct super_block *d_sb;
	struct inode *d_inode;
	refcount_t d_count;
	atomic_t d_children; /* the dentries whose d_parent this is */
	unsigned int d_flags;
	unsigned int d_hash;
	unsigned int d_referenced; /* looked up since the LRU last saw it */
	atomic_t d_mounted; /* the mounts on it, of any namespace */
	struct dentry *d_hnext;
	struct dentry *d_lru_prev;
	struct dentry *d_lru_next; /* out of the LRU: the next one to free */
	struct rcu_head d_rcu;
	size_t d_namelen;
	char *d_name; /* d_iname, or its own memory for a long one */
	char d_iname[DNAME_INLINE_LEN];
};

/*
 * A parentless dentry for @inode, the root of a mount, with one reference.
 * It takes over the caller's reference on @inode.
 */
struct dentry *d_alloc_root(struct inode *inode);

/* The cached child @name (@len bytes) of @parent with a reference, or NULL. */
struct dentry *d_lookup(struct dentry *parent, const char *name, size_t len);

/*
 * A walk without references, in an RCU reader: @seq is from d_seq_begin(), and
 * what was found stands while d_seq_retry() says 0. dget_rcu() makes it a
 * reference, or says that there is none left to share.
 */
unsigned int d_seq_begin(void);
int d_seq_retry(unsigned int seq);
struct dentry *d_lookup_rcu(struct dentry *parent, const char *name, size_t len,
			    unsigned int seq);
bool dget_rcu(struct dentry *dentry);

/*
 * One more mount on @dentry, which the caller holds as long: -ENOENT when it
 * was removed (Linux d_set_mounted()). A filesystem that is not cached gives
 * this very dentry for its name until d_clear_mounted().
 */
int d_set_mounted(struct dentry *dentry);
void d_clear_mounted(struct dentry *dentry);
/* Something may be mounted on @dentry: 0 for most, and no lock to know. */
static inline int d_mountpoint(const struct dentry *dentry)
{
	return atomic_read(&dentry->d_mounted) != 0;
}

/*
 * Cache the result of a lookup of @name in @parent: @inode (its reference
 * is taken over) or NULL for a negative entry. Returns the dentry with one
 * reference, or NULL when out of memory. A filesystem whose super_block is
 * SB_NOCACHE gets a dentry that lives only while it is referenced, or the one
 * that has a mount on it or below it.
 */
struct dentry *d_add(struct dentry *parent, const char *name, size_t len,
		     struct inode *inode);

/*
 * A dentry in @parent for @inode, a file that no name leads to (Linux
 * d_tmpfile()): d_is_dead() from the start. It takes over the caller's
 * reference on @inode; NULL when out of memory.
 */
struct dentry *d_tmpfile(struct dentry *parent, struct inode *inode);
/*
 * The cache has its size again after d_add(). It gives inodes back: with no
 * directory locked.
 */
void d_trim(void);

struct dentry *dget(struct dentry *dentry);
void dput(struct dentry *dentry);
/* "struct dentry *d __free(dput) = NULL;" is let go of at scope exit. */
DEFINE_FREE(dput, struct dentry *, dput(_T))

/*
 * Make @dentry and every cached name below it unreachable (Linux
 * d_invalidate()): the name changed in the filesystem.
 */
void d_drop_tree(struct dentry *dentry);

/*
 * @dentry is the name @target was, of the same filesystem, and @target, with
 * whatever it held, is out of the cache (Linux d_move()).
 */
void d_move(struct dentry *dentry, struct dentry *target);

/* Nonzero when @d is @ancestor or below it. */
int d_is_below(const struct dentry *d, const struct dentry *ancestor);
/* How many dentries there are from @d, itself included, up; 0 for NULL. */
int d_depth(const struct dentry *d);
/*
 * Nonzero for a directory that was removed: a cached one is out of the cache,
 * while something holds it, only for that. Its names are locked.
 */
int d_is_dead(const struct dentry *d);

/*
 * The names from @root, or the root of the filesystem, down to @dentry, each
 * after a '/', at the end of the @size bytes of @buf. Returns where they
 * start, or -ENAMETOOLONG.
 */
int dentry_path(const struct dentry *dentry, const struct dentry *root,
		char *buf, size_t size);

/* Forget the cached names of @sb that nothing uses (umount). */
void d_prune_sb(struct super_block *sb);

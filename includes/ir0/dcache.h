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

#include <stddef.h>
#include <ir0/types.h>

struct inode;
struct super_block;

/* d_flags */
#define DCACHE_HASHED 1u /* reachable by d_lookup(); the hash holds a ref */

/*
 * One name in one directory of a filesystem with inode operations. A
 * positive dentry holds a reference on its inode; a negative one
 * (d_inode == NULL) records that the name does not exist. A dentry holds
 * a reference on its parent, so the chain to the root of its filesystem
 * stays valid while it lives. A mount root has no parent.
 *
 * dcache_lock (fs/dcache.c) guards the hash, the LRU, d_count and
 * d_flags; the rest is fixed for the dentry's life.
 */
struct dentry
{
	struct dentry *d_parent;
	struct super_block *d_sb;
	struct inode *d_inode;
	int d_count;
	unsigned int d_flags;
	unsigned int d_hash;
	struct dentry *d_hnext;
	struct dentry *d_lru_prev;
	struct dentry *d_lru_next;
	size_t d_namelen;
	char d_name[];
};

/*
 * A parentless dentry for @inode, the root of a mount, with one reference.
 * It takes over the caller's reference on @inode.
 */
struct dentry *d_alloc_root(struct inode *inode);

/* The cached child @name (@len bytes) of @parent with a reference, or NULL. */
struct dentry *d_lookup(struct dentry *parent, const char *name, size_t len);

/*
 * Cache the result of a lookup of @name in @parent: @inode (its reference
 * is taken over) or NULL for a negative entry. Returns the dentry with one
 * reference, or NULL when out of memory. A filesystem whose super_block is
 * SB_NOCACHE gets a dentry that lives only while it is referenced.
 */
struct dentry *d_add(struct dentry *parent, const char *name, size_t len,
		     struct inode *inode);

struct dentry *dget(struct dentry *dentry);
void dput(struct dentry *dentry);

/*
 * Make @dentry and every cached name below it unreachable (Linux
 * d_invalidate()): the name changed in the filesystem.
 */
void d_drop_tree(struct dentry *dentry);

/* Forget every cached name of @sb (umount, shrink_dcache_sb()). */
void d_prune_sb(struct super_block *sb);

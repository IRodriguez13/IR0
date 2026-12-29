/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: filemap.h
 * Description: Page cache of mapped files (Linux mm/filemap.c).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <ir0/types.h>
#include <stdbool.h>

struct file;
struct inode;
struct iov_iter;
struct mmap_region;

/*
 * A file has one page cache: the pages that its mappings and read(2) share. A
 * page is read at its first use, with its neighbours. While the cache
 * exists it is the file's contents: read() returns its pages, write() and
 * truncate() update them, so mappings and file I/O see the same bytes. Access
 * past the end of the file raises SIGBUS. The pages that shared mappings
 * stored to are written back by msync(), fsync() and sync() and when the last
 * mapping goes. Then they stay for the next mapping, until memory is short or
 * the inode goes. The cache belongs to the file's inode (inode->i_mapping),
 * and mappings hold a reference on it, so every name of a file shares one
 * cache and a mapped file outlives its names.
 */

/* The mmap operation of regular files (Linux generic_file_mmap()). */
int generic_file_mmap(struct file *f, struct mmap_region *vma);
/*
 * read(2) from the cache, which takes in what it lacks (Linux
 * filemap_read()). *@done bytes went to @to: 0 when that is all there is or
 * was asked for, -EFAULT, or -EAGAIN when the file system must be asked for the
 * rest, for a file that keeps no pages or when memory is short.
 */
int filemap_read(struct inode *inode, struct iov_iter *to, off_t offset,
		 size_t *done);
/*
 * What mappings and write(2) changed of @inode goes back to the file system: 0 or -errno. The
 * caller holds no mmap_lock and no lock that is taken inside one.
 */
int filemap_writeback(struct inode *inode);
void filemap_writeback_all(void);
/*
 * After a store through a mapping: wait for the disk when files lack too much
 * (Linux balance_dirty_pages()). No lock held.
 */
void filemap_balance_dirty(void);

/*
 * write(2) to the cache: the file gets its blocks, size and times now, and the
 * data when it is written back. filemap_write_begin(), with no lock but that of
 * who writes to @inode, says whether this one goes that way, and waits for the
 * disk when files lack too much; filemap_write() then, with the locks of a
 * change of @inode: 0 or -errno, and in *@done the bytes that are in anyway.
 * After -ENOMEM the rest can go to the file itself.
 */
bool filemap_write_begin(struct inode *inode);
int filemap_write(struct inode *inode, const void *buf, size_t count,
		  size_t *done, off_t offset);
/*
 * Put a reference on @inode, which has no name: false, and not put, when it is
 * the last one. That of the cache does not count: what it did not write is
 * for nobody, and goes.
 */
bool filemap_put_orphan(struct inode *inode);

/*
 * VFS hooks, called with its i_data_sem after a backend read, write or
 * truncate of @inode's file succeeded.
 */
void filemap_sync_read(struct inode *inode, void *buf, size_t done,
		       off_t offset);
void filemap_sync_write(struct inode *inode, const void *buf, size_t done,
			off_t offset);
void filemap_sync_truncate(struct inode *inode, size_t length);
/*
 * After a truncation to @length, with none of the locks of the VFS: the pages past the end
 * leave every mapping (Linux truncate_pagecache()).
 */
void filemap_unmap_truncated(struct inode *inode, size_t length);
/* @inode goes, with nobody that uses it: its pages too. */
void filemap_evict(struct inode *inode);
/* Clean pages of files that nobody maps: memory that can be had at once. */
uint64_t nr_idle_file_pages(void);
/*
 * Free up to @target clean pages of mapped files that no page table has, out of
 * the next @look pages: how many went.
 */
uint64_t filemap_reclaim_mapped(uint64_t target, uint64_t look);
/* Changed pages that the files do not have. */
uint64_t nr_dirty_file_pages(void);
/* At boot: the pages above are given back when memory is short. */
void filemap_init(void);

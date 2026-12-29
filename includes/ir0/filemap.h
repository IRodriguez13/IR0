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

struct file;
struct inode;
struct mmap_region;

/*
 * A mapped file has one page cache: the pages every mapping of it shares. A
 * page is read at its first fault, with its neighbours. While the cache
 * exists it is the file's contents: read() returns its pages, write() and
 * truncate() update them, so mappings and file I/O see the same bytes. Access
 * past the end of the file raises SIGBUS. The pages that shared mappings
 * stored to are written back by msync(), fsync() and sync() and when the last
 * mapping goes, which drops the cache. The cache belongs to the file's inode
 * (inode->i_mapping) and holds a reference on it, so every name of a file
 * shares one cache and a mapped file outlives its names.
 */

/* The mmap operation of regular files (Linux generic_file_mmap()). */
int generic_file_mmap(struct file *f, struct mmap_region *vma);
/* Write the cache of @inode, if it has one, back to the file system. */
void filemap_writeback(struct inode *inode);
void filemap_writeback_all(void);

/*
 * VFS hooks, called with its i_data_sem after a backend read, write or
 * truncate of @inode's file succeeded; a NULL @inode has no cache.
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
/* Any cache exists: I/O by name must look for the file's inode. */
int filemap_active(void);

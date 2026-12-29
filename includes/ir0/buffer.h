/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: buffer.h
 * Description: Cached access to block devices (Linux fs/buffer.c).
 */

#pragma once

#include <ir0/errseq.h>
#include <ir0/types.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Filesystems and the files of /dev reach a disk through these, so all see
 * the same contents. A write is in memory when it returns; it goes to the
 * disk within seconds, at sync_blockdev(), or when too much is waiting. They
 * may sleep. ir0_block_read() and ir0_block_write() go past the cache: swap.
 */
/*
 * @len bytes at byte @pos of @dev; 0 or -errno. Any position and length:
 * what of a write is in one page is written whole, whoever writes next to it.
 */
int bdev_read(dev_t dev, uint64_t pos, void *buf, size_t len);
/*
 * The same for the data of a file, which its own page cache keeps: the whole
 * pages that are not here go from the disk to @buf and are not kept twice.
 */
int bdev_read_direct(dev_t dev, uint64_t pos, void *buf, size_t len);
int bdev_write(dev_t dev, uint64_t pos, const void *buf, size_t len);
/* The same: whole pages that are not here go from @buf to the disk, now. */
int bdev_write_direct(dev_t dev, uint64_t pos, const void *buf, size_t len);

/*
 * Everything written to @dev is on the medium when it returns 0. Otherwise
 * the error of this call, or of a write since the last one.
 */
int sync_blockdev(dev_t dev);
/*
 * The same for one of several that watch @dev: a write that failed is told to
 * each of them once, whoever wrote it. *@since is its bdev_wb_err_sample().
 */
int sync_blockdev_since(dev_t dev, errseq_t *since);
errseq_t bdev_wb_err_sample(dev_t dev);
void sync_bdevs(void);

/* sync_blockdev() and forget: the disk is about to change behind the cache. */
int invalidate_bdev(dev_t dev);

/*
 * Pages the cache holds, those of them the disk does not have yet, and those
 * it can give back at once.
 */
uint64_t nr_buffer_pages(void);
uint64_t nr_dirty_buffer_pages(void);
uint64_t nr_clean_buffer_pages(void);

/* Register with reclaim, and start the thread that writes back. */
void buffer_init(void);

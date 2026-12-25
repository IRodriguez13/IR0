/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: slab.h
 * Description: mm-private size-class caches behind kmalloc() for small
 *              blocks. Everything outside mm/ uses <ir0/kmem.h>.
 */

#pragma once

#include <stddef.h>

/* The largest block a size class holds; larger ones take whole frames. */
#define SLAB_MAX_SIZE	1024U
/*
 * Where the first object of a slab starts in its frame: never at the
 * kmalloc_large() offset (16), so kfree() tells them apart by address.
 */
#define SLAB_HDR_SIZE	96U

/* A zeroed block of at least @size bytes, or NULL (too large, no memory). */
void *slab_alloc(size_t size);
/* HEAP_BLOCK_OK, or HEAP_BLOCK_BAD / HEAP_BLOCK_FREE without freeing. */
int slab_free(void *ptr);
/* Bytes of frames the caches hold, bytes handed out, and live blocks. */
void slab_stats(size_t *total, size_t *used, size_t *allocs);

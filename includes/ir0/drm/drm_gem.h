/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: drm_gem.h
 * Description: GEM buffer objects backed by shmem (Linux drm_gem.h and
 * drm_gem_shmem_helper.h): userspace holds them by handle and maps them by
 * offset; a driver pins their pages to hand them to the device.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

struct drm_device;
struct dma_buf;
struct file;

struct drm_gem_object
{
	struct drm_device *dev;
	unsigned int refcount;		/* handles, framebuffers, pins */
	size_t size;			/* bytes, whole pages */
	struct file *filp;		/* the shmem object holding the pages */
	uint64_t mmap_pgoff;		/* fake offset of the card's mmap, in pages */
	uintptr_t *pages;		/* pinned frames, while pin_count > 0 */
	unsigned int pin_count;
	void *driver_private;		/* the driver's (virtio-gpu: its resource) */
	/* Last put: the driver unrefs a host resource and unpins. NULL for dumb. */
	void (*release)(struct drm_gem_object *obj);
	struct dma_buf *dma_buf;	/* its export, under drm_prime_lock */
	struct drm_gem_object *next;	/* the device's objects */
};

void drm_gem_object_get(struct drm_gem_object *obj);
void drm_gem_object_put(struct drm_gem_object *obj);

/*
 * drm_gem_pin_pages - The frames of @obj, one per page, made and held until
 * drm_gem_unpin_pages() (Linux drm_gem_shmem_get_pages()). NULL without memory.
 */
const uintptr_t *drm_gem_pin_pages(struct drm_gem_object *obj);
void drm_gem_unpin_pages(struct drm_gem_object *obj);

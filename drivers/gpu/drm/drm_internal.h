/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: drm_internal.h
 * Description: What the DRM core's files share (Linux drm_internal.h).
 */

#pragma once

#include <ir0/drm/drm_drv.h>
#include <ir0/drm/drm_gem.h>
#include <stdbool.h>
#include <stdint.h>

struct mmap_region;

#define DRM_FILE_MAX_HANDLES 64

/* One open of a DRM node (Linux struct drm_file). */
struct drm_file
{
	struct drm_device *dev;
	bool universal_planes;
	bool atomic;
	bool aspect_ratio;
	/* GEM handle N names handles[N - 1]. */
	struct drm_gem_object *handles[DRM_FILE_MAX_HANDLES];
};

int64_t drm_ioctl(struct drm_file *file, uint32_t cmd, void *arg);

struct drm_mode_object *drm_mode_object_find(struct drm_device *dev,
					     uint32_t id, uint32_t type);
int drm_mode_object_add(struct drm_device *dev, struct drm_mode_object *obj,
			uint32_t type);
void drm_mode_object_remove(struct drm_device *dev, struct drm_mode_object *obj);
void drm_fb_release(struct drm_file *file);
int drm_mode_addfb_ioctl(struct drm_file *file, void *data);
int drm_mode_addfb2_ioctl(struct drm_file *file, void *data);
int drm_mode_rmfb_ioctl(struct drm_file *file, void *data);
int drm_mode_dirtyfb_ioctl(struct drm_file *file, void *data);
int drm_mode_setcrtc_ioctl(struct drm_file *file, void *data);
int drm_mode_getresources(struct drm_file *file, void *data);
struct drm_gem_object *drm_gem_object_lookup(struct drm_file *file, uint32_t handle);
void drm_gem_release(struct drm_file *file);
int drm_gem_mmap(struct drm_file *file, struct mmap_region *vma);
int drm_gem_close_ioctl(struct drm_file *file, void *data);
int drm_mode_create_dumb_ioctl(struct drm_file *file, void *data);
int drm_mode_mmap_dumb_ioctl(struct drm_file *file, void *data);
int drm_mode_destroy_dumb_ioctl(struct drm_file *file, void *data);
int drm_mode_getcrtc(struct drm_file *file, void *data);
int drm_mode_getencoder(struct drm_file *file, void *data);
int drm_mode_getconnector(struct drm_file *file, void *data);
int drm_mode_getplane_res(struct drm_file *file, void *data);
int drm_mode_getplane(struct drm_file *file, void *data);

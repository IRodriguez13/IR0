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
#include <stdbool.h>
#include <stdint.h>

/* One open of a DRM node (Linux struct drm_file). */
struct drm_file
{
	struct drm_device *dev;
	bool universal_planes;
	bool atomic;
	bool aspect_ratio;
};

int64_t drm_ioctl(struct drm_file *file, uint32_t cmd, void *arg);

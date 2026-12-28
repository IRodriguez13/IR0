/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: virtgpu_internal.h
 * Description: virtio-gpu capset table shared by the device state and the
 * DRM ioctls. Not a public facade.
 */

#pragma once

#include <ir0/mutex.h>
#include <stdint.h>

/*
 * virtgpu_capset_lookup - Index of the capset @id whose max_version is at
 * least @version, and its size, or -1. Linux virtio_gpu_get_caps_ioctl().
 */
int virtgpu_capset_lookup(uint32_t id, uint32_t version, uint32_t *max_size);

/*
 * virtgpu_capset_read - Copy capset @idx as @version to @blob, which has room
 * for its max_size. The host is asked only when the last answer was for
 * another version. The byte count or -errno.
 */
int virtgpu_capset_read(int idx, uint32_t version, void *blob);

/* Per open file (Linux virtio_gpu_fpriv). Lives in drm_file.driver_priv. */
struct virtgpu_fpriv
{
	uint32_t ctx_id;
	struct mutex context_lock;	/* context_created and its CTX_CREATE */
	int context_created;
};

/* Host resource behind a GEM handle (Linux virtio_gpu_object). */
struct virtgpu_bo
{
	uint32_t res_handle;
};

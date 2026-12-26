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

#include <stdint.h>

int virtgpu_capset_lookup(uint32_t id, uint32_t version, uint32_t *max_size);
const void *virtgpu_capset_cached(int idx, uint32_t version, uint32_t *size);
int virtgpu_capset_store(int idx, uint32_t version, const void *blob, uint32_t size);

/* Per open file (Linux virtio_gpu_fpriv). Lives in drm_file.driver_priv. */
struct virtgpu_fpriv
{
	uint32_t ctx_id;
	int context_created;
};

/* Host resource behind a GEM handle (Linux virtio_gpu_object). */
struct virtgpu_bo
{
	uint32_t res_handle;
	uint32_t ctx_id;
};

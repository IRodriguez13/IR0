/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: virtgpu.h
 * Description: virtio-gpu 3D state the DRM core and the Rust driver share
 * (Linux virtgpu_drv.h): whether VIRGL was negotiated, the capset table
 * userspace names, and the driver ioctls. Handles and contexts live here,
 * next to GEM; the virtqueue stays in Rust.
 */

#pragma once

#include <stdint.h>

struct drm_file;

/*
 * virtgpu_set_virgl - Record whether the device agreed to VIRTIO_GPU_F_VIRGL.
 * Called once from probe, before the card is registered.
 */
void virtgpu_set_virgl(int has_virgl);

/* virtgpu_has_virgl - Non-zero when VIRGL was negotiated. */
int virtgpu_has_virgl(void);

/*
 * virtgpu_add_capset - Record one GET_CAPSET_INFO result (Linux
 * virtio_gpu_get_capsets()). id is 1..63. Returns 0 or -errno.
 */
int virtgpu_add_capset(uint32_t id, uint32_t max_version, uint32_t max_size);

/* virtgpu_num_capsets - How many capsets probe recorded. */
uint32_t virtgpu_num_capsets(void);

/* virtgpu_capset_id_mask - Bit (1 << id) for each recorded capset. */
uint32_t virtgpu_capset_id_mask(void);

/*
 * virtgpu_hw_get_capset - Ask the host for capset @id version @version and
 * copy min(@len, host size) bytes into @dst. Implemented by the Rust
 * virtqueue driver. Returns the byte count or -errno.
 */
int virtgpu_hw_get_capset(uint32_t id, uint32_t version, void *dst, uint32_t len);

/*
 * virtgpu_drm_ioctl - Driver command @nr (DRM_COMMAND_BASE + nr) on @file.
 * @kdata is the argument copied in by drm_ioctl(); output fields are written
 * back there, except GETPARAM which copies an int to the userspace pointer
 * in the struct, as Linux does. GET_CAPS copies the capset blob to the
 * userspace pointer in args->addr. 0 or -errno.
 */
int virtgpu_drm_ioctl(struct drm_file *file, unsigned int nr, void *kdata);

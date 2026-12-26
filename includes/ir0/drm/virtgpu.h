/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: virtgpu.h
 * Description: virtio-gpu 3D state the DRM core and the Rust driver share
 * (Linux virtgpu_drv.h): whether VIRGL was negotiated, and the driver
 * ioctls. Handles and contexts live here, next to GEM; the virtqueue stays
 * in Rust.
 */

#pragma once

struct drm_file;

/*
 * virtgpu_set_virgl - Record whether the device agreed to VIRTIO_GPU_F_VIRGL.
 * Called once from probe, before the card is registered.
 */
void virtgpu_set_virgl(int has_virgl);

/* virtgpu_has_virgl - Non-zero when VIRGL was negotiated. */
int virtgpu_has_virgl(void);

/*
 * virtgpu_drm_ioctl - Driver command @nr (DRM_COMMAND_BASE + nr) on @file.
 * @kdata is the argument copied in by drm_ioctl(); output fields are written
 * back there, except GETPARAM which copies an int to the userspace pointer
 * in the struct, as Linux does. 0 or -errno.
 */
int virtgpu_drm_ioctl(struct drm_file *file, unsigned int nr, void *kdata);

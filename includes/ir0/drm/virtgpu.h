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
#include <stddef.h>

struct drm_file;
struct drm_gem_object;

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
uint64_t virtgpu_capset_id_mask(void);

/*
 * virtgpu_hw_get_capset - Ask the host for capset @id version @version and
 * copy min(@len, host size) bytes into @dst. Implemented by the Rust
 * virtqueue driver. Returns the byte count or -errno.
 */
int virtgpu_hw_get_capset(uint32_t id, uint32_t version, void *dst, uint32_t len);

/*
 * virtgpu_file_open / virtgpu_file_close - A 3D context id for this open
 * (Linux virtio_gpu_driver_open/postclose()). 2D devices do nothing.
 */
int virtgpu_file_open(struct drm_file *file);
void virtgpu_file_close(struct drm_file *file);

/*
 * virtgpu_create_context - CTX_CREATE on first 3D use of @file (Linux
 * virtio_gpu_create_context()). 0 if the device is 2D or the context exists.
 */
int virtgpu_create_context(struct drm_file *file);

/* The context id of @file, or 0 when it has none. */
uint32_t virtgpu_file_ctx_id(const struct drm_file *file);

/*
 * virtgpu_bo_resource - The host resource RESOURCE_CREATE made for @obj, or 0
 * for a dumb buffer, whose pixels are the guest's pages.
 */
uint32_t virtgpu_bo_resource(const struct drm_gem_object *obj);

/*
 * Hardware commands (Rust virtqueue). Each waits for the host response.
 * resource_create allocates an id, CREATE_2D or CREATE_3D, and
 * ATTACH_BACKING of @pages. 0 or -errno.
 */
int virtgpu_hw_ctx_create(uint32_t ctx_id);
int virtgpu_hw_ctx_destroy(uint32_t ctx_id);
int virtgpu_hw_ctx_attach(uint32_t ctx_id, uint32_t res_id);
int virtgpu_hw_ctx_detach(uint32_t ctx_id, uint32_t res_id);
int virtgpu_hw_resource_unref(uint32_t res_id);
int virtgpu_hw_resource_create(int virgl, uint32_t target, uint32_t format,
			       uint32_t bind, uint32_t width, uint32_t height,
			       uint32_t depth, uint32_t array_size,
			       uint32_t last_level, uint32_t nr_samples,
			       uint32_t flags, const uintptr_t *pages,
			       uint32_t npages, uint32_t *res_id);

/*
 * virtgpu_hw_submit_3d - SUBMIT_3D of @size bytes on context @ctx_id
 * (Linux virtio_gpu_cmd_submit()). The control queue waits for the host
 * response, so the command has finished when this returns.
 */
int virtgpu_hw_submit_3d(uint32_t ctx_id, const void *cmd, uint32_t size);

/*
 * virtgpu_hw_transfer_to_host_2d - TRANSFER_TO_HOST_2D of a rectangle
 * (Linux virtio_gpu_cmd_transfer_to_host_2d()). Used when virgl is off.
 */
int virtgpu_hw_transfer_to_host_2d(uint32_t res_id, uint64_t offset,
				   uint32_t x, uint32_t y, uint32_t w,
				   uint32_t h);

/*
 * virtgpu_hw_transfer_3d - TRANSFER_TO_HOST_3D or TRANSFER_FROM_HOST_3D
 * (Linux virtio_gpu_cmd_transfer_{to,from}_host_3d()). @from_host != 0
 * copies host to guest. The queue waits for the host.
 */
int virtgpu_hw_transfer_3d(int from_host, uint32_t ctx_id, uint32_t res_id,
			   uint64_t offset, uint32_t level, uint32_t stride,
			   uint32_t layer_stride, uint32_t x, uint32_t y,
			   uint32_t z, uint32_t w, uint32_t h, uint32_t d);

/*
 * virtgpu_drm_ioctl - Driver command @nr (DRM_COMMAND_BASE + nr) on @file.
 * @kdata is the argument copied in by drm_ioctl(); output fields are written
 * back there, except GETPARAM which copies an int to the userspace pointer
 * in the struct, as Linux does. GET_CAPS copies the capset blob to the
 * userspace pointer in args->addr. 0 or -errno.
 */
int virtgpu_drm_ioctl(struct drm_file *file, unsigned int nr, void *kdata);

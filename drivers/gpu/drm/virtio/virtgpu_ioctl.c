/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: virtgpu_ioctl.c
 * Description: virtio-gpu DRM ioctls (Linux virtgpu_ioctl.c). GETPARAM,
 * GET_CAPS, MAP, RESOURCE_CREATE, RESOURCE_INFO, EXECBUFFER, WAIT and
 * TRANSFER_TO_HOST / TRANSFER_FROM_HOST.
 */

#include "virtgpu_internal.h"

#include "gpu/drm/drm_internal.h"

#include <drm/virtgpu_drm.h>
#include <ir0/copy_user.h>
#include <ir0/drm/drm_gem.h>
#include <ir0/drm/virtgpu.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/paging.h>
#include <ir0/sync_file.h>
#include <stdint.h>

/* Linux virtio_gpu_getparam_ioctl(): value is a userspace pointer to int. */
static int virtgpu_getparam_ioctl(struct drm_file *file, void *data)
{
	struct drm_virtgpu_getparam *param = data;
	int value;

	(void)file;
	switch (param->param)
	{
	case VIRTGPU_PARAM_3D_FEATURES:
		value = virtgpu_has_virgl() ? 1 : 0;
		break;
	case VIRTGPU_PARAM_CAPSET_QUERY_FIX:
		value = 1;
		break;
	case VIRTGPU_PARAM_RESOURCE_BLOB:
	case VIRTGPU_PARAM_HOST_VISIBLE:
	case VIRTGPU_PARAM_CROSS_DEVICE:
	case VIRTGPU_PARAM_CONTEXT_INIT:
	case VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME:
		/* Venus stays off: this host's QEMU did not offer those features. */
		value = 0;
		break;
	case VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs:
		value = (int)virtgpu_capset_id_mask();
		break;
	case VIRTGPU_PARAM_BLOB_ALIGNMENT:
		return -ENOENT;
	default:
		return -EINVAL;
	}
	if (copy_to_user((void *)(uintptr_t)param->value, &value, sizeof(value)) != 0)
		return -EFAULT;
	return 0;
}

/*
 * Linux virtio_gpu_get_caps_ioctl(): ENOSYS with no capsets, EINVAL for
 * size 0 or an unknown id/version, then copy min(user size, host size).
 */
static int virtgpu_get_caps_ioctl(struct drm_file *file, void *data)
{
	struct drm_virtgpu_get_caps *args = data;
	uint32_t host_size = 0;
	uint32_t copy_size;
	uint32_t cached_size = 0;
	const void *cached;
	void *blob;
	int idx;
	int n;
	int ret;

	(void)file;
	if (virtgpu_num_capsets() == 0)
		return -ENOSYS;
	if (args->size == 0)
		return -EINVAL;

	idx = virtgpu_capset_lookup(args->cap_set_id, args->cap_set_ver, &host_size);
	if (idx < 0)
		return -EINVAL;

	copy_size = args->size < host_size ? args->size : host_size;
	cached = virtgpu_capset_cached(idx, args->cap_set_ver, &cached_size);
	if (cached)
	{
		if (copy_size > cached_size)
			copy_size = cached_size;
		if (copy_to_user((void *)(uintptr_t)args->addr, cached, copy_size) != 0)
			return -EFAULT;
		return 0;
	}

	blob = kmalloc(host_size);
	if (!blob)
		return -ENOMEM;
	n = virtgpu_hw_get_capset(args->cap_set_id, args->cap_set_ver, blob, host_size);
	if (n < 0)
	{
		kfree(blob);
		return n;
	}
	if (n == 0)
	{
		kfree(blob);
		return -EIO;
	}
	ret = virtgpu_capset_store(idx, args->cap_set_ver, blob, (uint32_t)n);
	if (ret < 0)
	{
		kfree(blob);
		return ret;
	}
	if (copy_size > (uint32_t)n)
		copy_size = (uint32_t)n;
	ret = 0;
	if (copy_to_user((void *)(uintptr_t)args->addr, blob, copy_size) != 0)
		ret = -EFAULT;
	kfree(blob);
	return ret;
}

/* Linux drm_gem_dumb_map_offset(): the mmap offset of the GEM object. */
static int virtgpu_map_ioctl(struct drm_file *file, void *data)
{
	struct drm_virtgpu_map *map = data;
	struct drm_gem_object *obj;

	obj = drm_gem_object_lookup(file, map->handle);
	if (!obj)
		return -ENOENT;
	map->offset = obj->mmap_pgoff * PAGE_SIZE_4KB;
	drm_gem_object_put(obj);
	return 0;
}

/*
 * Linux virtio_gpu_gem_object_open(): the host takes commands on a resource
 * from the contexts it is attached to, so every file with a handle attaches
 * it. The file may have no context yet when its first ioctl is an import.
 */
static int virtgpu_bo_open(struct drm_gem_object *obj, struct drm_file *file)
{
	struct virtgpu_bo *bo = obj->driver_private;
	int ret;

	if (!virtgpu_has_virgl())
		return 0;
	ret = virtgpu_create_context(file);
	if (ret)
		return ret;
	return virtgpu_hw_ctx_attach(virtgpu_file_ctx_id(file), bo->res_handle);
}

/* Linux virtio_gpu_gem_object_close(). */
static void virtgpu_bo_close(struct drm_gem_object *obj, struct drm_file *file)
{
	struct virtgpu_bo *bo = obj->driver_private;

	if (virtgpu_has_virgl())
		(void)virtgpu_hw_ctx_detach(virtgpu_file_ctx_id(file), bo->res_handle);
}

/* Last GEM put of a RESOURCE_CREATE object. */
static void virtgpu_bo_release(struct drm_gem_object *obj)
{
	struct virtgpu_bo *bo = obj->driver_private;

	(void)virtgpu_hw_resource_unref(bo->res_handle);
	drm_gem_unpin_pages(obj);
	kfree(bo);
	obj->driver_private = NULL;
}

static const struct drm_gem_object_funcs virtgpu_bo_funcs = {
	.open = virtgpu_bo_open,
	.close = virtgpu_bo_close,
	.release = virtgpu_bo_release,
};

/*
 * Linux virtio_gpu_resource_create_ioctl(): 3D creates the file context
 * and a virgl resource; 2D rejects any target but PIPE_TEXTURE_2D (2).
 * Size 0 becomes one page. The handle owns the object.
 */
static int virtgpu_resource_create_ioctl(struct drm_file *file, void *data)
{
	struct drm_virtgpu_resource_create *rc = data;
	struct drm_gem_object *obj;
	struct virtgpu_bo *bo;
	const uintptr_t *pages;
	uint64_t size;
	uint32_t handle = 0;
	uint32_t res_id = 0;
	int virgl;
	int ret;

	virgl = virtgpu_has_virgl();
	if (virgl)
	{
		ret = virtgpu_create_context(file);
		if (ret)
			return ret;
	}
	else
	{
		if (rc->depth > 1)
			return -EINVAL;
		if (rc->nr_samples > 1)
			return -EINVAL;
		if (rc->last_level > 1)
			return -EINVAL;
		if (rc->target != 2)
			return -EINVAL;
		if (rc->array_size > 1)
			return -EINVAL;
	}

	size = rc->size ? rc->size : PAGE_SIZE_4KB;
	obj = drm_gem_create(file->dev, size);
	if (!obj)
		return -ENOMEM;

	bo = kmalloc(sizeof(*bo));
	if (!bo)
	{
		drm_gem_object_put(obj);
		return -ENOMEM;
	}

	pages = drm_gem_pin_pages(obj);
	if (!pages)
	{
		kfree(bo);
		drm_gem_object_put(obj);
		return -ENOMEM;
	}

	ret = virtgpu_hw_resource_create(virgl, rc->target, rc->format, rc->bind,
					 rc->width, rc->height, rc->depth,
					 rc->array_size, rc->last_level,
					 rc->nr_samples, rc->flags, pages,
					 (uint32_t)(obj->size / PAGE_SIZE_4KB),
					 &res_id);
	if (ret)
	{
		drm_gem_unpin_pages(obj);
		kfree(bo);
		drm_gem_object_put(obj);
		return ret;
	}

	bo->res_handle = res_id;
	obj->driver_private = bo;
	obj->funcs = &virtgpu_bo_funcs;

	ret = drm_gem_handle_create(file, obj, &handle);
	if (ret)
	{
		drm_gem_object_put(obj);
		return ret;
	}
	rc->res_handle = res_id;
	rc->bo_handle = handle;
	return 0;
}

/* Linux virtio_gpu_resource_info_ioctl(): unknown handle is ENOENT. */
static int virtgpu_resource_info_ioctl(struct drm_file *file, void *data)
{
	struct drm_virtgpu_resource_info *ri = data;
	struct drm_gem_object *obj;
	struct virtgpu_bo *bo;

	obj = drm_gem_object_lookup(file, ri->bo_handle);
	if (!obj)
		return -ENOENT;
	bo = obj->driver_private;
	if (!bo)
	{
		drm_gem_object_put(obj);
		return -ENOENT;
	}
	ri->size = (uint32_t)obj->size;
	ri->res_handle = bo->res_handle;
	ri->blob_mem = 0;
	drm_gem_object_put(obj);
	return 0;
}

/* Linux does not cap the BO list; refuse a count that cannot fit the file. */
#define VIRTGPU_MAX_BO_HANDLES 1024
/* Guest streams larger than this cannot be a Mesa command buffer here. */
#define VIRTGPU_MAX_SUBMIT_BYTES (16u * 1024u * 1024u)

/*
 * Look up every handle the guest named. Linux virtio_gpu_array_from_handles()
 * returns ENOENT if any handle is missing. Each object must be a virtgpu BO.
 */
static int virtgpu_check_bo_handles(struct drm_file *file, uint64_t user_handles,
				    uint32_t n)
{
	uint32_t *handles;
	uint32_t i;
	int ret = 0;

	if (n == 0)
		return 0;
	if (n > VIRTGPU_MAX_BO_HANDLES)
		return -EINVAL;
	handles = kmalloc(n * sizeof(*handles));
	if (!handles)
		return -ENOMEM;
	if (copy_from_user(handles, (void *)(uintptr_t)user_handles,
			   n * sizeof(*handles)) != 0)
	{
		kfree(handles);
		return -EFAULT;
	}
	for (i = 0; i < n; i++)
	{
		struct drm_gem_object *obj = drm_gem_object_lookup(file, handles[i]);

		if (!obj || !obj->driver_private)
		{
			if (obj)
				drm_gem_object_put(obj);
			ret = -ENOENT;
			break;
		}
		drm_gem_object_put(obj);
	}
	kfree(handles);
	return ret;
}

/*
 * Linux virtio_gpu_execbuffer_ioctl() and virtio_gpu_init_submit():
 * ENOSYS without virgl; unknown flags EINVAL; RING_IDX EINVAL while
 * CONTEXT_INIT is off; syncobjs EINVAL because DRM_CAP_SYNCOBJ is 0.
 * FENCE_FD_IN waits on a sync_file (already signaled here). FENCE_FD_OUT
 * installs a signaled sync_file, as Linux does after SUBMIT_3D. Size 0
 * is an empty stream. Referenced BOs must exist. SUBMIT_3D waits for
 * the host, so the command has retired when the ioctl returns.
 */
static int virtgpu_execbuffer_ioctl(struct drm_file *file, void *data)
{
	struct drm_virtgpu_execbuffer *eb = data;
	void *cmd = NULL;
	int ret;
	int fence_fd = -1;

	if (!virtgpu_has_virgl())
		return -ENOSYS;
	if (eb->flags & ~VIRTGPU_EXECBUF_FLAGS)
		return -EINVAL;
	if (eb->flags & VIRTGPU_EXECBUF_RING_IDX)
		return -EINVAL;
	if (eb->num_in_syncobjs || eb->num_out_syncobjs)
		return -EINVAL;
	if (eb->size > VIRTGPU_MAX_SUBMIT_BYTES)
		return -EINVAL;
	if (eb->flags & VIRTGPU_EXECBUF_FENCE_FD_IN)
	{
		ret = sync_file_wait_fd(eb->fence_fd);
		if (ret)
			return ret;
	}

	ret = virtgpu_create_context(file);
	if (ret)
		return ret;

	ret = virtgpu_check_bo_handles(file, eb->bo_handles, eb->num_bo_handles);
	if (ret)
		return ret;

	if (eb->size)
	{
		cmd = kmalloc(eb->size);
		if (!cmd)
			return -ENOMEM;
		if (copy_from_user(cmd, (void *)(uintptr_t)eb->command, eb->size) != 0)
		{
			kfree(cmd);
			return -EFAULT;
		}
	}

	ret = virtgpu_hw_submit_3d(virtgpu_file_ctx_id(file), cmd, eb->size);
	kfree(cmd);
	if (ret)
		return ret;
	if (eb->flags & VIRTGPU_EXECBUF_FENCE_FD_OUT)
	{
		fence_fd = sync_file_install_signaled("virtio_gpu");
		if (fence_fd < 0)
			return fence_fd;
		eb->fence_fd = fence_fd;
	}
	return 0;
}

/*
 * Linux virtio_gpu_wait_ioctl(): unknown handle ENOENT. Fences retire
 * before EXECBUFFER returns, so a known handle is already idle.
 */
static int virtgpu_wait_ioctl(struct drm_file *file, void *data)
{
	struct drm_virtgpu_3d_wait *args = data;
	struct drm_gem_object *obj;

	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;
	drm_gem_object_put(obj);
	return 0;
}

/*
 * Look up a virtgpu BO the guest named. Linux
 * virtio_gpu_array_from_handles() returns ENOENT if the handle is missing.
 */
static struct drm_gem_object *virtgpu_lookup_bo(struct drm_file *file,
					       uint32_t handle,
					       struct virtgpu_bo **bo)
{
	struct drm_gem_object *obj;

	obj = drm_gem_object_lookup(file, handle);
	if (!obj)
		return NULL;
	*bo = obj->driver_private;
	if (!*bo)
	{
		drm_gem_object_put(obj);
		return NULL;
	}
	return obj;
}

/*
 * Linux virtio_gpu_transfer_from_host_ioctl(): ENOSYS without virgl.
 * Unknown handle ENOENT. stride or layer_stride on a non-blob is EINVAL
 * (this kernel has no blobs). Then TRANSFER_FROM_HOST_3D on the file
 * context. The queue waits, so the mapping is updated when this returns.
 */
static int virtgpu_transfer_from_host_ioctl(struct drm_file *file, void *data)
{
	struct drm_virtgpu_3d_transfer_from_host *args = data;
	struct drm_gem_object *obj;
	struct virtgpu_bo *bo;
	int ret;

	if (!virtgpu_has_virgl())
		return -ENOSYS;
	ret = virtgpu_create_context(file);
	if (ret)
		return ret;
	obj = virtgpu_lookup_bo(file, args->bo_handle, &bo);
	if (!obj)
		return -ENOENT;
	if (args->stride || args->layer_stride)
	{
		drm_gem_object_put(obj);
		return -EINVAL;
	}
	ret = virtgpu_hw_transfer_3d(1, virtgpu_file_ctx_id(file), bo->res_handle,
				     args->offset, args->level, args->stride,
				     args->layer_stride, args->box.x, args->box.y,
				     args->box.z, args->box.w, args->box.h,
				     args->box.d);
	drm_gem_object_put(obj);
	return ret;
}

/*
 * Linux virtio_gpu_transfer_to_host_ioctl(): unknown handle ENOENT.
 * Without virgl, TRANSFER_TO_HOST_2D of the rectangle. With virgl,
 * stride on a non-blob is EINVAL, then TRANSFER_TO_HOST_3D.
 */
static int virtgpu_transfer_to_host_ioctl(struct drm_file *file, void *data)
{
	struct drm_virtgpu_3d_transfer_to_host *args = data;
	struct drm_gem_object *obj;
	struct virtgpu_bo *bo;
	int ret;

	obj = virtgpu_lookup_bo(file, args->bo_handle, &bo);
	if (!obj)
		return -ENOENT;
	if (!virtgpu_has_virgl())
	{
		ret = virtgpu_hw_transfer_to_host_2d(bo->res_handle, args->offset,
						     args->box.x, args->box.y,
						     args->box.w, args->box.h);
		drm_gem_object_put(obj);
		return ret;
	}
	ret = virtgpu_create_context(file);
	if (ret)
	{
		drm_gem_object_put(obj);
		return ret;
	}
	if (args->stride || args->layer_stride)
	{
		drm_gem_object_put(obj);
		return -EINVAL;
	}
	ret = virtgpu_hw_transfer_3d(0, virtgpu_file_ctx_id(file), bo->res_handle,
				     args->offset, args->level, args->stride,
				     args->layer_stride, args->box.x, args->box.y,
				     args->box.z, args->box.w, args->box.h,
				     args->box.d);
	drm_gem_object_put(obj);
	return ret;
}

int virtgpu_drm_ioctl(struct drm_file *file, unsigned int nr, void *kdata)
{
	switch (nr)
	{
	case DRM_VIRTGPU_MAP:
		return virtgpu_map_ioctl(file, kdata);
	case DRM_VIRTGPU_EXECBUFFER:
		return virtgpu_execbuffer_ioctl(file, kdata);
	case DRM_VIRTGPU_GETPARAM:
		return virtgpu_getparam_ioctl(file, kdata);
	case DRM_VIRTGPU_RESOURCE_CREATE:
		return virtgpu_resource_create_ioctl(file, kdata);
	case DRM_VIRTGPU_RESOURCE_INFO:
		return virtgpu_resource_info_ioctl(file, kdata);
	case DRM_VIRTGPU_TRANSFER_FROM_HOST:
		return virtgpu_transfer_from_host_ioctl(file, kdata);
	case DRM_VIRTGPU_TRANSFER_TO_HOST:
		return virtgpu_transfer_to_host_ioctl(file, kdata);
	case DRM_VIRTGPU_WAIT:
		return virtgpu_wait_ioctl(file, kdata);
	case DRM_VIRTGPU_GET_CAPS:
		return virtgpu_get_caps_ioctl(file, kdata);
	default:
		return -EINVAL;
	}
}

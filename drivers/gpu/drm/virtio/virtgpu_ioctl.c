/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: virtgpu_ioctl.c
 * Description: virtio-gpu DRM ioctls (Linux virtgpu_ioctl.c). GETPARAM,
 * GET_CAPS, MAP, RESOURCE_CREATE and RESOURCE_INFO. Other driver commands
 * stay EINVAL until their step lands.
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
 * Last GEM put of a RESOURCE_CREATE object: detach from the context that
 * created it, unref the host resource, unpin the backing.
 */
static void virtgpu_bo_release(struct drm_gem_object *obj)
{
	struct virtgpu_bo *bo = obj->driver_private;

	if (!bo)
		return;
	if (bo->ctx_id)
		(void)virtgpu_hw_ctx_detach(bo->ctx_id, bo->res_handle);
	(void)virtgpu_hw_resource_unref(bo->res_handle);
	drm_gem_unpin_pages(obj);
	kfree(bo);
	obj->driver_private = NULL;
}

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
	uint32_t ctx_id = 0;
	int virgl;
	int ret;

	virgl = virtgpu_has_virgl();
	if (virgl)
	{
		ret = virtgpu_create_context(file);
		if (ret)
			return ret;
		ctx_id = virtgpu_file_ctx_id(file);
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

	if (virgl)
	{
		ret = virtgpu_hw_ctx_attach(ctx_id, res_id);
		if (ret)
		{
			(void)virtgpu_hw_resource_unref(res_id);
			drm_gem_unpin_pages(obj);
			kfree(bo);
			drm_gem_object_put(obj);
			return ret;
		}
		bo->ctx_id = ctx_id;
	}
	else
		bo->ctx_id = 0;
	bo->res_handle = res_id;
	obj->driver_private = bo;
	obj->release = virtgpu_bo_release;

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

int virtgpu_drm_ioctl(struct drm_file *file, unsigned int nr, void *kdata)
{
	switch (nr)
	{
	case DRM_VIRTGPU_MAP:
		return virtgpu_map_ioctl(file, kdata);
	case DRM_VIRTGPU_GETPARAM:
		return virtgpu_getparam_ioctl(file, kdata);
	case DRM_VIRTGPU_RESOURCE_CREATE:
		return virtgpu_resource_create_ioctl(file, kdata);
	case DRM_VIRTGPU_RESOURCE_INFO:
		return virtgpu_resource_info_ioctl(file, kdata);
	case DRM_VIRTGPU_GET_CAPS:
		return virtgpu_get_caps_ioctl(file, kdata);
	default:
		return -EINVAL;
	}
}

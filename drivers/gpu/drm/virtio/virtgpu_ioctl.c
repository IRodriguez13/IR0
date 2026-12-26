/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: virtgpu_ioctl.c
 * Description: virtio-gpu DRM ioctls (Linux virtgpu_ioctl.c). GETPARAM and
 * GET_CAPS. Other driver commands stay EINVAL until their step lands.
 */

#include "virtgpu_internal.h"

#include <drm/virtgpu_drm.h>
#include <ir0/copy_user.h>
#include <ir0/drm/virtgpu.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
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

int virtgpu_drm_ioctl(struct drm_file *file, unsigned int nr, void *kdata)
{
	switch (nr)
	{
	case DRM_VIRTGPU_GETPARAM:
		return virtgpu_getparam_ioctl(file, kdata);
	case DRM_VIRTGPU_GET_CAPS:
		return virtgpu_get_caps_ioctl(file, kdata);
	default:
		return -EINVAL;
	}
}

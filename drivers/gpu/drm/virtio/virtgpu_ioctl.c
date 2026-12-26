/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: virtgpu_ioctl.c
 * Description: virtio-gpu DRM ioctls (Linux virtgpu_ioctl.c). Step 1:
 * GETPARAM. Other driver commands stay EINVAL until their step lands.
 */

#include <drm/virtgpu_drm.h>
#include <ir0/copy_user.h>
#include <ir0/drm/virtgpu.h>
#include <ir0/errno.h>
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
	case VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs:
	case VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME:
		/* Venus and capsets are later steps; Linux reports 0 without them. */
		value = 0;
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

int virtgpu_drm_ioctl(struct drm_file *file, unsigned int nr, void *kdata)
{
	switch (nr)
	{
	case DRM_VIRTGPU_GETPARAM:
		return virtgpu_getparam_ioctl(file, kdata);
	default:
		return -EINVAL;
	}
}

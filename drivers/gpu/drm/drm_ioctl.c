/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: drm_ioctl.c
 * Description: The DRM ioctl table (Linux drm_ioctl.c): the argument is
 * copied in and out by the size the table knows, as Linux does, so a
 * newer or older userspace struct is truncated or zero-filled.
 */

#include "drm_internal.h"

#include <drm/drm.h>
#include <drm/virtgpu_drm.h>
#include <ir0/capability.h>
#include <ir0/copy_user.h>
#include <ir0/drm/virtgpu.h>
#include <ir0/errno.h>
#include <ir0/mutex.h>
#include <string.h>

/* Linux drm_ioctl.h: the request number of a DRM ioctl. */
#define DRM_IOCTL_NR(n) _IOC_NR(n)
/* Linux enum drm_ioctl_flags: master only; callable on a render node. */
#define DRM_MASTER (1u << 1)
#define DRM_RENDER_ALLOW (1u << 5)
/* Linux drm_ioctl() keeps arguments up to this size on the stack. */
#define DRM_ARG_MAX 128

typedef int drm_ioctl_t(struct drm_file *file, void *data);

struct drm_ioctl_desc
{
	uint32_t cmd;
	drm_ioctl_t *func;
	uint32_t flags;		/* DRM_RENDER_ALLOW */
};

/* Linux drm_copy_field(): copy what fits, report the whole length. */
static int drm_copy_field(char *buf, __kernel_size_t *len, const char *value)
{
	size_t full = value ? strlen(value) : 0;
	size_t n = full < *len ? full : *len;

	*len = full;
	if (n && copy_to_user(buf, value, n) != 0)
		return -EFAULT;
	return 0;
}

static int drm_version(struct drm_file *file, void *data)
{
	const struct drm_driver *drv = file->dev->driver;
	struct drm_version *v = data;
	int ret;

	v->version_major = drv->major;
	v->version_minor = drv->minor;
	v->version_patchlevel = drv->patchlevel;
	ret = drm_copy_field(v->name, &v->name_len, drv->name);
	if (!ret)
		ret = drm_copy_field(v->date, &v->date_len, drv->date);
	if (!ret)
		ret = drm_copy_field(v->desc, &v->desc_len, drv->desc);
	return ret;
}

static int drm_getcap(struct drm_file *file, void *data)
{
	struct drm_get_cap *req = data;

	req->value = 0;
	/* Only these two are answered without modesetting. */
	switch (req->capability)
	{
	case DRM_CAP_TIMESTAMP_MONOTONIC:
		req->value = 1;
		return 0;
	case DRM_CAP_PRIME:
		if (drm_core_check_feature(file->dev, DRIVER_GEM))
			req->value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
		return 0;
	}
	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	switch (req->capability)
	{
	case DRM_CAP_DUMB_BUFFER:
		req->value = drm_core_check_feature(file->dev, DRIVER_GEM);
		return 0;
	case DRM_CAP_VBLANK_HIGH_CRTC:
	case DRM_CAP_CRTC_IN_VBLANK_EVENT:
		req->value = 1;
		return 0;
	case DRM_CAP_CURSOR_WIDTH:
		req->value = file->dev->mode_config.cursor_width;
		return 0;
	case DRM_CAP_CURSOR_HEIGHT:
		req->value = file->dev->mode_config.cursor_height;
		return 0;
	case DRM_CAP_DUMB_PREFERRED_DEPTH:
	case DRM_CAP_DUMB_PREFER_SHADOW:
	case DRM_CAP_ASYNC_PAGE_FLIP:
	case DRM_CAP_PAGE_FLIP_TARGET:
	case DRM_CAP_ADDFB2_MODIFIERS:
	case DRM_CAP_SYNCOBJ:
	case DRM_CAP_SYNCOBJ_TIMELINE:
	case DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP:
		/* Nothing behind them yet: the driver gains them with KMS. */
		return 0;
	}
	return -EINVAL;
}

bool drm_is_current_master(const struct drm_file *file)
{
	return file->dev->master == file;
}

/*
 * Become master again (Linux drm_setmaster_ioctl()): a file that was
 * master, or CAP_SYS_ADMIN, while no other file is.
 */
int drm_setmaster_ioctl(struct drm_file *file, void *data)
{
	struct drm_device *dev = file->dev;
	int ret = 0;

	(void)data;
	mutex_lock(&drm_modeset_lock);
	if (dev->master == file)
		ret = 0;
	else if (dev->master)
		ret = -EBUSY;
	else if (!file->was_master && !capable(CAP_SYS_ADMIN))
		ret = -EACCES;
	else
	{
		dev->master = file;
		file->was_master = true;
	}
	mutex_unlock(&drm_modeset_lock);
	return ret;
}

int drm_dropmaster_ioctl(struct drm_file *file, void *data)
{
	int ret = 0;

	(void)data;
	mutex_lock(&drm_modeset_lock);
	if (file->dev->master != file)
		ret = -EINVAL;
	else
		file->dev->master = NULL;
	mutex_unlock(&drm_modeset_lock);
	return ret;
}

static int drm_setclientcap(struct drm_file *file, void *data)
{
	struct drm_set_client_cap *req = data;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	switch (req->capability)
	{
	case DRM_CLIENT_CAP_STEREO_3D:
		return req->value > 1 ? -EINVAL : 0;
	case DRM_CLIENT_CAP_UNIVERSAL_PLANES:
		if (req->value > 1)
			return -EINVAL;
		file->universal_planes = req->value;
		return 0;
	case DRM_CLIENT_CAP_ATOMIC:
		if (!drm_core_check_feature(file->dev, DRIVER_ATOMIC))
			return -EOPNOTSUPP;
		if (req->value > 2)
			return -EINVAL;
		file->atomic = req->value != 0;
		file->universal_planes = file->universal_planes || file->atomic;
		return 0;
	case DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT:
		if (!file->atomic || req->value > 1)
			return -EINVAL;
		file->cursor_hotspot = req->value;
		return 0;
	case DRM_CLIENT_CAP_ASPECT_RATIO:
		if (req->value > 1)
			return -EINVAL;
		file->aspect_ratio = req->value;
		return 0;
	}
	return -EINVAL;
}

#define DRM_IOCTL_DEF(ioctl, fn, fl) \
	[DRM_IOCTL_NR(ioctl)] = { .cmd = ioctl, .func = fn, .flags = fl }

static const struct drm_ioctl_desc drm_ioctls[] = {
	DRM_IOCTL_DEF(DRM_IOCTL_VERSION, drm_version, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF(DRM_IOCTL_GEM_CLOSE, drm_gem_close_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF(DRM_IOCTL_GET_CAP, drm_getcap, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF(DRM_IOCTL_PRIME_HANDLE_TO_FD, drm_prime_handle_to_fd_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF(DRM_IOCTL_PRIME_FD_TO_HANDLE, drm_prime_fd_to_handle_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF(DRM_IOCTL_SET_MASTER, drm_setmaster_ioctl, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_DROP_MASTER, drm_dropmaster_ioctl, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETFB, drm_mode_getfb_ioctl, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETFB2, drm_mode_getfb2_ioctl, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_WAIT_VBLANK, drm_wait_vblank_ioctl, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_PAGE_FLIP, drm_mode_page_flip_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_CURSOR, drm_mode_cursor_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_CURSOR2, drm_mode_cursor2_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF(DRM_IOCTL_SET_CLIENT_CAP, drm_setclientcap, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETRESOURCES, drm_mode_getresources, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETCRTC, drm_mode_getcrtc, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETENCODER, drm_mode_getencoder, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETCONNECTOR, drm_mode_getconnector, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETPLANERESOURCES, drm_mode_getplane_res, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETPLANE, drm_mode_getplane, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_SETCRTC, drm_mode_setcrtc_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_ADDFB, drm_mode_addfb_ioctl, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_RMFB, drm_mode_rmfb_ioctl, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_DIRTYFB, drm_mode_dirtyfb_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_ADDFB2, drm_mode_addfb2_ioctl, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETPROPERTY, drm_mode_getproperty_ioctl, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_SETPROPERTY, drm_connector_property_set_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETPROPBLOB, drm_mode_getblob_ioctl, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_OBJ_GETPROPERTIES, drm_mode_obj_get_properties_ioctl, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_OBJ_SETPROPERTY, drm_mode_obj_set_property_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_ATOMIC, drm_mode_atomic_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_CREATEPROPBLOB, drm_mode_createblob_ioctl, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_DESTROYPROPBLOB, drm_mode_destroyblob_ioctl, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_CREATE_DUMB, drm_mode_create_dumb_ioctl, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_MAP_DUMB, drm_mode_mmap_dumb_ioctl, 0),
	DRM_IOCTL_DEF(DRM_IOCTL_MODE_DESTROY_DUMB, drm_mode_destroy_dumb_ioctl, 0),
};

int64_t drm_ioctl(struct drm_file *file, uint32_t cmd, void *arg)
{
	const struct drm_ioctl_desc *desc;
	uint8_t kdata[DRM_ARG_MAX];
	uint32_t nr = DRM_IOCTL_NR(cmd);
	uint32_t in_size;
	uint32_t out_size;
	uint32_t ksize;
	int ret;

	if (!file)
		return -ENODEV;
	if (_IOC_TYPE(cmd) != DRM_IOCTL_BASE)
		return -EINVAL;
	/*
	 * Driver commands sit in DRM_COMMAND_BASE .. DRM_COMMAND_END-1
	 * (Linux drm_ioctl()). Core KMS numbers start at DRM_COMMAND_END.
	 */
	if (nr >= DRM_COMMAND_BASE && nr < DRM_COMMAND_END)
	{
		if (!file->dev->driver->name ||
		    strcmp(file->dev->driver->name, "virtio_gpu") != 0)
			return -EINVAL;
		/* Linux virtio_gpu_ioctls[]: every virtgpu ioctl is RENDER_ALLOW. */
		ksize = _IOC_SIZE(cmd);
		in_size = (cmd & IOC_IN) ? ksize : 0;
		out_size = (cmd & IOC_OUT) ? ksize : 0;
		if (ksize > sizeof(kdata))
			return -EINVAL;
		memset(kdata, 0, sizeof(kdata));
		if (in_size && copy_from_user(kdata, arg, in_size) != 0)
			return -EFAULT;
		ret = virtgpu_drm_ioctl(file, nr - DRM_COMMAND_BASE, kdata);
		if (out_size && copy_to_user(arg, kdata, out_size) != 0 && !ret)
			ret = -EFAULT;
		return ret;
	}
	if (nr >= sizeof(drm_ioctls) / sizeof(drm_ioctls[0]))
		return -EINVAL;
	desc = &drm_ioctls[nr];
	if (!desc->func)
		return -EINVAL;
	/* A render node runs no modesetting and no legacy calls (Linux drm_ioctl_permit()). */
	if (file->render && !(desc->flags & DRM_RENDER_ALLOW))
		return -EACCES;
	if ((desc->flags & DRM_MASTER) && !drm_is_current_master(file))
		return -EACCES;
	ksize = _IOC_SIZE(desc->cmd);
	in_size = (cmd & IOC_IN) ? _IOC_SIZE(cmd) : 0;
	out_size = (cmd & IOC_OUT) ? _IOC_SIZE(cmd) : 0;
	if (ksize > sizeof(kdata))
		return -EINVAL;
	if (in_size > ksize)
		in_size = ksize;
	if (out_size > ksize)
		out_size = ksize;
	memset(kdata, 0, sizeof(kdata));
	if (in_size && copy_from_user(kdata, arg, in_size) != 0)
		return -EFAULT;
	ret = desc->func(file, kdata);
	if (out_size && copy_to_user(arg, kdata, out_size) != 0 && !ret)
		ret = -EFAULT;
	return ret;
}

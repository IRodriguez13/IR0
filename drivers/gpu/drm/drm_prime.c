/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: drm_prime.c
 * Description: PRIME (Linux drm_prime.c): GEM objects as dma-buf file
 *              descriptors, so processes and devices share buffers. An
 *              object has one export at a time; importing it back gives
 *              the handle its file already has.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "drm_internal.h"

#include <drm/drm.h>
#include <ir0/dma-buf.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/mutex.h>
#include <ir0/vma.h>

/* Every object's export: export, reuse and release agree under it. */
static DEFINE_MUTEX(drm_prime_lock);

static void drm_gem_dmabuf_release(struct dma_buf *dmabuf)
{
	struct drm_gem_object *obj = dmabuf->priv;

	mutex_lock(&drm_prime_lock);
	if (obj->dma_buf == dmabuf)
		obj->dma_buf = NULL;
	mutex_unlock(&drm_prime_lock);
	drm_gem_object_put(obj);
}

/* The object's pages, as the card's mmap gives them (Linux drm_gem_prime_mmap()). */
static int drm_gem_dmabuf_mmap(struct dma_buf *dmabuf, struct mmap_region *vma)
{
	struct file *filp = drm_gem_object_file(dmabuf->priv);

	fput(vma->file);
	vma->file = filp;
	return filp->op->mmap(filp, vma);
}

/*
 * No cpu_access hooks: shmem pages are cached RAM, and a driver of a
 * device that does not snoop them adds its own (Linux drm_gem_shmem).
 */
static const struct dma_buf_ops drm_gem_dmabuf_ops = {
	.release = drm_gem_dmabuf_release,
	.mmap = drm_gem_dmabuf_mmap,
};

/* @obj's export, referenced; made on the first call. Takes @obj's reference. */
static struct dma_buf *drm_gem_prime_export(struct drm_gem_object *obj, int flags)
{
	struct dma_buf *dmabuf;

	mutex_lock(&drm_prime_lock);
	dmabuf = obj->dma_buf;
	if (dmabuf && get_file_active(dmabuf->file))
	{
		mutex_unlock(&drm_prime_lock);
		drm_gem_object_put(obj);
		return dmabuf;
	}
	/* The export holds @obj until its last descriptor closes. */
	dmabuf = dma_buf_export(&drm_gem_dmabuf_ops, obj, obj->size, flags);
	if (dmabuf)
		obj->dma_buf = dmabuf;
	mutex_unlock(&drm_prime_lock);
	if (!dmabuf)
		drm_gem_object_put(obj);
	return dmabuf;
}

int drm_prime_handle_to_fd_ioctl(struct drm_file *file, void *data)
{
	struct drm_prime_handle *args = data;
	struct drm_gem_object *obj;
	struct dma_buf *dmabuf;
	int fd;

	if (!drm_core_check_feature(file->dev, DRIVER_GEM))
		return -EOPNOTSUPP;
	if (args->flags & ~(DRM_CLOEXEC | DRM_RDWR))
		return -EINVAL;
	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;
	dmabuf = drm_gem_prime_export(obj, (args->flags & DRM_RDWR) ? O_RDWR : O_RDONLY);
	if (!dmabuf)
		return -ENOMEM;
	fd = dma_buf_fd(dmabuf, args->flags & DRM_CLOEXEC);
	if (fd < 0)
	{
		dma_buf_put(dmabuf);
		return fd;
	}
	args->fd = fd;
	return 0;
}

int drm_prime_fd_to_handle_ioctl(struct drm_file *file, void *data)
{
	struct drm_prime_handle *args = data;
	struct dma_buf *dmabuf;
	struct drm_gem_object *obj;
	int ret;

	if (!drm_core_check_feature(file->dev, DRIVER_GEM))
		return -EOPNOTSUPP;
	ret = dma_buf_get(args->fd, &dmabuf);
	if (ret)
		return ret;
	obj = dmabuf->priv;
	/* Only this card's own buffers: no driver here imports foreign memory. */
	if (dmabuf->ops != &drm_gem_dmabuf_ops || obj->dev != file->dev)
		ret = -EINVAL;
	else
	{
		mutex_lock(&file->prime_lock);
		ret = drm_gem_handle_get(file, obj, &args->handle);
		mutex_unlock(&file->prime_lock);
	}
	dma_buf_put(dmabuf);
	return ret;
}

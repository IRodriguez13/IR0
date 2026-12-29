/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: drm_gem.c
 * Description: GEM objects on shmem and dumb buffers (Linux drm_gem.c,
 * drm_gem_shmem_helper.c, drm_dumb_buffers.c). A handle is per open file;
 * the card's mmap finds the object by its fake offset and hands the
 * mapping to the object's shmem file, as SysV shm does.
 */

#include "drm_internal.h"

#include <drm/drm_mode.h>
#include <ir0/err.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/page.h>
#include <ir0/pmm.h>
#include <ir0/shmem.h>
#include <ir0/vma.h>
#include <string.h>

/* Linux DRM_FILE_PAGE_OFFSET: fake offsets start at 4 GiB. */
#define DRM_FILE_PAGE_OFFSET (0x100000000ull / PAGE_SIZE_4KB)
#define DRM_GEM_MAX_SIZE (256ull << 20)

/*
 * One lock for every device's GEM lists and handle tables: they change on
 * open, close and the dumb ioctls only.
 */
static DEFINE_MUTEX(drm_gem_lock);

static uint64_t drm_gem_pages(const struct drm_gem_object *obj)
{
	return obj->size / PAGE_SIZE_4KB;
}

void drm_gem_object_get(struct drm_gem_object *obj)
{
	mutex_lock(&drm_gem_lock);
	obj->refcount++;
	mutex_unlock(&drm_gem_lock);
}

static void drm_gem_unlink(struct drm_gem_object *obj)
{
	struct drm_gem_object **at = &obj->dev->gem_objects;

	while (*at && *at != obj)
		at = &(*at)->next;
	if (*at)
		*at = obj->next;
}

void drm_gem_object_put(struct drm_gem_object *obj)
{
	int last;

	mutex_lock(&drm_gem_lock);
	last = --obj->refcount == 0;
	if (last)
		drm_gem_unlink(obj);
	mutex_unlock(&drm_gem_lock);
	if (!last)
		return;
	if (obj->funcs)
		obj->funcs->release(obj);
	/* Mappings hold the shmem file themselves; the pages go with it. */
	fput(obj->filp);
	kfree(obj);
}

const uintptr_t *drm_gem_pin_pages(struct drm_gem_object *obj)
{
	uint64_t n = drm_gem_pages(obj);
	uint64_t i;

	mutex_lock(&drm_gem_lock);
	if (obj->pin_count++ == 0)
	{
		obj->pages = kcalloc(n, sizeof(*obj->pages));
		for (i = 0; obj->pages && i < n; i++)
		{
			obj->pages[i] = shmem_read_mapping_page(obj->filp, i);
			if (!obj->pages[i])
				break;
		}
		if (!obj->pages || i < n)
		{
			while (obj->pages && i--)
				pmm_free_frame(obj->pages[i]);
			kfree(obj->pages);
			obj->pages = NULL;
			obj->pin_count = 0;
		}
	}
	mutex_unlock(&drm_gem_lock);
	return obj->pages;
}

void drm_gem_unpin_pages(struct drm_gem_object *obj)
{
	uint64_t i;

	mutex_lock(&drm_gem_lock);
	if (obj->pin_count && --obj->pin_count == 0)
	{
		for (i = 0; i < drm_gem_pages(obj); i++)
			pmm_free_frame(obj->pages[i]);
		kfree(obj->pages);
		obj->pages = NULL;
	}
	mutex_unlock(&drm_gem_lock);
}

struct drm_gem_object *drm_gem_create(struct drm_device *dev, uint64_t size)
{
	struct drm_gem_object *obj;

	size = (size + PAGE_SIZE_4KB - 1) & ~(uint64_t)(PAGE_SIZE_4KB - 1);
	if (size == 0 || size > DRM_GEM_MAX_SIZE)
		return NULL;
	obj = kmalloc(sizeof(*obj));
	if (!obj)
		return NULL;
	obj->filp = shmem_file_setup("drm mm object", size, 0);
	if (IS_ERR(obj->filp))
	{
		kfree(obj);
		return NULL;
	}
	obj->dev = dev;
	obj->size = size;
	obj->refcount = 1;
	mutex_lock(&drm_gem_lock);
	if (!dev->gem_next_pgoff)
		dev->gem_next_pgoff = DRM_FILE_PAGE_OFFSET;
	obj->mmap_pgoff = dev->gem_next_pgoff;
	dev->gem_next_pgoff += size / PAGE_SIZE_4KB;
	obj->next = dev->gem_objects;
	dev->gem_objects = obj;
	mutex_unlock(&drm_gem_lock);
	return obj;
}

int drm_gem_handle_create(struct drm_file *file, struct drm_gem_object *obj,
				 uint32_t *handle)
{
	unsigned int i;
	int ret;

	/* First, so that no handle names an object the driver has not opened. */
	ret = obj->funcs ? obj->funcs->open(obj, file) : 0;
	if (ret)
		return ret;
	mutex_lock(&drm_gem_lock);
	for (i = 0; i < DRM_FILE_MAX_HANDLES && file->handles[i]; i++)
		;
	if (i < DRM_FILE_MAX_HANDLES)
		file->handles[i] = obj;
	mutex_unlock(&drm_gem_lock);
	if (i == DRM_FILE_MAX_HANDLES)
	{
		if (obj->funcs)
			obj->funcs->close(obj, file);
		return -ENOSPC;
	}
	*handle = i + 1;
	return 0;
}

int drm_gem_handle_get(struct drm_file *file, struct drm_gem_object *obj, uint32_t *handle)
{
	unsigned int i;
	int ret;

	mutex_lock(&drm_gem_lock);
	for (i = 0; i < DRM_FILE_MAX_HANDLES; i++)
	{
		if (file->handles[i] == obj)
		{
			mutex_unlock(&drm_gem_lock);
			*handle = i + 1;
			return 0;
		}
	}
	obj->refcount++;
	mutex_unlock(&drm_gem_lock);
	ret = drm_gem_handle_create(file, obj, handle);
	if (ret)
		drm_gem_object_put(obj);
	return ret;
}

struct file *drm_gem_object_file(struct drm_gem_object *obj)
{
	return get_file(obj->filp);
}

struct drm_gem_object *drm_gem_object_lookup(struct drm_file *file, uint32_t handle)
{
	struct drm_gem_object *obj = NULL;

	mutex_lock(&drm_gem_lock);
	if (handle && handle <= DRM_FILE_MAX_HANDLES && file->handles[handle - 1])
	{
		obj = file->handles[handle - 1];
		obj->refcount++;
	}
	mutex_unlock(&drm_gem_lock);
	return obj;
}

static int drm_gem_handle_delete(struct drm_file *file, uint32_t handle)
{
	struct drm_gem_object *obj = NULL;

	mutex_lock(&drm_gem_lock);
	if (handle && handle <= DRM_FILE_MAX_HANDLES)
	{
		obj = file->handles[handle - 1];
		file->handles[handle - 1] = NULL;
	}
	mutex_unlock(&drm_gem_lock);
	if (!obj)
		return -EINVAL;
	if (obj->funcs)
		obj->funcs->close(obj, file);
	drm_gem_object_put(obj);
	return 0;
}

void drm_gem_release(struct drm_file *file)
{
	uint32_t i;

	for (i = 1; i <= DRM_FILE_MAX_HANDLES; i++)
		(void)drm_gem_handle_delete(file, i);
}

int drm_gem_close_ioctl(struct drm_file *file, void *data)
{
	struct drm_gem_close *req = data;

	if (!drm_core_check_feature(file->dev, DRIVER_GEM))
		return -EOPNOTSUPP;
	return drm_gem_handle_delete(file, req->handle);
}

/* Linux drm_mode_create_dumb() with drm_gem_shmem_dumb_create(). */
int drm_mode_create_dumb_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_create_dumb *req = data;
	struct drm_gem_object *obj;
	uint64_t pitch;
	uint64_t size;
	int ret;

	if (!drm_core_check_feature(file->dev, DRIVER_GEM | DRIVER_MODESET))
		return -EOPNOTSUPP;
	if (!req->width || !req->height || !req->bpp || req->flags)
		return -EINVAL;
	pitch = ((uint64_t)req->width * req->bpp + 7) / 8;
	size = pitch * req->height;
	if (pitch > UINT32_MAX || size > DRM_GEM_MAX_SIZE)
		return -EINVAL;
	obj = drm_gem_create(file->dev, size);
	if (!obj)
		return -ENOMEM;
	ret = drm_gem_handle_create(file, obj, &req->handle);
	if (ret)
	{
		drm_gem_object_put(obj);
		return ret;
	}
	req->pitch = (uint32_t)pitch;
	req->size = obj->size;
	return 0;
}

int drm_mode_mmap_dumb_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_map_dumb *req = data;
	struct drm_gem_object *obj;

	if (!drm_core_check_feature(file->dev, DRIVER_GEM | DRIVER_MODESET))
		return -EOPNOTSUPP;
	obj = drm_gem_object_lookup(file, req->handle);
	if (!obj)
		return -ENOENT;
	req->offset = obj->mmap_pgoff * PAGE_SIZE_4KB;
	drm_gem_object_put(obj);
	return 0;
}

int drm_mode_destroy_dumb_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_destroy_dumb *req = data;

	if (!drm_core_check_feature(file->dev, DRIVER_GEM | DRIVER_MODESET))
		return -EOPNOTSUPP;
	return drm_gem_handle_delete(file, req->handle);
}

/* Linux drm_gem_mmap(): the object whose offsets hold the mapping. */
int drm_gem_mmap(struct drm_file *file, struct mmap_region *vma)
{
	struct drm_gem_object *obj;
	struct file *filp = NULL;
	uint64_t pages = vma->length / PAGE_SIZE_4KB;

	mutex_lock(&drm_gem_lock);
	for (obj = file->dev->gem_objects; obj; obj = obj->next)
	{
		if (vma->pgoff >= obj->mmap_pgoff &&
		    vma->pgoff + pages <= obj->mmap_pgoff + drm_gem_pages(obj))
		{
			filp = get_file(obj->filp);
			vma->pgoff -= obj->mmap_pgoff;
			break;
		}
	}
	mutex_unlock(&drm_gem_lock);
	if (!filp)
		return -EINVAL;
	fput(vma->file);
	vma->file = filp;
	return filp->op->mmap(filp, vma);
}

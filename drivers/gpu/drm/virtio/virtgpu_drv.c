/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: virtgpu_drv.c
 * Description: virtio-gpu 3D device state (Linux virtgpu_kms.c): VIRGL
 * negotiated or not, and the capset table GET_CAPS looks up. Cached
 * blobs stay here; the virtqueue stays in the Rust driver.
 */

#include "virtgpu_internal.h"

#include "gpu/drm/drm_internal.h"

#include <ir0/drm/virtgpu.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <string.h>

/* Linux virtgpu_drv.h: capability ids are 1..63. */
#define VIRTGPU_MAX_CAPSET_ID 63
#define VIRTGPU_MAX_CAPSETS 16
/* Host capsets on this path are a few KiB; refuse a size that cannot fit. */
#define VIRTGPU_CAPSET_MAX_BYTES (256u * 1024u)

struct virtgpu_capset
{
	uint32_t id;
	uint32_t max_version;
	uint32_t max_size;
	uint32_t cached_version;
	uint32_t cached_size;
	uint8_t *blob;
};

static int virtgpu_virgl;
static uint32_t virtgpu_ncapsets;
static uint32_t virtgpu_capset_mask;
static struct virtgpu_capset virtgpu_capsets[VIRTGPU_MAX_CAPSETS];

void virtgpu_set_virgl(int has_virgl)
{
	virtgpu_virgl = has_virgl ? 1 : 0;
}

int virtgpu_has_virgl(void)
{
	return virtgpu_virgl;
}

int virtgpu_add_capset(uint32_t id, uint32_t max_version, uint32_t max_size)
{
	struct virtgpu_capset *c;

	if (id == 0 || id > VIRTGPU_MAX_CAPSET_ID)
		return -EINVAL;
	if (max_size == 0 || max_size > VIRTGPU_CAPSET_MAX_BYTES)
		return -EINVAL;
	if (virtgpu_ncapsets >= VIRTGPU_MAX_CAPSETS)
		return -ENOSPC;
	c = &virtgpu_capsets[virtgpu_ncapsets];
	c->id = id;
	c->max_version = max_version;
	c->max_size = max_size;
	c->cached_version = 0;
	c->cached_size = 0;
	c->blob = NULL;
	virtgpu_ncapsets++;
	virtgpu_capset_mask |= 1u << id;
	return 0;
}

uint32_t virtgpu_num_capsets(void)
{
	return virtgpu_ncapsets;
}

uint32_t virtgpu_capset_id_mask(void)
{
	return virtgpu_capset_mask;
}

/*
 * virtgpu_capset_lookup - Index of the capset @id whose max_version is at
 * least @version, or -1. Linux virtio_gpu_get_caps_ioctl().
 */
int virtgpu_capset_lookup(uint32_t id, uint32_t version, uint32_t *max_size)
{
	uint32_t i;

	for (i = 0; i < virtgpu_ncapsets; i++)
	{
		if (virtgpu_capsets[i].id == id &&
		    virtgpu_capsets[i].max_version >= version)
		{
			if (max_size)
				*max_size = virtgpu_capsets[i].max_size;
			return (int)i;
		}
	}
	return -1;
}

/*
 * virtgpu_capset_cached - Kernel pointer of the cached blob for (@id,
 * @version), or NULL. @size receives the cached length.
 */
const void *virtgpu_capset_cached(int idx, uint32_t version, uint32_t *size)
{
	struct virtgpu_capset *c;

	if (idx < 0 || (uint32_t)idx >= virtgpu_ncapsets)
		return NULL;
	c = &virtgpu_capsets[idx];
	if (!c->blob || c->cached_version != version)
		return NULL;
	if (size)
		*size = c->cached_size;
	return c->blob;
}

/*
 * virtgpu_capset_store - Keep @blob of @size bytes as the cache of capset
 * @idx version @version. Replaces a previous cache of that slot.
 */
int virtgpu_capset_store(int idx, uint32_t version, const void *blob, uint32_t size)
{
	struct virtgpu_capset *c;
	uint8_t *copy;

	if (idx < 0 || (uint32_t)idx >= virtgpu_ncapsets || !blob || size == 0)
		return -EINVAL;
	c = &virtgpu_capsets[idx];
	copy = kmalloc(size);
	if (!copy)
		return -ENOMEM;
	memcpy(copy, blob, size);
	kfree(c->blob);
	c->blob = copy;
	c->cached_version = version;
	c->cached_size = size;
	return 0;
}

/* Linux ida: context ids start at 1 and are not reused in this step. */
static uint32_t virtgpu_next_ctx = 1;

int virtgpu_file_open(struct drm_file *file)
{
	struct virtgpu_fpriv *fp;

	if (!virtgpu_has_virgl())
		return 0;
	fp = kmalloc(sizeof(*fp));
	if (!fp)
		return -ENOMEM;
	fp->ctx_id = virtgpu_next_ctx++;
	fp->context_created = 0;
	file->driver_priv = fp;
	return 0;
}

void virtgpu_file_close(struct drm_file *file)
{
	struct virtgpu_fpriv *fp = file->driver_priv;

	if (!fp)
		return;
	if (fp->context_created)
		(void)virtgpu_hw_ctx_destroy(fp->ctx_id);
	kfree(fp);
	file->driver_priv = NULL;
}

int virtgpu_create_context(struct drm_file *file)
{
	struct virtgpu_fpriv *fp = file->driver_priv;
	int ret;

	if (!virtgpu_has_virgl())
		return 0;
	if (!fp)
		return -EINVAL;
	if (fp->context_created)
		return 0;
	ret = virtgpu_hw_ctx_create(fp->ctx_id);
	if (ret)
		return ret;
	fp->context_created = 1;
	return 0;
}

uint32_t virtgpu_file_ctx_id(const struct drm_file *file)
{
	const struct virtgpu_fpriv *fp = file->driver_priv;

	return fp ? fp->ctx_id : 0;
}

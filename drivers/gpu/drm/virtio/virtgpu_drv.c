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
#include <ir0/atomic.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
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
	uint8_t *blob;		/* max_size bytes, made by the first request */
};

static int virtgpu_virgl;
static uint32_t virtgpu_ncapsets;
static uint64_t virtgpu_capset_mask;
/* Filled by probe; after that only the cached_* fields and blob change. */
static struct virtgpu_capset virtgpu_capsets[VIRTGPU_MAX_CAPSETS];
/* The cached blobs. Held while the host answers, so one request asks it. */
static DEFINE_MUTEX(virtgpu_capset_lock);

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
	virtgpu_capset_mask |= 1ull << id;
	return 0;
}

uint32_t virtgpu_num_capsets(void)
{
	return virtgpu_ncapsets;
}

uint64_t virtgpu_capset_id_mask(void)
{
	return virtgpu_capset_mask;
}

int virtgpu_capset_lookup(uint32_t id, uint32_t version, uint32_t *max_size)
{
	uint32_t i;

	for (i = 0; i < virtgpu_ncapsets; i++)
	{
		if (virtgpu_capsets[i].id == id &&
		    virtgpu_capsets[i].max_version >= version)
		{
			*max_size = virtgpu_capsets[i].max_size;
			return (int)i;
		}
	}
	return -1;
}

int virtgpu_capset_read(int idx, uint32_t version, void *blob)
{
	struct virtgpu_capset *c = &virtgpu_capsets[idx];
	int n;

	mutex_lock(&virtgpu_capset_lock);
	if (c->cached_size == 0 || c->cached_version != version)
	{
		c->cached_size = 0;
		if (!c->blob)
			c->blob = kmalloc(c->max_size);
		n = c->blob ? virtgpu_hw_get_capset(c->id, version, c->blob,
						    c->max_size) : -ENOMEM;
		if (n <= 0)
		{
			mutex_unlock(&virtgpu_capset_lock);
			return n ? n : -EIO;
		}
		c->cached_version = version;
		c->cached_size = (uint32_t)n;
	}
	n = (int)c->cached_size;
	memcpy(blob, c->blob, c->cached_size);
	mutex_unlock(&virtgpu_capset_lock);
	return n;
}

/* Linux ida: context ids start at 1 and are not reused in this step. */
static atomic_t virtgpu_last_ctx = ATOMIC_INIT(0);

int virtgpu_file_open(struct drm_file *file)
{
	struct virtgpu_fpriv *fp;

	if (!virtgpu_has_virgl())
		return 0;
	fp = kmalloc(sizeof(*fp));
	if (!fp)
		return -ENOMEM;
	fp->ctx_id = (uint32_t)atomic_add_return(1, &virtgpu_last_ctx);
	mutex_init(&fp->context_lock);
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
	mutex_lock(&fp->context_lock);
	ret = fp->context_created ? 0 : virtgpu_hw_ctx_create(fp->ctx_id);
	if (!ret)
		fp->context_created = 1;
	mutex_unlock(&fp->context_lock);
	return ret;
}

uint32_t virtgpu_file_ctx_id(const struct drm_file *file)
{
	const struct virtgpu_fpriv *fp = file->driver_priv;

	return fp ? fp->ctx_id : 0;
}

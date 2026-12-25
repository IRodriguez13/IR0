/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: drm_fb.c
 * Description: Framebuffers and modesetting (Linux drm_framebuffer.c,
 * drm_atomic.c, drm_crtc.c's SETCRTC and drm_atomic_helper.c): every
 * change of what a CRTC shows is one commit of new plane, CRTC and
 * connector states; legacy SETCRTC builds such a commit, as Linux's
 * drm_atomic_helper_set_config() does.
 */

#include "drm_internal.h"

#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <ir0/capability.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/page.h>
#include <ir0/paging.h>
#include <string.h>

/* Linux DRM_MODE_FB_DIRTY_MAX_CLIPS. */
#define DRM_DIRTY_MAX_CLIPS 256
#define DRM_SETCRTC_MAX_CONNECTORS DRM_MAX_CONNECTORS

DEFINE_MUTEX(drm_modeset_lock);

static uint32_t drm_format_cpp(uint32_t format)
{
	switch (format)
	{
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ARGB8888:
		return 4;
	}
	return 0;
}

/* The legacy depth of @format (Linux drm_format_info.depth). */
static uint32_t drm_format_depth(uint32_t format)
{
	return format == DRM_FORMAT_ARGB8888 ? 32 : 24;
}

static void drm_framebuffer_get(struct drm_framebuffer *fb)
{
	if (fb)
		fb->refcount++;
}

/* Called with drm_modeset_lock held. */
static void drm_framebuffer_put(struct drm_framebuffer *fb)
{
	const struct drm_kms_funcs *kms;

	if (!fb || --fb->refcount)
		return;
	kms = fb->dev->driver->kms;
	if (kms && kms->fb_destroy)
		kms->fb_destroy(fb);
	drm_mode_object_remove(fb->dev, &fb->base);
	drm_gem_unpin_pages(fb->obj);
	drm_gem_object_put(fb->obj);
	kfree(fb);
}

struct drm_framebuffer *drm_framebuffer_lookup(struct drm_device *dev, uint32_t id)
{
	return (struct drm_framebuffer *)drm_mode_object_find(dev, id, DRM_MODE_OBJECT_FB);
}

/* One plane's new state; the old one's framebuffer reference moves over. */
void drm_plane_commit(struct drm_plane *plane, const struct drm_plane_state *state)
{
	const struct drm_kms_funcs *kms = plane->dev->driver->kms;
	struct drm_framebuffer *old = plane->state.fb;

	drm_framebuffer_get(state->fb);
	plane->state = *state;
	if (kms && kms->plane_update)
		kms->plane_update(plane);
	drm_framebuffer_put(old);
}

/* Add to @state what turns @crtc off: no planes on it, no connectors to it. */
static void drm_atomic_disable_crtc(struct drm_atomic_state *state, struct drm_crtc *crtc)
{
	struct drm_mode_config *config = &crtc->dev->mode_config;
	struct drm_crtc_state *cs;
	unsigned int i;

	for (i = 0; i < config->num_plane; i++)
	{
		if (config->planes[i]->state.crtc == crtc)
			memset(drm_atomic_plane(state, config->planes[i]), 0, sizeof(struct drm_plane_state));
	}
	for (i = 0; i < config->num_connector; i++)
	{
		if (config->connectors[i]->state.crtc == crtc)
			drm_atomic_connector(state, config->connectors[i])->crtc = NULL;
	}
	cs = drm_atomic_crtc(state, crtc);
	cs->active = false;
	(void)drm_atomic_set_mode_blob(state, crtc, NULL);
}

/*
 * Remove @fb from every plane, then drop its owner's reference (Linux
 * drm_framebuffer_remove(): a CRTC whose primary plane showed it goes off).
 */
static void drm_framebuffer_remove(struct drm_framebuffer *fb)
{
	struct drm_mode_config *config = &fb->dev->mode_config;
	struct drm_atomic_state state;
	unsigned int i;

	drm_atomic_state_init(&state, fb->dev);
	for (i = 0; i < config->num_plane; i++)
	{
		struct drm_plane *plane = config->planes[i];

		if (plane->state.fb != fb)
			continue;
		if (plane->type == DRM_PLANE_TYPE_PRIMARY && plane->state.crtc)
			drm_atomic_disable_crtc(&state, plane->state.crtc);
		else
			memset(drm_atomic_plane(&state, plane), 0, sizeof(struct drm_plane_state));
	}
	drm_atomic_commit(&state);
	fb->owner = NULL;
	drm_framebuffer_put(fb);
}

void drm_fb_release(struct drm_file *file)
{
	struct drm_mode_config *config = &file->dev->mode_config;
	unsigned int i;

	mutex_lock(&drm_modeset_lock);
	for (i = 0; i < DRM_MAX_OBJECTS; i++)
	{
		struct drm_mode_object *obj = config->objects[i];

		if (obj && obj->type == DRM_MODE_OBJECT_FB &&
		    ((struct drm_framebuffer *)obj)->owner == file)
			drm_framebuffer_remove((struct drm_framebuffer *)obj);
	}
	mutex_unlock(&drm_modeset_lock);
}

/*
 * A framebuffer over @file's GEM @handle; @owner is the file that may
 * remove it, NULL for the core's own (the legacy cursor's).
 */
static int drm_framebuffer_add(struct drm_file *file, struct drm_file *owner, uint32_t width,
			       uint32_t height, uint32_t format, uint32_t handle, uint32_t pitch,
			       uint32_t offset, uint32_t *fb_id)
{
	struct drm_device *dev = file->dev;
	const struct drm_kms_funcs *kms = dev->driver->kms;
	struct drm_mode_config *config = &dev->mode_config;
	struct drm_framebuffer *fb;
	uint32_t cpp = drm_format_cpp(format);
	int ret;

	if (!drm_core_check_feature(dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	if (!cpp || width < config->min_width || width > config->max_width ||
	    height < config->min_height || height > config->max_height)
		return -EINVAL;
	if (pitch < width * cpp)
		return -EINVAL;
	fb = kmalloc(sizeof(*fb));
	if (!fb)
		return -ENOMEM;
	fb->obj = drm_gem_object_lookup(file, handle);
	if (!fb->obj)
	{
		kfree(fb);
		return -ENOENT;
	}
	if ((uint64_t)offset + (uint64_t)pitch * (height - 1) + width * cpp > fb->obj->size)
	{
		ret = -EINVAL;
		goto out_obj;
	}
	fb->pages = drm_gem_pin_pages(fb->obj);
	if (!fb->pages)
	{
		ret = -ENOMEM;
		goto out_obj;
	}
	fb->dev = dev;
	fb->owner = owner;
	fb->refcount = 1;
	fb->format = format;
	fb->width = width;
	fb->height = height;
	fb->pitch = pitch;
	fb->offset = offset;
	mutex_lock(&drm_modeset_lock);
	ret = drm_mode_object_add(dev, &fb->base, DRM_MODE_OBJECT_FB);
	if (!ret && kms && kms->fb_create)
	{
		ret = kms->fb_create(fb);
		if (ret)
			drm_mode_object_remove(dev, &fb->base);
	}
	mutex_unlock(&drm_modeset_lock);
	if (ret)
	{
		drm_gem_unpin_pages(fb->obj);
		goto out_obj;
	}
	*fb_id = fb->base.id;
	return 0;
out_obj:
	drm_gem_object_put(fb->obj);
	kfree(fb);
	return ret;
}

int drm_mode_addfb2_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_fb_cmd2 *req = data;
	unsigned int i;

	if (req->flags & ~DRM_MODE_FB_MODIFIERS)
		return -EINVAL;
	/* One plane, linear. */
	for (i = 1; i < 4; i++)
	{
		if (req->handles[i] || req->pitches[i] || req->offsets[i])
			return -EINVAL;
	}
	if ((req->flags & DRM_MODE_FB_MODIFIERS) && req->modifier[0] != DRM_FORMAT_MOD_LINEAR)
		return -EINVAL;
	return drm_framebuffer_add(file, file, req->width, req->height, req->pixel_format,
				   req->handles[0], req->pitches[0], req->offsets[0],
				   &req->fb_id);
}

/* Linux drm_mode_legacy_fb_format(): bpp and depth name the format. */
int drm_mode_addfb_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_fb_cmd *req = data;
	uint32_t format;

	if (req->bpp == 32 && req->depth == 24)
		format = DRM_FORMAT_XRGB8888;
	else if (req->bpp == 32 && req->depth == 32)
		format = DRM_FORMAT_ARGB8888;
	else
		return -EINVAL;
	return drm_framebuffer_add(file, file, req->width, req->height, format, req->handle,
				   req->pitch, 0, &req->fb_id);
}

/*
 * A new handle of @fb's buffer for @file, or 0: only the master and
 * CAP_SYS_ADMIN may read another client's pixels (Linux drm_mode_getfb()).
 * drm_modeset_lock held.
 */
static int drm_framebuffer_handle(struct drm_file *file, struct drm_framebuffer *fb,
				  uint32_t *handle)
{
	int ret;

	*handle = 0;
	if (!drm_is_current_master(file) && !capable(CAP_SYS_ADMIN))
		return 0;
	drm_gem_object_get(fb->obj);
	ret = drm_gem_handle_create(file, fb->obj, handle);
	if (ret)
		drm_gem_object_put(fb->obj);
	return ret;
}

int drm_mode_getfb_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_fb_cmd *r = data;
	struct drm_framebuffer *fb;
	int ret;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	mutex_lock(&drm_modeset_lock);
	fb = drm_framebuffer_lookup(file->dev, r->fb_id);
	if (!fb)
	{
		mutex_unlock(&drm_modeset_lock);
		return -ENOENT;
	}
	r->width = fb->width;
	r->height = fb->height;
	r->pitch = fb->pitch;
	r->bpp = drm_format_cpp(fb->format) * 8;
	r->depth = drm_format_depth(fb->format);
	ret = drm_framebuffer_handle(file, fb, &r->handle);
	mutex_unlock(&drm_modeset_lock);
	return ret;
}

int drm_mode_getfb2_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_fb_cmd2 *r = data;
	struct drm_framebuffer *fb;
	int ret;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	mutex_lock(&drm_modeset_lock);
	fb = drm_framebuffer_lookup(file->dev, r->fb_id);
	if (!fb)
	{
		mutex_unlock(&drm_modeset_lock);
		return -ENOENT;
	}
	memset(r, 0, sizeof(*r));
	r->fb_id = fb->base.id;
	r->width = fb->width;
	r->height = fb->height;
	r->pixel_format = fb->format;
	/* One linear plane: no modifiers, no DRM_MODE_FB_MODIFIERS. */
	r->pitches[0] = fb->pitch;
	r->offsets[0] = fb->offset;
	ret = drm_framebuffer_handle(file, fb, &r->handles[0]);
	mutex_unlock(&drm_modeset_lock);
	return ret;
}

int drm_mode_rmfb_ioctl(struct drm_file *file, void *data)
{
	uint32_t id = *(uint32_t *)data;
	struct drm_framebuffer *fb;
	int ret = 0;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	mutex_lock(&drm_modeset_lock);
	fb = drm_framebuffer_lookup(file->dev, id);
	if (!fb || fb->owner != file)
		ret = -ENOENT;
	else
		drm_framebuffer_remove(fb);
	mutex_unlock(&drm_modeset_lock);
	return ret;
}

int drm_mode_dirtyfb_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_fb_dirty_cmd *req = data;
	const struct drm_kms_funcs *kms = file->dev->driver->kms;
	struct drm_clip_rect *clips = NULL;
	struct drm_framebuffer *fb;
	unsigned int n = req->num_clips;
	int ret = 0;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	if (req->flags & ~DRM_MODE_FB_DIRTY_FLAGS)
		return -EINVAL;
	if ((req->flags & DRM_MODE_FB_DIRTY_ANNOTATE_COPY) && (n % 2))
		return -EINVAL;
	if (n > DRM_DIRTY_MAX_CLIPS || (n && !req->clips_ptr))
		return -EINVAL;
	if (n)
	{
		clips = kcalloc(n, sizeof(*clips));
		if (!clips)
			return -ENOMEM;
		if (copy_from_user(clips, (void *)(uintptr_t)req->clips_ptr, n * sizeof(*clips)))
		{
			kfree(clips);
			return -EFAULT;
		}
	}
	mutex_lock(&drm_modeset_lock);
	fb = drm_framebuffer_lookup(file->dev, req->fb_id);
	if (!fb)
		ret = -ENOENT;
	else if (!kms || !kms->fb_dirty)
		ret = -ENOSYS;
	else
		kms->fb_dirty(fb, clips, n);
	mutex_unlock(&drm_modeset_lock);
	kfree(clips);
	return ret;
}

/* Linux drm_mode_convert_umode(). */
int drm_mode_from_user(struct drm_display_mode *out, const struct drm_mode_modeinfo *in)
{
	if (!in->clock || !in->hdisplay || !in->vdisplay ||
	    in->hsync_start < in->hdisplay || in->hsync_end < in->hsync_start ||
	    in->htotal < in->hsync_end || in->vsync_start < in->vdisplay ||
	    in->vsync_end < in->vsync_start || in->vtotal < in->vsync_end)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	out->clock = (int)in->clock;
	out->hdisplay = in->hdisplay;
	out->hsync_start = in->hsync_start;
	out->hsync_end = in->hsync_end;
	out->htotal = in->htotal;
	out->hskew = in->hskew;
	out->vdisplay = in->vdisplay;
	out->vsync_start = in->vsync_start;
	out->vsync_end = in->vsync_end;
	out->vtotal = in->vtotal;
	out->vscan = in->vscan;
	out->flags = in->flags;
	out->type = in->type;
	memcpy(out->name, in->name, sizeof(out->name));
	out->name[sizeof(out->name) - 1] = 0;
	return 0;
}

/*
 * Show @fb on @crtc in @umode, panned to (@x, @y), through @connectors
 * (Linux drm_atomic_helper_set_config()); @umode NULL turns @crtc off.
 * drm_modeset_lock held.
 */
static int drm_mode_set_config_locked(struct drm_crtc *crtc, struct drm_framebuffer *fb,
				      const struct drm_mode_modeinfo *umode,
				      struct drm_connector *const *connectors, unsigned int count,
				      uint32_t x, uint32_t y)
{
	struct drm_device *dev = crtc->dev;
	struct drm_mode_config *config = &dev->mode_config;
	struct drm_property_blob *blob;
	struct drm_display_mode mode;
	struct drm_atomic_state state;
	struct drm_plane_state *primary;
	unsigned int i;
	int ret;

	drm_atomic_state_init(&state, dev);
	if (!umode)
	{
		if (fb || count)
			return -EINVAL;
		drm_atomic_disable_crtc(&state, crtc);
		drm_atomic_commit(&state);
		return 0;
	}
	if (drm_mode_from_user(&mode, umode))
		return -EINVAL;
	if (!fb || !count)
		return fb ? -EINVAL : -ENOENT;
	/* MODE_ID from the mode. */
	blob = drm_property_blob_create(dev, NULL, umode, sizeof(*umode));
	if (!blob)
		return -ENOMEM;
	ret = drm_atomic_set_mode_blob(&state, crtc, blob);
	if (ret)
		goto out;
	drm_atomic_crtc(&state, crtc)->active = true;
	for (i = 0; i < config->num_connector; i++)
	{
		if (config->connectors[i]->state.crtc == crtc)
			drm_atomic_connector(&state, config->connectors[i])->crtc = NULL;
	}
	for (i = 0; i < count; i++)
		drm_atomic_connector(&state, connectors[i])->crtc = crtc;
	primary = drm_atomic_plane(&state, crtc->primary);
	primary->crtc = crtc;
	primary->fb = fb;
	primary->crtc_x = 0;
	primary->crtc_y = 0;
	primary->crtc_w = mode.hdisplay;
	primary->crtc_h = mode.vdisplay;
	primary->src_x = x << 16;
	primary->src_y = y << 16;
	primary->src_w = (uint32_t)mode.hdisplay << 16;
	primary->src_h = (uint32_t)mode.vdisplay << 16;
	ret = drm_atomic_check(&state, true);
	if (!ret)
		drm_atomic_commit(&state);
out:
	/* The commit holds the blob it kept; this was the creator's hold. */
	drm_property_blob_put(dev, blob);
	return ret;
}

int drm_mode_set_config(struct drm_crtc *crtc, struct drm_framebuffer *fb,
			const struct drm_mode_modeinfo *umode,
			struct drm_connector *const *connectors, unsigned int count)
{
	int ret;

	mutex_lock(&drm_modeset_lock);
	ret = drm_mode_set_config_locked(crtc, fb, umode, connectors, count, 0, 0);
	mutex_unlock(&drm_modeset_lock);
	return ret;
}

int drm_mode_setcrtc_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_crtc *req = data;
	struct drm_device *dev = file->dev;
	struct drm_connector *connectors[DRM_SETCRTC_MAX_CONNECTORS];
	struct drm_framebuffer *fb = NULL;
	struct drm_crtc *crtc;
	unsigned int i;
	int ret;

	if (!drm_core_check_feature(dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	if (req->count_connectors > DRM_SETCRTC_MAX_CONNECTORS)
		return -EINVAL;
	for (i = 0; i < req->count_connectors; i++)
	{
		uint32_t id;
		struct drm_mode_object *obj;

		if (copy_from_user(&id, (uint32_t *)(uintptr_t)req->set_connectors_ptr + i, sizeof(id)))
			return -EFAULT;
		obj = drm_mode_object_find(dev, id, DRM_MODE_OBJECT_CONNECTOR);
		if (!obj)
			return -ENOENT;
		connectors[i] = (struct drm_connector *)obj;
	}

	mutex_lock(&drm_modeset_lock);
	crtc = (struct drm_crtc *)drm_mode_object_find(dev, req->crtc_id, DRM_MODE_OBJECT_CRTC);
	if (!crtc)
	{
		ret = -ENOENT;
		goto out;
	}
	if (req->mode_valid)
	{
		/* fb_id -1: keep the framebuffer the CRTC shows. */
		fb = req->fb_id == UINT32_MAX ? crtc->primary->state.fb
					      : drm_framebuffer_lookup(dev, req->fb_id);
		if (!fb)
		{
			ret = -ENOENT;
			goto out;
		}
	}
	else if (req->fb_id)
	{
		ret = -EINVAL;
		goto out;
	}
	ret = drm_mode_set_config_locked(crtc, fb, req->mode_valid ? &req->mode : NULL,
					 connectors, req->count_connectors, req->x, req->y);
out:
	mutex_unlock(&drm_modeset_lock);
	return ret;
}

/*
 * The legacy cursor (Linux drm_mode_cursor_universal()): a buffer becomes
 * an internal framebuffer only the cursor plane holds; position and
 * hotspot change the plane in a commit.
 */
static int drm_mode_cursor_common(struct drm_file *file, const struct drm_mode_cursor2 *req)
{
	struct drm_device *dev = file->dev;
	struct drm_atomic_state *state;
	struct drm_plane_state *ps;
	struct drm_framebuffer *fb = NULL;
	struct drm_crtc *crtc;
	int32_t x, y;
	int ret = 0;

	if (!drm_core_check_feature(dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	if (!req->flags || (req->flags & ~DRM_MODE_CURSOR_FLAGS))
		return -EINVAL;
	if ((req->flags & DRM_MODE_CURSOR_BO) && req->handle)
	{
		uint32_t fb_id;

		ret = drm_framebuffer_add(file, NULL, req->width, req->height, DRM_FORMAT_ARGB8888,
					  req->handle, req->width * 4, 0, &fb_id);
		if (ret)
			return ret;
		fb = drm_framebuffer_lookup(dev, fb_id);
	}
	state = kmalloc(sizeof(*state));
	if (!state)
	{
		ret = -ENOMEM;
		goto out_fb;
	}
	drm_atomic_state_init(state, dev);
	mutex_lock(&drm_modeset_lock);
	crtc = (struct drm_crtc *)drm_mode_object_find(dev, req->crtc_id, DRM_MODE_OBJECT_CRTC);
	if (!crtc)
	{
		ret = -ENOENT;
		goto out;
	}
	if (!crtc->cursor)
	{
		ret = -ENXIO;
		goto out;
	}
	x = req->flags & DRM_MODE_CURSOR_MOVE ? req->x : crtc->cursor_x;
	y = req->flags & DRM_MODE_CURSOR_MOVE ? req->y : crtc->cursor_y;
	ps = drm_atomic_plane(state, crtc->cursor);
	if (!(req->flags & DRM_MODE_CURSOR_BO))
	{
		fb = crtc->cursor->state.fb;
		drm_framebuffer_get(fb);
	}
	else
	{
		ps->hotspot_x = req->hot_x;
		ps->hotspot_y = req->hot_y;
	}
	if (fb)
	{
		ps->crtc = crtc;
		ps->fb = fb;
		ps->crtc_x = x;
		ps->crtc_y = y;
		ps->crtc_w = fb->width;
		ps->crtc_h = fb->height;
		ps->src_x = 0;
		ps->src_y = 0;
		ps->src_w = fb->width << 16;
		ps->src_h = fb->height << 16;
	}
	else
		memset(ps, 0, sizeof(*ps));
	ret = drm_atomic_check(state, false);
	if (!ret)
	{
		drm_atomic_commit(state);
		if (req->flags & DRM_MODE_CURSOR_MOVE)
		{
			crtc->cursor_x = req->x;
			crtc->cursor_y = req->y;
		}
	}
out:
	mutex_unlock(&drm_modeset_lock);
	kfree(state);
out_fb:
	/* The plane holds what it shows; this hold was the lookup's. */
	if (fb)
	{
		mutex_lock(&drm_modeset_lock);
		drm_framebuffer_put(fb);
		mutex_unlock(&drm_modeset_lock);
	}
	return ret;
}

int drm_mode_cursor_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_cursor *req = data;
	struct drm_mode_cursor2 req2 = { 0 };

	memcpy(&req2, req, sizeof(*req));
	return drm_mode_cursor_common(file, &req2);
}

int drm_mode_cursor2_ioctl(struct drm_file *file, void *data)
{
	return drm_mode_cursor_common(file, data);
}

void drm_fb_memcpy(void *dst, uint32_t dst_pitch, const struct drm_framebuffer *fb,
		   const struct drm_clip_rect *clip)
{
	uint32_t cpp = drm_format_cpp(fb->format);
	uint32_t words = (uint32_t)(clip->x2 - clip->x1) * cpp / 4;
	uint32_t y;

	/* Device memory takes whole aligned words: every format has 4 bytes. */
	if ((fb->offset | fb->pitch | dst_pitch) & 3)
		return;
	for (y = clip->y1; y < clip->y2; y++)
	{
		volatile uint32_t *out = (volatile uint32_t *)((uint8_t *)dst +
							       (size_t)(y - clip->y1) * dst_pitch);
		uint64_t at = fb->offset + (uint64_t)y * fb->pitch + (uint64_t)clip->x1 * cpp;
		uint32_t i = 0;

		while (i < words)
		{
			const uint32_t *in = (const uint32_t *)((uint8_t *)phys_to_virt(
				fb->pages[at / PAGE_SIZE_4KB]) + at % PAGE_SIZE_4KB);
			uint32_t run = (uint32_t)((PAGE_SIZE_4KB - at % PAGE_SIZE_4KB) / 4);

			if (run > words - i)
				run = words - i;
			at += (uint64_t)run * 4;
			while (run--)
				out[i++] = *in++;
		}
	}
}

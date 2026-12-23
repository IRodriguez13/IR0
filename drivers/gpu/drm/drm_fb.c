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
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <string.h>

/* Linux DRM_MODE_FB_DIRTY_MAX_CLIPS. */
#define DRM_DIRTY_MAX_CLIPS 256
#define DRM_SETCRTC_MAX_CONNECTORS DRM_MAX_CONNECTORS

/* Serialises commits and framebuffer changes of every device. */
static DEFINE_MUTEX(drm_modeset_lock);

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

static struct drm_framebuffer *drm_framebuffer_lookup(struct drm_device *dev, uint32_t id)
{
	return (struct drm_framebuffer *)drm_mode_object_find(dev, id, DRM_MODE_OBJECT_FB);
}

/* One plane's new state; the old one's framebuffer reference moves over. */
static void drm_plane_commit(struct drm_plane *plane, const struct drm_plane_state *state)
{
	const struct drm_kms_funcs *kms = plane->dev->driver->kms;
	struct drm_framebuffer *old = plane->state.fb;

	drm_framebuffer_get(state->fb);
	plane->state = *state;
	if (kms && kms->plane_update)
		kms->plane_update(plane);
	drm_framebuffer_put(old);
}

/* Turn @crtc off: no planes on it, no connectors to it. */
static void drm_crtc_disable(struct drm_crtc *crtc)
{
	struct drm_mode_config *config = &crtc->dev->mode_config;
	struct drm_plane_state off = { 0 };
	unsigned int i;

	for (i = 0; i < config->num_plane; i++)
	{
		if (config->planes[i]->state.crtc == crtc)
			drm_plane_commit(config->planes[i], &off);
	}
	for (i = 0; i < config->num_connector; i++)
	{
		if (config->connectors[i]->state.crtc == crtc)
			config->connectors[i]->state.crtc = NULL;
	}
	memset(&crtc->state, 0, sizeof(crtc->state));
}

/* Remove @fb from every plane, then drop its owner's reference (RMFB). */
static void drm_framebuffer_remove(struct drm_framebuffer *fb)
{
	struct drm_mode_config *config = &fb->dev->mode_config;
	unsigned int i;

	for (i = 0; i < config->num_plane; i++)
	{
		struct drm_plane *plane = config->planes[i];

		if (plane->state.fb != fb)
			continue;
		if (plane->type == DRM_PLANE_TYPE_PRIMARY && plane->state.crtc)
			drm_crtc_disable(plane->state.crtc);
		else
		{
			struct drm_plane_state off = { 0 };

			drm_plane_commit(plane, &off);
		}
	}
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

static int drm_framebuffer_add(struct drm_file *file, uint32_t width, uint32_t height,
			       uint32_t format, uint32_t handle, uint32_t pitch,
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
	fb->owner = file;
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
	return drm_framebuffer_add(file, req->width, req->height, req->pixel_format,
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
	return drm_framebuffer_add(file, req->width, req->height, format, req->handle,
				   req->pitch, 0, &req->fb_id);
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
static int drm_mode_from_user(struct drm_display_mode *out, const struct drm_mode_modeinfo *in)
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

int drm_mode_setcrtc_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_crtc *req = data;
	struct drm_device *dev = file->dev;
	struct drm_mode_config *config = &dev->mode_config;
	struct drm_connector *connectors[DRM_SETCRTC_MAX_CONNECTORS];
	struct drm_display_mode mode;
	struct drm_plane_state primary = { 0 };
	struct drm_framebuffer *fb;
	struct drm_crtc *crtc;
	unsigned int i;
	int ret = 0;

	if (!drm_core_check_feature(dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	if (req->count_connectors > DRM_SETCRTC_MAX_CONNECTORS)
		return -EINVAL;
	if (req->mode_valid && drm_mode_from_user(&mode, &req->mode))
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
	if (!req->mode_valid)
	{
		if (req->fb_id || req->count_connectors)
			ret = -EINVAL;
		else
			drm_crtc_disable(crtc);
		goto out;
	}
	/* fb_id -1: keep the framebuffer the CRTC shows. */
	fb = req->fb_id == UINT32_MAX ? crtc->primary->state.fb
				      : drm_framebuffer_lookup(dev, req->fb_id);
	if (!fb)
	{
		ret = -ENOENT;
		goto out;
	}
	if (!req->count_connectors || mode.hdisplay > fb->width || mode.vdisplay > fb->height ||
	    req->x > fb->width - mode.hdisplay || req->y > fb->height - mode.vdisplay)
	{
		ret = -EINVAL;
		goto out;
	}
	for (i = 0; i < req->count_connectors; i++)
	{
		if (!(connectors[i]->encoder->possible_crtcs & (1u << crtc->index)))
		{
			ret = -EINVAL;
			goto out;
		}
	}
	/* The new states: connectors, the CRTC, then its primary plane. */
	for (i = 0; i < config->num_connector; i++)
	{
		if (config->connectors[i]->state.crtc == crtc)
			config->connectors[i]->state.crtc = NULL;
	}
	for (i = 0; i < req->count_connectors; i++)
		connectors[i]->state.crtc = crtc;
	crtc->state.enable = true;
	crtc->state.active = true;
	crtc->state.mode = mode;
	primary.crtc = crtc;
	primary.fb = fb;
	primary.crtc_w = mode.hdisplay;
	primary.crtc_h = mode.vdisplay;
	primary.src_x = req->x << 16;
	primary.src_y = req->y << 16;
	primary.src_w = (uint32_t)mode.hdisplay << 16;
	primary.src_h = (uint32_t)mode.vdisplay << 16;
	drm_plane_commit(crtc->primary, &primary);
out:
	mutex_unlock(&drm_modeset_lock);
	return ret;
}

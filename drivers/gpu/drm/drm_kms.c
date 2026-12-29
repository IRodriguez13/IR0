/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: drm_kms.c
 * Description: KMS objects and the ioctls that list them (Linux
 * drm_mode_object.c, drm_mode_config.c, drm_crtc.c, drm_plane.c,
 * drm_encoder.c, drm_connector.c, drm_modes.c): an id per object, CVT
 * modes, and the count-then-copy rule of every list ioctl.
 */

#include "drm_internal.h"

#include <drm/drm_mode.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <string.h>

/* virtio-gpu's cursor and Linux's default limits for a virtual output. */
#define DRM_CURSOR_SIZE 64
#define DRM_MIN_SIZE 32
#define DRM_MAX_SIZE 8192

/* An EDID block, and where the first one says how many follow. */
#define EDID_LENGTH 128
#define EDID_EXTENSIONS 126

/* CVT 1.2 reduced blanking (Linux drm_cvt_mode()). */
#define CVT_RB_H_BLANK 160
#define CVT_RB_H_SYNC 32
#define CVT_RB_MIN_V_BLANK_US 460
#define CVT_RB_V_FPORCH 3
#define CVT_MIN_V_BPORCH 6
#define CVT_CLOCK_STEP_KHZ 250
#define CVT_REFRESH 60
/* Linux enum subpixel_order: SubPixelUnknown. */
#define DRM_SUBPIXEL_UNKNOWN 0

int drm_mode_object_add(struct drm_device *dev,
			       struct drm_mode_object *obj, uint32_t type)
{
	struct drm_mode_config *config = &dev->mode_config;
	unsigned int i;

	for (i = 0; i < DRM_MAX_OBJECTS; i++)
	{
		if (!config->objects[i])
		{
			config->objects[i] = obj;
			obj->id = i + 1;
			obj->type = type;
			return 0;
		}
	}
	return -ENOSPC;
}

void drm_mode_object_remove(struct drm_device *dev, struct drm_mode_object *obj)
{
	if (obj->id && obj->id <= DRM_MAX_OBJECTS && dev->mode_config.objects[obj->id - 1] == obj)
		dev->mode_config.objects[obj->id - 1] = NULL;
	obj->id = 0;
}

struct drm_mode_object *drm_mode_object_find(struct drm_device *dev,
					     uint32_t id, uint32_t type)
{
	struct drm_mode_object *obj;

	if (id == 0 || id > DRM_MAX_OBJECTS)
		return NULL;
	obj = dev->mode_config.objects[id - 1];
	if (!obj || (type != DRM_MODE_OBJECT_ANY && obj->type != type))
		return NULL;
	return obj;
}

static int drm_plane_add(struct drm_device *dev, struct drm_plane *plane,
			 enum drm_plane_type type, uint32_t possible_crtcs,
			 const uint32_t *formats, unsigned int count)
{
	struct drm_mode_config *config = &dev->mode_config;

	if (config->num_plane == DRM_MAX_PLANES)
		return -ENOSPC;
	if (drm_mode_object_add(dev, &plane->base, DRM_MODE_OBJECT_PLANE))
		return -ENOSPC;
	plane->dev = dev;
	plane->type = type;
	plane->possible_crtcs = possible_crtcs;
	plane->formats = formats;
	plane->format_count = count;
	plane->index = config->num_plane;
	config->planes[config->num_plane++] = plane;
	return 0;
}

int drm_output_init(struct drm_device *dev, struct drm_output *out,
		    const uint32_t *formats, unsigned int format_count,
		    const uint32_t *cursor_formats, unsigned int cursor_count)
{
	struct drm_mode_config *config = &dev->mode_config;
	uint32_t crtc_bit;

	if (config->num_crtc == DRM_MAX_CRTCS ||
	    config->num_encoder == DRM_MAX_ENCODERS ||
	    config->num_connector == DRM_MAX_CONNECTORS)
		return -ENOSPC;
	if (!config->max_width)
	{
		config->min_width = config->min_height = DRM_MIN_SIZE;
		config->max_width = config->max_height = DRM_MAX_SIZE;
		config->cursor_width = config->cursor_height = DRM_CURSOR_SIZE;
	}
	crtc_bit = 1u << config->num_crtc;
	if (drm_plane_add(dev, &out->primary, DRM_PLANE_TYPE_PRIMARY, crtc_bit,
			  formats, format_count) ||
	    (cursor_count && drm_plane_add(dev, &out->cursor, DRM_PLANE_TYPE_CURSOR,
					   crtc_bit, cursor_formats, cursor_count)) ||
	    drm_mode_object_add(dev, &out->crtc.base, DRM_MODE_OBJECT_CRTC) ||
	    drm_mode_object_add(dev, &out->encoder.base, DRM_MODE_OBJECT_ENCODER) ||
	    drm_mode_object_add(dev, &out->connector.base, DRM_MODE_OBJECT_CONNECTOR))
		return -ENOSPC;

	out->crtc.dev = dev;
	out->crtc.primary = &out->primary;
	out->crtc.cursor = cursor_count ? &out->cursor : NULL;
	out->crtc.index = config->num_crtc;
	config->crtcs[config->num_crtc++] = &out->crtc;
	drm_crtc_vblank_init(&out->crtc);

	out->encoder.dev = dev;
	out->encoder.encoder_type = DRM_MODE_ENCODER_VIRTUAL;
	out->encoder.possible_crtcs = crtc_bit;
	out->encoder.index = config->num_encoder;
	config->encoders[config->num_encoder++] = &out->encoder;

	out->connector.dev = dev;
	out->connector.connector_type = DRM_MODE_CONNECTOR_VIRTUAL;
	out->connector.connector_type_id = config->num_connector + 1;
	out->connector.status = connector_status_disconnected;
	out->connector.probed_status = connector_status_disconnected;
	out->connector.encoder = &out->encoder;
	out->connector.index = config->num_connector;
	config->connectors[config->num_connector++] = &out->connector;
	return 0;
}

/* Linux drm_cvt_mode(dev, w, h, 60, reduced = true, false, false). */
static void drm_cvt_mode(struct drm_display_mode *mode, uint32_t width,
			 uint32_t height)
{
	uint32_t hdisplay = width & ~7u;
	uint32_t vsync;
	uint32_t period_ns;
	uint32_t vbi;
	uint32_t htotal;
	uint32_t vtotal;
	uint64_t clock;

	/* The vertical sync width tells the aspect ratio (CVT table 3-2). */
	if (height * 4 == hdisplay * 3)
		vsync = 4;
	else if (height * 16 == hdisplay * 9)
		vsync = 5;
	else if (height * 16 == hdisplay * 10)
		vsync = 6;
	else if (height * 5 == hdisplay * 4 || height * 15 == hdisplay * 9)
		vsync = 7;
	else
		vsync = 10;
	/* Line period that leaves the minimum vertical blank, then the blank. */
	period_ns = (1000000000u / CVT_REFRESH - CVT_RB_MIN_V_BLANK_US * 1000u) / height;
	vbi = CVT_RB_MIN_V_BLANK_US * 1000u / period_ns + 1;
	if (vbi < CVT_RB_V_FPORCH + vsync + CVT_MIN_V_BPORCH)
		vbi = CVT_RB_V_FPORCH + vsync + CVT_MIN_V_BPORCH;
	htotal = hdisplay + CVT_RB_H_BLANK;
	vtotal = height + vbi;
	clock = (uint64_t)htotal * vtotal * CVT_REFRESH / 1000;
	clock -= clock % CVT_CLOCK_STEP_KHZ;

	memset(mode, 0, sizeof(*mode));
	mode->clock = (int)clock;
	mode->hdisplay = (uint16_t)hdisplay;
	mode->hsync_end = (uint16_t)(hdisplay + CVT_RB_H_BLANK / 2);
	mode->hsync_start = (uint16_t)(mode->hsync_end - CVT_RB_H_SYNC);
	mode->htotal = (uint16_t)htotal;
	mode->vdisplay = (uint16_t)height;
	mode->vsync_start = (uint16_t)(height + CVT_RB_V_FPORCH);
	mode->vsync_end = (uint16_t)(mode->vsync_start + vsync);
	mode->vtotal = (uint16_t)vtotal;
	mode->flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC;
	mode->type = DRM_MODE_TYPE_DRIVER;
	snprintf(mode->name, sizeof(mode->name), "%ux%u", hdisplay, height);
}

/* The sizes of the VESA DMT modes at 60 Hz, larger first as Linux sorts them. */
static const struct
{
	uint16_t width, height;
} drm_dmt_sizes[] = {
	{ 4096, 2160 }, { 2560, 1600 }, { 1920, 1440 }, { 1856, 1392 },
	{ 1792, 1344 }, { 2048, 1152 }, { 1920, 1200 }, { 1920, 1080 },
	{ 1600, 1200 }, { 1680, 1050 }, { 1400, 1050 }, { 1600, 900 },
	{ 1280, 1024 }, { 1440, 900 }, { 1280, 960 }, { 1360, 768 },
	{ 1280, 800 }, { 1280, 768 }, { 1280, 720 }, { 1024, 768 },
	{ 800, 600 }, { 640, 480 },
};

_Static_assert(sizeof(drm_dmt_sizes) / sizeof(drm_dmt_sizes[0]) < DRM_CONNECTOR_MAX_MODES,
	       "the preferred mode and every DMT size fit a connector");

/*
 * Add to the @count modes of @connector the sizes up to @width x @height, at
 * 60 Hz. Returns how many it has.
 */
static unsigned int drm_add_dmt_modes(struct drm_connector *connector, unsigned int count,
				      uint32_t width, uint32_t height)
{
	unsigned int first = count;
	unsigned int i;

	for (i = 0; i < sizeof(drm_dmt_sizes) / sizeof(drm_dmt_sizes[0]); i++)
	{
		uint32_t w = drm_dmt_sizes[i].width;
		uint32_t h = drm_dmt_sizes[i].height;

		if (w > width || h > height || count == DRM_CONNECTOR_MAX_MODES ||
		    (first && w == connector->modes[0].hdisplay &&
		     h == connector->modes[0].vdisplay))
			continue;
		drm_cvt_mode(&connector->modes[count++], w, h);
	}
	return count;
}

/* What userspace sees of what the device said. drm_modeset_lock held. */
static void drm_connector_update(struct drm_connector *connector)
{
	connector->status = connector->probed_status;
	connector->mode_count = connector->probed_count;
	if (connector->force == DRM_FORCE_OFF)
	{
		connector->status = connector_status_disconnected;
		connector->mode_count = 0;
	}
	else if (connector->force == DRM_FORCE_ON)
	{
		connector->status = connector_status_connected;
		/* Linux drm_helper_probe_single_connector_modes(). */
		if (!connector->mode_count)
			connector->mode_count = drm_add_dmt_modes(connector, 0, 1024, 768);
	}
}

void drm_connector_force(struct drm_connector *connector, enum drm_connector_force force)
{
	uint32_t before;
	bool changed;

	mutex_lock(&drm_modeset_lock);
	before = connector->status;
	connector->force = force;
	drm_connector_update(connector);
	changed = connector->status != before;
	mutex_unlock(&drm_modeset_lock);
	if (changed)
		(void)drm_sysfs_hotplug_event(connector->dev);
}

void drm_connector_set_mode(struct drm_connector *connector, uint32_t width,
			    uint32_t height)
{
	mutex_lock(&drm_modeset_lock);
	if (!width || !height)
	{
		connector->probed_status = connector_status_disconnected;
		connector->probed_count = 0;
	}
	else
	{
		drm_cvt_mode(&connector->modes[0], width, height);
		connector->modes[0].type |= DRM_MODE_TYPE_PREFERRED;
		connector->probed_count = 1;
		connector->probed_status = connector_status_connected;
	}
	drm_connector_update(connector);
	mutex_unlock(&drm_modeset_lock);
}

void drm_add_modes_noedid(struct drm_connector *connector)
{
	const struct drm_mode_config *config = &connector->dev->mode_config;

	mutex_lock(&drm_modeset_lock);
	if (connector->probed_count)
		connector->probed_count = drm_add_dmt_modes(connector, connector->probed_count,
							    config->max_width,
							    config->max_height);
	drm_connector_update(connector);
	mutex_unlock(&drm_modeset_lock);
}

/* The length of the whole blocks in @edid, 0 if they are damaged. */
static uint32_t drm_edid_size(const uint8_t *edid, uint32_t length)
{
	static const uint8_t header[] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
	uint32_t size;
	uint32_t i;
	uint8_t sum = 0;

	if (length < EDID_LENGTH || memcmp(edid, header, sizeof(header)) != 0)
		return 0;
	size = (edid[EDID_EXTENSIONS] + 1u) * EDID_LENGTH;
	if (size > length || size > DRM_EDID_MAX)
		return 0;
	for (i = 0; i < size; i++)
	{
		sum = (uint8_t)(sum + edid[i]);
		if (i % EDID_LENGTH == EDID_LENGTH - 1 && sum)
			return 0;
	}
	return size;
}

int drm_edid_connector_update(struct drm_connector *connector, const uint8_t *edid,
			      uint32_t length)
{
	uint32_t size = length ? drm_edid_size(edid, length) : 0;

	mutex_lock(&drm_modeset_lock);
	connector->edid_length = size;
	memcpy(connector->edid, edid, size);
	mutex_unlock(&drm_modeset_lock);
	return length && !size ? -EINVAL : 0;
}

void drm_mode_to_user(struct drm_mode_modeinfo *out,
			     const struct drm_display_mode *in)
{
	uint64_t frame = (uint64_t)in->htotal * in->vtotal;

	memset(out, 0, sizeof(*out));
	out->clock = (uint32_t)in->clock;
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
	out->vrefresh = frame ? (uint32_t)(((uint64_t)in->clock * 1000 + frame / 2) / frame) : 0;
	out->flags = in->flags;
	out->type = in->type;
	memcpy(out->name, in->name, sizeof(out->name));
	out->name[sizeof(out->name) - 1] = 0;
}

/* Copy the ids of @n objects to the user array at @ptr. */
static int drm_copy_ids(uint64_t ptr, struct drm_mode_object *const *objs,
			unsigned int stride, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++)
	{
		const struct drm_mode_object *obj =
			*(struct drm_mode_object *const *)((const char *)objs + i * stride);

		if (copy_to_user((uint32_t *)(uintptr_t)ptr + i, &obj->id, sizeof(obj->id)))
			return -EFAULT;
	}
	return 0;
}

#define DRM_COPY_IDS(ptr, array, n) \
	drm_copy_ids((ptr), (struct drm_mode_object *const *)(array), sizeof((array)[0]), (n))

int drm_mode_getresources(struct drm_file *file, void *data)
{
	struct drm_mode_card_res *res = data;
	struct drm_mode_config *config = &file->dev->mode_config;
	int ret = 0;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	/* The caller's framebuffers (Linux lists file_priv->fbs). */
	{
		unsigned int i;
		unsigned int n = 0;

		for (i = 0; i < DRM_MAX_OBJECTS; i++)
		{
			struct drm_mode_object *obj = config->objects[i];

			if (!obj || obj->type != DRM_MODE_OBJECT_FB ||
			    ((struct drm_framebuffer *)obj)->owner != file)
				continue;
			if (n < res->count_fbs && !ret &&
			    copy_to_user((uint32_t *)(uintptr_t)res->fb_id_ptr + n, &obj->id, sizeof(obj->id)))
				ret = -EFAULT;
			n++;
		}
		res->count_fbs = n;
	}
	if (res->count_crtcs >= config->num_crtc)
		ret = ret ? ret : DRM_COPY_IDS(res->crtc_id_ptr, config->crtcs, config->num_crtc);
	res->count_crtcs = config->num_crtc;
	if (res->count_encoders >= config->num_encoder)
		ret = ret ? ret : DRM_COPY_IDS(res->encoder_id_ptr, config->encoders, config->num_encoder);
	res->count_encoders = config->num_encoder;
	if (res->count_connectors >= config->num_connector)
		ret = ret ? ret : DRM_COPY_IDS(res->connector_id_ptr, config->connectors, config->num_connector);
	res->count_connectors = config->num_connector;
	res->min_width = config->min_width;
	res->max_width = config->max_width;
	res->min_height = config->min_height;
	res->max_height = config->max_height;
	return ret;
}

int drm_mode_getcrtc(struct drm_file *file, void *data)
{
	struct drm_mode_crtc *req = data;
	struct drm_mode_object *obj;
	struct drm_crtc *crtc;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	obj = drm_mode_object_find(file->dev, req->crtc_id, DRM_MODE_OBJECT_CRTC);
	if (!obj)
		return -ENOENT;
	crtc = (struct drm_crtc *)obj;
	req->gamma_size = 0;
	req->x = crtc->primary->state.src_x >> 16;
	req->y = crtc->primary->state.src_y >> 16;
	req->fb_id = crtc->primary->state.fb ? crtc->primary->state.fb->base.id : 0;
	req->mode_valid = crtc->state.enable;
	if (crtc->state.enable)
		drm_mode_to_user(&req->mode, &crtc->state.mode);
	else
		memset(&req->mode, 0, sizeof(req->mode));
	return 0;
}

int drm_mode_getencoder(struct drm_file *file, void *data)
{
	struct drm_mode_get_encoder *req = data;
	struct drm_mode_object *obj;
	struct drm_encoder *encoder;
	struct drm_connector *connector;
	unsigned int i;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	obj = drm_mode_object_find(file->dev, req->encoder_id, DRM_MODE_OBJECT_ENCODER);
	if (!obj)
		return -ENOENT;
	encoder = (struct drm_encoder *)obj;
	req->crtc_id = 0;
	for (i = 0; i < file->dev->mode_config.num_connector; i++)
	{
		connector = file->dev->mode_config.connectors[i];
		if (connector->encoder == encoder && connector->state.crtc)
			req->crtc_id = connector->state.crtc->base.id;
	}
	req->encoder_type = encoder->encoder_type;
	req->possible_crtcs = encoder->possible_crtcs;
	req->possible_clones = 1u << encoder->index;
	return 0;
}

int drm_mode_getconnector(struct drm_file *file, void *data)
{
	struct drm_mode_get_connector *req = data;
	struct drm_mode_object *obj;
	struct drm_connector *connector;
	struct drm_mode_modeinfo *modes;
	unsigned int count;
	unsigned int i;
	int ret = 0;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	obj = drm_mode_object_find(file->dev, req->connector_id, DRM_MODE_OBJECT_CONNECTOR);
	if (!obj)
		return -ENOENT;
	connector = (struct drm_connector *)obj;
	modes = kmalloc(DRM_CONNECTOR_MAX_MODES * sizeof(*modes));
	if (!modes)
		return -ENOMEM;
	/* The host may change them meanwhile (drm_connector_set_mode()). */
	mutex_lock(&drm_modeset_lock);
	req->connector_type = connector->connector_type;
	req->connector_type_id = connector->connector_type_id;
	req->mm_width = connector->mm_width;
	req->mm_height = connector->mm_height;
	req->subpixel = DRM_SUBPIXEL_UNKNOWN;
	req->connection = connector->status;
	req->encoder_id = connector->state.crtc ? connector->encoder->base.id : 0;
	count = connector->mode_count;
	for (i = 0; i < count; i++)
		drm_mode_to_user(&modes[i], &connector->modes[i]);
	mutex_unlock(&drm_modeset_lock);
	if (count && req->count_modes >= count &&
	    copy_to_user((void *)(uintptr_t)req->modes_ptr, modes, count * sizeof(*modes)))
		ret = -EFAULT;
	kfree(modes);
	if (ret)
		return ret;
	req->count_modes = count;
	if (req->count_encoders >= 1 &&
	    copy_to_user((uint32_t *)(uintptr_t)req->encoders_ptr,
			 &connector->encoder->base.id, sizeof(uint32_t)))
		return -EFAULT;
	req->count_encoders = 1;
	return drm_mode_object_get_properties(file, &connector->base, req->props_ptr,
					      req->prop_values_ptr, &req->count_props);
}

int drm_mode_getplane_res(struct drm_file *file, void *data)
{
	struct drm_mode_get_plane_res *req = data;
	struct drm_mode_config *config = &file->dev->mode_config;
	unsigned int count = 0;
	unsigned int i;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	/* Primary and cursor planes only for clients that asked for them. */
	for (i = 0; i < config->num_plane; i++)
	{
		struct drm_plane *plane = config->planes[i];

		if (!drm_plane_visible(file, plane))
			continue;
		if (count < req->count_planes &&
		    copy_to_user((uint32_t *)(uintptr_t)req->plane_id_ptr + count,
				 &plane->base.id, sizeof(uint32_t)))
			return -EFAULT;
		count++;
	}
	req->count_planes = count;
	return 0;
}

int drm_mode_getplane(struct drm_file *file, void *data)
{
	struct drm_mode_get_plane *req = data;
	struct drm_mode_object *obj;
	struct drm_plane *plane;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	obj = drm_mode_object_find(file->dev, req->plane_id, DRM_MODE_OBJECT_PLANE);
	if (!obj)
		return -ENOENT;
	plane = (struct drm_plane *)obj;
	req->crtc_id = plane->state.crtc ? plane->state.crtc->base.id : 0;
	req->fb_id = plane->state.fb ? plane->state.fb->base.id : 0;
	req->possible_crtcs = plane->possible_crtcs;
	req->gamma_size = 0;
	if (req->count_format_types >= plane->format_count &&
	    copy_to_user((uint32_t *)(uintptr_t)req->format_type_ptr, plane->formats,
			 plane->format_count * sizeof(uint32_t)))
		return -EFAULT;
	req->count_format_types = plane->format_count;
	return 0;
}

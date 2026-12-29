/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: drm_atomic.c
 * Description: Properties, blobs and atomic commits (Linux drm_property.c,
 * drm_mode_object.c's property ioctls, drm_atomic.c, drm_atomic_uapi.c and
 * drm_atomic_helper.c's checks). A commit starts from copies of the
 * current states, changes them by property, is checked as a whole and
 * then applied; SETCRTC and SETPROPERTY take the same path.
 */

#include "drm_internal.h"

#include <drm/drm_mode.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <string.h>

/* Linux DRM_MODE_PROP_* atomic properties hidden from legacy clients. */
#define DRM_PROP_ATOMIC DRM_MODE_PROP_ATOMIC
#define DRM_ATOMIC_FLAGS (DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_TEST_ONLY | \
			  DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_ATOMIC_ALLOW_MODESET)
/* Linux drm_mode_atomic_ioctl() has no limit; one commit's worth here. */
#define DRM_ATOMIC_MAX_PROPS 256
#define DRM_BLOB_MAX (1u << 20)
#define DRM_MAX_PROPS_PER_OBJECT 16

struct drm_prop_enum
{
	uint64_t value;
	const char *name;
};

struct drm_property
{
	struct drm_mode_object base;
	uint32_t flags;			/* DRM_MODE_PROP_* */
	char name[DRM_PROP_NAME_LEN];
	uint64_t min, max;		/* range; object: its type in min */
	const struct drm_prop_enum *enums;
	unsigned int enum_count;
};

static const struct drm_prop_enum drm_plane_type_enum[] = {
	{ DRM_PLANE_TYPE_OVERLAY, "Overlay" },
	{ DRM_PLANE_TYPE_PRIMARY, "Primary" },
	{ DRM_PLANE_TYPE_CURSOR, "Cursor" },
};

static const struct drm_prop_enum drm_dpms_enum[] = {
	{ DRM_MODE_DPMS_ON, "On" },
	{ DRM_MODE_DPMS_STANDBY, "Standby" },
	{ DRM_MODE_DPMS_SUSPEND, "Suspend" },
	{ DRM_MODE_DPMS_OFF, "Off" },
};

static struct drm_property *drm_property_create(struct drm_device *dev, const char *name,
						uint32_t flags, uint64_t min, uint64_t max,
						const struct drm_prop_enum *enums,
						unsigned int enum_count)
{
	struct drm_property *prop = kmalloc(sizeof(*prop));

	if (!prop)
		return NULL;
	if (drm_mode_object_add(dev, &prop->base, DRM_MODE_OBJECT_PROPERTY))
	{
		kfree(prop);
		return NULL;
	}
	prop->flags = flags;
	strncpy(prop->name, name, sizeof(prop->name) - 1);
	prop->min = min;
	prop->max = max;
	prop->enums = enums;
	prop->enum_count = enum_count;
	return prop;
}

#define RANGE(name, max) drm_property_create(dev, name, DRM_MODE_PROP_RANGE | DRM_PROP_ATOMIC, 0, max, NULL, 0)
#define SRANGE(name) drm_property_create(dev, name, DRM_MODE_PROP_SIGNED_RANGE | DRM_PROP_ATOMIC, \
					 (uint64_t)(int64_t)INT32_MIN, INT32_MAX, NULL, 0)
#define OBJECT(name, type) drm_property_create(dev, name, DRM_MODE_PROP_OBJECT | DRM_PROP_ATOMIC, \
					       type, 0, NULL, 0)

int drm_mode_config_props_init(struct drm_device *dev)
{
	struct drm_mode_config *c = &dev->mode_config;

	c->prop_type = drm_property_create(dev, "type", DRM_MODE_PROP_ENUM | DRM_MODE_PROP_IMMUTABLE,
					   0, 0, drm_plane_type_enum, 3);
	c->prop_fb_id = OBJECT("FB_ID", DRM_MODE_OBJECT_FB);
	c->prop_crtc_id = OBJECT("CRTC_ID", DRM_MODE_OBJECT_CRTC);
	c->prop_src_x = RANGE("SRC_X", UINT32_MAX);
	c->prop_src_y = RANGE("SRC_Y", UINT32_MAX);
	c->prop_src_w = RANGE("SRC_W", UINT32_MAX);
	c->prop_src_h = RANGE("SRC_H", UINT32_MAX);
	c->prop_crtc_x = SRANGE("CRTC_X");
	c->prop_crtc_y = SRANGE("CRTC_Y");
	c->prop_crtc_w = RANGE("CRTC_W", INT32_MAX);
	c->prop_crtc_h = RANGE("CRTC_H", INT32_MAX);
	c->prop_active = RANGE("ACTIVE", 1);
	c->prop_mode_id = drm_property_create(dev, "MODE_ID", DRM_MODE_PROP_BLOB | DRM_PROP_ATOMIC,
					      0, 0, NULL, 0);
	c->prop_dpms = drm_property_create(dev, "DPMS", DRM_MODE_PROP_ENUM, 0, 0, drm_dpms_enum, 4);
	c->prop_hotspot_x = SRANGE("HOTSPOT_X");
	c->prop_hotspot_y = SRANGE("HOTSPOT_Y");
	if (!c->prop_type || !c->prop_fb_id || !c->prop_crtc_id || !c->prop_src_x ||
	    !c->prop_src_y || !c->prop_src_w || !c->prop_src_h || !c->prop_crtc_x ||
	    !c->prop_crtc_y || !c->prop_crtc_w || !c->prop_crtc_h || !c->prop_active ||
	    !c->prop_mode_id || !c->prop_dpms || !c->prop_hotspot_x || !c->prop_hotspot_y)
		return -ENOMEM;
	return 0;
}

/* --- blobs --- */

struct drm_property_blob *drm_property_blob_create(struct drm_device *dev, struct drm_file *owner,
						  const void *data, uint32_t length)
{
	struct drm_property_blob *blob;

	if (!length || length > DRM_BLOB_MAX)
		return NULL;
	blob = kmalloc(sizeof(*blob) + length);
	if (!blob)
		return NULL;
	if (drm_mode_object_add(dev, &blob->base, DRM_MODE_OBJECT_BLOB))
	{
		kfree(blob);
		return NULL;
	}
	blob->owner = owner;
	blob->refcount = 1;
	blob->length = length;
	if (data)
		memcpy(blob->data, data, length);
	return blob;
}

void drm_property_blob_get(struct drm_property_blob *blob)
{
	if (blob)
		blob->refcount++;
}

void drm_property_blob_put(struct drm_device *dev, struct drm_property_blob *blob)
{
	if (!blob || --blob->refcount)
		return;
	drm_mode_object_remove(dev, &blob->base);
	kfree(blob);
}

static struct drm_property_blob *drm_blob_lookup(struct drm_device *dev, uint32_t id)
{
	return (struct drm_property_blob *)drm_mode_object_find(dev, id, DRM_MODE_OBJECT_BLOB);
}

void drm_property_release(struct drm_file *file)
{
	struct drm_mode_config *config = &file->dev->mode_config;
	unsigned int i;

	mutex_lock(&drm_modeset_lock);
	for (i = 0; i < DRM_MAX_OBJECTS; i++)
	{
		struct drm_property_blob *blob = (struct drm_property_blob *)config->objects[i];

		if (blob && blob->base.type == DRM_MODE_OBJECT_BLOB && blob->owner == file)
		{
			blob->owner = NULL;
			drm_property_blob_put(file->dev, blob);
		}
	}
	mutex_unlock(&drm_modeset_lock);
}

int drm_mode_createblob_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_create_blob *req = data;
	struct drm_property_blob *blob;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	if (!req->length || req->length > DRM_BLOB_MAX)
		return -EINVAL;
	mutex_lock(&drm_modeset_lock);
	blob = drm_property_blob_create(file->dev, file, NULL, req->length);
	mutex_unlock(&drm_modeset_lock);
	if (!blob)
		return -ENOMEM;
	if (copy_from_user(blob->data, (void *)(uintptr_t)req->data, req->length))
	{
		mutex_lock(&drm_modeset_lock);
		drm_property_blob_put(file->dev, blob);
		mutex_unlock(&drm_modeset_lock);
		return -EFAULT;
	}
	req->blob_id = blob->base.id;
	return 0;
}

int drm_mode_destroyblob_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_destroy_blob *req = data;
	struct drm_property_blob *blob;
	int ret = 0;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	mutex_lock(&drm_modeset_lock);
	blob = drm_blob_lookup(file->dev, req->blob_id);
	if (!blob)
		ret = -ENOENT;
	else if (blob->owner != file)
		ret = -EPERM;
	else
	{
		blob->owner = NULL;
		drm_property_blob_put(file->dev, blob);
	}
	mutex_unlock(&drm_modeset_lock);
	return ret;
}

int drm_mode_getblob_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_get_blob *req = data;
	struct drm_property_blob *blob;
	int ret = 0;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	mutex_lock(&drm_modeset_lock);
	blob = drm_blob_lookup(file->dev, req->blob_id);
	if (!blob)
		ret = -ENOENT;
	else
	{
		if (req->length >= blob->length &&
		    copy_to_user((void *)(uintptr_t)req->data, blob->data, blob->length))
			ret = -EFAULT;
		req->length = blob->length;
	}
	mutex_unlock(&drm_modeset_lock);
	return ret;
}

/* --- which properties an object has, and their values --- */

static unsigned int drm_object_props(struct drm_device *dev, struct drm_mode_object *obj,
				     struct drm_property **props)
{
	struct drm_mode_config *c = &dev->mode_config;
	unsigned int n = 0;

	switch (obj->type)
	{
	case DRM_MODE_OBJECT_PLANE:
		props[n++] = c->prop_type;
		props[n++] = c->prop_fb_id;
		props[n++] = c->prop_crtc_id;
		props[n++] = c->prop_src_x;
		props[n++] = c->prop_src_y;
		props[n++] = c->prop_src_w;
		props[n++] = c->prop_src_h;
		props[n++] = c->prop_crtc_x;
		props[n++] = c->prop_crtc_y;
		props[n++] = c->prop_crtc_w;
		props[n++] = c->prop_crtc_h;
		if (((struct drm_plane *)obj)->type == DRM_PLANE_TYPE_CURSOR &&
		    drm_core_check_feature(dev, DRIVER_CURSOR_HOTSPOT))
		{
			props[n++] = c->prop_hotspot_x;
			props[n++] = c->prop_hotspot_y;
		}
		break;
	case DRM_MODE_OBJECT_CRTC:
		props[n++] = c->prop_active;
		props[n++] = c->prop_mode_id;
		break;
	case DRM_MODE_OBJECT_CONNECTOR:
		props[n++] = c->prop_dpms;
		props[n++] = c->prop_crtc_id;
		break;
	}
	return n;
}

static uint64_t drm_object_prop_value(struct drm_device *dev, struct drm_mode_object *obj,
				      struct drm_property *prop)
{
	struct drm_mode_config *c = &dev->mode_config;

	if (obj->type == DRM_MODE_OBJECT_PLANE)
	{
		struct drm_plane *plane = (struct drm_plane *)obj;
		const struct drm_plane_state *s = &plane->state;

		if (prop == c->prop_type)
			return plane->type;
		if (prop == c->prop_fb_id)
			return s->fb ? s->fb->base.id : 0;
		if (prop == c->prop_crtc_id)
			return s->crtc ? s->crtc->base.id : 0;
		if (prop == c->prop_src_x)
			return s->src_x;
		if (prop == c->prop_src_y)
			return s->src_y;
		if (prop == c->prop_src_w)
			return s->src_w;
		if (prop == c->prop_src_h)
			return s->src_h;
		if (prop == c->prop_crtc_x)
			return (uint64_t)(int64_t)s->crtc_x;
		if (prop == c->prop_crtc_y)
			return (uint64_t)(int64_t)s->crtc_y;
		if (prop == c->prop_crtc_w)
			return s->crtc_w;
		if (prop == c->prop_crtc_h)
			return s->crtc_h;
		if (prop == c->prop_hotspot_x)
			return (uint64_t)(int64_t)s->hotspot_x;
		if (prop == c->prop_hotspot_y)
			return (uint64_t)(int64_t)s->hotspot_y;
	}
	else if (obj->type == DRM_MODE_OBJECT_CRTC)
	{
		struct drm_crtc *crtc = (struct drm_crtc *)obj;

		if (prop == c->prop_active)
			return crtc->state.active;
		if (prop == c->prop_mode_id)
			return crtc->state.mode_blob ? crtc->state.mode_blob->base.id : 0;
	}
	else if (obj->type == DRM_MODE_OBJECT_CONNECTOR)
	{
		struct drm_connector *conn = (struct drm_connector *)obj;

		if (prop == c->prop_crtc_id)
			return conn->state.crtc ? conn->state.crtc->base.id : 0;
		if (prop == c->prop_dpms)
			return conn->state.crtc && conn->state.crtc->state.active ? DRM_MODE_DPMS_ON
										   : DRM_MODE_DPMS_OFF;
	}
	return 0;
}

/* Copy @obj's properties a client of @file sees to the user arrays. */
int drm_mode_object_get_properties(struct drm_file *file, struct drm_mode_object *obj,
				   uint64_t props_ptr, uint64_t values_ptr, uint32_t *count)
{
	struct drm_property *props[DRM_MAX_PROPS_PER_OBJECT];
	unsigned int n = drm_object_props(file->dev, obj, props);
	unsigned int seen = 0;
	unsigned int i;

	for (i = 0; i < n; i++)
	{
		uint64_t value;

		if ((props[i]->flags & DRM_PROP_ATOMIC) && !file->atomic)
			continue;
		if (seen < *count)
		{
			value = drm_object_prop_value(file->dev, obj, props[i]);
			if (copy_to_user((uint32_t *)(uintptr_t)props_ptr + seen, &props[i]->base.id,
					 sizeof(uint32_t)) ||
			    copy_to_user((uint64_t *)(uintptr_t)values_ptr + seen, &value, sizeof(value)))
				return -EFAULT;
		}
		seen++;
	}
	*count = seen;
	return 0;
}

int drm_mode_obj_get_properties_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_obj_get_properties *req = data;
	struct drm_mode_object *obj;
	int ret;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	mutex_lock(&drm_modeset_lock);
	obj = drm_mode_object_find(file->dev, req->obj_id, req->obj_type);
	if (!obj)
		ret = -ENOENT;
	else
		ret = drm_mode_object_get_properties(file, obj, req->props_ptr,
						     req->prop_values_ptr, &req->count_props);
	mutex_unlock(&drm_modeset_lock);
	return ret;
}

int drm_mode_getproperty_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_get_property *req = data;
	struct drm_property *prop;
	uint32_t values = 0;
	uint32_t i;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	prop = (struct drm_property *)drm_mode_object_find(file->dev, req->prop_id,
							   DRM_MODE_OBJECT_PROPERTY);
	if (!prop)
		return -ENOENT;
	memcpy(req->name, prop->name, sizeof(req->name));
	req->flags = prop->flags;
	if (prop->flags & (DRM_MODE_PROP_RANGE | DRM_MODE_PROP_SIGNED_RANGE))
	{
		uint64_t range[2] = { prop->min, prop->max };

		if (req->count_values >= 2 &&
		    copy_to_user((void *)(uintptr_t)req->values_ptr, range, sizeof(range)))
			return -EFAULT;
		values = 2;
	}
	else if (prop->flags & DRM_MODE_PROP_OBJECT)
	{
		if (req->count_values >= 1 &&
		    copy_to_user((void *)(uintptr_t)req->values_ptr, &prop->min, sizeof(uint64_t)))
			return -EFAULT;
		values = 1;
	}
	else if (prop->flags & DRM_MODE_PROP_ENUM)
	{
		if (req->count_enum_blobs >= prop->enum_count)
		{
			for (i = 0; i < prop->enum_count; i++)
			{
				struct drm_mode_property_enum e = { 0 };

				e.value = prop->enums[i].value;
				strncpy(e.name, prop->enums[i].name, sizeof(e.name) - 1);
				if (copy_to_user((struct drm_mode_property_enum *)(uintptr_t)req->enum_blob_ptr + i,
						 &e, sizeof(e)))
					return -EFAULT;
			}
		}
		if (req->count_values >= prop->enum_count)
		{
			for (i = 0; i < prop->enum_count; i++)
			{
				if (copy_to_user((uint64_t *)(uintptr_t)req->values_ptr + i,
						 &prop->enums[i].value, sizeof(uint64_t)))
					return -EFAULT;
			}
		}
		values = prop->enum_count;
		req->count_enum_blobs = prop->enum_count;
	}
	if (!(prop->flags & DRM_MODE_PROP_ENUM))
		req->count_enum_blobs = 0;
	req->count_values = values;
	return 0;
}

/* --- atomic state --- */

void drm_atomic_state_init(struct drm_atomic_state *state, struct drm_device *dev)
{
	memset(state, 0, sizeof(*state));
	state->dev = dev;
}

struct drm_plane_state *drm_atomic_plane(struct drm_atomic_state *state, struct drm_plane *plane)
{
	if (!state->plane_set[plane->index])
	{
		state->planes[plane->index] = plane->state;
		state->plane_set[plane->index] = true;
	}
	return &state->planes[plane->index];
}

struct drm_crtc_state *drm_atomic_crtc(struct drm_atomic_state *state, struct drm_crtc *crtc)
{
	if (!state->crtc_set[crtc->index])
	{
		state->crtcs[crtc->index] = crtc->state;
		state->crtc_set[crtc->index] = true;
	}
	return &state->crtcs[crtc->index];
}

struct drm_connector_state *drm_atomic_connector(struct drm_atomic_state *state,
						 struct drm_connector *conn)
{
	if (!state->connector_set[conn->index])
	{
		state->connectors[conn->index] = conn->state;
		state->connector_set[conn->index] = true;
	}
	return &state->connectors[conn->index];
}

/* The CRTC's new state if the commit has one, else its current one. */
static const struct drm_crtc_state *drm_new_crtc_state(const struct drm_atomic_state *state,
						       const struct drm_crtc *crtc)
{
	return state->crtc_set[crtc->index] ? &state->crtcs[crtc->index] : &crtc->state;
}

/* MODE_ID: a blob holding struct drm_mode_modeinfo, or 0 to turn off. */
int drm_atomic_set_mode_blob(struct drm_atomic_state *state, struct drm_crtc *crtc,
			     struct drm_property_blob *blob)
{
	struct drm_crtc_state *s = drm_atomic_crtc(state, crtc);

	if (!blob)
	{
		s->enable = false;
		s->mode_blob = NULL;
		memset(&s->mode, 0, sizeof(s->mode));
		return 0;
	}
	if (blob->length != sizeof(struct drm_mode_modeinfo) ||
	    drm_mode_from_user(&s->mode, (const struct drm_mode_modeinfo *)blob->data))
		return -EINVAL;
	s->enable = true;
	s->mode_blob = blob;
	return 0;
}

static int drm_atomic_set_property(struct drm_atomic_state *state, struct drm_mode_object *obj,
				   struct drm_property *prop, uint64_t value)
{
	struct drm_device *dev = state->dev;
	struct drm_mode_config *c = &dev->mode_config;
	struct drm_mode_object *ref;

	if (obj->type == DRM_MODE_OBJECT_PLANE)
	{
		struct drm_plane_state *s = drm_atomic_plane(state, (struct drm_plane *)obj);
		bool plane_has_hotspot = ((struct drm_plane *)obj)->type == DRM_PLANE_TYPE_CURSOR &&
					 drm_core_check_feature(dev, DRIVER_CURSOR_HOTSPOT);

		if (prop == c->prop_fb_id)
		{
			ref = value ? drm_mode_object_find(dev, (uint32_t)value, DRM_MODE_OBJECT_FB) : NULL;
			if (value && !ref)
				return -EINVAL;
			s->fb = (struct drm_framebuffer *)ref;
		}
		else if (prop == c->prop_crtc_id)
		{
			ref = value ? drm_mode_object_find(dev, (uint32_t)value, DRM_MODE_OBJECT_CRTC) : NULL;
			if (value && !ref)
				return -EINVAL;
			s->crtc = (struct drm_crtc *)ref;
		}
		else if (prop == c->prop_src_x)
			s->src_x = (uint32_t)value;
		else if (prop == c->prop_src_y)
			s->src_y = (uint32_t)value;
		else if (prop == c->prop_src_w)
			s->src_w = (uint32_t)value;
		else if (prop == c->prop_src_h)
			s->src_h = (uint32_t)value;
		else if (prop == c->prop_crtc_x)
			s->crtc_x = (int32_t)value;
		else if (prop == c->prop_crtc_y)
			s->crtc_y = (int32_t)value;
		else if (prop == c->prop_crtc_w)
			s->crtc_w = (uint32_t)value;
		else if (prop == c->prop_crtc_h)
			s->crtc_h = (uint32_t)value;
		else if (prop == c->prop_hotspot_x && plane_has_hotspot)
			s->hotspot_x = (int32_t)value;
		else if (prop == c->prop_hotspot_y && plane_has_hotspot)
			s->hotspot_y = (int32_t)value;
		else
			return -EINVAL;	/* "type" is immutable */
		return 0;
	}
	if (obj->type == DRM_MODE_OBJECT_CRTC)
	{
		struct drm_crtc *crtc = (struct drm_crtc *)obj;

		if (prop == c->prop_active)
		{
			if (value > 1)
				return -EINVAL;
			drm_atomic_crtc(state, crtc)->active = value;
			return 0;
		}
		if (prop == c->prop_mode_id)
		{
			struct drm_property_blob *blob = value ? drm_blob_lookup(dev, (uint32_t)value) : NULL;

			if (value && !blob)
				return -EINVAL;
			return drm_atomic_set_mode_blob(state, crtc, blob);
		}
		return -EINVAL;
	}
	if (obj->type == DRM_MODE_OBJECT_CONNECTOR)
	{
		struct drm_connector *conn = (struct drm_connector *)obj;

		if (prop == c->prop_crtc_id)
		{
			ref = value ? drm_mode_object_find(dev, (uint32_t)value, DRM_MODE_OBJECT_CRTC) : NULL;
			if (value && !ref)
				return -EINVAL;
			drm_atomic_connector(state, conn)->crtc = (struct drm_crtc *)ref;
			return 0;
		}
		if (prop == c->prop_dpms)
		{
			/* Linux drm_atomic_connector_commit_dpms(): DPMS drives ACTIVE. */
			if (value > DRM_MODE_DPMS_OFF)
				return -EINVAL;
			if (conn->state.crtc)
				drm_atomic_crtc(state, conn->state.crtc)->active = value == DRM_MODE_DPMS_ON;
			return 0;
		}
		return -EINVAL;
	}
	return -EINVAL;
}

static bool drm_plane_has_format(const struct drm_plane *plane, uint32_t format)
{
	unsigned int i;

	for (i = 0; i < plane->format_count; i++)
	{
		if (plane->formats[i] == format)
			return true;
	}
	return false;
}

/* Linux drm_atomic_check_only() with the helpers virtio-gpu uses. */
int drm_atomic_check(struct drm_atomic_state *state, bool allow_modeset)
{
	struct drm_mode_config *c = &state->dev->mode_config;
	unsigned int i;

	for (i = 0; i < c->num_crtc; i++)
	{
		const struct drm_crtc_state *s = &state->crtcs[i];
		const struct drm_crtc_state *old = &c->crtcs[i]->state;

		if (!state->crtc_set[i])
			continue;
		if (s->active && !s->enable)
			return -EINVAL;
		if (s->enable != old->enable || s->active != old->active ||
		    memcmp(&s->mode, &old->mode, sizeof(s->mode)))
		{
			if (!allow_modeset)
				return -EINVAL;
		}
	}
	for (i = 0; i < c->num_connector; i++)
	{
		struct drm_connector *conn = c->connectors[i];
		const struct drm_connector_state *s = &state->connectors[i];

		if (!state->connector_set[i])
			continue;
		if (s->crtc != conn->state.crtc && !allow_modeset)
			return -EINVAL;
		if (s->crtc && !(conn->encoder->possible_crtcs & (1u << s->crtc->index)))
			return -EINVAL;
	}
	for (i = 0; i < c->num_plane; i++)
	{
		struct drm_plane *plane = c->planes[i];
		const struct drm_plane_state *s = &state->planes[i];
		const struct drm_crtc_state *cs;
		const struct drm_framebuffer *fb = s->fb;

		if (!state->plane_set[i])
			continue;
		if (!s->crtc != !fb)
			return -EINVAL;
		if (!fb)
			continue;
		if (!(plane->possible_crtcs & (1u << s->crtc->index)))
			return -EINVAL;
		if (!drm_plane_has_format(plane, fb->format))
			return -EINVAL;
		if ((uint64_t)s->src_x + s->src_w > (uint64_t)fb->width << 16 ||
		    (uint64_t)s->src_y + s->src_h > (uint64_t)fb->height << 16 ||
		    (s->src_x | s->src_y | s->src_w | s->src_h) & 0xffff)
			return -EINVAL;
		/* No scaling (virtio-gpu, like most display engines here). */
		if (s->src_w >> 16 != s->crtc_w || s->src_h >> 16 != s->crtc_h)
			return -EINVAL;
		cs = drm_new_crtc_state(state, s->crtc);
		if (!cs->enable)
			return -EINVAL;
		if (plane->type == DRM_PLANE_TYPE_PRIMARY &&
		    (s->crtc_x || s->crtc_y || s->crtc_w != cs->mode.hdisplay ||
		     s->crtc_h != cs->mode.vdisplay))
			return -EINVAL;
		if (plane->type == DRM_PLANE_TYPE_CURSOR &&
		    (fb->width > c->cursor_width || fb->height > c->cursor_height))
			return -EINVAL;
	}
	return 0;
}

void drm_atomic_commit(struct drm_atomic_state *state)
{
	struct drm_mode_config *c = &state->dev->mode_config;
	const struct drm_kms_funcs *kms = state->dev->driver->kms;
	bool active_changed[DRM_MAX_CRTCS] = { false };
	unsigned int i;

	for (i = 0; i < c->num_connector; i++)
	{
		struct drm_connector *conn = c->connectors[i];

		if (!state->connector_set[i])
			continue;
		if (conn->state.crtc && !state->connectors[i].crtc)
			conn->dpms = DRM_MODE_DPMS_OFF;
		conn->state = state->connectors[i];
	}
	for (i = 0; i < c->num_crtc; i++)
	{
		struct drm_crtc *crtc = c->crtcs[i];
		struct drm_property_blob *old_blob = crtc->state.mode_blob;

		if (!state->crtc_set[i])
			continue;
		active_changed[i] = crtc->state.active != state->crtcs[i].active;
		if (crtc->state.active && !state->crtcs[i].active)
			drm_crtc_vblank_off(crtc);
		else if (state->crtcs[i].active &&
			 (!crtc->state.active ||
			  memcmp(&crtc->state.mode, &state->crtcs[i].mode, sizeof(crtc->state.mode))))
			drm_crtc_vblank_on(crtc, &state->crtcs[i].mode);
		drm_property_blob_get(state->crtcs[i].mode_blob);
		crtc->state = state->crtcs[i];
		drm_property_blob_put(state->dev, old_blob);
	}
	/* Linux drm_atomic_helper_update_legacy_modeset_state(). */
	for (i = 0; i < c->num_connector; i++)
	{
		struct drm_connector *conn = c->connectors[i];

		if (conn->state.crtc)
			conn->dpms = conn->state.crtc->state.active ? DRM_MODE_DPMS_ON
								    : DRM_MODE_DPMS_OFF;
	}
	for (i = 0; i < c->num_plane; i++)
	{
		struct drm_plane *plane = c->planes[i];

		if (state->plane_set[i])
			drm_plane_commit(plane, &state->planes[i]);
		else if (plane->state.crtc && active_changed[plane->state.crtc->index] &&
			 kms && kms->plane_update)
			kms->plane_update(plane);
	}
}

/* The CRTCs @state touches: its own, and those its planes leave or join. */
static uint32_t drm_atomic_crtc_mask(const struct drm_atomic_state *state)
{
	struct drm_mode_config *c = &state->dev->mode_config;
	uint32_t mask = 0;
	unsigned int i;

	for (i = 0; i < c->num_crtc; i++)
	{
		if (state->crtc_set[i])
			mask |= 1u << i;
	}
	for (i = 0; i < c->num_plane; i++)
	{
		if (!state->plane_set[i])
			continue;
		if (state->planes[i].crtc)
			mask |= 1u << state->planes[i].crtc->index;
		if (c->planes[i]->state.crtc)
			mask |= 1u << c->planes[i]->state.crtc->index;
	}
	return mask;
}

/*
 * Commit @state as a flip of every CRTC it touches (Linux
 * drm_atomic_helper_commit()): a nonblocking commit finds them busy while
 * an earlier flip waits for its vblank, a blocking one waits for it;
 * PAGE_FLIP_EVENT sends each CRTC an event at its next vblank.
 */
int drm_atomic_commit_flips(struct drm_file *file, struct drm_atomic_state *state, uint32_t flags,
			    uint64_t user_data)
{
	struct drm_mode_config *c = &state->dev->mode_config;
	struct drm_pending_event *events[DRM_MAX_CRTCS] = { NULL };
	uint32_t mask = drm_atomic_crtc_mask(state);
	unsigned int i;
	int ret = 0;

	if ((flags & DRM_MODE_PAGE_FLIP_EVENT) && !mask)
		return -EINVAL;
	for (i = 0; i < c->num_crtc && !ret; i++)
	{
		struct drm_crtc *crtc = c->crtcs[i];

		if (!(mask & (1u << i)) || !drm_crtc_flip_pending(crtc))
			continue;
		if (flags & DRM_MODE_ATOMIC_NONBLOCK)
			ret = -EBUSY;
		else
			ret = drm_crtc_wait_vblank(crtc, crtc->vblank.flip_sequence);
	}
	for (i = 0; i < c->num_crtc && !ret && (flags & DRM_MODE_PAGE_FLIP_EVENT); i++)
	{
		if (!(mask & (1u << i)))
			continue;
		events[i] = drm_event_reserve(file, c->crtcs[i], DRM_EVENT_FLIP_COMPLETE, user_data);
		if (!events[i])
			ret = -ENOMEM;
	}
	if (ret)
	{
		for (i = 0; i < c->num_crtc; i++)
		{
			if (events[i])
				drm_event_cancel(events[i]);
		}
		return ret;
	}
	drm_atomic_commit(state);
	for (i = 0; i < c->num_crtc; i++)
	{
		struct drm_crtc *crtc = c->crtcs[i];
		uint64_t sequence;

		if (!(mask & (1u << i)) || !crtc->state.active)
		{
			if (events[i])
				drm_event_queue(crtc, events[i], 0);
			continue;
		}
		sequence = drm_crtc_arm_flip(crtc);
		if (events[i])
			drm_event_queue(crtc, events[i], sequence);
	}
	return 0;
}

int drm_mode_atomic_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_atomic *req = data;
	struct drm_device *dev = file->dev;
	struct drm_atomic_state *state;
	uint32_t total = 0;
	uint32_t i;
	int ret = 0;

	if (!drm_core_check_feature(dev, DRIVER_ATOMIC))
		return -EOPNOTSUPP;
	if (!file->atomic || req->reserved || (req->flags & ~DRM_ATOMIC_FLAGS))
		return -EINVAL;
	state = kmalloc(sizeof(*state));
	if (!state)
		return -ENOMEM;
	drm_atomic_state_init(state, dev);
	mutex_lock(&drm_modeset_lock);
	for (i = 0; i < req->count_objs && !ret; i++)
	{
		uint32_t obj_id;
		uint32_t count;
		uint32_t j;
		struct drm_mode_object *obj;

		if (copy_from_user(&obj_id, (uint32_t *)(uintptr_t)req->objs_ptr + i, sizeof(obj_id)) ||
		    copy_from_user(&count, (uint32_t *)(uintptr_t)req->count_props_ptr + i, sizeof(count)))
		{
			ret = -EFAULT;
			break;
		}
		obj = drm_mode_object_find(dev, obj_id, DRM_MODE_OBJECT_ANY);
		if (!obj || (obj->type != DRM_MODE_OBJECT_PLANE && obj->type != DRM_MODE_OBJECT_CRTC &&
			     obj->type != DRM_MODE_OBJECT_CONNECTOR))
		{
			ret = -ENOENT;
			break;
		}
		if (count > DRM_ATOMIC_MAX_PROPS - total)
		{
			ret = -EINVAL;
			break;
		}
		for (j = 0; j < count && !ret; j++, total++)
		{
			uint32_t prop_id;
			uint64_t value;
			struct drm_property *prop;

			if (copy_from_user(&prop_id, (uint32_t *)(uintptr_t)req->props_ptr + total, sizeof(prop_id)) ||
			    copy_from_user(&value, (uint64_t *)(uintptr_t)req->prop_values_ptr + total, sizeof(value)))
			{
				ret = -EFAULT;
				break;
			}
			prop = (struct drm_property *)drm_mode_object_find(dev, prop_id, DRM_MODE_OBJECT_PROPERTY);
			if (!prop)
				ret = -ENOENT;
			else
				ret = drm_atomic_set_property(state, obj, prop, value);
		}
	}
	if (!ret)
		ret = drm_atomic_check(state, req->flags & DRM_MODE_ATOMIC_ALLOW_MODESET);
	if (!ret && (req->flags & DRM_MODE_PAGE_FLIP_EVENT) &&
	    (req->flags & DRM_MODE_ATOMIC_TEST_ONLY))
		ret = -EINVAL;
	if (!ret && !(req->flags & DRM_MODE_ATOMIC_TEST_ONLY))
		ret = drm_atomic_commit_flips(file, state, req->flags, req->user_data);
	mutex_unlock(&drm_modeset_lock);
	kfree(state);
	return ret;
}

/* Legacy SETPROPERTY on any object: a one-property commit that may modeset. */
static int drm_setproperty(struct drm_file *file, uint32_t obj_id, uint32_t obj_type,
			   uint32_t prop_id, uint64_t value)
{
	struct drm_device *dev = file->dev;
	struct drm_atomic_state *state;
	struct drm_mode_object *obj;
	struct drm_property *prop;
	int ret;

	if (!drm_core_check_feature(dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	state = kmalloc(sizeof(*state));
	if (!state)
		return -ENOMEM;
	drm_atomic_state_init(state, dev);
	mutex_lock(&drm_modeset_lock);
	obj = drm_mode_object_find(dev, obj_id, obj_type);
	prop = (struct drm_property *)drm_mode_object_find(dev, prop_id, DRM_MODE_OBJECT_PROPERTY);
	if (!obj || !prop)
		ret = -ENOENT;
	else if ((prop->flags & DRM_PROP_ATOMIC) && !file->atomic)
		ret = -EINVAL;
	else
		ret = drm_atomic_set_property(state, obj, prop, value);
	if (!ret)
		ret = drm_atomic_check(state, true);
	if (!ret)
		drm_atomic_commit(state);
	mutex_unlock(&drm_modeset_lock);
	kfree(state);
	return ret;
}

int drm_mode_obj_set_property_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_obj_set_property *req = data;

	return drm_setproperty(file, req->obj_id, req->obj_type, req->prop_id, req->value);
}

int drm_connector_property_set_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_connector_set_property *req = data;

	return drm_setproperty(file, req->connector_id, DRM_MODE_OBJECT_CONNECTOR, req->prop_id,
			       req->value);
}

/*
 * Whether @file sees @plane (Linux drm_mode_getplane_res()): primary and
 * cursor planes only for universal-plane clients, and a cursor the host
 * draws only for atomic clients that set its hotspot.
 */
bool drm_plane_visible(const struct drm_file *file, const struct drm_plane *plane)
{
	if (plane->type != DRM_PLANE_TYPE_OVERLAY && !file->universal_planes)
		return false;
	if (plane->type == DRM_PLANE_TYPE_CURSOR && file->atomic && !file->cursor_hotspot &&
	    drm_core_check_feature(plane->dev, DRIVER_CURSOR_HOTSPOT))
		return false;
	return true;
}

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: drm_kms.h
 * Description: KMS objects of the DRM core (Linux drm_mode_object.h,
 * drm_crtc.h, drm_plane.h, drm_encoder.h, drm_connector.h, drm_modes.h in
 * one place): CRTCs, planes, encoders and connectors, each with the state
 * an atomic commit swaps.
 */

#pragma once

#include <ir0/timer.h>
#include <ir0/wait.h>
#include <stdbool.h>
#include <stdint.h>

struct device;
struct drm_clip_rect;
struct drm_device;
struct drm_file;
struct drm_gem_object;
struct drm_plane;
struct drm_property;

/* Linux drm_mode_object: the id userspace names it by, and its type. */
struct drm_mode_object
{
	uint32_t id;
	uint32_t type;		/* DRM_MODE_OBJECT_* */
};

/*
 * Linux struct drm_framebuffer, one plane: the GEM object's pages are
 * pinned while the framebuffer exists, for the driver to hand them over.
 */
struct drm_framebuffer
{
	struct drm_mode_object base;
	struct drm_device *dev;
	struct drm_file *owner;		/* RMFB and close remove it */
	unsigned int refcount;		/* the owner's and each plane state's */
	uint32_t format;		/* DRM_FORMAT_* */
	uint32_t width, height;
	uint32_t pitch;
	uint32_t offset;
	struct drm_gem_object *obj;
	const uintptr_t *pages;		/* obj's frames, pinned */
	void *driver_private;
};

/*
 * What a KMS driver does (Linux drm_mode_config_funcs.fb_create with the
 * plane helpers' atomic_update and drm_framebuffer_funcs.dirty). Every
 * hook is optional.
 */
struct drm_kms_funcs
{
	/* A framebuffer is about to be usable: make the device's side of it. */
	int (*fb_create)(struct drm_framebuffer *fb);
	void (*fb_destroy)(struct drm_framebuffer *fb);
	/* A commit changed @plane, whose state is new now (its fb may be NULL). */
	void (*plane_update)(struct drm_plane *plane);
	/* Userspace drew into @fb: @n rectangles, none means all of it. */
	void (*fb_dirty)(struct drm_framebuffer *fb, const struct drm_clip_rect *clips,
			 unsigned int n);
};

/* Linux struct drm_display_mode, the fields struct drm_mode_modeinfo has. */
struct drm_display_mode
{
	int clock;		/* kHz */
	uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
	uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
	uint32_t flags;		/* DRM_MODE_FLAG_* */
	uint32_t type;		/* DRM_MODE_TYPE_* */
	char name[32];
};

struct drm_crtc;

/* Linux struct drm_property_blob: bytes userspace or the core made. */
struct drm_property_blob
{
	struct drm_mode_object base;
	struct drm_file *owner;		/* NULL: the core's */
	unsigned int refcount;
	uint32_t length;
	uint8_t data[];
};

struct drm_crtc_state
{
	bool enable;
	bool active;
	struct drm_display_mode mode;
	struct drm_property_blob *mode_blob;	/* MODE_ID; NULL when disabled */
};

struct drm_plane_state
{
	struct drm_crtc *crtc;
	struct drm_framebuffer *fb;
	int32_t crtc_x, crtc_y;
	uint32_t crtc_w, crtc_h;
	uint32_t src_x, src_y, src_w, src_h;	/* 16.16 fixed point */
	int32_t hotspot_x, hotspot_y;		/* cursor planes */
};

struct drm_connector_state
{
	struct drm_crtc *crtc;
};

enum drm_plane_type
{
	DRM_PLANE_TYPE_OVERLAY,
	DRM_PLANE_TYPE_PRIMARY,
	DRM_PLANE_TYPE_CURSOR,
};

struct drm_plane
{
	struct drm_mode_object base;
	struct drm_device *dev;
	enum drm_plane_type type;
	uint32_t possible_crtcs;	/* bit N: the CRTC of index N */
	const uint32_t *formats;	/* DRM_FORMAT_* fourccs */
	unsigned int format_count;
	struct drm_plane_state state;
	unsigned int index;
};

struct drm_pending_event;

/*
 * A CRTC's vblanks: count = base + (now - epoch_ns) / period_ns. The timer
 * runs only while events or waiters want the next one.
 */
struct drm_vblank_crtc
{
	struct timer_list timer;
	uint64_t base;
	uint64_t epoch_ns;
	uint64_t period_ns;
	uint64_t flip_sequence;		/* a flip is busy until this vblank */
	unsigned int waiters;
	struct drm_pending_event *events;
	wait_queue_head_t queue;	/* drm_crtc_wait_vblank() sleepers */
};

struct drm_crtc
{
	struct drm_mode_object base;
	struct drm_device *dev;
	struct drm_plane *primary;
	struct drm_plane *cursor;
	struct drm_crtc_state state;
	struct drm_vblank_crtc vblank;
	int32_t cursor_x, cursor_y;		/* the legacy cursor ioctls' position */
	unsigned int index;
};

struct drm_encoder
{
	struct drm_mode_object base;
	struct drm_device *dev;
	uint32_t encoder_type;		/* DRM_MODE_ENCODER_* */
	uint32_t possible_crtcs;
	unsigned int index;
};

/* Linux enum drm_connector_status values. */
#define connector_status_connected 1
#define connector_status_disconnected 2

#define DRM_CONNECTOR_MAX_MODES 32
/* The base block and the extensions virtio-gpu has room for. */
#define DRM_EDID_MAX 1024

/* What the user says of a connector, whatever the device says (Linux). */
enum drm_connector_force
{
	DRM_FORCE_UNSPECIFIED,
	DRM_FORCE_OFF,
	DRM_FORCE_ON,
};

struct drm_connector
{
	struct drm_mode_object base;
	struct drm_device *dev;
	uint32_t connector_type;	/* DRM_MODE_CONNECTOR_* */
	uint32_t connector_type_id;	/* N of Virtual-N */
	uint32_t status;		/* connector_status_* */
	uint32_t mm_width, mm_height;
	struct drm_encoder *encoder;	/* the one it can use */
	struct drm_display_mode modes[DRM_CONNECTOR_MAX_MODES];
	unsigned int mode_count;
	struct drm_connector_state state;
	unsigned int index;
	struct device *kdev;		/* /sys/class/drm/cardN-<name> */
	int dpms;			/* DRM_MODE_DPMS_* */
	/* status and mode_count are these two unless @force says otherwise. */
	uint32_t probed_status;
	unsigned int probed_count;
	enum drm_connector_force force;
	unsigned int edid_length;	/* 0: the display gave none */
	uint8_t edid[DRM_EDID_MAX];
};

/*
 * One display output, as virtio-gpu has per scanout: a CRTC with a primary
 * and a cursor plane, a virtual encoder and a virtual connector.
 */
struct drm_output
{
	struct drm_crtc crtc;
	struct drm_plane primary;
	struct drm_plane cursor;
	struct drm_encoder encoder;
	struct drm_connector connector;
};

#define DRM_MAX_CRTCS 4
#define DRM_MAX_PLANES 8
#define DRM_MAX_ENCODERS 4
#define DRM_MAX_CONNECTORS 4
#define DRM_MAX_OBJECTS 256

/* Linux struct drm_mode_config: a device's KMS objects and limits. */
struct drm_mode_config
{
	uint32_t min_width, max_width, min_height, max_height;
	uint32_t cursor_width, cursor_height;
	struct drm_crtc *crtcs[DRM_MAX_CRTCS];
	struct drm_plane *planes[DRM_MAX_PLANES];
	struct drm_encoder *encoders[DRM_MAX_ENCODERS];
	struct drm_connector *connectors[DRM_MAX_CONNECTORS];
	unsigned int num_crtc, num_plane, num_encoder, num_connector;
	/* Object id N names objects[N - 1]. */
	struct drm_mode_object *objects[DRM_MAX_OBJECTS];
	/* Standard properties (Linux mode_config.*_property). */
	struct drm_property *prop_type, *prop_fb_id, *prop_crtc_id;
	struct drm_property *prop_src_x, *prop_src_y, *prop_src_w, *prop_src_h;
	struct drm_property *prop_crtc_x, *prop_crtc_y, *prop_crtc_w, *prop_crtc_h;
	struct drm_property *prop_active, *prop_mode_id, *prop_dpms;
	struct drm_property *prop_hotspot_x, *prop_hotspot_y;
};

/*
 * drm_output_init - Add @out to @dev before drm_dev_register(): its primary
 * plane scans out the @format_count fourccs of @formats, its cursor plane the
 * @cursor_count of @cursor_formats; a device without a cursor passes none
 * and the CRTC gets no cursor plane. Returns 0 or -ENOSPC.
 */
int drm_output_init(struct drm_device *dev, struct drm_output *out,
		    const uint32_t *formats, unsigned int format_count,
		    const uint32_t *cursor_formats, unsigned int cursor_count);

/*
 * drm_fb_memcpy - Copy the @clip rectangle of @fb to @dst, the place of its
 * first pixel in device memory whose lines are @dst_pitch bytes apart (Linux
 * drm_fb_memcpy()): what a driver that scans out its own memory does with
 * the system-memory framebuffers of the core. @clip lies inside @fb; a
 * pitch or offset that is not a multiple of 4 copies nothing.
 */
void drm_fb_memcpy(void *dst, uint32_t dst_pitch, const struct drm_framebuffer *fb,
		   const struct drm_clip_rect *clip);

/*
 * drm_connector_set_mode - The host offers @width x @height on @connector
 * (0 x 0: nothing is connected). The mode becomes its preferred one, with
 * CVT reduced-blanking timings at 60 Hz, as Linux drm_cvt_mode().
 */
void drm_connector_set_mode(struct drm_connector *connector, uint32_t width,
			    uint32_t height);

/*
 * drm_edid_connector_update - @length bytes of @edid came from the display on
 * @connector; 0 of them: it gave none. The blocks that the first one counts
 * are kept; -EINVAL, and none is, if one is missing or damaged (Linux
 * drm_edid_connector_update() and drm_edid_valid()).
 */
int drm_edid_connector_update(struct drm_connector *connector, const uint8_t *edid,
			      uint32_t length);

/*
 * drm_add_modes_noedid - After drm_connector_set_mode(), also offer the
 * standard VESA sizes the device takes, for a virtual display that shows any
 * size and has no EDID to list them (Linux drm_add_modes_noedid()).
 */
void drm_add_modes_noedid(struct drm_connector *connector);

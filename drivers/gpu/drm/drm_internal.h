/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: drm_internal.h
 * Description: What the DRM core's files share (Linux drm_internal.h).
 */

#pragma once

#include <ir0/drm/drm_drv.h>
#include <ir0/drm/drm_gem.h>
#include <ir0/mutex.h>
#include <ir0/poll.h>
#include <stdbool.h>
#include <stdint.h>

struct class;
struct mmap_region;

#define DRM_FILE_MAX_HANDLES 64

struct drm_mode_modeinfo;
struct mutex;

/* Serialises commits and framebuffer changes of every device. */
extern struct mutex drm_modeset_lock;

/* The new states of one commit (Linux struct drm_atomic_state). */
struct drm_atomic_state
{
	struct drm_device *dev;
	struct drm_plane_state planes[DRM_MAX_PLANES];
	struct drm_crtc_state crtcs[DRM_MAX_CRTCS];
	struct drm_connector_state connectors[DRM_MAX_CONNECTORS];
	bool plane_set[DRM_MAX_PLANES];
	bool crtc_set[DRM_MAX_CRTCS];
	bool connector_set[DRM_MAX_CONNECTORS];
};

/* One open of a DRM node (Linux struct drm_file). */
struct drm_file
{
	struct drm_device *dev;
	bool render;		/* opened through /dev/dri/renderD* */
	bool was_master;	/* may take master back without CAP_SYS_ADMIN */
	bool universal_planes;
	bool atomic;
	bool aspect_ratio;
	/* An atomic client that sets cursor hotspots (Linux supports_virtualized_cursor_plane). */
	bool cursor_hotspot;
	/* GEM handle N names handles[N - 1]. */
	struct drm_gem_object *handles[DRM_FILE_MAX_HANDLES];
	/* Events to read, oldest first, and the room left for more. */
	struct drm_pending_event *event_head;
	struct drm_pending_event **event_tail;
	uint32_t event_space;
	wait_queue_head_t event_wait;	/* readers and pollers of the events */
	void *driver_priv;		/* virtio-gpu: per-file 3D context */
	struct mutex prime_lock;	/* one import at a time finds or makes a handle */
};

int64_t drm_ioctl(struct drm_file *file, uint32_t cmd, void *arg);

struct drm_mode_object *drm_mode_object_find(struct drm_device *dev,
					     uint32_t id, uint32_t type);
int drm_mode_object_add(struct drm_device *dev, struct drm_mode_object *obj,
			uint32_t type);
void drm_mode_object_remove(struct drm_device *dev, struct drm_mode_object *obj);
void drm_fb_release(struct drm_file *file);
/* The framebuffer @id, no reference taken. drm_modeset_lock held. */
struct drm_framebuffer *drm_framebuffer_lookup(struct drm_device *dev, uint32_t id);
void drm_plane_commit(struct drm_plane *plane, const struct drm_plane_state *state);
int drm_mode_from_user(struct drm_display_mode *out, const struct drm_mode_modeinfo *in);
void drm_mode_to_user(struct drm_mode_modeinfo *out, const struct drm_display_mode *in);
/*
 * Show @fb on @crtc in @umode through @connectors, or turn @crtc off when
 * @umode is NULL (Linux drm_mode_set_config_internal()); for in-kernel
 * clients. Takes drm_modeset_lock.
 */
int drm_mode_set_config(struct drm_crtc *crtc, struct drm_framebuffer *fb,
			const struct drm_mode_modeinfo *umode,
			struct drm_connector *const *connectors, unsigned int count);
/* The fbdev client puts its configuration back once userspace lets go. */
void drm_client_restore(struct drm_device *dev);

int drm_mode_config_props_init(struct drm_device *dev);

/* /sys/class/drm, of the cards and their connectors. */
extern struct class drm_class;
/* cardN-<name> of every connector of @dev, once cardN is there. */
void drm_sysfs_connectors_add(struct drm_device *dev);
/* The user's word on @connector; a hotplug event if its status changed. */
void drm_connector_force(struct drm_connector *connector, enum drm_connector_force force);

void drm_crtc_vblank_init(struct drm_crtc *crtc);
void drm_crtc_vblank_on(struct drm_crtc *crtc, const struct drm_display_mode *mode);
void drm_crtc_vblank_off(struct drm_crtc *crtc);
bool drm_crtc_flip_pending(struct drm_crtc *crtc);
uint64_t drm_crtc_arm_flip(struct drm_crtc *crtc);
int drm_crtc_wait_vblank(struct drm_crtc *crtc, uint64_t target);
struct drm_pending_event *drm_event_reserve(struct drm_file *file, struct drm_crtc *crtc,
					    uint32_t type, uint64_t user_data);
void drm_event_cancel(struct drm_pending_event *e);
void drm_event_queue(struct drm_crtc *crtc, struct drm_pending_event *e, uint64_t sequence);
int drm_wait_vblank_ioctl(struct drm_file *file, void *data);
int drm_mode_page_flip_ioctl(struct drm_file *file, void *data);
int64_t drm_read(struct file *f, void *buf, size_t count);
unsigned int drm_poll(struct file *f, poll_table *pt);
void drm_file_events_init(struct drm_file *file);
void drm_events_release(struct drm_file *file);
struct drm_property_blob *drm_property_blob_create(struct drm_device *dev, struct drm_file *owner,
						  const void *data, uint32_t length);
void drm_property_blob_get(struct drm_property_blob *blob);
void drm_property_blob_put(struct drm_device *dev, struct drm_property_blob *blob);
void drm_property_release(struct drm_file *file);
int drm_mode_object_get_properties(struct drm_file *file, struct drm_mode_object *obj,
				   uint64_t props_ptr, uint64_t values_ptr, uint32_t *count);
void drm_atomic_state_init(struct drm_atomic_state *state, struct drm_device *dev);
struct drm_plane_state *drm_atomic_plane(struct drm_atomic_state *state, struct drm_plane *plane);
struct drm_crtc_state *drm_atomic_crtc(struct drm_atomic_state *state, struct drm_crtc *crtc);
struct drm_connector_state *drm_atomic_connector(struct drm_atomic_state *state,
						 struct drm_connector *conn);
int drm_atomic_set_mode_blob(struct drm_atomic_state *state, struct drm_crtc *crtc,
			     struct drm_property_blob *blob);
int drm_atomic_check(struct drm_atomic_state *state, bool allow_modeset);
void drm_atomic_commit(struct drm_atomic_state *state);
bool drm_plane_visible(const struct drm_file *file, const struct drm_plane *plane);
int drm_mode_cursor_ioctl(struct drm_file *file, void *data);
int drm_mode_cursor2_ioctl(struct drm_file *file, void *data);
int drm_atomic_commit_flips(struct drm_file *file, struct drm_atomic_state *state, uint32_t flags,
			    uint64_t user_data);
int drm_mode_createblob_ioctl(struct drm_file *file, void *data);
int drm_mode_destroyblob_ioctl(struct drm_file *file, void *data);
int drm_mode_getblob_ioctl(struct drm_file *file, void *data);
int drm_mode_obj_get_properties_ioctl(struct drm_file *file, void *data);
int drm_mode_getproperty_ioctl(struct drm_file *file, void *data);
int drm_mode_atomic_ioctl(struct drm_file *file, void *data);
int drm_mode_obj_set_property_ioctl(struct drm_file *file, void *data);
int drm_connector_property_set_ioctl(struct drm_file *file, void *data);
int drm_mode_addfb_ioctl(struct drm_file *file, void *data);
int drm_mode_addfb2_ioctl(struct drm_file *file, void *data);
int drm_mode_rmfb_ioctl(struct drm_file *file, void *data);
int drm_mode_dirtyfb_ioctl(struct drm_file *file, void *data);
int drm_mode_setcrtc_ioctl(struct drm_file *file, void *data);
int drm_mode_getresources(struct drm_file *file, void *data);
struct drm_gem_object *drm_gem_object_lookup(struct drm_file *file, uint32_t handle);
/* A shmem GEM object of @size bytes, rounded up to whole pages. NULL without memory. */
struct drm_gem_object *drm_gem_create(struct drm_device *dev, uint64_t size);
/* A new handle of @obj in @file; it takes over the caller's reference. */
int drm_gem_handle_create(struct drm_file *file, struct drm_gem_object *obj, uint32_t *handle);
/* @file's handle of @obj, a new one (with a reference) if it has none. */
int drm_gem_handle_get(struct drm_file *file, struct drm_gem_object *obj, uint32_t *handle);
/* The shmem file holding @obj's pages, referenced. */
struct file *drm_gem_object_file(struct drm_gem_object *obj);
int drm_prime_handle_to_fd_ioctl(struct drm_file *file, void *data);
int drm_mode_getfb_ioctl(struct drm_file *file, void *data);
int drm_mode_getfb2_ioctl(struct drm_file *file, void *data);
/* @file is its card's master (Linux drm_is_current_master()). */
bool drm_is_current_master(const struct drm_file *file);
int drm_setmaster_ioctl(struct drm_file *file, void *data);
int drm_dropmaster_ioctl(struct drm_file *file, void *data);
int drm_prime_fd_to_handle_ioctl(struct drm_file *file, void *data);
void drm_gem_release(struct drm_file *file);
int drm_gem_mmap(struct drm_file *file, struct mmap_region *vma);
int drm_gem_close_ioctl(struct drm_file *file, void *data);
int drm_mode_create_dumb_ioctl(struct drm_file *file, void *data);
int drm_mode_mmap_dumb_ioctl(struct drm_file *file, void *data);
int drm_mode_destroy_dumb_ioctl(struct drm_file *file, void *data);
int drm_mode_getcrtc(struct drm_file *file, void *data);
int drm_mode_getencoder(struct drm_file *file, void *data);
int drm_mode_getconnector(struct drm_file *file, void *data);
int drm_mode_getplane_res(struct drm_file *file, void *data);
int drm_mode_getplane(struct drm_file *file, void *data);

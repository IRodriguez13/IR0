/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: drm_drv.h
 * Description: The DRM core's device and driver (Linux include/drm/drm_drv.h
 * shape). A driver fills a struct drm_device and registers it; the core
 * gives it /dev/dri/cardN, /sys/class/drm/cardN and the DRM ioctls.
 */

#pragma once

#include <ir0/drm/drm_kms.h>
#include <stdint.h>

struct device;
struct drm_fb_helper;

/* drm_driver.driver_features, Linux enum drm_driver_feature. */
#define DRIVER_GEM	(1u << 0)
#define DRIVER_MODESET	(1u << 1)
#define DRIVER_RENDER	(1u << 3)
#define DRIVER_ATOMIC	(1u << 4)
/* The host draws the cursor: it needs the hotspot (Linux, for virtual GPUs). */
#define DRIVER_CURSOR_HOTSPOT	(1u << 9)

struct drm_driver
{
	const char *name;	/* "virtio_gpu" */
	const char *desc;
	const char *date;
	int major;
	int minor;
	int patchlevel;
	uint32_t driver_features;
	const struct drm_kms_funcs *kms;
};

struct drm_device
{
	const struct drm_driver *driver;
	void *dev_private;
	/* The parent device in sysfs (Linux drm_device.dev); NULL: virtual. */
	struct device *dev;
	struct device *kdev;	/* /sys/class/drm/cardN */
	int index;		/* N of cardN, set by drm_dev_register() */
	struct drm_mode_config mode_config;
	struct drm_gem_object *gem_objects;	/* by mmap offset */
	uint64_t gem_next_pgoff;
	unsigned int open_count;	/* open files of /dev/dri/cardN */
	struct drm_file *master;	/* the file that may modeset, if any */
	struct drm_fb_helper *fb_helper;	/* the fbdev client, if any */
};

/*
 * drm_pci_probe - Bind every PCI display function that a DRM driver claims
 * (the table in drivers/gpu/drm/pci.rs). Returns how many.
 */
int drm_pci_probe(void);

/*
 * drm_dev_register - Publish @dev as /dev/dri/cardN. @dev lives for ever.
 * Returns 0, -ENOSPC when every minor is taken, or another -errno.
 */
int drm_dev_register(struct drm_device *dev);
/*
 * Start fbdev emulation on a registered @dev (Linux drm_client_setup()):
 * /dev/fbN and the console show its first connected output.
 */
int drm_client_setup(struct drm_device *dev);
/*
 * Connectors or modes of a registered @dev changed: tell udev's listeners,
 * who ask for them again (Linux drm_sysfs_hotplug_event()). The console
 * keeps its mode; a buffer of another size is not made for it. 0 or -errno.
 */
int drm_sysfs_hotplug_event(struct drm_device *dev);

/* drm_core_check_feature - Does @dev's driver have @feature? */
static inline int drm_core_check_feature(const struct drm_device *dev,
					 uint32_t feature)
{
	return (dev->driver->driver_features & feature) != 0;
}

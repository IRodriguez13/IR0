/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: drm_sysfs.c
 * Description: What /sys/class/drm shows of every card (Linux drm_sysfs.c):
 * the cards and render nodes, and card<N>-<connector> with its status, modes
 * and EDID, which udev and compositors read.
 */

#include "drm_internal.h"

#include <drm/drm_mode.h>
#include <ir0/device.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <string.h>

/* A connector's directory; device_register() keeps the name. */
struct connector_dev
{
	struct device dev;
	char name[32];
};

/* By DRM_MODE_CONNECTOR_* (Linux drm_connector_enum_list). */
static const char *const connector_names[] = {
	"Unknown", "VGA", "DVI-I", "DVI-D", "DVI-A", "Composite", "SVIDEO",
	"LVDS", "Component", "DIN", "DP", "HDMI-A", "HDMI-B", "TV", "eDP",
	"Virtual", "DSI", "DPI", "Writeback", "SPI", "USB",
};

static struct drm_connector *to_connector(struct kobject *kobj)
{
	return kobj_to_dev(kobj)->driver_data;
}

static ssize_t status_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	(void)attr;
	return snprintf(buf, SYSFS_ATTR_SIZE, "%s\n",
			to_connector(kobj)->status == connector_status_connected
				? "connected" : "disconnected");
}

/* What the user says of the connector goes before what the device says. */
static ssize_t status_store(struct kobject *kobj, const struct attribute *attr, const char *buf,
			    size_t count)
{
	static const struct
	{
		const char *word;
		enum drm_connector_force force;
	} words[] = {
		{ "detect", DRM_FORCE_UNSPECIFIED },
		{ "on", DRM_FORCE_ON },
		{ "on-digital", DRM_FORCE_ON },
		{ "off", DRM_FORCE_OFF },
	};
	size_t n = count && buf[count - 1] == '\n' ? count - 1 : count;
	size_t i;

	(void)attr;
	for (i = 0; i < sizeof(words) / sizeof(words[0]); i++)
	{
		if (strlen(words[i].word) == n && memcmp(buf, words[i].word, n) == 0)
		{
			drm_connector_force(to_connector(kobj), words[i].force);
			return (ssize_t)count;
		}
	}
	return -EINVAL;
}

static ssize_t enabled_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	(void)attr;
	return snprintf(buf, SYSFS_ATTR_SIZE, "%s\n",
			to_connector(kobj)->state.crtc ? "enabled" : "disabled");
}

static ssize_t dpms_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	(void)attr;
	return snprintf(buf, SYSFS_ATTR_SIZE, "%s\n",
			to_connector(kobj)->dpms == DRM_MODE_DPMS_ON ? "On" : "Off");
}

static ssize_t modes_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	const struct drm_connector *connector = to_connector(kobj);
	ssize_t len = 0;
	unsigned int i;

	(void)attr;
	/* DRM_CONNECTOR_MAX_MODES names of 32 bytes fit the page. */
	mutex_lock(&drm_modeset_lock);
	for (i = 0; i < connector->mode_count; i++)
		len += snprintf(buf + len, SYSFS_ATTR_SIZE - (size_t)len, "%s\n",
				connector->modes[i].name);
	mutex_unlock(&drm_modeset_lock);
	return len;
}

static ssize_t connector_id_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	(void)attr;
	return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n", to_connector(kobj)->base.id);
}

static ssize_t edid_read(struct kobject *kobj, const struct bin_attribute *attr, char *buf,
			 off_t offset, size_t count)
{
	const struct drm_connector *connector = to_connector(kobj);
	size_t left = 0;

	(void)attr;
	mutex_lock(&drm_modeset_lock);
	if (offset >= 0 && (uint64_t)offset < connector->edid_length)
		left = connector->edid_length - (size_t)offset;
	if (count > left)
		count = left;
	if (count)
		memcpy(buf, connector->edid + offset, count);
	mutex_unlock(&drm_modeset_lock);
	return (ssize_t)count;
}

static const struct attribute status_attr = {
	.name = "status", .mode = 0644, .show = status_show, .store = status_store,
};
static const struct attribute enabled_attr = {
	.name = "enabled", .mode = 0444, .show = enabled_show,
};
static const struct attribute dpms_attr = { .name = "dpms", .mode = 0444, .show = dpms_show };
static const struct attribute modes_attr = { .name = "modes", .mode = 0444, .show = modes_show };
static const struct attribute connector_id_attr = {
	.name = "connector_id", .mode = 0444, .show = connector_id_show,
};
static const struct bin_attribute edid_attr = { .name = "edid", .mode = 0444, .read = edid_read };

static const struct attribute *const connector_attrs[] = {
	&status_attr, &enabled_attr, &dpms_attr, &modes_attr, &connector_id_attr, NULL,
};
static const struct bin_attribute *const connector_bin_attrs[] = { &edid_attr, NULL };
static const struct attribute_group connector_group = {
	.attrs = connector_attrs, .bin_attrs = connector_bin_attrs,
};
static const struct attribute_group *const connector_groups[] = { &connector_group, NULL };

/* Linux's device types, by which udev's listeners tell cards and connectors. */
static ssize_t drm_uevent(struct device *dev, char *buf, size_t size)
{
	return snprintf(buf, size, "DEVTYPE=%s\n",
			dev->groups == connector_groups ? "drm_connector" : "drm_minor");
}

struct class drm_class = { .name = "drm", .dev_uevent = drm_uevent };

int drm_sysfs_hotplug_event(struct drm_device *dev)
{
	static const char *const envp[] = { "HOTPLUG=1", NULL };

	if (!dev->kdev)
		return -ENODEV;
	return kobject_uevent_env(&dev->kdev->kobj, KOBJ_CHANGE, envp);
}

/* Linux drm_sysfs_connector_add(). The card works without it. */
static void drm_sysfs_connector_add(struct drm_connector *connector)
{
	struct drm_device *dev = connector->dev;
	uint32_t type = connector->connector_type;
	struct connector_dev *cd = kmalloc(sizeof(*cd));

	if (!cd)
		return;
	memset(cd, 0, sizeof(*cd));
	if (type >= sizeof(connector_names) / sizeof(connector_names[0]))
		type = DRM_MODE_CONNECTOR_Unknown;
	snprintf(cd->name, sizeof(cd->name), "card%d-%s-%u", dev->index, connector_names[type],
		 connector->connector_type_id);
	cd->dev.init_name = cd->name;
	cd->dev.class = &drm_class;
	cd->dev.parent = dev->kdev;
	cd->dev.groups = connector_groups;
	cd->dev.driver_data = connector;
	if (device_register(&cd->dev))
	{
		kfree(cd);
		return;
	}
	connector->kdev = &cd->dev;
}

void drm_sysfs_connectors_add(struct drm_device *dev)
{
	unsigned int i;

	for (i = 0; i < dev->mode_config.num_connector; i++)
		drm_sysfs_connector_add(dev->mode_config.connectors[i]);
}

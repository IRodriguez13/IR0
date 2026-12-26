/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: device.h
 * Description: The device model as /sys shows it (Linux device.h): buses,
 * classes and devices. A device lives below its parent in /sys/devices,
 * appears in its bus's devices and its class's directory, and has a dev
 * number in /sys/dev when it has a node in /dev.
 */

#pragma once

#include <ir0/kobject.h>
#include <stdbool.h>
#include <stdint.h>

struct device;
struct net;

/* /sys/bus/<name>: devices/ and drivers/ (Linux bus_type). */
struct bus_type
{
	const char *name;
	/* Lines this bus adds to a device's uevent; their length or -errno. */
	ssize_t (*uevent)(struct device *dev, char *buf, size_t size);
	struct kobject *devices_kobj;	/* set by bus_register() */
	struct kobject *drivers_kobj;
};

/* /sys/class/<name> (Linux class). */
struct class
{
	const char *name;
	/* Lines this class adds to a device's uevent, as bus_type's. */
	ssize_t (*dev_uevent)(struct device *dev, char *buf, size_t size);
	/* The network namespace a device of it belongs to; NULL: they have none. */
	struct net *(*namespace)(const struct device *dev);
	struct kobject *kobj;		/* set by class_register() */
};

struct device
{
	struct kobject kobj;
	struct device *parent;
	struct bus_type *bus;
	struct class *class;
	const char *init_name;		/* the name device_register() gives it */
	uint32_t id;			/* instance number: cpuN's N */
	uint32_t devt;			/* IR0_MKDEV(); 0: no node */
	bool block;			/* devt is a block device's */
	const char *devname;		/* below /dev; NULL: the device name */
	const struct attribute_group *const *groups;	/* NULL-terminated */
	void *driver_data;
};

static inline struct device *kobj_to_dev(struct kobject *kobj)
{
	return (struct device *)((char *)kobj - offsetof(struct device, kobj));
}

static inline const char *dev_name(const struct device *dev)
{
	return dev->kobj.name;
}

/* What happened to a device (Linux kobject_action): the ones IR0 sends. */
enum kobject_action
{
	KOBJ_ADD,
	KOBJ_REMOVE,
	KOBJ_CHANGE,
};

/*
 * Tell NETLINK_KOBJECT_UEVENT's listeners (udev) that @action happened to
 * the device of @kobj; every kobject with events is a device's. 0 or -errno.
 */
int kobject_uevent(struct kobject *kobj, enum kobject_action action);
/* The same with more variables: @envp, "NAME=value" strings up to a NULL. */
int kobject_uevent_env(struct kobject *kobj, enum kobject_action action, const char *const envp[]);

/* The devices that exist from boot (Linux driver_init()): the CPUs. */
void driver_init(void);

int bus_register(struct bus_type *bus);
int class_register(struct class *cls);

/*
 * Add @dev, named init_name, below its parent: in <parent>/<class>/ for a
 * class device, /sys/devices/virtual/<class>/ without a parent.
 */
int device_register(struct device *dev);
void device_unregister(struct device *dev);
/* @dev is named @name from now on (Linux device_rename()). */
int device_rename(struct device *dev, const char *name);
/* A new class device @name with node @devt (Linux device_create()). */
struct device *device_create(struct class *cls, struct device *parent, uint32_t devt,
			     void *drvdata, const char *name);
void device_destroy(struct class *cls, uint32_t devt);
/* @dev is driven by @driver: the driver link and bus/<b>/drivers/<driver>. */
int device_bind_driver(struct device *dev, const char *driver);

/* /sys/devices/platform/<name>.<id>, on the platform bus. */
struct platform_device
{
	const char *name;
	int id;				/* -1: the name alone */
	struct device dev;
};

int platform_device_register(struct platform_device *pdev);

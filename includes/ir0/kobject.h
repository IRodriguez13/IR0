/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: kobject.h
 * Description: The objects /sys shows (Linux kobject.h and sysfs.h): a
 * tree of directories, each with attributes and links, that subsystems
 * build and sysfs serves. Embed a struct kobject in the object it stands
 * for and get back to it with container_of().
 */

#pragma once

#include <ir0/types.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

/* What show() may write: one page, as on Linux. */
#define SYSFS_ATTR_SIZE 4096

struct kernfs_node;
struct kobject;

struct kobject
{
	const char *name;		/* set by kobject_add() */
	struct kobject *parent;
	struct kernfs_node *kn;		/* its directory; NULL when not added */
	/*
	 * The namespace it is seen from, set before it is added (Linux
	 * kernfs tags); NULL: every one. Two of a name may share a directory
	 * when their namespaces differ.
	 */
	const void *ns;
};

/* A text file of a kobject (Linux kobj_attribute). */
struct attribute
{
	const char *name;
	uint16_t mode;			/* 0444, 0644... */
	/* Write at most SYSFS_ATTR_SIZE bytes to @buf: their count or -errno. */
	ssize_t (*show)(struct kobject *kobj, const struct attribute *attr, char *buf);
	/* @buf holds the whole write: bytes taken or -errno. */
	ssize_t (*store)(struct kobject *kobj, const struct attribute *attr, const char *buf,
			 size_t count);
};

/* A binary file of a kobject, read at any offset (Linux bin_attribute). */
struct bin_attribute
{
	const char *name;
	uint16_t mode;
	size_t size;			/* what stat() reports; 0 if unknown */
	ssize_t (*read)(struct kobject *kobj, const struct bin_attribute *attr, char *buf,
			off_t offset, size_t count);
	void *private;
};

/* Files created together, in a subdirectory when @name is set. */
struct attribute_group
{
	const char *name;
	const struct attribute *const *attrs;		/* NULL-terminated */
	const struct bin_attribute *const *bin_attrs;	/* NULL-terminated */
	/* The mode @attr gets, 0 to leave it out; NULL: attr->mode. */
	uint16_t (*is_visible)(struct kobject *kobj, const struct attribute *attr);
};

/* The top directories of /sys (Linux kernel_kobj, firmware_kobj...). */
extern struct kobject *const kernel_kobj;
extern struct kobject *const firmware_kobj;
extern struct kobject *const devices_kobj;
extern struct kobject *const bus_kobj;
extern struct kobject *const class_kobj;
extern struct kobject *const dev_kobj;
extern struct kobject *const block_kobj;
extern struct kobject *const fs_kobj;

/* Give @kobj a directory @name (copied) below @parent; NULL: /sys. */
int kobject_add(struct kobject *kobj, struct kobject *parent, const char *name);
/* kobject_add() of a new bare kobject; the existing one if @name is there. */
struct kobject *kobject_create_and_add(const char *name, struct kobject *parent);
/* @kobj's directory, and the links to it that have its name, become @name. */
int kobject_rename(struct kobject *kobj, const char *name);
/* Remove @kobj's directory, all below it and every link to it. */
void kobject_del(struct kobject *kobj);

int sysfs_create_file(struct kobject *kobj, const struct attribute *attr);
int sysfs_create_bin_file(struct kobject *kobj, const struct bin_attribute *attr);
int sysfs_create_group(struct kobject *kobj, const struct attribute_group *grp);
/* A link @name in @kobj to @target's directory (relative, as Linux makes). */
int sysfs_create_link(struct kobject *kobj, struct kobject *target, const char *name);
void sysfs_remove_link(struct kobject *kobj, const char *name);
/*
 * Linux sysfs_notify(): @attr of @kobj (or of the subdirectory @dir)
 * changed. poll(2) then reports POLLPRI|POLLERR and inotify IN_MODIFY.
 * @dir NULL: the attribute is directly below @kobj.
 */
void sysfs_notify(struct kobject *kobj, const char *dir, const char *attr);

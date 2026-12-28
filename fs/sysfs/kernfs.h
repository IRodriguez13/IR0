/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: kernfs.h
 * Description: The /sys tree as sysfs's file operations see it, by path
 * below /sys ("" is /sys itself), from the network namespace @ns.
 */

#pragma once

#include <ir0/stat.h>
#include <ir0/types.h>
#include <stddef.h>

struct file;
struct poll_table_struct;
struct vfs_dirent;
struct vfs_file;

int kernfs_path_stat(const char *rel, const void *ns, stat_t *st);
int kernfs_path_readdir(const char *rel, const void *ns, struct vfs_dirent *entries, int max);
int kernfs_path_read(const char *rel, const void *ns, void *buf, size_t count, size_t *done, off_t offset);
int kernfs_path_write(const char *rel, const void *ns, const void *buf, size_t count, size_t *done,
		      off_t offset);
int kernfs_path_readlink(const char *rel, const void *ns, char *buf, size_t buflen);

/*
 * poll(2) of attribute @rel: @vf has seen it as it is now (at open and after
 * a read, Linux of->event), and POLLPRI | POLLERR once sysfs_notify() ran
 * since (Linux kernfs_generic_poll()).
 */
void kernfs_file_seen(const char *rel, const void *ns, struct vfs_file *vf);
unsigned int kernfs_file_poll(const char *rel, const void *ns, struct file *f,
			      struct vfs_file *vf, struct poll_table_struct *pt);

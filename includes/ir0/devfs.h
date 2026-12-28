/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: devfs.h
 * Description: IR0 kernel source/header file
 */

#pragma once

#include <stdint.h>
#include <stddef.h>

#include <ir0/types.h>
#include <ir0/stat.h>

// Virtual Device Filesystem - /dev
// Implements Unix "everything is a file" for devices

struct vfs_dirent;

typedef struct {
    const char *name;
    uint32_t mode;        // Permissions, with S_IFBLK for a block device
    uid_t uid;            // Runtime node owner (devpts grantpt/chown)
    gid_t gid;            // Runtime node group
    uint32_t device_id;   // Device identifier
    /*
     * Linux (major,minor) for nodes that have a canonical upstream number,
     * encoded with IR0_MKDEV; 0 when the node is IR0-specific. Distinct from
     * device_id, which is an internal handle with no upstream meaning: this
     * is what lets `mknod path c 1 3` resolve to /dev/null.
     */
    uint32_t rdev;
    void *driver_data;    // Driver-specific data
} devfs_entry_t;

struct file_operations;

// Device node structure
typedef struct devfs_node
{
	devfs_entry_t entry;
	/* The driver's: the open file uses them directly. */
	const struct file_operations *file_ops;
} devfs_node_t;

/*
 * /dev/ktm (CONFIG_KTM_USERDEV). Must sit after the pty slaves
 * (PTS0_DEVICE_ID in drivers/tty/pty.c).
 */
#define DEVFS_KTM_DEVICE_ID 56u

/* Device filesystem management */
int devfs_init(void);
/* Local-use majors (Linux Documentation/admin-guide/devices.txt 240-254). */
#define DEVFS_DYN_MAJOR 240u
/* virtio-serial ports: a dynamic major on Linux, the last of these here. */
#define VIRTIO_PORTS_MAJOR 254u
/* /dev/rtc0, a dynamic major on Linux too. */
#define RTC_DEV_MAJOR 253u
/*
 * Mount devtmpfs on /dev, make a node for every registered device and
 * mount the tmpfs of POSIX shm on /dev/shm;
 * from then on registering or unregistering a node adds or removes it.
 * devtmpfs_create_node() also brings an existing node back to the
 * registry's mode and owner (a reused pty).
 */
int devtmpfs_mount(void);
void devtmpfs_create_node(devfs_node_t *node);
void devtmpfs_delete_node(devfs_node_t *node);
devfs_node_t *devfs_find_node(const char *path);
devfs_node_t *devfs_find_node_by_id(uint32_t device_id);
/*
 * Node carrying Linux (major,minor) as a character or a block device.
 * @type is S_IFCHR or S_IFBLK: the two number spaces are separate, so the
 * same pair can name one node of each.
 */
devfs_node_t *devfs_find_node_by_rdev(uint32_t rdev, uint32_t type);
int devfs_register_node(devfs_node_t *node);
void devfs_unregister_node(devfs_node_t *node);

struct file;
/* open(2) of @node as @path: 0 and the file in *@out, or -errno. */
int devfs_file_open(const char *path, devfs_node_t *node, int flags,
		    struct file **out);



// Disk device operations (also driven by the in-kernel contract tests)

// IOCTL requests for different devices
#define AUDIO_SET_VOLUME    0x1001
#define AUDIO_GET_VOLUME    0x1002
#define AUDIO_PLAY          0x1003
#define AUDIO_STOP          0x1004
#define AUDIO_SET_FORMAT    0x1005
#define AUDIO_GET_FORMAT    0x1006

/* PCM format (11025 Hz, 8-bit mono default) */
struct audio_format {
    uint32_t sample_rate;   /* 4000-45454 Hz */
    uint8_t channels;      /* 1=mono, 2=stereo */
    uint8_t bits_per_sample; /* 8 or 16 */
};



/* Framebuffer (OSDev /dev/fb0, Linux-compatible ioctl) */
/* Framebuffer uapi (FBIO*, fb_var/fix_screeninfo): <ir0/fb.h>. */
#include <ir0/fb.h>


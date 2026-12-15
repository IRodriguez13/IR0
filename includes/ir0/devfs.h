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
#include <ir0/pty_devfs.h>
#include <ir0/refcount.h>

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

// Device operations - polymorphic interface
typedef struct {
    int64_t (*read)(devfs_entry_t *entry, void *buf, size_t count, off_t offset);
    int64_t (*write)(devfs_entry_t *entry, const void *buf, size_t count, off_t offset);
    int64_t (*ioctl)(devfs_entry_t *entry, uint64_t request, void *arg);
    int64_t (*open)(devfs_entry_t *entry, int flags);
    int64_t (*close)(devfs_entry_t *entry);
    int (*can_read)(devfs_entry_t *entry, pid_t pid);
    int (*can_write)(devfs_entry_t *entry, pid_t pid);
    /* DEVFS_MMAP_* feature flags: what mmap(2) of the node maps. */
    unsigned int mmap_caps;
} devfs_ops_t;

/* mmap(2) of the node is an anonymous mapping (Linux mmap_zero()). */
#define DEVFS_MMAP_ANON 0x1u

struct devfs_node;

/*
 * Per-open file operations (Linux struct file_operations with
 * file->private_data). A node with fops gets its own state for every
 * open: open() returns it, the fd layer keeps it for the descriptor and
 * passes it back to every call. get() and release() follow dup/fork and
 * close. Each call validates its own arguments and returns -errno.
 */
struct devfs_file_ops
{
	int (*open)(struct devfs_node *node, int flags, void **priv);
	void (*get)(void *priv);
	void (*release)(void *priv);
	int64_t (*read)(void *priv, void *buf, size_t count, int nonblock);
	int64_t (*write)(void *priv, const void *buf, size_t count);
	int64_t (*ioctl)(void *priv, uint64_t request, void *arg);
	/* Readable now: 1, or 0. */
	int (*poll)(void *priv);
};

// Device node structure
typedef struct devfs_node
{
	devfs_entry_t entry;
	const devfs_ops_t *ops;
	const struct devfs_file_ops *fops;
	uint64_t ref_count;
} devfs_node_t;

/*
 * Finite text snapshots for /dev/net and /dev/kmsg (per-open, refcounted).
 * Captured at open; read honors offset and returns 0 at EOF.
 */
typedef struct devfs_text_snap
{
	char *buf;
	size_t len;
	refcount_t refs;
} devfs_text_snap_t;

#define DEVFS_ID_KMSG 5u
#define DEVFS_ID_NET  8u

/*
 * /dev/ktm (CONFIG_KTM_USERDEV). Must sit after the fixed PTY slave block
 * (DEVFS_PTS0_DEVICE_ID .. DEVFS_PTY_ID_END-1 in pty_devfs.h).
 */
#define DEVFS_KTM_DEVICE_ID 56u

int devfs_node_wants_text_snap(uint32_t device_id);
devfs_text_snap_t *devfs_text_snap_capture(uint32_t device_id);
void devfs_text_snap_acquire(devfs_text_snap_t *snap);
void devfs_text_snap_release(devfs_text_snap_t *snap);
int64_t devfs_text_snap_read(const devfs_text_snap_t *snap, void *buf,
			     size_t count, off_t offset);

/* Device filesystem management */
int devfs_init(void);
/* Local-use majors (Linux Documentation/admin-guide/devices.txt 240-254). */
#define DEVFS_DYN_MAJOR 240u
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
/* Node carrying a given Linux (major,minor); NULL when none claims it. */
devfs_node_t *devfs_find_node_by_rdev(uint32_t rdev);
int devfs_register_node(devfs_node_t *node);
void devfs_unregister_node(devfs_node_t *node);
int devfs_fd_can_read(uint32_t device_id, pid_t pid);

int64_t devfs_open_node(devfs_node_t *node, int flags);
/* One more open descriptor on @node; devfs_close_node() drops it. */
void devfs_node_get(devfs_node_t *node);
int64_t devfs_close_node(devfs_node_t *node);
/* Per-syscall: O_NONBLOCK for shared console/tty read ops. */
void devfs_set_read_nonblock(int nonblock);

int dev_console_is_graphics(void);

// Disk device operations (also driven by the in-kernel contract tests)
int64_t dev_disk_read(devfs_entry_t *entry, void *buf, size_t count, off_t offset);
int64_t dev_disk_write(devfs_entry_t *entry, const void *buf, size_t count, off_t offset);
int64_t dev_disk_ioctl(devfs_entry_t *entry, uint64_t request, void *arg);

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

#define NET_SEND_ECHO       0x3001
#define NET_GET_CONFIG      0x3002
#define NET_SET_CONFIG      0x3003
#define NET_GET_ECHO_RESULT 0x3004

#define DISK_READ_SECTOR    0x4001
#define DISK_WRITE_SECTOR   0x4002
#define DISK_GET_GEOMETRY   0x4003

#define IPC_CREATE_CHANNEL  0x5001
#define IPC_DESTROY_CHANNEL 0x5002
#define IPC_GET_CHANNEL_ID  0x5003

/* Framebuffer (OSDev /dev/fb0, Linux-compatible ioctl) */
/* Framebuffer uapi (FBIO*, fb_var/fix_screeninfo): <ir0/fb.h>. */
#include <ir0/fb.h>

#include <ir0/fd_types.h>

/*
 * Resolve the devfs node bound to an fd slot. Prefer the pointer stored at
 * open time — devfs_find_node_by_id() is first-match and unsafe if IDs collide.
 */
static inline devfs_node_t *fd_entry_devfs_node(const fd_entry_t *e)
{
	if (!e || !e->is_devfs)
		return NULL;
	if (e->dev_node)
		return e->dev_node;
	return devfs_find_node_by_id(e->dev_device_id);
}

static inline void fd_entry_devfs_bind(fd_entry_t *e, devfs_node_t *node)
{
	if (!e || !node)
		return;

	e->is_devfs = true;
	e->dev_device_id = node->entry.device_id;
	e->dev_node = node;
}

static inline void fd_entry_devfs_unbind(fd_entry_t *e)
{
	if (!e)
		return;

	e->is_devfs = false;
	e->dev_device_id = 0;
	e->dev_node = NULL;
}

/* Mount /dev on first use (fs/io_sys.c). */
void ensure_devfs_init(void);

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * File: devfs_internal.h
 * Description: Private helpers shared by the split /dev backend.
 */

#pragma once

#include "devfs.h"
#include <ir0/kmem.h>
#include <ir0/errno.h>
#include <config.h>
#include <ir0/console_backend.h>
#include <ir0/console.h>
#include <ir0/tty.h>
#include <ir0/audio.h>
#include <ir0/kbd.h>
#include <ir0/net.h>
#include <ir0/blockdev.h>
#include <ir0/partition.h>
#include <string.h>
#include <ir0/clock.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/cpu.h>
#include <ir0/klog.h>
#include <ir0/serial_io.h>
#include <ir0/bluetooth.h>
#include <ir0/copy_user.h>
#include <ir0/input.h>
#include <ir0/cred.h>
#include <ir0/fb.h>
#include <ir0/ktm/userdev.h>
#include <ir0/io_async.h>
#include <linux/kd.h>
#include <linux/keyboard.h>
#include <linux/vt.h>
#include "vfs.h"
#include <ir0/devfs.h>

/* Device nodes owned by the split /dev backend files. */
extern devfs_node_t dev_null;
extern devfs_node_t dev_zero;
extern devfs_node_t dev_kmsg;
extern devfs_node_t dev_audio;
extern devfs_node_t dev_random;
extern devfs_node_t dev_urandom;
extern devfs_node_t dev_full;
extern devfs_node_t dev_fb0;
#if CONFIG_ENABLE_BLUETOOTH
extern devfs_node_t dev_bluetooth_hci0;
#endif

/* Cross-file helpers for the split /dev backend. */
int64_t dev_net_read(devfs_entry_t *entry, void *buf, size_t count, off_t offset);
int64_t dev_net_write(devfs_entry_t *entry, const void *buf, size_t count, off_t offset);
int64_t dev_net_ioctl(devfs_entry_t *entry, uint64_t request, void *arg);
int dev_net_pid_has_echo_result(pid_t pid);
void devfs_register_disk_topology(void);

pid_t devfs_current_pid(void);

#define DEVFS_DISK_BASE_ID       20

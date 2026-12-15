/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: devfs_fb.c
 * Description: framebuffer device node
 */

#include "devfs_internal.h"

/*
 * /dev/fb0 - framebuffer node 0 of the fb class (<ir0/fb.h>): open,
 * write and FBIO* requests go to fb_open(0), fb_write() and fb_ioctl().
 */
static int64_t dev_fb0_read(devfs_entry_t *entry, void *buf, size_t count, off_t offset)
{
    (void)entry; (void)buf; (void)count; (void)offset;
    return 0;
}

static int64_t dev_fb0_open(devfs_entry_t *entry, int flags)
{
    (void)entry;
    (void)flags;
    if (!fb_open(0))
        return -ENODEV;
    return 0;
}

static int64_t dev_fb0_write_simple(devfs_entry_t *entry, const void *buf, size_t count, off_t offset)
{
    (void)entry;
    return fb_write(fb_open(0), buf, count, (size_t)offset);
}

static int64_t dev_fb0_ioctl(devfs_entry_t *entry, uint64_t request, void *arg)
{
    struct fb_info *info = fb_open(0);

    (void)entry;
    if (!info)
        return -ENODEV;
    return fb_ioctl(info, request, arg);
}

static const devfs_ops_t fb0_ops = {
    .read = dev_fb0_read,
    .write = dev_fb0_write_simple,
    .ioctl = dev_fb0_ioctl,
    .open = dev_fb0_open,
};

devfs_node_t dev_fb0 = {
    .entry = { .name = "fb0", .mode = 0660, .device_id = 15, .rdev = IR0_MKDEV(29, 0) },
    .ops = &fb0_ops,
    .ref_count = 0,
};

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: devfs_fb.c
 * Description: The /dev/fb0 node of the framebuffer class.
 */

#include "devfs_internal.h"
#include <ir0/fb.h>

devfs_node_t dev_fb0 = {
	.entry = { .name = "fb0", .mode = 0660, .device_id = 15,
		   .rdev = IR0_MKDEV(29, 0) },
	.file_ops = &fb_fops,
};

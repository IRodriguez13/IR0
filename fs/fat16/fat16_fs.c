/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fat16_fs.c
 * Description: The "fat16" filesystem type: a FAT16 volume on a block device.
 */

#include "fat16_internal.h"
#include <fs/vfs.h>

static const struct super_operations fat16_super_ops = {
	.open_inode = fat16_iopen,
	.evict_inode = fat16_ievict,
	.free_inode = fat16_irelease,
};

struct file_system_type fat16_fs_type = {
	.name = "fat16",
	.fs_flags = FS_REQUIRES_DEV,
	.s_op = &fat16_super_ops,
	.i_op = &fat16_inode_ops,
	.io_op = &fat16_io_ops,
	.fill_super = fat16_fill_super,
	.kill_sb = fat16_kill_sb,
};

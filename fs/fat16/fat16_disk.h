/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fat16_disk.h
 * Description: FAT16 on a block device (BPB, FAT chains, 8.3 directories).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/stat.h>
#include <stddef.h>
#include <stdint.h>
#include <ir0/types.h>

struct vfs_dirent;

int fat16_disk_mount(const char *dev, const char *mount_dir);
int fat16_disk_umount(const char *mount_dir);

int fat16_disk_stat(const char *path, stat_t *buf);

struct super_block;
struct vfs_inode_ops;
/* Inode operations (a file by its directory slot) and the mount hook. */
extern const struct vfs_inode_ops fat16_inode_ops;
int fat16_disk_fill_super(struct super_block *sb, const char *dir);

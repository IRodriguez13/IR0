/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: devfs_file.h
 * Description: Device nodes as open files.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

struct devfs_node;
struct file;

/*
 * open(2) of device @node under the name @path. 0 and the file in *@out, or
 * -errno.
 */
int devfs_file_open(const char *path, struct devfs_node *node, int flags,
		    struct file **out);

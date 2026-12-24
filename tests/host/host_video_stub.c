/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: host_video_stub.c
 * Description: No-op deferred-I/O hook for host-linked fbmem.c
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/fb.h>

void fb_damage_range(struct fb_info *info, uint64_t offset, uint64_t len)
{
	(void)info;
	(void)offset;
	(void)len;
}

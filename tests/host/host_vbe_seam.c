/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: host_vbe_seam.c
 * Description: Host-test seam into the boot framebuffer driver. The driver
 * keeps its setup static (it is reached through the fb class only), so the
 * test builds the source here, with kernel flags, and exports two hooks.
 */

#include <drivers/video/vbe.c>

int host_vbe_setup(const struct ir0_boot_framebuffer *bfb)
{
	int reason;

	return vbe_setup(bfb, &reason);
}

struct fb_info *host_vbe_info(void)
{
	return &vbe_fb;
}

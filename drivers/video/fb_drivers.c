/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fb_drivers.c
 * Description: The framebuffer driver table and its probe loop.
 *
 * Adding a framebuffer: implement struct fb_ops in drivers/video/<dev>.c,
 * export one const struct fb_driver from it (declared in fb_drivers.h) and
 * list it here. Nothing outside drivers/video changes.
 */

#include "fb_drivers.h"

#include <ir0/errno.h>
#include <ir0/fb.h>
#include <stddef.h>

/* The firmware framebuffer first; the text screen only without one. */
const struct fb_driver *const fb_drivers[] = {
	&vbe_fb_driver,
	&textfb_driver,
	NULL,
};

int fb_probe_drivers(void)
{
	const struct fb_driver *const *drv;

	for (drv = fb_drivers; *drv; drv++)
	{
		if ((*drv)->probe() == 0)
			return 0;
	}
	return -ENODEV;
}

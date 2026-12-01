/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fb_drivers.h
 * Description: Framebuffer driver table entry. Private to drivers/video.
 */

#pragma once

/*
 * One per framebuffer driver. probe() finds its screen and registers it
 * with register_framebuffer(); 0 when it did.
 */
struct fb_driver
{
	const char *name;
	int (*probe)(void);
};

/* NULL-terminated, in probe order (fb_drivers.c). */
extern const struct fb_driver *const fb_drivers[];

extern const struct fb_driver textfb_driver;
extern const struct fb_driver vbe_fb_driver;

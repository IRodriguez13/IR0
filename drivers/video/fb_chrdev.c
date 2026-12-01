/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fb_chrdev.c
 * Description: FBIO* requests of the framebuffer class (Linux
 * drivers/video/fbdev/core/fb_chrdev.c), on the registered fb_info.
 */

#include <ir0/fb.h>
#include <ir0/errno.h>
#include <ir0/copy_user.h>
#include <string.h>

int64_t fb_ioctl(struct fb_info *info, uint64_t cmd, void *arg)
{
	const struct fb_ops *ops;

	if (!info)
		return -ENODEV;
	ops = info->fbops;
	if (cmd == FBIOGET_VSCREENINFO && arg)
	{
		if (copy_to_user(arg, &info->var, sizeof(info->var)) != 0)
			return -EFAULT;
		return 0;
	}
	/*
	 * Without fb_check_var the mode is fixed: like Linux fb_set_var() on
	 * efifb or simplefb, FBIOPUT_VSCREENINFO keeps the current mode and
	 * succeeds; FBIOGET_* keep reporting it.
	 */
	if (cmd == FBIOPUT_VSCREENINFO && arg)
	{
		struct fb_var_screeninfo var;

		if (copy_from_user(&var, arg, sizeof(var)) != 0)
			return -EFAULT;
		if (ops && ops->fb_check_var)
			return ops->fb_check_var(&var, info);
		return 0;
	}
	if (cmd == FBIOGET_FSCREENINFO && arg)
	{
		struct fb_fix_screeninfo fix = info->fix;

		/*
		 * IR0 mmap(/dev/fb0) maps the screen at offset 0 of the returned
		 * VA (see sys_mmap fb path). Clients locate the pixels at
		 *   mmap_base + (smem_start % pagesize),
		 * so smem_start must agree with that mapping: report 0. Linux
		 * reports the physical address and maps from its page instead;
		 * IR0 diverges until mmap(/dev/fb0) does the same.
		 */
		fix.smem_start = 0;
		if (copy_to_user(arg, &fix, sizeof(fix)) != 0)
			return -EFAULT;
		return 0;
	}
	if (cmd == FBIOPAN_DISPLAY)
	{
		/* No hardware pan without fb_pan_display: succeed (KDrive). */
		return 0;
	}
	if (cmd == FBIOBLANK)
	{
		if (ops && ops->fb_blank)
			return ops->fb_blank((int)(uintptr_t)arg, info);
		return 0;
	}
	/*
	 * Colormap put/get: a TrueColor framebuffer has no hardware palette;
	 * accept the call as Linux drivers with a pseudo palette do.
	 */
	if (cmd == FBIOPUTCMAP || cmd == FBIOGETCMAP)
		return 0;
	return -EINVAL;
}

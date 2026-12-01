/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fbmem.c
 * Description: Framebuffer class core: registry, /dev/fbN node checks,
 * screen writes, console palette and the supervisor mapping.
 */

#include <ir0/fb.h>
#include <ir0/errno.h>
#include <ir0/paging.h>
#include <string.h>

/*
 * Scanout memory is shared with the display engine: never map it cacheable
 * (Linux maps fbdev memory with pgprot_writecombine()).
 */
#define FB_MAP_FLAGS (PAGE_PRESENT | PAGE_RW | PAGE_WRITECOMBINE)

static struct fb_info *registered_fbs[FB_MAX];

int register_framebuffer(struct fb_info *info)
{
	int i;

	if (!info)
		return -EINVAL;
	for (i = 0; i < FB_MAX; i++)
	{
		if (registered_fbs[i] == info)
			return 0;
	}
	for (i = 0; i < FB_MAX; i++)
	{
		if (!registered_fbs[i])
		{
			info->node = i;
			registered_fbs[i] = info;
			return 0;
		}
	}
	return -ENXIO;
}

void unregister_framebuffer(struct fb_info *info)
{
	int i;

	for (i = 0; i < FB_MAX; i++)
	{
		if (info && registered_fbs[i] == info)
			registered_fbs[i] = NULL;
	}
}

struct fb_info *registered_fb(int node)
{
	if (node < 0 || node >= FB_MAX)
		return NULL;
	return registered_fbs[node];
}

struct fb_info *fb_open(int node)
{
	struct fb_info *info = registered_fb(node);

	if (!info || info->fix.type != FB_TYPE_PACKED_PIXELS)
		return NULL;
	if (info->var.xres < 320 || info->var.yres < 200)
		return NULL;
	if (info->fix.line_length == 0 || info->screen_size == 0)
		return NULL;
	return info;
}

int64_t fb_write(struct fb_info *info, const void *buf, size_t count,
		 size_t offset)
{
	if (!buf)
		return -EFAULT;
	if (!info || !info->screen_base)
		return -ENODEV;
	if (offset >= info->screen_size)
		return 0;
	if ((uint64_t)count > info->screen_size - offset)
		count = (size_t)(info->screen_size - offset);
	memcpy(info->screen_base + offset, buf, count);
	return (int64_t)count;
}

int fb_set_console_palette(struct fb_info *info, const uint8_t rgb[16][3])
{
	unsigned int i;

	if (!info || !rgb)
		return -EINVAL;
	if (!info->fbops || !info->fbops->fb_setcolreg)
		return -EINVAL;
	for (i = 0; i < 16; i++)
	{
		int rc = info->fbops->fb_setcolreg(i, rgb[i][0] * 0x101u,
						   rgb[i][1] * 0x101u,
						   rgb[i][2] * 0x101u, 0xFFFFu,
						   info);

		if (rc != 0)
			return rc;
	}
	return 0;
}

/*
 * Kernel console writes go through the PA==VA screen pointer, so every
 * address space the kernel runs in needs all of the screen pages.
 */
int fb_map_supervisor(address_space_root_t root)
{
	int i;

	if (!root)
		return 0;
	for (i = 0; i < FB_MAX; i++)
	{
		struct fb_info *info = registered_fbs[i];
		uint64_t base;

		if (!info || (info->flags & FBINFO_VIRTFB))
			continue;
		base = info->screen_phys;
		if (base == 0 || info->screen_size == 0)
			continue;
		for (uint64_t off = 0; off < info->screen_size; off += 4096U)
		{
			if (map_page_in_directory(root, base + off, base + off,
						  FB_MAP_FLAGS) != 0)
				return -ENOMEM;
		}
	}
	return 0;
}

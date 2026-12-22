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
#include <ir0/sysfs.h>
#include <string.h>

#define FB_MAJOR 29

/*
 * Scanout memory is shared with the display engine: never map it cacheable
 * (Linux maps fbdev memory with pgprot_writecombine()).
 */

static struct fb_info *registered_fbs[FB_MAX];

/*
 * Linux's device_create(fb_class): /sys/class/graphics/fbN for a node /dev
 * serves: userspace finds the screen's device through that link.
 */
static void fb_sysfs_add(struct fb_info *info)
{
	char name[8];
	struct sysfs_class_device dev = {
		.cls = "graphics",
		.name = name,
		.bus = info->bus,
		.parent = info->device,
		.major = FB_MAJOR,
		.minor = (unsigned int)info->node,
	};

	if (fb_open(info->node) != info)
		return;
	snprintf(name, sizeof(name), "fb%d", info->node);
	(void)sysfs_class_device_add(&dev);
}

static void fb_sysfs_remove(int node)
{
	char name[8];

	snprintf(name, sizeof(name), "fb%d", node);
	sysfs_class_device_remove("graphics", name);
}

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
			fb_sysfs_add(info);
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
		{
			fb_sysfs_remove(i);
			registered_fbs[i] = NULL;
		}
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


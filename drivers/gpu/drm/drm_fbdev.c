/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: drm_fbdev.c
 * Description: fbdev emulation for KMS drivers (Linux drm_fbdev_shmem.c
 *              with drm_fb_helper.c): an in-kernel DRM client shows a
 *              dumb buffer in the preferred mode, offers it as /dev/fbN
 *              with deferred I/O, and takes the console from the
 *              firmware's screen.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "drm_internal.h"

#include <ir0/drm/drm_drv.h>
#include <ir0/drm/drm_kms.h>
#include <ir0/errno.h>
#include <ir0/fb.h>
#include <ir0/kmem.h>
#include <ir0/ktm/klog.h>
#include <ir0/mutex.h>
#include <ir0/page.h>
#include <ir0/vmalloc.h>
#include <string.h>
#include <uapi/drm/drm_fourcc.h>
#include <uapi/drm/drm_mode.h>

#define DRM_FBDEV_BPP 32
/* Linux drm_fbdev's default: 20 flushes a second at most. */
#define DRM_FBDEV_DELAY_MS 50

/* Linux struct drm_fb_helper: the client and what it shows where. */
struct drm_fb_helper
{
	struct drm_file client;
	struct drm_crtc *crtc;
	struct drm_connector *connector;
	struct drm_mode_modeinfo mode;
	struct drm_framebuffer *fb;
	struct fb_deferred_io defio;
	struct fb_info info;
};

/* Show @fb's pixels again after the CPU wrote pages [@first, @last]. */
static void drm_fbdev_dirty(struct drm_fb_helper *helper, uint32_t y1, uint32_t y2)
{
	const struct drm_kms_funcs *kms = helper->client.dev->driver->kms;
	struct drm_clip_rect clip;

	if (y1 >= y2 || !kms || !kms->fb_dirty)
		return;
	clip.x1 = 0;
	clip.y1 = (unsigned short)y1;
	clip.x2 = (unsigned short)helper->fb->width;
	clip.y2 = (unsigned short)y2;
	mutex_lock(&drm_modeset_lock);
	/* A userspace master shows its own buffer: nothing of ours is seen. */
	if (helper->crtc->primary->state.fb == helper->fb)
		kms->fb_dirty(helper->fb, &clip, 1);
	mutex_unlock(&drm_modeset_lock);
}

static void drm_fbdev_deferred_io(struct fb_info *info, uint64_t first, uint64_t last)
{
	struct drm_fb_helper *helper = info->par;
	uint32_t pitch = helper->fb->pitch;
	uint64_t y1 = first * PAGE_SIZE_4KB / pitch;
	uint64_t y2 = ((last + 1) * PAGE_SIZE_4KB + pitch - 1) / pitch;

	if (y2 > helper->fb->height)
		y2 = helper->fb->height;
	drm_fbdev_dirty(helper, (uint32_t)y1, (uint32_t)y2);
}

static int drm_fbdev_setcolreg(unsigned int regno, unsigned int red, unsigned int green,
			       unsigned int blue, unsigned int transp, struct fb_info *info)
{
	(void)transp;
	if (regno >= 16)
		return -EINVAL;
	/* XRGB8888, the format of the buffer. */
	info->pseudo_palette[regno] = ((red >> 8) << 16) | ((green >> 8) << 8) | (blue >> 8);
	return 0;
}

static const struct fb_ops drm_fbdev_ops = {
	.fb_setcolreg = drm_fbdev_setcolreg,
	.fb_mmap = fb_deferred_io_mmap,
};

/* The first connected connector, its preferred mode and a CRTC it can use. */
static int drm_fbdev_probe(struct drm_fb_helper *helper)
{
	struct drm_mode_config *config = &helper->client.dev->mode_config;
	unsigned int i;
	unsigned int c;

	for (i = 0; i < config->num_connector; i++)
	{
		struct drm_connector *connector = config->connectors[i];

		if (connector->status != connector_status_connected ||
		    !connector->mode_count || !connector->encoder)
			continue;
		for (c = 0; c < config->num_crtc; c++)
		{
			if (!(connector->encoder->possible_crtcs & (1u << c)))
				continue;
			helper->connector = connector;
			helper->crtc = config->crtcs[c];
			drm_mode_to_user(&helper->mode, &connector->modes[0]);
			return 0;
		}
	}
	return -ENODEV;
}

/* A dumb buffer of the mode's size as a framebuffer, mapped for the CPU. */
static int drm_fbdev_create_fb(struct drm_fb_helper *helper)
{
	struct drm_mode_create_dumb dumb;
	struct drm_mode_fb_cmd2 cmd;
	void *screen;
	int ret;

	memset(&dumb, 0, sizeof(dumb));
	dumb.width = helper->mode.hdisplay;
	dumb.height = helper->mode.vdisplay;
	dumb.bpp = DRM_FBDEV_BPP;
	ret = drm_mode_create_dumb_ioctl(&helper->client, &dumb);
	if (ret)
		return ret;
	memset(&cmd, 0, sizeof(cmd));
	cmd.width = dumb.width;
	cmd.height = dumb.height;
	cmd.pixel_format = DRM_FORMAT_XRGB8888;
	cmd.handles[0] = dumb.handle;
	cmd.pitches[0] = dumb.pitch;
	ret = drm_mode_addfb2_ioctl(&helper->client, &cmd);
	if (ret)
		return ret;
	mutex_lock(&drm_modeset_lock);
	helper->fb = drm_framebuffer_lookup(helper->client.dev, cmd.fb_id);
	mutex_unlock(&drm_modeset_lock);
	if (!helper->fb)
		return -ENOENT;
	screen = vmap(helper->fb->pages, (unsigned int)(dumb.size / PAGE_SIZE_4KB), VM_MAP,
		      PAGE_KERNEL);
	if (!screen)
		return -ENOMEM;
	helper->info.screen_base = screen;
	helper->info.screen_size = dumb.size;
	return 0;
}

/* The fb_info of the buffer, as Linux drm_fb_helper_fill_info() describes it. */
static void drm_fbdev_fill_info(struct drm_fb_helper *helper)
{
	struct fb_info *info = &helper->info;
	const struct drm_framebuffer *fb = helper->fb;

	info->flags = FBINFO_VIRTFB;
	info->fbops = &drm_fbdev_ops;
	info->device = helper->client.dev->dev;
	info->par = helper;
	info->pages = fb->pages;
	helper->defio.delay = DRM_FBDEV_DELAY_MS;
	helper->defio.deferred_io = drm_fbdev_deferred_io;
	info->fbdefio = &helper->defio;
	memset(&info->var, 0, sizeof(info->var));
	info->var.xres = info->var.xres_virtual = fb->width;
	info->var.yres = info->var.yres_virtual = fb->height;
	info->var.bits_per_pixel = DRM_FBDEV_BPP;
	info->var.red.offset = 16;
	info->var.red.length = 8;
	info->var.green.offset = 8;
	info->var.green.length = 8;
	info->var.blue.length = 8;
	memset(&info->fix, 0, sizeof(info->fix));
	/* "<driver>drmfb", as Linux names it. */
	strncpy(info->fix.id, helper->client.dev->driver->name, sizeof(info->fix.id) - 6);
	memcpy(info->fix.id + strlen(info->fix.id), "drmfb", 6);
	info->fix.smem_len = (uint32_t)info->screen_size;
	info->fix.type = FB_TYPE_PACKED_PIXELS;
	info->fix.visual = FB_VISUAL_TRUECOLOR;
	info->fix.line_length = fb->pitch;
	info->fix.accel = FB_ACCEL_NONE;
}

/* Show the console's buffer (Linux drm_fb_helper_restore_fbdev_mode_unlocked()). */
static int drm_fbdev_modeset(struct drm_fb_helper *helper)
{
	int ret = drm_mode_set_config(helper->crtc, helper->fb, &helper->mode,
				      &helper->connector, 1);

	if (!ret)
		drm_fbdev_dirty(helper, 0, helper->fb->height);
	return ret;
}

void drm_client_restore(struct drm_device *dev)
{
	if (dev->fb_helper)
		(void)drm_fbdev_modeset(dev->fb_helper);
}

int drm_client_setup(struct drm_device *dev)
{
	struct drm_fb_helper *helper;
	int ret;

	if (!dev || !drm_core_check_feature(dev, DRIVER_MODESET) || dev->fb_helper)
		return -EINVAL;
	helper = kcalloc(1, sizeof(*helper));
	if (!helper)
		return -ENOMEM;
	helper->client.dev = dev;
	drm_file_events_init(&helper->client);
	ret = drm_fbdev_probe(helper);
	if (!ret)
		ret = drm_fbdev_create_fb(helper);
	if (!ret)
	{
		drm_fbdev_fill_info(helper);
		ret = drm_fbdev_modeset(helper);
	}
	if (!ret)
		ret = fb_deferred_io_init(&helper->info);
	if (ret)
	{
		/* The buffer stays with the client file, which is never closed. */
		klog_warn_fmt("DRM", "fbdev: no emulation on card%d (%d)", dev->index, ret);
		return ret;
	}
	dev->fb_helper = helper;
	remove_conflicting_framebuffers();
	ret = register_framebuffer(&helper->info);
	klog_info_fmt("DRM", "fbdev: fb%d is card%d %ux%u", helper->info.node, dev->index,
		  helper->fb->width, helper->fb->height);
	return ret;
}

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: ktm_video_mock.c
 * Description: KTM framebuffer driver mock — replaces the driver table
 * (drivers/video/fb_drivers.c) with one RAM screen; the fb class core runs
 * unchanged.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/errno.h>
#include <ir0/fb.h>
#include <ktm_mock_video.h>
#include <string.h>

#define KTM_VIDEO_MOCK_FB_SIZE 4096u

static uint8_t g_fb[KTM_VIDEO_MOCK_FB_SIZE];
static int g_probe_result;
static int g_probe_calls;
static int g_setcolreg_calls;
static uint32_t g_width;
static uint32_t g_height;
static uint32_t g_bpp;
static uint32_t g_pitch;
static uint64_t g_fb_size;
static uint32_t g_type;

static int mock_setcolreg(unsigned int regno, unsigned int red,
			  unsigned int green, unsigned int blue,
			  unsigned int transp, struct fb_info *info)
{
	(void)transp;
	if (regno >= 16)
		return -EINVAL;
	g_setcolreg_calls++;
	info->pseudo_palette[regno] = ((red >> 8) << 16) | ((green >> 8) << 8) |
				      (blue >> 8);
	return 0;
}

static const struct fb_ops mock_fb_ops = {
	.fb_setcolreg = mock_setcolreg,
};

static struct fb_info mock_fb = {
	.flags = FBINFO_VIRTFB,
	.fbops = &mock_fb_ops,
};

void ktm_video_mock_reset(void)
{
	unregister_framebuffer(&mock_fb);
	memset(g_fb, 0, sizeof(g_fb));
	g_probe_result = -ENODEV;
	g_probe_calls = 0;
	g_setcolreg_calls = 0;
	g_width = 640;
	g_height = 480;
	g_bpp = 32;
	g_pitch = 640u * 4u;
	g_fb_size = KTM_VIDEO_MOCK_FB_SIZE;
	g_type = FB_TYPE_PACKED_PIXELS;
}

void ktm_video_mock_set_probe_result(int result)
{
	g_probe_result = result;
}

void ktm_video_mock_set_info(uint32_t width, uint32_t height, uint32_t bpp)
{
	g_width = width;
	g_height = height;
	g_bpp = bpp;
}

void ktm_video_mock_set_pitch(uint32_t pitch)
{
	g_pitch = pitch;
}

void ktm_video_mock_set_fb_size(uint64_t size)
{
	g_fb_size = size > KTM_VIDEO_MOCK_FB_SIZE ? KTM_VIDEO_MOCK_FB_SIZE : size;
}

void ktm_video_mock_set_type(uint32_t type)
{
	g_type = type;
}

/* The driver table: one mock screen. */
int fb_probe_drivers(void)
{
	g_probe_calls++;
	if (g_probe_result != 0)
		return g_probe_result;
	memset(&mock_fb.var, 0, sizeof(mock_fb.var));
	mock_fb.var.xres = g_width;
	mock_fb.var.yres = g_height;
	mock_fb.var.xres_virtual = g_width;
	mock_fb.var.yres_virtual = g_height;
	mock_fb.var.bits_per_pixel = g_bpp;
	memset(&mock_fb.fix, 0, sizeof(mock_fb.fix));
	strncpy(mock_fb.fix.id, "KTM mock", sizeof(mock_fb.fix.id) - 1);
	mock_fb.fix.type = g_type;
	mock_fb.fix.line_length = g_pitch;
	mock_fb.fix.smem_len = (uint32_t)g_fb_size;
	mock_fb.screen_base = g_fb;
	mock_fb.screen_size = g_fb_size;
	return register_framebuffer(&mock_fb);
}

uint8_t *ktm_video_mock_framebuffer(void)
{
	return g_fb;
}

int ktm_video_mock_probe_calls(void)
{
	return g_probe_calls;
}

int ktm_video_mock_setcolreg_calls(void)
{
	return g_setcolreg_calls;
}

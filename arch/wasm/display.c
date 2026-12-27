/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: display.c
 * Description: A linear framebuffer in the module's memory, that the host
 *              shows. The generic VBE driver maps it from the boot snapshot,
 *              as it maps a firmware screen on a machine.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "wasm.h"

#include <ir0/boot_memory.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define WASM_FB_WIDTH 800U
#define WASM_FB_HEIGHT 600U
#define WASM_FB_BPP 32U
#define WASM_FB_PITCH (WASM_FB_WIDTH * (WASM_FB_BPP / 8U))
#define WASM_FB_BYTES (WASM_FB_PITCH * WASM_FB_HEIGHT)

/* Before the heap: snapshot_fill runs before the PMM, so the pixels cannot
 * come from it. Aligned for the PMM's exclusion of the scanout range. */
static uint8_t wasm_fb[WASM_FB_BYTES] __attribute__((aligned(4096)));

struct wasm_fb_info
{
	uint64_t base;
	uint32_t width;
	uint32_t height;
	uint32_t pitch;
	uint32_t bpp;
};

static struct wasm_fb_info wasm_fb_exported;

void wasm_fb_fill_snapshot(struct ir0_boot_framebuffer *fb)
{
	memset(fb, 0, sizeof(*fb));
	fb->base = (uint64_t)(uintptr_t)wasm_fb;
	fb->size = WASM_FB_BYTES;
	fb->width = WASM_FB_WIDTH;
	fb->height = WASM_FB_HEIGHT;
	fb->pitch = WASM_FB_PITCH;
	fb->bpp = WASM_FB_BPP;
	fb->type = IR0_BOOT_FB_TYPE_RGB;
	/* Little-endian XRGB: blue in the low byte, as the VBE driver draws. */
	fb->red_pos = 16;
	fb->red_size = 8;
	fb->green_pos = 8;
	fb->green_size = 8;
	fb->blue_pos = 0;
	fb->blue_size = 8;
}

HOST_EXPORT(wasm_fb_info) struct wasm_fb_info *wasm_fb_info(void)
{
	wasm_fb_exported.base = (uint64_t)(uintptr_t)wasm_fb;
	wasm_fb_exported.width = WASM_FB_WIDTH;
	wasm_fb_exported.height = WASM_FB_HEIGHT;
	wasm_fb_exported.pitch = WASM_FB_PITCH;
	wasm_fb_exported.bpp = WASM_FB_BPP;
	return &wasm_fb_exported;
}

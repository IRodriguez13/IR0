/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: textfb.c
 * Description: Text-mode screen as an fb class device (FB_TYPE_TEXT).
 *
 * Fallback when the firmware gave no framebuffer: the platform's text
 * screen (PC: VGA text, 80x25 cells at 0xB8000) registers as a CGA text
 * framebuffer. /dev/fb0 and fbcon refuse it (not packed pixels); textcon
 * draws it. A platform without a text screen has nothing to fall back to.
 */

#include <ir0/fb.h>
#include <ir0/errno.h>
#include <ir0/video_console.h>
#include <string.h>
#include "fb_drivers.h"

static struct fb_info textfb;

static int textfb_probe(void)
{
	const struct console_text_screen *text = console_text_screen();

	if (!text)
		return -ENODEV;

	memset(&textfb.var, 0, sizeof(textfb.var));
	textfb.var.xres = (uint32_t)text->cols;
	textfb.var.yres = (uint32_t)text->rows;
	textfb.var.xres_virtual = textfb.var.xres;
	textfb.var.yres_virtual = textfb.var.yres;
	textfb.var.bits_per_pixel = 16;
	memset(&textfb.fix, 0, sizeof(textfb.fix));
	strncpy(textfb.fix.id, "VGA text", sizeof(textfb.fix.id) - 1);
	textfb.fix.type = FB_TYPE_TEXT;
	textfb.fix.type_aux = FB_AUX_TEXT_CGA;
	textfb.fix.line_length = (uint32_t)text->cols * 2U;
	textfb.fix.smem_start = (unsigned long)(uintptr_t)text->cells;
	textfb.fix.smem_len = 4096;
	textfb.screen_base = (uint8_t *)(uintptr_t)text->cells;
	textfb.screen_phys = (uint64_t)(uintptr_t)text->cells;
	textfb.screen_size = 4096;
	/* The firmware's text mode: a GPU's screen replaces it. */
	textfb.flags = FBINFO_MISC_FIRMWARE;
	return register_framebuffer(&textfb);
}

const struct fb_driver textfb_driver = {
	.name = "textfb",
	.probe = textfb_probe,
};

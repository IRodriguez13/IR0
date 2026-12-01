/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: graphics_fb.c
 * Description: KTM scenario — linear framebuffer info (fbdev MVP).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ktm_internal.h>
#include <ir0/fb.h>
#include "scenarios.h"

static int scenario_graphics_fb_run(ktm_context_t *ctx)
{
	ktm_system_snapshot_t before;
	ktm_system_snapshot_t after;
	struct fb_info *info = fb_open(0);

	(void)ctx;
	KTM_REQUIRE(ktm_snapshot_take(&before) == 0);

	/*
	 * VGA-text fallback is not fbdev; skip asserts but keep scenario green
	 * so boot suite stays portable when Multiboot VBE is absent.
	 */
	if (!info)
	{
		KTM_REQUIRE(ktm_snapshot_take(&after) == 0);
		KTM_ASSERT_NO_PROCESS_LEAK(&before, &after);
		KTM_ASSERT_NO_FRAME_LEAK(&before, &after);
		return KTM_OK;
	}

	KTM_V1_ASSERT_TRUE(info->fix.type == FB_TYPE_PACKED_PIXELS);
	KTM_V1_ASSERT_TRUE(info->var.xres >= 320);
	KTM_V1_ASSERT_TRUE(info->var.yres >= 200);
	KTM_V1_ASSERT_TRUE(info->var.bits_per_pixel >= 8);
	KTM_V1_ASSERT_TRUE(info->fix.line_length > 0);
	KTM_V1_ASSERT_TRUE(info->screen_size > 0);

	KTM_REQUIRE(ktm_snapshot_take(&after) == 0);
	KTM_ASSERT_NO_PROCESS_LEAK(&before, &after);
	KTM_ASSERT_NO_FRAME_LEAK(&before, &after);
	return KTM_OK;
}

static const ktm_scenario_t scenario_graphics_fb = {
	.name = "graphics.fb",
	.flags = 0,
	.setup = NULL,
	.run = scenario_graphics_fb_run,
	.teardown = NULL,
};

void ktm_scenario_register_graphics_fb(void)
{
	(void)ktm_scenario_register(&scenario_graphics_fb);
}

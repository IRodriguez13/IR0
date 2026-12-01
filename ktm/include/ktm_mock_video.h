/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: ktm_mock_video.h
 * Description: Test-only framebuffer driver mock control surface.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

/* Unregister the mock screen and restore the default 640x480x32 mode. */
void ktm_video_mock_reset(void);

/* fb_probe_drivers() returns @result; 0 also registers the mock screen. */
void ktm_video_mock_set_probe_result(int result);
void ktm_video_mock_set_info(uint32_t width, uint32_t height, uint32_t bpp);
void ktm_video_mock_set_pitch(uint32_t pitch);
void ktm_video_mock_set_fb_size(uint64_t size);
/* FB_TYPE_PACKED_PIXELS (default) or FB_TYPE_TEXT. */
void ktm_video_mock_set_type(uint32_t type);

uint8_t *ktm_video_mock_framebuffer(void);
int ktm_video_mock_probe_calls(void);
int ktm_video_mock_setcolreg_calls(void);

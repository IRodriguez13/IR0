/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: test_backend_mock_contract.c
 * Description: Host contracts for the KTM backend mocks. Each mock is linked
 *              instead of the production backend and observed only through
 *              the public facade in includes/ir0/.
 */

#include "test_harness_ir0.h"
#include <ir0/audio.h>
#include <ir0/console_backend.h>
#include <ir0/mm_port.h>
#include <ir0/errno.h>
#include <ir0/fb.h>
#include <ktm_mock_audio.h>
#include <ktm_mock_console.h>
#include <ktm_mock_mm_port.h>
#include <ktm_mock_platform.h>
#include <ktm_mock_video.h>

void test_console_backend_mock_contract(void)
{
	TEST_BEGIN("console_backend_mock_contract");

	ktm_console_mock_reset();
	ASSERT_EQ(console_backend_printk_to_screen(), 1);
	ASSERT_EQ(console_backend_uses_framebuffer(), 0);
	ASSERT_EQ(console_backend_fb_scale(), 1);
	ASSERT_EQ(console_backend_cursor_x(), 0);

	console_backend_init();
	console_backend_typewriter_init();
	ASSERT_EQ(ktm_console_mock_init_calls(), 1);
	ASSERT_EQ(ktm_console_mock_typewriter_init_calls(), 1);

	console_backend_write("hello", 5, 0x0A);
	ASSERT_EQ((int)ktm_console_mock_write_bytes(), 5);
	ASSERT_STR_EQ(ktm_console_mock_text(), "hello");
	ASSERT_EQ((int)ktm_console_mock_last_color(), 0x0A);

	/* NULL is a no-op, matching the production facade. */
	console_backend_write(NULL, 4, 0x0C);
	ASSERT_EQ((int)ktm_console_mock_write_bytes(), 5);

	console_backend_write_serial("ser", 3);
	ASSERT_EQ((int)ktm_console_mock_serial_bytes(), 3);
	ASSERT_STR_EQ(ktm_console_mock_serial_text(), "ser");

	/* Disk mirroring off drops serial bytes but not screen bytes. */
	console_backend_set_tty_serial_mirror(0);
	console_backend_write_serial("drop", 4);
	ASSERT_EQ((int)ktm_console_mock_serial_bytes(), 3);
	ASSERT_STR_EQ(ktm_console_mock_serial_text(), "ser");
	console_backend_set_tty_serial_mirror(1);
	console_backend_write_serial("!", 1);
	ASSERT_STR_EQ(ktm_console_mock_serial_text(), "ser!");

	console_backend_clear(0x1F);
	ASSERT_EQ(ktm_console_mock_clear_calls(), 1);
	ASSERT_EQ((int)ktm_console_mock_last_color(), 0x1F);

	console_backend_scroll(3);
	console_backend_scroll(2);
	ASSERT_EQ(ktm_console_mock_scroll_lines(), 5);

	console_backend_show_cursor(0x0B);
	ASSERT_EQ(ktm_console_mock_cursor_shows(), 1);
	ASSERT_EQ((int)ktm_console_mock_last_color(), 0x0B);

	ktm_console_mock_set_framebuffer(1);
	ktm_console_mock_set_fb_scale(2);
	ktm_console_mock_set_cursor_x(42);
	ASSERT_EQ(console_backend_uses_framebuffer(), 1);
	ASSERT_EQ(console_backend_fb_scale(), 2);
	ASSERT_EQ(console_backend_cursor_x(), 42);

	/* Handoff disables printk-to-screen; the panic path re-enables it. */
	console_backend_userspace_handoff();
	ASSERT_EQ(ktm_console_mock_handoff_calls(), 1);
	ASSERT_EQ(console_backend_printk_to_screen(), 0);
	console_backend_panic_screen_on();
	ASSERT_EQ(ktm_console_mock_panic_screen_calls(), 1);
	ASSERT_EQ(console_backend_printk_to_screen(), 1);

	TEST_END();
}

/* The fb class core (drivers/video/fbmem.c) driven by the mock driver. */
void test_video_class_contract(void)
{
	static const uint8_t pal[16][3] = {{0x12, 0x34, 0x56}};
	static uint64_t root_storage[512];
	const uint8_t px[4] = {1, 2, 3, 4};
	struct fb_info *info;
	struct fb_info other = {0};
	struct fb_info third = {0};
	int i;

	TEST_BEGIN("video_class_contract");

	for (i = 0; i < FB_MAX; i++)
		unregister_framebuffer(registered_fb(i));
	ktm_video_mock_reset();
	ASSERT(registered_fb(0) == NULL);
	ASSERT(registered_fb(-1) == NULL);
	ASSERT(registered_fb(FB_MAX) == NULL);
	ASSERT(fb_open(0) == NULL);
	ASSERT_EQ(fb_write(NULL, px, sizeof(px), 0), -ENODEV);
	ASSERT_EQ(register_framebuffer(NULL), -EINVAL);

	/* A probe that finds nothing registers nothing. */
	ASSERT_EQ(fb_probe_drivers(), -ENODEV);
	ASSERT(registered_fb(0) == NULL);

	ktm_video_mock_set_probe_result(0);
	ktm_video_mock_set_info(800, 600, 32);
	ktm_video_mock_set_pitch(3200);
	ktm_video_mock_set_fb_size(4096);
	ASSERT_EQ(fb_probe_drivers(), 0);
	ASSERT_EQ(ktm_video_mock_probe_calls(), 2);
	info = registered_fb(0);
	ASSERT(info != NULL);
	ASSERT_EQ(info->node, 0);
	ASSERT(fb_open(0) == info);
	ASSERT_EQ(info->var.xres, 800u);
	ASSERT_EQ(info->var.yres, 600u);
	ASSERT_EQ(info->var.bits_per_pixel, 32u);
	ASSERT_EQ(info->fix.line_length, 3200u);
	ASSERT(info->screen_base == ktm_video_mock_framebuffer());

	/* Registering the same screen again keeps its node. */
	ASSERT_EQ(fb_probe_drivers(), 0);
	ASSERT(registered_fb(0) == info);
	ASSERT(registered_fb(1) == NULL);

	/* Writes copy, clip at the end of the screen and stop past it. */
	ASSERT_EQ(fb_write(info, NULL, 4, 0), -EFAULT);
	ASSERT_EQ(fb_write(info, px, sizeof(px), 8), 4);
	ASSERT_EQ(ktm_video_mock_framebuffer()[8], 1);
	ASSERT_EQ(ktm_video_mock_framebuffer()[11], 4);
	ASSERT_EQ(fb_write(info, px, sizeof(px), 4094), 2);
	ASSERT_EQ(fb_write(info, px, sizeof(px), 4096), 0);

	/* The console palette comes from the driver's fb_setcolreg. */
	ASSERT_EQ(fb_set_console_palette(info, pal), 0);
	ASSERT_EQ(ktm_video_mock_setcolreg_calls(), 16);
	ASSERT_EQ(info->pseudo_palette[0], 0x123456u);
	ASSERT_EQ(fb_set_console_palette(&other, pal), -EINVAL);

	/* System-RAM screens are never mapped into process roots. */
	ASSERT_EQ(fb_map_supervisor(root_storage), 0);

	/* The registry is bounded. */
	ASSERT_EQ(register_framebuffer(&other), 0);
	ASSERT_EQ(other.node, 1);
	ASSERT_EQ(register_framebuffer(&third), -ENXIO);
	unregister_framebuffer(&other);
	ASSERT(registered_fb(1) == NULL);

	/* /dev/fb0 refuses a text screen and a mode under 320x200. */
	ktm_video_mock_set_type(FB_TYPE_TEXT);
	ASSERT_EQ(fb_probe_drivers(), 0);
	ASSERT(registered_fb(0) != NULL);
	ASSERT(fb_open(0) == NULL);
	ktm_video_mock_set_type(FB_TYPE_PACKED_PIXELS);
	ktm_video_mock_set_info(300, 200, 32);
	ASSERT_EQ(fb_probe_drivers(), 0);
	ASSERT(fb_open(0) == NULL);
	ktm_video_mock_set_info(800, 600, 32);
	ktm_video_mock_set_pitch(0);
	ASSERT_EQ(fb_probe_drivers(), 0);
	ASSERT(fb_open(0) == NULL);

	ktm_video_mock_reset();
	ASSERT(registered_fb(0) == NULL);

	TEST_END();
}

void test_audio_backend_mock_contract(void)
{
	const uint8_t pcm[4] = {1, 2, 3, 4};

	TEST_BEGIN("audio_backend_mock_contract");

	ktm_audio_mock_reset();
	ASSERT(!audio_is_available());
	ASSERT_EQ(audio_play_pcm(NULL, 4, 48000, 2, 16), 0);
	ASSERT_EQ(audio_play_pcm(pcm, 0, 48000, 2, 16), 0);
	ASSERT_EQ(ktm_audio_mock_play_calls(), 0);

	/* Without a codec the write is accepted but not programmed. */
	ASSERT_EQ(audio_play_pcm(pcm, 4, 48000, 2, 16), 4);
	ASSERT_EQ(ktm_audio_mock_play_calls(), 1);
	ASSERT_EQ((int)ktm_audio_mock_last_count(), 4);
	ASSERT_EQ(ktm_audio_mock_last_sample_rate(), 48000u);
	ASSERT_EQ((int)ktm_audio_mock_last_channels(), 2);
	ASSERT_EQ((int)ktm_audio_mock_last_bits(), 16);

	ktm_audio_mock_set_available(1);
	ASSERT(audio_is_available());
	ASSERT_EQ(audio_play_pcm(pcm, 4, 44100, 1, 8), 4);
	ASSERT_EQ(ktm_audio_mock_play_calls(), 2);
	ASSERT_EQ(ktm_audio_mock_last_sample_rate(), 44100u);
	ASSERT_EQ((int)ktm_audio_mock_last_channels(), 1);
	ASSERT_EQ((int)ktm_audio_mock_last_bits(), 8);

	/* A codec failure is reported as -1, not as a short write. */
	ktm_audio_mock_set_play_result(-1);
	ASSERT_EQ(audio_play_pcm(pcm, 4, 44100, 1, 8), -1);
	ASSERT_EQ(ktm_audio_mock_play_calls(), 3);

	audio_set_master_volume(77);
	ASSERT_EQ((int)audio_get_master_volume(), 77);
	audio_set_speaker(true);
	ASSERT_EQ(ktm_audio_mock_speaker_on_calls(), 1);
	ASSERT_EQ(ktm_audio_mock_speaker_state(), 1);
	audio_set_speaker(false);
	ASSERT_EQ(ktm_audio_mock_speaker_off_calls(), 1);
	ASSERT_EQ(ktm_audio_mock_speaker_state(), 0);

	TEST_END();
}

void test_mm_port_mock_contract(void)
{
	size_t total = 0;
	size_t used = 0;
	size_t free_frames = 0;
	size_t allocs = 0;

	TEST_BEGIN("mm_port_mock_contract");

	ktm_mm_port_mock_reset();
	ir0_mm_pmm_stats(&total, &used, &free_frames);
	ASSERT_EQ((int)total, 1024);
	ASSERT_EQ((int)used, 256);
	ASSERT_EQ((int)free_frames, 768);
	ASSERT_EQ(ktm_mm_port_mock_pmm_stats_calls(), 1);

	ktm_mm_port_mock_set_pmm_stats(10, 3, 7);
	ir0_mm_pmm_stats(&total, &used, &free_frames);
	ASSERT_EQ((int)total, 10);
	ASSERT_EQ((int)used, 3);
	ASSERT_EQ((int)free_frames, 7);

	/* NULL outputs are legal, matching the production facade. */
	ir0_mm_pmm_stats(NULL, NULL, NULL);
	ASSERT_EQ(ktm_mm_port_mock_pmm_stats_calls(), 3);

	ir0_mm_alloc_stats(&total, &used, &allocs);
	ASSERT_EQ((int)total, 4096);
	ASSERT_EQ((int)used, 1024);
	ASSERT_EQ((int)allocs, 7);
	ASSERT_EQ(ktm_mm_port_mock_alloc_stats_calls(), 1);

	ktm_mm_port_mock_set_alloc_stats(20, 5, 2);
	ir0_mm_alloc_stats(&total, &used, &allocs);
	ASSERT_EQ((int)total, 20);
	ASSERT_EQ((int)used, 5);
	ASSERT_EQ((int)allocs, 2);

	ktm_mm_port_mock_set_range(0x200000u, 0x5000000u);
	ASSERT_EQ((uintptr_t)ir0_mm_pmm_start(), (uintptr_t)0x200000u);
	ASSERT_EQ((uintptr_t)ir0_mm_pmm_end(), (uintptr_t)0x5000000u);

	TEST_END();
}

void test_platform_mock_contract(void)
{
	TEST_BEGIN("platform_mock_contract");

	ktm_platform_mock_reset();
	ASSERT(ktm_platform_mock_ops.halt != NULL);
	ASSERT(ktm_platform_mock_ops.reboot != NULL);
	ASSERT(ktm_platform_mock_ops.poweroff != NULL);

	ktm_platform_mock_ops.halt();
	ktm_platform_mock_ops.halt();
	ktm_platform_mock_ops.reboot();
	ktm_platform_mock_ops.poweroff();
	ASSERT_EQ(ktm_platform_mock_halt_count(), 2u);
	ASSERT_EQ(ktm_platform_mock_reboot_count(), 1u);
	ASSERT_EQ(ktm_platform_mock_poweroff_count(), 1u);

	ktm_platform_mock_reset();
	ASSERT_EQ(ktm_platform_mock_halt_count(), 0u);
	ASSERT_EQ(ktm_platform_mock_reboot_count(), 0u);
	ASSERT_EQ(ktm_platform_mock_poweroff_count(), 0u);

	TEST_END();
}

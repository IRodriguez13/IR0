/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: audio_drivers.c
 * Description: The audio driver probe loop.
 *
 * Adding an audio device: implement struct audio_device_ops in
 * drivers/sound/<card>.c, export one const struct audio_driver from it (declared in
 * audio_drivers.h), and list it in the platform's table
 * (audio_drivers_<platform>.c). Nothing outside drivers/sound/ changes.
 */

#include "audio_drivers.h"

#include <ir0/audio.h>
#include <ir0/ktm/klog.h>
#include <stddef.h>

/*
 * Probe every configured driver. An absent card never stops boot: each
 * driver logs its own outcome.
 */
int audio_probe_drivers(void)
{
	const struct audio_driver *const *drv;

	for (drv = audio_drivers; *drv; drv++)
	{
		int rc = (*drv)->probe();

		klog_debug_fmt("SOUND", "probe %s: %d", (*drv)->name, rc);
	}
	return 0;
}

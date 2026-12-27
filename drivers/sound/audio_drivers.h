/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: audio_drivers.h
 * Description: Audio driver table entry, shared by the drivers and the
 * platform table. Private to drivers/sound/.
 */

#pragma once

/*
 * One per audio driver. probe() finds the hardware and registers it with
 * register_audio_device(); a driver without a PCM device (FM synthesis)
 * registers only with the driver registry.
 */
struct audio_driver
{
	const char *name;
	int (*probe)(void);
};

/* NULL-terminated, defined by the platform (audio_drivers_<platform>.c). */
extern const struct audio_driver *const audio_drivers[];

extern const struct audio_driver adlib_driver;
extern const struct audio_driver sb16_driver;

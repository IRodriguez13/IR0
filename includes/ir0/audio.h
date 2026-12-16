/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: audio.h
 * Description: Audio device class: one ops table plus feature flags.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Feature flags. The class core calls an operation only when the device
 * sets the flag that owns it.
 */
#define AUDIO_F_PCM      0x1u /* play_pcm: unsigned 8-bit mono PCM */
#define AUDIO_F_MIXER    0x2u /* set_volume/get_volume: master volume */
#define AUDIO_F_SPEAKER  0x4u /* speaker: output gate */
#define AUDIO_F_SELFTEST 0x8u /* selftest: DMA/IRQ path once IRQs run */

struct audio_device;

struct audio_device_ops
{
	/* True once the hardware answered its probe. */
	bool (*ready)(struct audio_device *dev);
	/* 0 on success. */
	int (*play_pcm)(struct audio_device *dev, const void *buf, uint32_t size,
			uint32_t sample_rate);
	void (*set_volume)(struct audio_device *dev, uint8_t volume);
	uint8_t (*get_volume)(struct audio_device *dev);
	void (*speaker)(struct audio_device *dev, bool on);
	void (*selftest)(struct audio_device *dev);
};

struct audio_device
{
	const char *name;
	unsigned int features;	/* AUDIO_F_* */
	const struct audio_device_ops *ops;
	struct audio_device *next;
};

/*
 * Registration (one path for every driver). The first registered device is
 * the one the class API drives. -EINVAL without a name or ops.
 */
int register_audio_device(struct audio_device *dev);

/* Run every configured audio driver's probe (platform driver table). */
int audio_probe_drivers(void);

/*
 * Class API. Every caller (devfs /dev/audio, boot) goes through these; no
 * device: not available, play returns -1, volume reads 0.
 */
bool audio_is_available(void);
int audio_play_pcm(const void *buf, size_t count, uint32_t sample_rate,
		   uint8_t channels, uint8_t bits_per_sample);
void audio_set_master_volume(uint8_t volume);
uint8_t audio_get_master_volume(void);
void audio_set_speaker(bool on);
void audio_post_irq_selftest(void);

/* /dev/audio. */
struct file_operations;
extern const struct file_operations audio_fops;

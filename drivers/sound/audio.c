/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: audio.c
 * Description: Audio class core: device list and the class API.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/audio.h>

#include <errno.h>

/* Registered devices, oldest first; the first one is driven. */
static struct audio_device *audio_devices;

int register_audio_device(struct audio_device *dev)
{
	struct audio_device **link;

	if (!dev || !dev->name || !dev->ops)
		return -EINVAL;
	dev->next = NULL;
	for (link = &audio_devices; *link; link = &(*link)->next)
		;
	*link = dev;
	return 0;
}

static struct audio_device *audio_dev(unsigned int feature)
{
	struct audio_device *dev = audio_devices;

	if (!dev || !(dev->features & feature))
		return NULL;
	return dev;
}

bool audio_is_available(void)
{
	struct audio_device *dev = audio_devices;

	return dev && dev->ops->ready(dev);
}

int audio_play_pcm(const void *buf, size_t count, uint32_t sample_rate,
		   uint8_t channels, uint8_t bits_per_sample)
{
	struct audio_device *dev = audio_dev(AUDIO_F_PCM);
	int ret;

	if (!dev)
		return -1;
	if (!buf || count == 0)
		return 0;
	if (!dev->ops->ready(dev))
		return (int)count;
	(void)channels;
	(void)bits_per_sample;
	ret = dev->ops->play_pcm(dev, buf, (uint32_t)count, sample_rate);
	return (ret == 0) ? (int)count : -1;
}

void audio_set_master_volume(uint8_t volume)
{
	struct audio_device *dev = audio_dev(AUDIO_F_MIXER);

	if (dev)
		dev->ops->set_volume(dev, volume);
}

uint8_t audio_get_master_volume(void)
{
	struct audio_device *dev = audio_dev(AUDIO_F_MIXER);

	return dev ? dev->ops->get_volume(dev) : 0;
}

void audio_set_speaker(bool on)
{
	struct audio_device *dev = audio_dev(AUDIO_F_SPEAKER);

	if (dev)
		dev->ops->speaker(dev, on);
}

void audio_post_irq_selftest(void)
{
	struct audio_device *dev = audio_dev(AUDIO_F_SELFTEST);

	if (dev && dev->ops->ready(dev))
		dev->ops->selftest(dev);
}

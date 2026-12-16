/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: audio_chrdev.c
 * Description: /dev/audio: PCM writes and the mixer of the sound class.
 */

#include <config.h>
#include <ir0/audio.h>
#include <ir0/copy_user.h>
#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/mutex.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/signals.h>

/* The Sound Blaster rates of 8-bit mono, the one format it plays. */
#define AUDIO_RATE_MIN 4000
#define AUDIO_RATE_MAX 45454

/* The device and its format: one request at a time. */
static DEFINE_MUTEX(audio_lock);
static struct audio_format audio_pcm_format = {
	.sample_rate = 11025,
	.channels = 1,
	.bits_per_sample = 8,
};

static int audio_chr_open(struct file *f)
{
	(void)f;
	return CONFIG_ENABLE_SOUND ? 0 : -ENODEV;
}

static int64_t audio_chr_write(struct file *f, const void *buf, size_t count)
{
	uint8_t pcm[PAGE_SIZE_4KB];
	size_t done = 0;

	(void)f;
	while (done < count)
	{
		size_t n = count - done;
		int played;

		if (n > sizeof(pcm))
			n = sizeof(pcm);
		if (copy_from_user(pcm, (const uint8_t *)buf + done, n) != 0)
			return done ? (int64_t)done : -EFAULT;
		mutex_lock(&audio_lock);
		/* Without hardware the samples go nowhere, as on a null sink. */
		played = !audio_is_available() ? (int)n :
			 audio_play_pcm(pcm, n, audio_pcm_format.sample_rate,
					audio_pcm_format.channels,
					audio_pcm_format.bits_per_sample);
		mutex_unlock(&audio_lock);
		if (played < 0)
			return done ? (int64_t)done : -EIO;
		done += n;
		if (done < count && signal_pending(process_get_current()))
			break;
	}
	return (int64_t)done;
}

static int audio_set_format(const struct audio_format *fmt)
{
	if (fmt->sample_rate < AUDIO_RATE_MIN ||
	    fmt->sample_rate > AUDIO_RATE_MAX ||
	    fmt->channels != 1 || fmt->bits_per_sample != 8)
		return -EINVAL;
	mutex_lock(&audio_lock);
	audio_pcm_format = *fmt;
	mutex_unlock(&audio_lock);
	return 0;
}

static int64_t audio_chr_ioctl(struct file *f, uint32_t request, void *arg)
{
	struct audio_format fmt;
	uint8_t volume;

	(void)f;
	if (!audio_is_available())
		return -ENODEV;
	switch (request)
	{
	case AUDIO_SET_VOLUME:
		if (copy_from_user(&volume, arg, sizeof(volume)) != 0)
			return -EFAULT;
		if (volume > 100)
			volume = 100;
		mutex_lock(&audio_lock);
		audio_set_master_volume((uint8_t)(volume * 255 / 100));
		mutex_unlock(&audio_lock);
		return 0;
	case AUDIO_GET_VOLUME:
		mutex_lock(&audio_lock);
		volume = audio_get_master_volume();
		mutex_unlock(&audio_lock);
		/* Four bits a side: their mean, in percent. */
		volume = (uint8_t)(((volume >> 4) + (volume & 15)) / 2 * 100 / 15);
		return copy_to_user(arg, &volume, sizeof(volume)) ? -EFAULT : 0;
	case AUDIO_PLAY:
	case AUDIO_STOP:
		mutex_lock(&audio_lock);
		audio_set_speaker(request == AUDIO_PLAY);
		mutex_unlock(&audio_lock);
		return 0;
	case AUDIO_SET_FORMAT:
		if (copy_from_user(&fmt, arg, sizeof(fmt)) != 0)
			return -EFAULT;
		return audio_set_format(&fmt);
	case AUDIO_GET_FORMAT:
		mutex_lock(&audio_lock);
		fmt = audio_pcm_format;
		mutex_unlock(&audio_lock);
		return copy_to_user(arg, &fmt, sizeof(fmt)) ? -EFAULT : 0;
	default:
		return -ENOTTY;
	}
}

/* Playback only: without read(), read(2) is EINVAL. */
const struct file_operations audio_fops = {
	.type = FILE_DEVFS,
	.unlocked = true,
	.name = "audio",
	.open = audio_chr_open,
	.write = audio_chr_write,
	.ioctl = audio_chr_ioctl,
	.llseek = noop_llseek,
};

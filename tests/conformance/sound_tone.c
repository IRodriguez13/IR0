/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: sound_tone.c
 * Description: PID 1 that plays one second on the first card, 1000 Hz on
 *              the left and 2000 Hz on the right, and powers off.
 *              tests/smoke/smoke_sound.py records it and looks for both.
 */

#include "rt.h"

#include <sound/asound.h>
#include <sys/ioctl.h>

#define RATE 48000
/*
 * Silence after the tone: the card is stopped when the ring is empty, and
 * what QEMU's codec still holds then, 2048 frames, is not heard.
 */
#define TAIL 4800
#define FRAMES (RATE + TAIL)
#define PERIOD 1024
#define BUFFER 4096
#define REBOOT_MAGIC1 0xfee1deadL
#define REBOOT_MAGIC2 672274793L
#define REBOOT_POWER_OFF 0x4321fedcL
/* The cosine of a step, 2 pi / 48, and its sine, over 2^30. */
#define COS_STEP 1064555814LL
#define SIN_STEP 140151432LL

static short frames[FRAMES][2];
static short wave[48];

static void say(const char *what)
{
	(void)S3(SYS_write, 1, what, rt_strlen(what));
}

static void check(const char *what, long got)
{
	if (got >= 0)
		return;
	say("SOUND ");
	say(what);
	say(" failed\n");
	rt_diag("errno", -got);
}

static void set(struct snd_pcm_hw_params *p, int n, unsigned int value)
{
	struct snd_interval *i = &p->intervals[n - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

	i->min = value;
	i->max = value;
	i->integer = 1;
}

static void only(struct snd_pcm_hw_params *p, int n, unsigned int value)
{
	rt_fill(&p->masks[n], 0, sizeof(p->masks[n]));
	p->masks[n].bits[0] = 1u << value;
}

static void configure(struct snd_pcm_hw_params *p)
{
	int n;

	rt_fill(p, 0, sizeof(*p));
	rt_fill(p->masks, 0xff, sizeof(p->masks));
	for (n = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL;
	     n <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; n++)
		p->intervals[n - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].max = ~0u;
	p->rmask = ~0u;
	only(p, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
	only(p, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
	set(p, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	set(p, SNDRV_PCM_HW_PARAM_RATE, RATE);
	set(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, PERIOD);
	set(p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, BUFFER);
}

/* A point that turns by one step each time: its height is the wave. */
static void make_wave(void)
{
	long long x = 16000LL << 16;
	long long y = 0;
	long long turned;
	int i;

	for (i = 0; i < 48; i++)
	{
		wave[i] = (short)(y >> 16);
		turned = (x * COS_STEP - y * SIN_STEP) >> 30;
		y = (x * SIN_STEP + y * COS_STEP) >> 30;
		x = turned;
	}
	for (i = 0; i < RATE; i++)
	{
		frames[i][0] = wave[i % 48];
		frames[i][1] = wave[i * 2 % 48];
	}
}

int rt_main(int argc, char **argv)
{
	struct snd_pcm_hw_params hw;
	struct snd_xferi x = { .buf = frames, .frames = FRAMES };
	long start;
	long fd;

	(void)argc;
	(void)argv;
	/* The kernel mounts /dev; when it did, this is EBUSY. */
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	make_wave();
	fd = S4(SYS_openat, AT_FDCWD, "/dev/snd/pcmC0D0p", O_RDWR, 0);
	check("open", fd);
	configure(&hw);
	check("hw_params", S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw));
	check("prepare", S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_PREPARE, 0));
	start = rt_now_ms();
	check("write", S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x));
	if (x.result != FRAMES)
		say("SOUND a short write\n");
	check("drain", S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_DRAIN, 0));
	rt_diag("ms_played", rt_now_ms() - start);
	check("close", S1(SYS_close, fd));
	say("SOUND_DONE\n");
	(void)S4(SYS_reboot, REBOOT_MAGIC1, REBOOT_MAGIC2, REBOOT_POWER_OFF, 0);
	for (;;)
		(void)S5(SYS_ppoll, 0, 0, 0, 0, 0);
}

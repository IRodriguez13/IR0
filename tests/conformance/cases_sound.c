/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_sound.c
 * Description: ALSA: the control, PCM and timer devices of /dev/snd as
 *              alsa-lib uses them, on the card without hardware that the
 *              runner asks for (snd_dummy.enable=1).
 */

#include "conf.h"

#include <fcntl.h>
#include <poll.h>
#include <sound/asound.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>

#define SND_MAJOR 116
#define CTL "/dev/snd/controlC0"
#define PLAY "/dev/snd/pcmC0D0p"
#define CAPTURE "/dev/snd/pcmC0D0c"
#define TIMER "/dev/snd/timer"

#define RATE 48000
#define PERIOD 1024
#define BUFFER 4096
#define FRAME 4

/* The layout is ABI: what programs built elsewhere have. */
_Static_assert(sizeof(struct snd_pcm_hw_params) == 608, "hw_params");
_Static_assert(sizeof(struct snd_pcm_sync_ptr) == 136, "sync_ptr");
_Static_assert(sizeof(struct snd_pcm_status) == 152, "status");
_Static_assert(sizeof(struct snd_ctl_elem_value) == 1224, "elem_value");
_Static_assert(sizeof(struct snd_ctl_elem_info) == 272, "elem_info");
_Static_assert(sizeof(struct snd_ctl_event) == 72, "event");

static char ring[BUFFER * FRAME * 4];

static long snd_open(const char *path, int flags)
{
	return S4(SYS_openat, AT_FDCWD, path, flags | O_CLOEXEC, 0);
}

static struct snd_interval *interval(struct snd_pcm_hw_params *p, int n)
{
	return &p->intervals[n - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

/* Every configuration (alsa-lib _snd_pcm_hw_params_any()). */
static void hw_any(struct snd_pcm_hw_params *p)
{
	int n;

	rt_fill(p, 0, sizeof(*p));
	for (n = 0; n <= SNDRV_PCM_HW_PARAM_LAST_MASK; n++)
		rt_fill(&p->masks[n], 0xff, sizeof(p->masks[n]));
	for (n = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL;
	     n <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; n++)
		interval(p, n)->max = ~0u;
	p->rmask = ~0u;
	p->info = ~0u;
}

static void hw_mask(struct snd_pcm_hw_params *p, int n, unsigned int value)
{
	rt_fill(&p->masks[n], 0, sizeof(p->masks[n]));
	p->masks[n].bits[value / 32] = 1u << (value % 32);
}

static void hw_set(struct snd_pcm_hw_params *p, int n, unsigned int value)
{
	interval(p, n)->min = value;
	interval(p, n)->max = value;
	interval(p, n)->integer = 1;
}

static void hw_s16(struct snd_pcm_hw_params *p, unsigned int access)
{
	hw_any(p);
	hw_mask(p, SNDRV_PCM_HW_PARAM_ACCESS, access);
	hw_mask(p, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
	hw_set(p, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	hw_set(p, SNDRV_PCM_HW_PARAM_RATE, RATE);
	hw_set(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, PERIOD);
	hw_set(p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, BUFFER);
}

/* Open @path ready to run: 48 kHz, S16, stereo, 4 periods of 1024. */
static long pcm_prepared(const char *path, int flags, unsigned int access)
{
	struct snd_pcm_hw_params hw;
	long fd = snd_open(path, flags);
	long r;

	if (fd < 0)
		return fd;
	hw_s16(&hw, access);
	r = S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw);
	if (r == 0)
		r = S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_PREPARE, 0);
	if (r == 0)
		return fd;
	S1(SYS_close, fd);
	return r;
}

/* Frames that WRITEI or READI moved, or -errno. */
static long pcm_xfer(long fd, unsigned long cmd, long frames)
{
	struct snd_xferi x = { .buf = ring, .frames = frames };
	long r = S3(SYS_ioctl, fd, cmd, &x);

	return r < 0 ? r : x.result;
}

static int pcm_state(long fd)
{
	struct snd_pcm_status status;

	rt_fill(&status, 0, sizeof(status));
	if (S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_STATUS, &status) != 0)
		return -1;
	return status.state;
}

static long file_text(const char *path, char *buf, long size)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	long n;

	if (fd < 0)
		return fd;
	n = S3(SYS_read, fd, buf, size - 1);
	S1(SYS_close, fd);
	buf[n > 0 ? n : 0] = 0;
	return n;
}

static int has(const char *text, const char *part)
{
	size_t n = rt_strlen(part);

	for (; *text; text++)
		if (rt_memeq(text, part, n))
			return 1;
	return 0;
}

/* The devices, their numbers, and what the card says it is. */
int snd_ctl_card(void)
{
	static const struct
	{
		const char *path;
		unsigned int minor;
	} nodes[] = { { CTL, 0 }, { PLAY, 16 }, { CAPTURE, 24 }, { TIMER, 33 } };
	struct snd_ctl_card_info card;
	struct snd_pcm_info pcm;
	struct stat st;
	unsigned int i;
	int n;
	long fd;

	for (i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++)
	{
		EXPECT(S4(SYS_newfstatat, AT_FDCWD, nodes[i].path, &st, 0), 0);
		CHECK(S_ISCHR(st.st_mode));
		CHECK(st.st_rdev == makedev(SND_MAJOR, nodes[i].minor));
	}
	OK(fd, snd_open(CTL, O_RDWR));
	EXPECT(S3(SYS_ioctl, fd, SNDRV_CTL_IOCTL_PVERSION, &n), 0);
	CHECK(SNDRV_PROTOCOL_MAJOR(n) == 2);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_CTL_IOCTL_CARD_INFO, &card), 0);
	CHECK(card.card == 0);
	CHECK(rt_streq((char *)card.id, "Dummy"));
	CHECK(rt_streq((char *)card.driver, "Dummy"));
	n = -1;
	EXPECT(S3(SYS_ioctl, fd, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &n), 0);
	CHECK(n == 0);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &n), 0);
	CHECK(n == -1);
	rt_fill(&pcm, 0, sizeof(pcm));
	pcm.stream = SNDRV_PCM_STREAM_CAPTURE;
	EXPECT(S3(SYS_ioctl, fd, SNDRV_CTL_IOCTL_PCM_INFO, &pcm), 0);
	CHECK(pcm.subdevices_count == 1 && pcm.stream == SNDRV_PCM_STREAM_CAPTURE);
	pcm.device = 5;
	EXPECT_ERR(S3(SYS_ioctl, fd, SNDRV_CTL_IOCTL_PCM_INFO, &pcm), ENXIO);
	EXPECT_ERR(S3(SYS_ioctl, fd, _IO('U', 0xee), 0), ENOTTY);
	EXPECT_ERR(S3(SYS_ioctl, fd, SNDRV_CTL_IOCTL_CARD_INFO, 8), EFAULT);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* A volume is listed, read, written, locked, and tells who listens. */
int snd_ctl_elems(void)
{
	struct snd_ctl_elem_id ids[8];
	struct snd_ctl_elem_list list = { .space = 8, .pids = ids };
	struct snd_ctl_elem_info info;
	struct snd_ctl_elem_value value;
	struct snd_ctl_event event;
	unsigned int tlv[8] = { 1, sizeof(unsigned int) * 6 };
	struct pollfd p = { .events = POLLIN };
	long a;
	long b;
	long old;
	int on = 1;

	OK(a, snd_open(CTL, O_RDWR));
	OK(b, snd_open(CTL, O_RDWR | O_NONBLOCK));
	EXPECT_ERR(S3(SYS_read, b, &event, sizeof(event)), EBADFD);
	EXPECT(S3(SYS_ioctl, b, SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &on), 0);
	EXPECT_ERR(S3(SYS_read, b, &event, sizeof(event)), EAGAIN);

	EXPECT(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_LIST, &list), 0);
	CHECK(list.count == 2 && list.used == 2);
	CHECK(ids[0].numid == 1 && rt_streq((char *)ids[0].name, "Master Volume"));

	/* By name, as a mixer finds it. */
	rt_fill(&info, 0, sizeof(info));
	info.id = ids[0];
	info.id.numid = 0;
	EXPECT(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_INFO, &info), 0);
	CHECK(info.id.numid == 1);
	CHECK(info.type == SNDRV_CTL_ELEM_TYPE_INTEGER && info.count == 2);
	CHECK(info.value.integer.min == -50 && info.value.integer.max == 100);
	info.id.numid = 77;
	EXPECT_ERR(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_INFO, &info), ENOENT);

	rt_fill(&value, 0, sizeof(value));
	value.id.numid = 1;
	EXPECT(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_READ, &value), 0);
	old = value.value.integer.value[0];
	value.value.integer.value[0] = old == 40 ? 41 : 40;
	EXPECT(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_WRITE, &value), 0);
	p.fd = b;
	EXPECT(S5(SYS_ppoll, &p, 1, 0, 0, 8), 1);
	EXPECT(S3(SYS_read, b, &event, sizeof(event)), sizeof(event));
	CHECK(event.type == SNDRV_CTL_EVENT_ELEM && event.data.elem.id.numid == 1);
	CHECK(event.data.elem.mask == SNDRV_CTL_EVENT_MASK_VALUE);
	/* The same value again changes nothing: no event. */
	EXPECT(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_WRITE, &value), 0);
	EXPECT_ERR(S3(SYS_read, b, &event, sizeof(event)), EAGAIN);
	value.value.integer.value[0] = 101;
	EXPECT_ERR(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_WRITE, &value), EINVAL);

	EXPECT(S3(SYS_ioctl, b, SNDRV_CTL_IOCTL_ELEM_LOCK, &ids[0]), 0);
	EXPECT_ERR(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_LOCK, &ids[0]), EBUSY);
	value.value.integer.value[0] = old;
	EXPECT_ERR(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_WRITE, &value), EPERM);
	/* The lock goes with the file. */
	EXPECT(S1(SYS_close, b), 0);
	EXPECT(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_WRITE, &value), 0);

	EXPECT(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_TLV_READ, tlv), 0);
	CHECK(tlv[2] == 1 && tlv[3] == 8);
	tlv[0] = 1;
	tlv[1] = 8;
	EXPECT_ERR(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_TLV_READ, tlv), ENOMEM);
	EXPECT(S1(SYS_close, a), 0);
	return CONF_PASS;
}

/* A program adds a volume to the card, as alsa-lib does for one it scales. */
int snd_ctl_elem_add(void)
{
	static const char names[] = "Off\0On\0Automatic";
	struct snd_ctl_elem_info info;
	struct snd_ctl_elem_info mode;
	struct snd_ctl_elem_list list = { 0 };
	struct snd_ctl_elem_value value;
	struct snd_ctl_event event;
	unsigned int tlv[6] = { 0, 16, 1, 8, 1234, 50 };
	int on = 1;
	long a;
	long b;

	OK(a, snd_open(CTL, O_RDWR));
	OK(b, snd_open(CTL, O_RDWR | O_NONBLOCK));
	EXPECT(S3(SYS_ioctl, b, SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &on), 0);
	rt_fill(&info, 0, sizeof(info));
	info.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	info.type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	info.access = SNDRV_CTL_ELEM_ACCESS_READWRITE | SNDRV_CTL_ELEM_ACCESS_TLV_READWRITE;
	info.count = 2;
	info.value.integer.max = 255;
	/* It needs a name, and one that the card does not have. */
	EXPECT_ERR(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_ADD, &info), EINVAL);
	rt_copy(info.id.name, "Master Volume", 14);
	EXPECT_ERR(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_ADD, &info), EBUSY);
	EXPECT_ERR(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_REMOVE, &info.id), EINVAL);
	rt_copy(info.id.name, "Conf Volume", 12);
	EXPECT_ERR(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_REMOVE, &info.id), ENOENT);
	EXPECT(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_ADD, &info), 0);
	CHECK(info.id.numid > 2);
	EXPECT(S3(SYS_read, b, &event, sizeof(event)), sizeof(event));
	CHECK(event.data.elem.mask == SNDRV_CTL_EVENT_MASK_ADD);
	CHECK(rt_streq((char *)event.data.elem.id.name, "Conf Volume"));
	EXPECT(S3(SYS_ioctl, b, SNDRV_CTL_IOCTL_ELEM_LIST, &list), 0);
	CHECK(list.count == 3);

	/* Locked by who made it, until it unlocks it. */
	rt_fill(&value, 0, sizeof(value));
	value.id = info.id;
	value.value.integer.value[1] = 200;
	EXPECT_ERR(S3(SYS_ioctl, b, SNDRV_CTL_IOCTL_ELEM_WRITE, &value), EPERM);
	EXPECT(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_UNLOCK, &info.id), 0);
	EXPECT(S3(SYS_ioctl, b, SNDRV_CTL_IOCTL_ELEM_WRITE, &value), 0);
	value.value.integer.value[1] = 256;
	EXPECT_ERR(S3(SYS_ioctl, b, SNDRV_CTL_IOCTL_ELEM_WRITE, &value), EINVAL);
	EXPECT(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_READ, &value), 0);
	CHECK(value.value.integer.value[0] == 0 && value.value.integer.value[1] == 200);

	tlv[0] = info.id.numid;
	EXPECT_ERR(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_TLV_READ, tlv), ENXIO);
	EXPECT(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_TLV_WRITE, tlv), 0);
	tlv[4] = 0;
	EXPECT(S3(SYS_ioctl, b, SNDRV_CTL_IOCTL_TLV_READ, tlv), 0);
	CHECK(tlv[4] == 1234);
	info.access = 0;
	EXPECT(S3(SYS_ioctl, b, SNDRV_CTL_IOCTL_ELEM_INFO, &info), 0);
	CHECK(info.access & SNDRV_CTL_ELEM_ACCESS_USER);
	CHECK(info.access & SNDRV_CTL_ELEM_ACCESS_TLV_READ);

	/* An enumeration brings its names. */
	rt_fill(&mode, 0, sizeof(mode));
	mode.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	rt_copy(mode.id.name, "Conf Mode", 10);
	mode.type = SNDRV_CTL_ELEM_TYPE_ENUMERATED;
	mode.count = 1;
	mode.value.enumerated.items = 4;
	mode.value.enumerated.names_ptr = (unsigned long)names;
	mode.value.enumerated.names_length = sizeof(names);
	EXPECT_ERR(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_ADD, &mode), EINVAL);
	mode.value.enumerated.items = 3;
	EXPECT(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_ADD, &mode), 0);
	mode.value.enumerated.item = 2;
	EXPECT(S3(SYS_ioctl, a, SNDRV_CTL_IOCTL_ELEM_INFO, &mode), 0);
	CHECK(rt_streq(mode.value.enumerated.name, "Automatic"));

	/* Of the program that has it locked, no other removes it. */
	EXPECT_ERR(S3(SYS_ioctl, b, SNDRV_CTL_IOCTL_ELEM_REMOVE, &mode.id), EBUSY);
	EXPECT(S1(SYS_close, a), 0);
	EXPECT(S3(SYS_ioctl, b, SNDRV_CTL_IOCTL_ELEM_REMOVE, &mode.id), 0);
	EXPECT(S3(SYS_ioctl, b, SNDRV_CTL_IOCTL_ELEM_REMOVE, &info.id), 0);
	EXPECT_ERR(S3(SYS_ioctl, b, SNDRV_CTL_IOCTL_ELEM_READ, &value), ENOENT);
	EXPECT(S1(SYS_close, b), 0);
	return CONF_PASS;
}

/* The configuration space narrows as Linux narrows it. */
int snd_pcm_hw_params(void)
{
	struct snd_pcm_hw_params hw;
	struct snd_pcm_sw_params sw = { .avail_min = 1 };
	long fd;

	OK(fd, snd_open(PLAY, O_RDWR));
	/* Nothing works before a configuration. */
	EXPECT_ERR(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_PREPARE, 0), EBADFD);
	EXPECT_ERR(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_START, 0), EBADFD);
	EXPECT_ERR(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw), EBADFD);
	EXPECT_ERR(pcm_xfer(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, 16), EBADFD);

	hw_any(&hw);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_HW_REFINE, &hw), 0);
	CHECK(hw.masks[SNDRV_PCM_HW_PARAM_FORMAT].bits[0] ==
	      (1u << SNDRV_PCM_FORMAT_U8 | 1u << SNDRV_PCM_FORMAT_S16_LE));
	CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_RATE)->min == 5500);
	CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_RATE)->max == 48000);
	CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_CHANNELS)->max == 2);
	/* From the rest: 1 or 2 channels of 8 or 16 bits. */
	CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_FRAME_BITS)->min == 8);
	CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_FRAME_BITS)->max == 32);
	CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_BUFFER_SIZE)->max == 65536);
	CHECK((hw.info & SNDRV_PCM_INFO_MMAP) && (hw.info & SNDRV_PCM_INFO_PAUSE));

	/* 16 bits, 2 channels: 4 bytes a frame, 16384 frames at most. */
	hw_mask(&hw, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
	hw_set(&hw, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	hw.rmask = 1u << SNDRV_PCM_HW_PARAM_FORMAT | 1u << SNDRV_PCM_HW_PARAM_CHANNELS;
	hw.cmask = 0;
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_HW_REFINE, &hw), 0);
	CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_FRAME_BITS)->min == 32);
	CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_BUFFER_SIZE)->max == 16384);
	CHECK(hw.cmask & 1u << SNDRV_PCM_HW_PARAM_BUFFER_SIZE);
	CHECK(hw.msbits == 16);

	/* What the card cannot do. */
	hw_any(&hw);
	hw_mask(&hw, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S32_LE);
	EXPECT_ERR(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_HW_REFINE, &hw), EINVAL);
	hw_any(&hw);
	hw_set(&hw, SNDRV_PCM_HW_PARAM_RATE, 96000);
	EXPECT_ERR(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw), EINVAL);

	hw_s16(&hw, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw), 0);
	CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_PERIODS)->min == BUFFER / PERIOD);
	CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_PERIOD_BYTES)->max == PERIOD * FRAME);
	/* 1024 / 48000 s is between two microseconds. */
	CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_PERIOD_TIME)->min == 21333);
	CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_PERIOD_TIME)->max == 21334);
	CHECK(interval(&hw, SNDRV_PCM_HW_PARAM_PERIOD_TIME)->openmin);
	CHECK(hw.rate_num == RATE && hw.rate_den == 1);
	EXPECT(pcm_state(fd), SNDRV_PCM_STATE_SETUP);

	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw), 0);
	CHECK(sw.boundary >= BUFFER && sw.boundary % BUFFER == 0);
	sw.avail_min = 0;
	EXPECT_ERR(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw), EINVAL);

	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_HW_FREE, 0), 0);
	EXPECT_ERR(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_PREPARE, 0), EBADFD);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* Playing takes the time that the frames last, and drain waits for it. */
int snd_pcm_write(void)
{
	const long frames = 3 * BUFFER;
	const long ms = frames * 1000 / RATE;
	struct snd_pcm_status status;
	long start;
	long took;
	long fd;

	OK(fd, pcm_prepared(PLAY, O_RDWR, SNDRV_PCM_ACCESS_RW_INTERLEAVED));
	EXPECT(pcm_state(fd), SNDRV_PCM_STATE_PREPARED);
	/* Nothing to play. */
	EXPECT_ERR(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_START, 0), EPIPE);
	start = rt_now_ms();
	EXPECT(pcm_xfer(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, frames), frames);
	took = rt_now_ms() - start;
	/* All but what the ring holds was played. */
	CHECK(took >= (frames - BUFFER) * 1000 / RATE - 25);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_STATUS, &status), 0);
	CHECK(status.state == SNDRV_PCM_STATE_RUNNING);
	CHECK(status.appl_ptr == (unsigned long)frames);
	CHECK(status.hw_ptr <= status.appl_ptr);
	CHECK(status.avail + status.delay == BUFFER);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_DRAIN, 0), 0);
	took = rt_now_ms() - start;
	rt_diag("ms_drain", took);
	CHECK(took >= ms - 5 && took < ms + 2000);
	EXPECT(pcm_state(fd), SNDRV_PCM_STATE_SETUP);
	EXPECT_ERR(pcm_xfer(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, 16), EBADFD);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_PREPARE, 0), 0);
	EXPECT_ERR(pcm_xfer(fd, SNDRV_PCM_IOCTL_READI_FRAMES, 16), EINVAL);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* A program that is late finds an underrun, and goes on after PREPARE. */
int snd_pcm_xrun(void)
{
	struct pollfd p = { .events = POLLOUT };
	struct timespec wait = { 2, 0 };
	long delay;
	long fd;
	long n;

	OK(fd, pcm_prepared(PLAY, O_RDWR | O_NONBLOCK, SNDRV_PCM_ACCESS_RW_INTERLEAVED));
	EXPECT(pcm_xfer(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, 2 * BUFFER), BUFFER);
	/* Full, but for the frames that were played since. */
	n = pcm_xfer(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, BUFFER);
	CHECK(n == -EAGAIN || (n > 0 && n < BUFFER));
	p.fd = fd;
	EXPECT(S5(SYS_ppoll, &p, 1, &wait, 0, 8), 1);
	CHECK(p.revents == POLLOUT);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_DELAY, &delay), 0);
	CHECK(delay > 0 && delay <= BUFFER - PERIOD);

	/* Paused, it stays where it is. */
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_PAUSE, 1), 0);
	EXPECT(pcm_state(fd), SNDRV_PCM_STATE_PAUSED);
	rt_sleep_ms(150);
	EXPECT(pcm_state(fd), SNDRV_PCM_STATE_PAUSED);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_PAUSE, 0), 0);
	EXPECT_ERR(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_PAUSE, 0), EBADFD);
	EXPECT(pcm_state(fd), SNDRV_PCM_STATE_RUNNING);

	rt_sleep_ms(200);
	EXPECT(pcm_state(fd), SNDRV_PCM_STATE_XRUN);
	EXPECT_ERR(pcm_xfer(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, 16), EPIPE);
	EXPECT_ERR(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_HWSYNC, 0), EPIPE);
	EXPECT(S5(SYS_ppoll, &p, 1, &wait, 0, 8), 1);
	CHECK(p.revents & POLLERR);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_PREPARE, 0), 0);
	EXPECT(pcm_xfer(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, PERIOD), PERIOD);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_DROP, 0), 0);
	EXPECT(pcm_state(fd), SNDRV_PCM_STATE_SETUP);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* The ring and the positions, mapped: a program plays without a write. */
int snd_pcm_mmap(void)
{
	volatile struct snd_pcm_mmap_status *status;
	volatile struct snd_pcm_mmap_control *control;
	struct snd_pcm_sync_ptr sync;
	unsigned long hw;
	char *data;
	long end;
	long fd;
	long r;

	OK(fd, snd_open(PLAY, O_RDWR));
	/* No ring yet. */
	EXPECT_ERR(S6(SYS_mmap, 0, RT_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0), EBADFD);
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, pcm_prepared(PLAY, O_RDWR, SNDRV_PCM_ACCESS_MMAP_INTERLEAVED));
	r = S6(SYS_mmap, 0, BUFFER * FRAME, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(r > 0);
	data = (char *)r;
	EXPECT_ERR(S6(SYS_mmap, 0, BUFFER * FRAME + RT_PAGE, PROT_READ, MAP_SHARED, fd, 0), EINVAL);
	r = S6(SYS_mmap, 0, RT_PAGE, PROT_READ, MAP_SHARED, fd, SNDRV_PCM_MMAP_OFFSET_STATUS);
	CHECK(r > 0);
	status = (void *)r;
	r = S6(SYS_mmap, 0, RT_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	       SNDRV_PCM_MMAP_OFFSET_CONTROL);
	CHECK(r > 0);
	control = (void *)r;

	/* In use: it cannot be configured again. */
	EXPECT_ERR(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_HW_FREE, 0), EBADFD);
	CHECK(status->state == SNDRV_PCM_STATE_PREPARED);
	CHECK(control->avail_min == PERIOD && control->appl_ptr == 0);
	rt_fill(data, 0x11, BUFFER * FRAME);
	control->appl_ptr = BUFFER;
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_START, 0), 0);
	CHECK(status->state == SNDRV_PCM_STATE_RUNNING);
	/* The interrupts move the position on their own. */
	end = rt_now_ms() + 2000;
	while (status->hw_ptr < PERIOD && rt_now_ms() < end)
		rt_sleep_ms(1);
	hw = status->hw_ptr;
	CHECK(hw >= PERIOD && hw < BUFFER);

	rt_fill(&sync, 0, sizeof(sync));
	sync.flags = SNDRV_PCM_SYNC_PTR_HWSYNC | SNDRV_PCM_SYNC_PTR_APPL |
		     SNDRV_PCM_SYNC_PTR_AVAIL_MIN;
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sync), 0);
	CHECK(sync.s.status.hw_ptr >= hw);
	CHECK(sync.c.control.appl_ptr == BUFFER && sync.c.control.avail_min == PERIOD);

	/* No position that the page can hold harms the kernel. */
	control->appl_ptr = ~0ul;
	control->avail_min = 0;
	S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_HWSYNC, 0);
	S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sync);
	rt_sleep_ms(60);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_DROP, 0), 0);

	EXPECT(S2(SYS_munmap, data, BUFFER * FRAME), 0);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_HW_FREE, 0), 0);
	EXPECT(S1(SYS_close, fd), 0);
	/* The two pages outlive the file, and say that it is over. */
	CHECK(status->state == SNDRV_PCM_STATE_OPEN);
	EXPECT(S2(SYS_munmap, status, RT_PAGE), 0);
	EXPECT(S2(SYS_munmap, control, RT_PAGE), 0);
	return CONF_PASS;
}

/* One program has a stream; O_APPEND joins it, as a software mixer does. */
int snd_pcm_share(void)
{
	long a;
	long b;

	EXPECT_ERR(snd_open(PLAY, O_RDWR | O_APPEND), EBADFD);
	OK(a, pcm_prepared(PLAY, O_RDWR, SNDRV_PCM_ACCESS_RW_INTERLEAVED));
	EXPECT_ERR(snd_open(PLAY, O_RDWR | O_NONBLOCK), EBUSY);
	OK(b, snd_open(PLAY, O_RDWR | O_APPEND));
	EXPECT(S1(SYS_close, a), 0);
	/* The configuration is the stream's: the second file still has it. */
	EXPECT(pcm_state(b), SNDRV_PCM_STATE_PREPARED);
	EXPECT(S1(SYS_close, b), 0);
	OK(a, snd_open(PLAY, O_RDWR | O_NONBLOCK));
	EXPECT_ERR(S3(SYS_ioctl, a, SNDRV_PCM_IOCTL_PREPARE, 0), EBADFD);
	EXPECT(S1(SYS_close, a), 0);
	return CONF_PASS;
}

/* Recording gives frames at the pace of the clock. */
int snd_pcm_capture(void)
{
	const long frames = 2 * BUFFER;
	long start;
	long took;
	long fd;

	OK(fd, pcm_prepared(CAPTURE, O_RDONLY, SNDRV_PCM_ACCESS_RW_INTERLEAVED));
	rt_fill(ring, 0x55, sizeof(ring));
	start = rt_now_ms();
	EXPECT(pcm_xfer(fd, SNDRV_PCM_IOCTL_READI_FRAMES, frames), frames);
	took = rt_now_ms() - start;
	CHECK(took >= frames * 1000 / RATE - 5);
	/* The card records silence. */
	CHECK(ring[0] == 0 && ring[frames * FRAME - 1] == 0);
	CHECK(ring[frames * FRAME] == 0x55);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* read(2) and write(2): bytes in place of frames, and the same rules. */
int snd_pcm_read_write(void)
{
	const long bytes = BUFFER * FRAME;
	struct iovec iov[2] = { { ring, 64 }, { ring + 64, 64 } };
	struct snd_pcm_status status;
	long start;
	long took;
	long fd;
	long n;

	OK(fd, snd_open(PLAY, O_RDWR));
	EXPECT_ERR(S3(SYS_write, fd, ring, 64), EBADFD);
	EXPECT(S1(SYS_close, fd), 0);

	OK(fd, pcm_prepared(PLAY, O_RDWR, SNDRV_PCM_ACCESS_RW_INTERLEAVED));
	EXPECT_ERR(S3(SYS_write, fd, ring, FRAME + 1), EINVAL);
	EXPECT_ERR(S3(SYS_read, fd, ring, FRAME), EINVAL);
	/* A buffer for each channel, which this access does not have. */
	EXPECT_ERR(S3(SYS_writev, fd, iov, 2), EINVAL);
	EXPECT(S3(SYS_write, fd, ring, 0), 0);
	EXPECT_ERR(S3(SYS_write, fd, 16, FRAME), EFAULT);
	EXPECT(pcm_state(fd), SNDRV_PCM_STATE_PREPARED);
	/* All of it, at the pace of the clock. */
	start = rt_now_ms();
	EXPECT(S3(SYS_write, fd, ring, 3 * bytes), 3 * bytes);
	took = rt_now_ms() - start;
	CHECK(took >= 2 * BUFFER * 1000 / RATE - 25);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_STATUS, &status), 0);
	CHECK(status.state == SNDRV_PCM_STATE_RUNNING && status.appl_ptr == 3 * BUFFER);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_PCM_IOCTL_DROP, 0), 0);
	EXPECT_ERR(S3(SYS_write, fd, ring, FRAME), EBADFD);
	EXPECT(S1(SYS_close, fd), 0);

	/* What fits, and then nothing. */
	OK(fd, pcm_prepared(PLAY, O_RDWR | O_NONBLOCK, SNDRV_PCM_ACCESS_RW_INTERLEAVED));
	EXPECT(S3(SYS_write, fd, ring, 2 * bytes), bytes);
	n = S3(SYS_write, fd, ring, bytes);
	CHECK(n == -EAGAIN || (n > 0 && n < bytes && n % FRAME == 0));
	rt_sleep_ms(200);
	EXPECT_ERR(S3(SYS_write, fd, ring, FRAME), EPIPE);
	EXPECT(S1(SYS_close, fd), 0);

	OK(fd, pcm_prepared(PLAY, O_RDWR, SNDRV_PCM_ACCESS_MMAP_INTERLEAVED));
	EXPECT_ERR(S3(SYS_write, fd, ring, FRAME), EINVAL);
	EXPECT(S1(SYS_close, fd), 0);

	OK(fd, pcm_prepared(CAPTURE, O_RDONLY, SNDRV_PCM_ACCESS_RW_INTERLEAVED));
	rt_fill(ring, 0x55, sizeof(ring));
	EXPECT(S3(SYS_read, fd, ring, bytes), bytes);
	CHECK(ring[0] == 0 && ring[bytes - 1] == 0 && ring[bytes] == 0x55);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* A second program learns of each period through /dev/snd/timer. */
int snd_timer_periods(void)
{
	struct snd_timer_id id = { .dev_class = SNDRV_TIMER_CLASS_NONE };
	struct snd_timer_select select;
	struct snd_timer_info info;
	struct snd_timer_params params;
	struct snd_timer_read ticks = { 0 };
	struct pollfd p = { .events = POLLIN };
	struct timespec wait = { 2, 0 };
	long pcm;
	long fd;

	OK(fd, snd_open(TIMER, O_RDONLY | O_NONBLOCK));
	EXPECT(S3(SYS_ioctl, fd, SNDRV_TIMER_IOCTL_NEXT_DEVICE, &id), 0);
	CHECK(id.dev_class == SNDRV_TIMER_CLASS_PCM);
	CHECK(id.card == 0 && id.device == 0 && id.subdevice == 0);
	EXPECT_ERR(S3(SYS_ioctl, fd, SNDRV_TIMER_IOCTL_START, 0), EBADFD);
	rt_fill(&select, 0, sizeof(select));
	select.id = id;
	select.id.card = 9;
	EXPECT_ERR(S3(SYS_ioctl, fd, SNDRV_TIMER_IOCTL_SELECT, &select), ENODEV);
	select.id = id;
	EXPECT(S3(SYS_ioctl, fd, SNDRV_TIMER_IOCTL_SELECT, &select), 0);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_TIMER_IOCTL_INFO, &info), 0);
	CHECK(info.flags & SNDRV_TIMER_FLG_SLAVE);
	rt_fill(&params, 0, sizeof(params));
	params.flags = SNDRV_TIMER_PSFLG_AUTO;
	params.ticks = 1;
	EXPECT(S3(SYS_ioctl, fd, SNDRV_TIMER_IOCTL_PARAMS, &params), 0);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_TIMER_IOCTL_START, 0), 0);
	EXPECT_ERR(S3(SYS_read, fd, &ticks, sizeof(ticks)), EAGAIN);

	OK(pcm, pcm_prepared(PLAY, O_RDWR, SNDRV_PCM_ACCESS_RW_INTERLEAVED));
	EXPECT(pcm_xfer(pcm, SNDRV_PCM_IOCTL_WRITEI_FRAMES, BUFFER), BUFFER);
	p.fd = fd;
	EXPECT(S5(SYS_ppoll, &p, 1, &wait, 0, 8), 1);
	EXPECT(S3(SYS_read, fd, &ticks, sizeof(ticks)), sizeof(ticks));
	CHECK(ticks.ticks >= 1);
	/* 1024 frames at 48 kHz, in ns. */
	CHECK(ticks.resolution / 1000 == 21333);
	EXPECT(S3(SYS_ioctl, fd, SNDRV_TIMER_IOCTL_STOP, 0), 0);
	EXPECT(S1(SYS_close, pcm), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* What udev and alsa-lib read about the card. */
int snd_proc_sys(void)
{
	static const struct
	{
		const char *path;
		const char *text;
	} files[] = {
		{ "/proc/asound/version", "Advanced Linux Sound Architecture Driver Version k" },
		{ "/proc/asound/cards", " 0 [Dummy          ]: Dummy - Dummy\n" },
		{ "/proc/asound/devices", " 16: [ 0- 0]: digital audio playback\n" },
		{ "/proc/asound/pcm", "00-00: Dummy PCM : Dummy PCM : playback 1 : capture 1\n" },
		{ "/proc/asound/timers", "P0-0-0: PCM playback 0-0-0 :" },
		{ "/proc/asound/card0/id", "Dummy\n" },
		{ "/proc/asound/card0/pcm0p/info", "stream: PLAYBACK\n" },
		{ "/proc/asound/card0/pcm0p/sub0/hw_params", "closed\n" },
		{ "/proc/asound/card0/pcm0c/sub0/status", "closed\n" },
		{ "/sys/class/sound/card0/id", "Dummy\n" },
		{ "/sys/class/sound/card0/number", "0\n" },
		{ "/sys/class/sound/controlC0/dev", "116:0\n" },
		{ "/sys/class/sound/controlC0/uevent", "DEVNAME=snd/controlC0\n" },
		{ "/sys/class/sound/pcmC0D0p/uevent", "DEVNAME=snd/pcmC0D0p\n" },
		{ "/sys/class/sound/pcmC0D0p/pcm_class", "generic\n" },
		{ "/sys/class/sound/timer/dev", "116:33\n" },
	};
	char buf[1024];
	unsigned int i;
	long fd;

	conf_mounts();
	for (i = 0; i < sizeof(files) / sizeof(files[0]); i++)
	{
		if (file_text(files[i].path, buf, sizeof(buf)) > 0 && has(buf, files[i].text))
			continue;
		rt_puts("# file ");
		rt_puts(files[i].path);
		rt_puts("\n");
		return CONF_FAIL;
	}
	OK(fd, pcm_prepared(PLAY, O_RDWR, SNDRV_PCM_ACCESS_RW_INTERLEAVED));
	CHECK(file_text("/proc/asound/card0/pcm0p/sub0/hw_params", buf, sizeof(buf)) > 0);
	CHECK(has(buf, "format: S16_LE\n") && has(buf, "rate: 48000 (48000/1)\n"));
	CHECK(file_text("/proc/asound/card0/pcm0p/sub0/status", buf, sizeof(buf)) > 0);
	CHECK(has(buf, "state: PREPARED\n"));
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

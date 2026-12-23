/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_drm.c
 * Description: The DRM character device as libdrm opens it: /dev/dri/card0
 *              on major 226, DRM_IOCTL_VERSION's copy rules and GET_CAP.
 *              TCONF without a DRM device.
 */

#include "conf.h"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

/* Linux include/uapi/drm/drm.h (musl ships no DRM headers). */
struct drm_version
{
	int version_major;
	int version_minor;
	int version_patchlevel;
	size_t name_len;
	char *name;
	size_t date_len;
	char *date;
	size_t desc_len;
	char *desc;
};

struct drm_get_cap
{
	unsigned long long capability;
	unsigned long long value;
};

#define DRM_IOCTL_BASE 'd'
#define DRM_IOCTL_VERSION _IOWR(DRM_IOCTL_BASE, 0x00, struct drm_version)
#define DRM_IOCTL_GET_CAP _IOWR(DRM_IOCTL_BASE, 0x0c, struct drm_get_cap)
/* A core number Linux leaves unused (between WAIT_VBLANK and MODE_*). */
#define DRM_IOCTL_UNUSED _IOWR(DRM_IOCTL_BASE, 0x9e, struct drm_get_cap)
#define DRM_CAP_TIMESTAMP_MONOTONIC 0x6
#define DRM_MAJOR 226

int drm_card_version(void)
{
	struct drm_version v = { 0 };
	struct drm_get_cap cap = { 0 };
	struct stat st;
	char name[64];
	char cut[4] = { 'x', 'x', 'x', 'x' };
	char sysdev[16];
	size_t full;
	long fd;
	long sys;

	fd = S4(SYS_openat, AT_FDCWD, "/dev/dri/card0", O_RDWR | O_CLOEXEC, 0);
	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	CHECK(S_ISCHR(st.st_mode));
	CHECK(major(st.st_rdev) == DRM_MAJOR && minor(st.st_rdev) == 0);

	/* First call: lengths only, as drmGetVersion() does. */
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VERSION, &v), 0);
	full = v.name_len;
	CHECK(full > 0 && full < sizeof(name));
	v.name = name;
	v.date_len = 0;
	v.desc_len = 0;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VERSION, &v), 0);
	CHECK(v.name_len == full);
	name[full] = 0;
	CHECK(rt_strlen(name) == full);
	/* A short buffer gets what fits; the length stays the whole name. */
	v.name = cut;
	v.name_len = 3;
	v.date_len = 0;
	v.desc_len = 0;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VERSION, &v), 0);
	CHECK(v.name_len == full);
	CHECK(rt_memeq(cut, name, 3) && cut[3] == 'x');

	cap.capability = DRM_CAP_TIMESTAMP_MONOTONIC;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_GET_CAP, &cap), 0);
	CHECK(cap.value == 1);
	cap.capability = 0xdead;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_GET_CAP, &cap), EINVAL);
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_UNUSED, &cap), EINVAL);
	EXPECT(S1(SYS_close, fd), 0);

	/* libdrm finds the device through /sys/dev/char/226:0. */
	OK(sys, S4(SYS_openat, AT_FDCWD, "/sys/dev/char/226:0/dev", O_RDONLY, 0));
	EXPECT(S3(SYS_read, sys, sysdev, sizeof(sysdev)), 6);
	CHECK(rt_memeq(sysdev, "226:0\n", 6));
	EXPECT(S1(SYS_close, sys), 0);
	return CONF_PASS;
}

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
#include <sys/mman.h>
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

/* Linux include/uapi/drm/drm_mode.h. */
struct drm_mode_card_res
{
	unsigned long long fb_id_ptr, crtc_id_ptr, connector_id_ptr, encoder_id_ptr;
	unsigned int count_fbs, count_crtcs, count_connectors, count_encoders;
	unsigned int min_width, max_width, min_height, max_height;
};

struct drm_mode_modeinfo
{
	unsigned int clock;
	unsigned short hdisplay, hsync_start, hsync_end, htotal, hskew;
	unsigned short vdisplay, vsync_start, vsync_end, vtotal, vscan;
	unsigned int vrefresh, flags, type;
	char name[32];
};

struct drm_mode_get_connector
{
	unsigned long long encoders_ptr, modes_ptr, props_ptr, prop_values_ptr;
	unsigned int count_modes, count_props, count_encoders;
	unsigned int encoder_id, connector_id, connector_type, connector_type_id;
	unsigned int connection, mm_width, mm_height, subpixel, pad;
};

struct drm_mode_get_encoder
{
	unsigned int encoder_id, encoder_type, crtc_id, possible_crtcs, possible_clones;
};

struct drm_mode_get_plane_res
{
	unsigned long long plane_id_ptr;
	unsigned int count_planes;
};

struct drm_mode_get_plane
{
	unsigned int plane_id, crtc_id, fb_id, possible_crtcs, gamma_size;
	unsigned int count_format_types;
	unsigned long long format_type_ptr;
};

struct drm_set_client_cap
{
	unsigned long long capability, value;
};

#define DRM_IOCTL_SET_CLIENT_CAP _IOW(DRM_IOCTL_BASE, 0x0d, struct drm_set_client_cap)
#define DRM_IOCTL_MODE_GETRESOURCES _IOWR(DRM_IOCTL_BASE, 0xA0, struct drm_mode_card_res)
#define DRM_IOCTL_MODE_GETENCODER _IOWR(DRM_IOCTL_BASE, 0xA6, struct drm_mode_get_encoder)
#define DRM_IOCTL_MODE_GETCONNECTOR _IOWR(DRM_IOCTL_BASE, 0xA7, struct drm_mode_get_connector)
#define DRM_IOCTL_MODE_GETPLANERESOURCES _IOWR(DRM_IOCTL_BASE, 0xB5, struct drm_mode_get_plane_res)
#define DRM_IOCTL_MODE_GETPLANE _IOWR(DRM_IOCTL_BASE, 0xB6, struct drm_mode_get_plane)
#define DRM_CLIENT_CAP_UNIVERSAL_PLANES 2
#define DRM_MODE_CONNECTED 1
#define DRM_MODE_TYPE_PREFERRED (1 << 3)
#define DRM_FORMAT_XRGB8888 0x34325258u

struct drm_mode_create_dumb
{
	unsigned int height, width, bpp, flags, handle, pitch;
	unsigned long long size;
};

struct drm_mode_map_dumb
{
	unsigned int handle, pad;
	unsigned long long offset;
};

struct drm_mode_destroy_dumb
{
	unsigned int handle;
};

#define DRM_IOCTL_MODE_CREATE_DUMB _IOWR(DRM_IOCTL_BASE, 0xB2, struct drm_mode_create_dumb)
#define DRM_IOCTL_MODE_MAP_DUMB _IOWR(DRM_IOCTL_BASE, 0xB3, struct drm_mode_map_dumb)
#define DRM_IOCTL_MODE_DESTROY_DUMB _IOWR(DRM_IOCTL_BASE, 0xB4, struct drm_mode_destroy_dumb)
#define DRM_CAP_DUMB_BUFFER 0x1

struct drm_mode_fb_cmd2
{
	unsigned int fb_id, width, height, pixel_format, flags;
	unsigned int handles[4], pitches[4], offsets[4];
	unsigned long long modifier[4];
};

struct drm_mode_fb_cmd
{
	unsigned int fb_id, width, height, pitch, bpp, depth, handle;
};

struct drm_mode_crtc
{
	unsigned long long set_connectors_ptr;
	unsigned int count_connectors, crtc_id, fb_id, x, y, gamma_size, mode_valid;
	struct drm_mode_modeinfo mode;
};

struct drm_clip_rect
{
	unsigned short x1, y1, x2, y2;
};

struct drm_mode_fb_dirty_cmd
{
	unsigned int fb_id, flags, color, num_clips;
	unsigned long long clips_ptr;
};

#define DRM_IOCTL_MODE_GETCRTC _IOWR(DRM_IOCTL_BASE, 0xA1, struct drm_mode_crtc)
#define DRM_IOCTL_MODE_SETCRTC _IOWR(DRM_IOCTL_BASE, 0xA2, struct drm_mode_crtc)
#define DRM_IOCTL_MODE_ADDFB _IOWR(DRM_IOCTL_BASE, 0xAE, struct drm_mode_fb_cmd)
#define DRM_IOCTL_MODE_RMFB _IOWR(DRM_IOCTL_BASE, 0xAF, unsigned int)
#define DRM_IOCTL_MODE_DIRTYFB _IOWR(DRM_IOCTL_BASE, 0xB1, struct drm_mode_fb_dirty_cmd)
#define DRM_IOCTL_MODE_ADDFB2 _IOWR(DRM_IOCTL_BASE, 0xB8, struct drm_mode_fb_cmd2)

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

/* libdrm's drmModeGetResources() / GetConnector() / GetPlaneResources(). */
int drm_kms_query(void)
{
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_get_encoder enc = { 0 };
	struct drm_mode_get_plane_res pres = { 0 };
	struct drm_mode_get_plane plane = { 0 };
	struct drm_set_client_cap cc = { DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1 };
	struct drm_mode_modeinfo mode;
	unsigned int crtcs[4], connectors[4], encoders[4], planes[8], formats[8];
	unsigned int enc_id;
	unsigned int i;
	int xrgb = 0;
	long fd;

	fd = S4(SYS_openat, AT_FDCWD, "/dev/dri/card0", O_RDWR | O_CLOEXEC, 0);
	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	/* Counts first, then the arrays. */
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETRESOURCES, &res), 0);
	CHECK(res.count_crtcs >= 1 && res.count_crtcs <= 4);
	CHECK(res.count_connectors >= 1 && res.count_connectors <= 4);
	CHECK(res.count_encoders >= 1 && res.count_encoders <= 4);
	CHECK(res.min_width > 0 && res.max_width >= res.min_width);
	res.crtc_id_ptr = (unsigned long)crtcs;
	res.connector_id_ptr = (unsigned long)connectors;
	res.encoder_id_ptr = (unsigned long)encoders;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETRESOURCES, &res), 0);
	CHECK(crtcs[0] != 0 && connectors[0] != 0 && encoders[0] != 0);

	conn.connector_id = connectors[0];
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn), 0);
	CHECK(conn.connection == DRM_MODE_CONNECTED);
	CHECK(conn.count_modes >= 1 && conn.count_encoders == 1);
	conn.count_modes = 1;
	conn.modes_ptr = (unsigned long)&mode;
	conn.encoders_ptr = (unsigned long)&enc_id;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn), 0);
	CHECK(mode.type & DRM_MODE_TYPE_PREFERRED);
	CHECK(mode.hdisplay >= 640 && mode.vdisplay >= 480);
	CHECK(mode.vrefresh == 60);
	CHECK(mode.htotal > mode.hsync_end && mode.hsync_end > mode.hsync_start &&
	      mode.hsync_start >= mode.hdisplay);
	CHECK(mode.vtotal > mode.vsync_end && mode.vsync_end > mode.vsync_start &&
	      mode.vsync_start >= mode.vdisplay);

	enc.encoder_id = enc_id;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETENCODER, &enc), 0);
	CHECK(enc.possible_crtcs & 1);
	enc.encoder_id = 0xffff;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETENCODER, &enc), ENOENT);

	/* Without universal planes only overlays are listed: none here. */
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres), 0);
	CHECK(pres.count_planes == 0);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_SET_CLIENT_CAP, &cc), 0);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres), 0);
	CHECK(pres.count_planes == 2 * res.count_crtcs);
	pres.plane_id_ptr = (unsigned long)planes;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres), 0);
	plane.plane_id = planes[0];
	plane.count_format_types = 8;
	plane.format_type_ptr = (unsigned long)formats;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETPLANE, &plane), 0);
	CHECK(plane.possible_crtcs & 1);
	for (i = 0; i < plane.count_format_types && i < 8; i++)
		xrgb |= formats[i] == DRM_FORMAT_XRGB8888;
	CHECK(xrgb);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* A dumb buffer as a software renderer uses it: create, map, draw. */
int drm_dumb_buffer(void)
{
	struct drm_get_cap cap = { DRM_CAP_DUMB_BUFFER, 0 };
	struct drm_mode_create_dumb create = { 0 };
	struct drm_mode_map_dumb map = { 0 };
	struct drm_mode_destroy_dumb destroy = { 0 };
	unsigned int *a;
	unsigned int *b;
	long fd;
	long r;

	fd = S4(SYS_openat, AT_FDCWD, "/dev/dri/card0", O_RDWR | O_CLOEXEC, 0);
	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_GET_CAP, &cap), 0);
	CHECK(cap.value == 1);
	create.width = 64;
	create.height = 64;
	create.bpp = 32;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CREATE_DUMB, &create), 0);
	CHECK(create.handle != 0);
	CHECK(create.pitch == 64 * 4);
	CHECK(create.size == 64 * 64 * 4);
	map.handle = create.handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_MAP_DUMB, &map), 0);
	CHECK(map.offset != 0 && (map.offset & 4095) == 0);

	/* Two shared mappings see one buffer, zero-filled at first. */
	r = S6(SYS_mmap, 0, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
	CHECK(r > 0 && (r & 4095) == 0);
	a = (unsigned int *)r;
	r = S6(SYS_mmap, 0, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
	CHECK(r > 0 && (r & 4095) == 0);
	b = (unsigned int *)r;
	CHECK(a[0] == 0 && a[64 * 64 - 1] == 0);
	a[0] = 0x00ff0000;
	a[64 * 64 - 1] = 0x0000ff00;
	CHECK(b[0] == 0x00ff0000 && b[64 * 64 - 1] == 0x0000ff00);
	/* An offset past the object maps nothing. */
	EXPECT_ERR(S6(SYS_mmap, 0, create.size + 4096, PROT_READ, MAP_SHARED, fd, map.offset), EINVAL);

	/* The mappings outlive the handle (Linux keeps the object for them). */
	destroy.handle = create.handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy), 0);
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy), EINVAL);
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_MAP_DUMB, &map), ENOENT);
	CHECK(b[0] == 0x00ff0000);
	EXPECT(S2(SYS_munmap, a, create.size), 0);
	EXPECT(S2(SYS_munmap, b, create.size), 0);

	create.bpp = 0;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CREATE_DUMB, &create), EINVAL);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* A framebuffer shown on a CRTC, then removed, as a KMS client does. */
int drm_modeset(void)
{
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_create_dumb create = { 0 };
	struct drm_mode_fb_cmd2 fb = { 0 };
	struct drm_mode_fb_cmd legacy = { 0 };
	struct drm_mode_crtc set = { 0 };
	struct drm_mode_crtc get = { 0 };
	struct drm_clip_rect clip = { 0, 0, 16, 16 };
	struct drm_mode_fb_dirty_cmd dirty = { 0 };
	struct drm_mode_modeinfo mode;
	unsigned int crtc, connector, encoder, fbs[4];
	long fd;

	fd = S4(SYS_openat, AT_FDCWD, "/dev/dri/card0", O_RDWR | O_CLOEXEC, 0);
	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	res.count_crtcs = res.count_connectors = res.count_encoders = 1;
	res.crtc_id_ptr = (unsigned long)&crtc;
	res.connector_id_ptr = (unsigned long)&connector;
	res.encoder_id_ptr = (unsigned long)&encoder;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETRESOURCES, &res), 0);
	conn.connector_id = connector;
	conn.count_modes = 1;
	conn.modes_ptr = (unsigned long)&mode;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn), 0);

	create.width = mode.hdisplay;
	create.height = mode.vdisplay;
	create.bpp = 32;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CREATE_DUMB, &create), 0);
	fb.width = mode.hdisplay;
	fb.height = mode.vdisplay;
	fb.pixel_format = DRM_FORMAT_XRGB8888;
	fb.handles[0] = create.handle;
	fb.pitches[0] = create.pitch / 2;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ADDFB2, &fb), EINVAL);
	fb.pitches[0] = create.pitch;
	fb.handles[0] = 0xffff;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ADDFB2, &fb), ENOENT);
	fb.handles[0] = create.handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ADDFB2, &fb), 0);
	CHECK(fb.fb_id != 0);
	/* GETRESOURCES lists the caller's framebuffers. */
	res.count_fbs = 4;
	res.fb_id_ptr = (unsigned long)fbs;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETRESOURCES, &res), 0);
	CHECK(res.count_fbs == 1 && fbs[0] == fb.fb_id);

	set.crtc_id = crtc;
	set.fb_id = fb.fb_id;
	set.set_connectors_ptr = (unsigned long)&connector;
	set.count_connectors = 1;
	set.mode = mode;
	set.mode_valid = 1;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_SETCRTC, &set), 0);
	get.crtc_id = crtc;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETCRTC, &get), 0);
	CHECK(get.mode_valid == 1 && get.fb_id == fb.fb_id);
	CHECK(get.mode.hdisplay == mode.hdisplay && get.mode.vdisplay == mode.vdisplay);
	dirty.fb_id = fb.fb_id;
	dirty.num_clips = 1;
	dirty.clips_ptr = (unsigned long)&clip;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_DIRTYFB, &dirty), 0);

	/* RMFB of the framebuffer a CRTC shows turns that CRTC off. */
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_RMFB, &fb.fb_id), 0);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETCRTC, &get), 0);
	CHECK(get.mode_valid == 0 && get.fb_id == 0);
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_RMFB, &fb.fb_id), ENOENT);

	/* Legacy ADDFB: 32 bpp, depth 24 is XRGB8888. */
	legacy.width = mode.hdisplay;
	legacy.height = mode.vdisplay;
	legacy.pitch = create.pitch;
	legacy.bpp = 32;
	legacy.depth = 24;
	legacy.handle = create.handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ADDFB, &legacy), 0);
	legacy.depth = 16;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ADDFB, &legacy), EINVAL);
	/* close() removes what the file still holds. */
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

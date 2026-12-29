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

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>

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

/* Linux include/uapi/linux/fb.h. */
struct fb_fix_screeninfo
{
	char id[16];
	unsigned long smem_start;
	unsigned int smem_len;
	unsigned int type, type_aux, visual;
	unsigned short xpanstep, ypanstep, ywrapstep;
	unsigned int line_length;
	unsigned long mmio_start;
	unsigned int mmio_len;
	unsigned int accel;
	unsigned short capabilities;
	unsigned short reserved[2];
};

#define FBIOGET_FSCREENINFO 0x4602
/* Page flips drm_page_flip tries to see one still pending. */
#define FLIP_TRIES 20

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

/* Linux include/uapi/drm/drm.h and include/uapi/linux/dma-buf.h. */
struct drm_gem_close
{
	unsigned int handle;
	unsigned int pad;
};

struct drm_prime_handle
{
	unsigned int handle;
	unsigned int flags;
	int fd;
};

struct dma_buf_sync
{
	unsigned long long flags;
};

#define DRM_IOCTL_GEM_CLOSE _IOW(DRM_IOCTL_BASE, 0x09, struct drm_gem_close)
#define DRM_IOCTL_SET_MASTER _IO(DRM_IOCTL_BASE, 0x1e)
#define DRM_IOCTL_DROP_MASTER _IO(DRM_IOCTL_BASE, 0x1f)
#define DRM_IOCTL_MODE_GETFB _IOWR(DRM_IOCTL_BASE, 0xAD, struct drm_mode_fb_cmd)
#define DRM_IOCTL_MODE_GETFB2 _IOWR(DRM_IOCTL_BASE, 0xCE, struct drm_mode_fb_cmd2)
#define DRM_IOCTL_PRIME_HANDLE_TO_FD _IOWR(DRM_IOCTL_BASE, 0x2d, struct drm_prime_handle)
#define DRM_IOCTL_PRIME_FD_TO_HANDLE _IOWR(DRM_IOCTL_BASE, 0x2e, struct drm_prime_handle)
#define DRM_CAP_PRIME 0x5
#define DRM_PRIME_CAP_IMPORT 0x1
#define DRM_PRIME_CAP_EXPORT 0x2
#define DMA_BUF_SYNC_READ (1 << 0)
#define DMA_BUF_SYNC_WRITE (2 << 0)
#define DMA_BUF_SYNC_START (0 << 2)
#define DMA_BUF_SYNC_END (1 << 2)
#define DMA_BUF_IOCTL_SYNC _IOW('b', 0, struct dma_buf_sync)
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

struct drm_mode_get_property
{
	unsigned long long values_ptr, enum_blob_ptr;
	unsigned int prop_id, flags;
	char name[32];
	unsigned int count_values, count_enum_blobs;
};

struct drm_mode_obj_get_properties
{
	unsigned long long props_ptr, prop_values_ptr;
	unsigned int count_props, obj_id, obj_type;
};

struct drm_mode_atomic
{
	unsigned int flags, count_objs;
	unsigned long long objs_ptr, count_props_ptr, props_ptr, prop_values_ptr, reserved, user_data;
};

struct drm_mode_create_blob
{
	unsigned long long data;
	unsigned int length, blob_id;
};

struct drm_mode_get_blob
{
	unsigned int blob_id, length;
	unsigned long long data;
};

#define DRM_IOCTL_MODE_GETPROPERTY _IOWR(DRM_IOCTL_BASE, 0xAA, struct drm_mode_get_property)
#define DRM_IOCTL_MODE_GETPROPBLOB _IOWR(DRM_IOCTL_BASE, 0xAC, struct drm_mode_get_blob)
#define DRM_IOCTL_MODE_OBJ_GETPROPERTIES _IOWR(DRM_IOCTL_BASE, 0xB9, struct drm_mode_obj_get_properties)
#define DRM_IOCTL_MODE_ATOMIC _IOWR(DRM_IOCTL_BASE, 0xBC, struct drm_mode_atomic)
#define DRM_IOCTL_MODE_CREATEPROPBLOB _IOWR(DRM_IOCTL_BASE, 0xBD, struct drm_mode_create_blob)
#define DRM_CLIENT_CAP_ATOMIC 3

struct drm_mode_crtc_page_flip
{
	unsigned int crtc_id, fb_id, flags, reserved;
	unsigned long long user_data;
};

struct drm_wait_vblank_request
{
	unsigned int type, sequence;
	unsigned long signal;
};

struct drm_wait_vblank_reply
{
	unsigned int type, sequence;
	long tval_sec, tval_usec;
};

union drm_wait_vblank
{
	struct drm_wait_vblank_request request;
	struct drm_wait_vblank_reply reply;
};

struct drm_event_vblank
{
	unsigned int type, length;
	unsigned long long user_data;
	unsigned int tv_sec, tv_usec, sequence, crtc_id;
};

struct drm_mode_cursor2
{
	unsigned int flags, crtc_id;
	int x, y;
	unsigned int width, height, handle;
	int hot_x, hot_y;
};

#define DRM_IOCTL_MODE_CURSOR2 _IOWR(DRM_IOCTL_BASE, 0xBB, struct drm_mode_cursor2)
#define DRM_CAP_CURSOR_WIDTH 0x8
#define DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT 6
#define DRM_MODE_CURSOR_BO 0x01
#define DRM_MODE_CURSOR_MOVE 0x02
#define DRM_IOCTL_WAIT_VBLANK _IOWR(DRM_IOCTL_BASE, 0x3a, union drm_wait_vblank)
#define DRM_IOCTL_MODE_PAGE_FLIP _IOWR(DRM_IOCTL_BASE, 0xB0, struct drm_mode_crtc_page_flip)
#define DRM_CAP_CRTC_IN_VBLANK_EVENT 0x12
#define DRM_MODE_PAGE_FLIP_EVENT 0x01
#define DRM_EVENT_VBLANK 0x01
#define DRM_EVENT_FLIP_COMPLETE 0x02
#define DRM_VBLANK_RELATIVE 0x1
#define DRM_VBLANK_EVENT 0x4000000
#define DRM_MODE_OBJECT_CRTC 0xcccccccc
#define DRM_MODE_OBJECT_CONNECTOR 0xc0c0c0c0
#define DRM_MODE_OBJECT_PLANE 0xeeeeeeee
#define DRM_MODE_ATOMIC_TEST_ONLY 0x0100
#define DRM_MODE_ATOMIC_ALLOW_MODESET 0x0400

/* More modes than any connector of these machines has. */
#define DRM_MODES 64

/* The port whose other end is the VNC server of QEMU's virtio-gpu. */
#define VNC_PORT "/dev/vport0p4"
#define VNC_WAIT_MS 5000
#define VNC_SET_DESKTOP_SIZE 251
#define VNC_ENC_DESKTOP_SIZE_EXT (-308)
#define UEVENT_KERNEL_GROUP 1
#define NETLINK_KOBJECT_UEVENT_ 15

#define BOCHS_FLUSH_FRAMES 16
#define BOCHS_CURSOR_FLUSHES 256
/* Uncached VRAM took 160 ms a 1280x800 frame under KVM; WC takes ~1 ms. */
#define BOCHS_FLUSH_MAX_US 80000

/* GETCONNECTOR with room for every mode; @mode is the first, the preferred. */
static long drm_get_connector(long fd, struct drm_mode_get_connector *conn,
			      struct drm_mode_modeinfo *mode)
{
	static struct drm_mode_modeinfo modes[DRM_MODES];
	long ret;

	conn->count_modes = DRM_MODES;
	conn->modes_ptr = (unsigned long)modes;
	ret = S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETCONNECTOR, conn);
	if (ret == 0 && conn->count_modes > 0 && conn->count_modes <= DRM_MODES)
		*mode = modes[0];
	return ret;
}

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
	conn.encoders_ptr = (unsigned long)&enc_id;
	conn.count_props = 0;
	EXPECT(drm_get_connector(fd, &conn, &mode), 0);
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
	EXPECT(drm_get_connector(fd, &conn, &mode), 0);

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

/* The id of @obj's property called @name, and its value; 0 when none. */
static unsigned int drm_prop(long fd, unsigned int obj, unsigned int type, const char *name,
			     unsigned long long *value)
{
	struct drm_mode_obj_get_properties op = { 0 };
	unsigned int ids[16];
	unsigned long long values[16];
	unsigned int i;

	op.obj_id = obj;
	op.obj_type = type;
	op.count_props = 16;
	op.props_ptr = (unsigned long)ids;
	op.prop_values_ptr = (unsigned long)values;
	if (S3(SYS_ioctl, fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &op) != 0)
		return 0;
	for (i = 0; i < op.count_props && i < 16; i++)
	{
		struct drm_mode_get_property gp = { 0 };

		gp.prop_id = ids[i];
		if (S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETPROPERTY, &gp) == 0 && rt_streq(gp.name, name))
		{
			if (value)
				*value = values[i];
			return ids[i];
		}
	}
	return 0;
}

/* Turn @crtc off (legacy SETCRTC without a mode). */
static long drm_crtc_off(long fd, unsigned int crtc)
{
	struct drm_mode_crtc off = { 0 };

	off.crtc_id = crtc;
	return S3(SYS_ioctl, fd, DRM_IOCTL_MODE_SETCRTC, &off);
}

/* An atomic client lights an output in one commit, as Weston or Mutter do. */
int drm_atomic_modeset(void)
{
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_get_plane_res pres = { 0 };
	struct drm_mode_create_dumb create = { 0 };
	struct drm_mode_fb_cmd2 fb = { 0 };
	struct drm_mode_create_blob blob = { 0 };
	struct drm_mode_get_blob back = { 0 };
	struct drm_mode_crtc get = { 0 };
	struct drm_set_client_cap cc = { DRM_CLIENT_CAP_ATOMIC, 1 };
	struct drm_mode_modeinfo mode, copy;
	struct drm_mode_atomic req = { 0 };
	unsigned int crtc, connector, encoder, planes[8], primary = 0;
	unsigned int objs[3], counts[3], props[16];
	unsigned long long values[16], v;
	unsigned int i, n;
	long fd, legacy;

	fd = S4(SYS_openat, AT_FDCWD, "/dev/dri/card0", O_RDWR | O_CLOEXEC, 0);
	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	OK(legacy, S4(SYS_openat, AT_FDCWD, "/dev/dri/card0", O_RDWR | O_CLOEXEC, 0));
	res.count_crtcs = res.count_connectors = res.count_encoders = 1;
	res.crtc_id_ptr = (unsigned long)&crtc;
	res.connector_id_ptr = (unsigned long)&connector;
	res.encoder_id_ptr = (unsigned long)&encoder;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETRESOURCES, &res), 0);
	/* fbdev keeps the console on the CRTC: these cases start from a dark one. */
	EXPECT(drm_crtc_off(fd, crtc), 0);
	conn.connector_id = connector;
	EXPECT(drm_get_connector(fd, &conn, &mode), 0);

	/* ATOMIC implies universal planes; atomic properties only for it. */
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_SET_CLIENT_CAP, &cc), 0);
	CHECK(drm_prop(legacy, connector, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", 0) == 0);
	CHECK(drm_prop(legacy, connector, DRM_MODE_OBJECT_CONNECTOR, "DPMS", 0) != 0);
	CHECK(drm_prop(fd, connector, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", 0) != 0);
	pres.count_planes = 8;
	pres.plane_id_ptr = (unsigned long)planes;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres), 0);
	for (i = 0; i < pres.count_planes && i < 8; i++)
	{
		if (drm_prop(fd, planes[i], DRM_MODE_OBJECT_PLANE, "type", &v) && v == 1 && !primary)
			primary = planes[i];
	}
	CHECK(primary != 0);

	blob.data = (unsigned long)&mode;
	blob.length = sizeof(mode);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &blob), 0);
	back.blob_id = blob.blob_id;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETPROPBLOB, &back), 0);
	CHECK(back.length == sizeof(mode));
	back.data = (unsigned long)&copy;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETPROPBLOB, &back), 0);
	CHECK(rt_memeq(&copy, &mode, sizeof(mode)));

	create.width = mode.hdisplay;
	create.height = mode.vdisplay;
	create.bpp = 32;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CREATE_DUMB, &create), 0);
	fb.width = mode.hdisplay;
	fb.height = mode.vdisplay;
	fb.pixel_format = DRM_FORMAT_XRGB8888;
	fb.handles[0] = create.handle;
	fb.pitches[0] = create.pitch;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ADDFB2, &fb), 0);

	/* connector → CRTC; CRTC: mode, active; plane: fb on the CRTC, full size. */
	objs[0] = connector;
	counts[0] = 1;
	props[0] = drm_prop(fd, connector, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", 0);
	values[0] = crtc;
	objs[1] = crtc;
	counts[1] = 2;
	props[1] = drm_prop(fd, crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", 0);
	values[1] = blob.blob_id;
	props[2] = drm_prop(fd, crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", 0);
	values[2] = 1;
	objs[2] = primary;
	counts[2] = 10;
	{
		static const char *const names[10] = { "FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W",
						       "SRC_H", "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H" };
		unsigned long long vals[10] = { fb.fb_id, crtc, 0, 0,
						(unsigned long long)mode.hdisplay << 16,
						(unsigned long long)mode.vdisplay << 16, 0, 0,
						mode.hdisplay, mode.vdisplay };

		for (n = 0; n < 10; n++)
		{
			props[3 + n] = drm_prop(fd, primary, DRM_MODE_OBJECT_PLANE, names[n], 0);
			values[3 + n] = vals[n];
			CHECK(props[3 + n] != 0);
		}
	}
	req.count_objs = 3;
	req.objs_ptr = (unsigned long)objs;
	req.count_props_ptr = (unsigned long)counts;
	req.props_ptr = (unsigned long)props;
	req.prop_values_ptr = (unsigned long)values;
	/* A modeset needs ALLOW_MODESET. */
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ATOMIC, &req), EINVAL);
	req.flags = DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_ATOMIC_TEST_ONLY;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ATOMIC, &req), 0);
	get.crtc_id = crtc;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETCRTC, &get), 0);
	CHECK(get.fb_id != fb.fb_id);
	req.flags = DRM_MODE_ATOMIC_ALLOW_MODESET;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ATOMIC, &req), 0);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETCRTC, &get), 0);
	CHECK(get.mode_valid == 1 && get.fb_id == fb.fb_id);
	CHECK(drm_prop(fd, crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", &v) && v == 1);
	CHECK(drm_prop(fd, crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", &v) && v != 0);

	/* A plane with a framebuffer but no CRTC is refused. */
	req.count_objs = 1;
	req.objs_ptr = (unsigned long)&objs[2];
	req.count_props_ptr = (unsigned long)&counts[2];
	counts[2] = 2;
	req.props_ptr = (unsigned long)&props[3];
	req.prop_values_ptr = (unsigned long)&values[3];
	values[4] = 0;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ATOMIC, &req), EINVAL);

	/* ACTIVE 0: still a modeset. */
	req.objs_ptr = (unsigned long)&objs[1];
	req.count_props_ptr = (unsigned long)&counts[1];
	counts[1] = 1;
	req.props_ptr = (unsigned long)&props[2];
	values[2] = 0;
	req.prop_values_ptr = (unsigned long)&values[2];
	req.flags = 0;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ATOMIC, &req), EINVAL);
	req.flags = DRM_MODE_ATOMIC_ALLOW_MODESET;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ATOMIC, &req), 0);
	CHECK(drm_prop(fd, crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", &v) && v == 0);
	/* Legacy clients may not use ATOMIC, even as master. */
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_DROP_MASTER, 0), 0);
	EXPECT(S3(SYS_ioctl, legacy, DRM_IOCTL_SET_MASTER, 0), 0);
	EXPECT_ERR(S3(SYS_ioctl, legacy, DRM_IOCTL_MODE_ATOMIC, &req), EINVAL);
	EXPECT(S1(SYS_close, legacy), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* Wait up to a second for an event on @fd and read it. */
static long drm_read_event(long fd, struct drm_event_vblank *ev)
{
	struct pollfd p = { (int)fd, POLLIN, 0 };
	struct timespec ts = { 1, 0 };

	if (S5(SYS_ppoll, &p, 1, &ts, 0, 8) != 1)
		return -ETIMEDOUT;
	return S3(SYS_read, fd, ev, sizeof(*ev));
}

/* Double buffering as a compositor does it: flip, wait for the event, flip. */
int drm_page_flip(void)
{
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_create_dumb create = { 0 };
	struct drm_mode_fb_cmd2 fb = { 0 };
	struct drm_mode_crtc set = { 0 };
	struct drm_mode_crtc get = { 0 };
	struct drm_mode_crtc_page_flip flip = { 0 };
	struct drm_get_cap cap = { DRM_CAP_CRTC_IN_VBLANK_EVENT, 0 };
	union drm_wait_vblank vbl;
	struct drm_event_vblank ev;
	struct drm_mode_modeinfo mode;
	unsigned int crtc, connector, encoder, fbs[2], seq;
	long fd, t0, i;
	int tries;

	fd = S4(SYS_openat, AT_FDCWD, "/dev/dri/card0", O_RDWR | O_CLOEXEC | O_NONBLOCK, 0);
	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_GET_CAP, &cap), 0);
	CHECK(cap.value == 1);
	res.count_crtcs = res.count_connectors = res.count_encoders = 1;
	res.crtc_id_ptr = (unsigned long)&crtc;
	res.connector_id_ptr = (unsigned long)&connector;
	res.encoder_id_ptr = (unsigned long)&encoder;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETRESOURCES, &res), 0);
	/* fbdev keeps the console on the CRTC: these cases start from a dark one. */
	EXPECT(drm_crtc_off(fd, crtc), 0);
	conn.connector_id = connector;
	EXPECT(drm_get_connector(fd, &conn, &mode), 0);
	for (i = 0; i < 2; i++)
	{
		create.width = mode.hdisplay;
		create.height = mode.vdisplay;
		create.bpp = 32;
		create.handle = 0;
		EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CREATE_DUMB, &create), 0);
		fb.width = mode.hdisplay;
		fb.height = mode.vdisplay;
		fb.pixel_format = DRM_FORMAT_XRGB8888;
		fb.handles[0] = create.handle;
		fb.pitches[0] = create.pitch;
		EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ADDFB2, &fb), 0);
		fbs[i] = fb.fb_id;
	}

	/* No vblanks on a dark CRTC, no flips either. */
	vbl.request.type = DRM_VBLANK_RELATIVE;
	vbl.request.sequence = 0;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_WAIT_VBLANK, &vbl), EINVAL);
	flip.crtc_id = crtc;
	flip.fb_id = fbs[1];
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip), EINVAL);

	set.crtc_id = crtc;
	set.fb_id = fbs[0];
	set.set_connectors_ptr = (unsigned long)&connector;
	set.count_connectors = 1;
	set.mode = mode;
	set.mode_valid = 1;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_SETCRTC, &set), 0);

	/* The count advances at the mode's rate: two vblanks well within a second. */
	vbl.request.type = DRM_VBLANK_RELATIVE;
	vbl.request.sequence = 0;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_WAIT_VBLANK, &vbl), 0);
	seq = vbl.reply.sequence;
	t0 = rt_now_ms();
	vbl.request.type = DRM_VBLANK_RELATIVE;
	vbl.request.sequence = 2;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_WAIT_VBLANK, &vbl), 0);
	CHECK(vbl.reply.sequence - seq >= 2);
	CHECK(rt_now_ms() - t0 < 1000);
	CHECK(vbl.reply.tval_sec > 0 || vbl.reply.tval_usec > 0);

	/* Nothing to read yet. */
	EXPECT_ERR(S3(SYS_read, fd, &ev, sizeof(ev)), EAGAIN);

	/*
	 * A flip is busy until its vblank, then its event arrives. When that
	 * vblank comes before the second call, which a loaded host can do, the
	 * second is accepted: take both events and try again.
	 */
	flip.flags = DRM_MODE_PAGE_FLIP_EVENT;
	flip.user_data = 0x1234abcd;
	for (tries = 0;; tries++)
	{
		long ret;

		flip.fb_id = fbs[1];
		EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip), 0);
		flip.fb_id = fbs[0];
		ret = S3(SYS_ioctl, fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip);
		if (ret != 0 || tries == FLIP_TRIES)
		{
			EXPECT(ret, -EBUSY);
			break;
		}
		EXPECT(drm_read_event(fd, &ev), (long)sizeof(ev));
		EXPECT(drm_read_event(fd, &ev), (long)sizeof(ev));
	}
	EXPECT(drm_read_event(fd, &ev), (long)sizeof(ev));
	CHECK(ev.type == DRM_EVENT_FLIP_COMPLETE && ev.length == sizeof(ev));
	CHECK(ev.user_data == 0x1234abcd && ev.crtc_id == crtc);
	CHECK(ev.sequence - seq >= 3);
	get.crtc_id = crtc;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETCRTC, &get), 0);
	CHECK(get.fb_id == fbs[1]);
	/* The flip back is accepted now. */
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip), 0);
	EXPECT(drm_read_event(fd, &ev), (long)sizeof(ev));
	CHECK(ev.type == DRM_EVENT_FLIP_COMPLETE);

	/* A vblank event two vblanks ahead; a short buffer reads nothing. */
	vbl.request.type = DRM_VBLANK_RELATIVE | DRM_VBLANK_EVENT;
	vbl.request.sequence = 2;
	vbl.request.signal = 77;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_WAIT_VBLANK, &vbl), 0);
	seq = vbl.reply.sequence;
	{
		struct pollfd p = { (int)fd, POLLIN, 0 };
		struct timespec ts = { 1, 0 };

		EXPECT(S5(SYS_ppoll, &p, 1, &ts, 0, 8), 1);
	}
	EXPECT(S3(SYS_read, fd, &ev, 8), 0);
	EXPECT(S3(SYS_read, fd, &ev, sizeof(ev)), (long)sizeof(ev));
	CHECK(ev.type == DRM_EVENT_VBLANK && ev.user_data == 77 && ev.sequence == seq);

	/* Close with a flip in flight: its event goes with the file. */
	flip.fb_id = fbs[1];
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* The cursor plane of the first CRTC as @fd sees it; 0 when hidden from it. */
static unsigned int drm_cursor_plane(long fd)
{
	struct drm_mode_get_plane_res pres = { 0 };
	unsigned int planes[8];
	unsigned long long v;
	unsigned int i;

	pres.count_planes = 8;
	pres.plane_id_ptr = (unsigned long)planes;
	if (S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres) != 0)
		return 0;
	for (i = 0; i < pres.count_planes && i < 8; i++)
	{
		if (drm_prop(fd, planes[i], DRM_MODE_OBJECT_PLANE, "type", &v) && v == 2)
			return planes[i];
	}
	return 0;
}

/* The legacy cursor as Xorg drives it, and the atomic view of it. */
int drm_cursor(void)
{
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_create_dumb create = { 0 };
	struct drm_mode_fb_cmd2 fb = { 0 };
	struct drm_mode_crtc set = { 0 };
	struct drm_mode_get_plane plane = { 0 };
	struct drm_mode_cursor2 cur = { 0 };
	struct drm_get_cap cap = { DRM_CAP_CURSOR_WIDTH, 0 };
	struct drm_set_client_cap cc = { DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1 };
	struct drm_mode_modeinfo mode;
	unsigned int crtc, connector, encoder, cursor_plane, cursor_handle;
	unsigned long long v;
	long fd, atomic_fd;

	fd = S4(SYS_openat, AT_FDCWD, "/dev/dri/card0", O_RDWR | O_CLOEXEC, 0);
	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_GET_CAP, &cap), 0);
	CHECK(cap.value == 64);
	res.count_crtcs = res.count_connectors = res.count_encoders = 1;
	res.crtc_id_ptr = (unsigned long)&crtc;
	res.connector_id_ptr = (unsigned long)&connector;
	res.encoder_id_ptr = (unsigned long)&encoder;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETRESOURCES, &res), 0);
	conn.connector_id = connector;
	EXPECT(drm_get_connector(fd, &conn, &mode), 0);
	create.width = mode.hdisplay;
	create.height = mode.vdisplay;
	create.bpp = 32;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CREATE_DUMB, &create), 0);
	fb.width = mode.hdisplay;
	fb.height = mode.vdisplay;
	fb.pixel_format = DRM_FORMAT_XRGB8888;
	fb.handles[0] = create.handle;
	fb.pitches[0] = create.pitch;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ADDFB2, &fb), 0);
	set.crtc_id = crtc;
	set.fb_id = fb.fb_id;
	set.set_connectors_ptr = (unsigned long)&connector;
	set.count_connectors = 1;
	set.mode = mode;
	set.mode_valid = 1;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_SETCRTC, &set), 0);
	create.width = create.height = 64;
	create.handle = 0;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CREATE_DUMB, &create), 0);
	cursor_handle = create.handle;

	/* Bad requests. */
	cur.crtc_id = crtc;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CURSOR2, &cur), EINVAL);
	cur.flags = DRM_MODE_CURSOR_MOVE;
	cur.crtc_id = 0xdead;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CURSOR2, &cur), ENOENT);
	cur.crtc_id = crtc;

	/* An image with its hotspot, at a position. */
	cur.flags = DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE;
	cur.handle = cursor_handle;
	cur.width = cur.height = 64;
	cur.x = 100;
	cur.y = 50;
	cur.hot_x = 5;
	cur.hot_y = 7;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CURSOR2, &cur), 0);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_SET_CLIENT_CAP, &cc), 0);
	cursor_plane = drm_cursor_plane(fd);
	CHECK(cursor_plane != 0);
	plane.plane_id = cursor_plane;
	plane.count_format_types = 0;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETPLANE, &plane), 0);
	CHECK(plane.crtc_id == crtc && plane.fb_id != 0);
	/* Moves keep the image; it may hang off the screen's edge. */
	cur.flags = DRM_MODE_CURSOR_MOVE;
	cur.x = -10;
	cur.y = 300;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CURSOR2, &cur), 0);
	plane.count_format_types = 0;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETPLANE, &plane), 0);
	CHECK(plane.fb_id != 0);
	/* Larger than the cursor size: refused. */
	cur.flags = DRM_MODE_CURSOR_BO;
	cur.width = cur.height = 65;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CURSOR2, &cur), EINVAL);

	/* Atomic clients see the host-drawn cursor only with hotspots. */
	OK(atomic_fd, S4(SYS_openat, AT_FDCWD, "/dev/dri/card0", O_RDWR | O_CLOEXEC, 0));
	cc.capability = DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT;
	EXPECT_ERR(S3(SYS_ioctl, atomic_fd, DRM_IOCTL_SET_CLIENT_CAP, &cc), EINVAL);
	cc.capability = DRM_CLIENT_CAP_ATOMIC;
	EXPECT(S3(SYS_ioctl, atomic_fd, DRM_IOCTL_SET_CLIENT_CAP, &cc), 0);
	CHECK(drm_cursor_plane(atomic_fd) == 0);
	cc.capability = DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT;
	EXPECT(S3(SYS_ioctl, atomic_fd, DRM_IOCTL_SET_CLIENT_CAP, &cc), 0);
	CHECK(drm_cursor_plane(atomic_fd) == cursor_plane);
	CHECK(drm_prop(atomic_fd, cursor_plane, DRM_MODE_OBJECT_PLANE, "HOTSPOT_X", &v) && v == 5);
	CHECK(drm_prop(atomic_fd, cursor_plane, DRM_MODE_OBJECT_PLANE, "HOTSPOT_Y", &v) && v == 7);
	CHECK(drm_prop(atomic_fd, cursor_plane, DRM_MODE_OBJECT_PLANE, "CRTC_X", &v) &&
	      (long long)v == -10);
	EXPECT(S1(SYS_close, atomic_fd), 0);

	/* Handle 0 hides it. */
	cur.flags = DRM_MODE_CURSOR_BO;
	cur.handle = 0;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CURSOR2, &cur), 0);
	plane.count_format_types = 0;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETPLANE, &plane), 0);
	CHECK(plane.fb_id == 0 && plane.crtc_id == 0);
	/* Shown again; the file closes with the cursor up. */
	cur.handle = cursor_handle;
	cur.width = cur.height = 64;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CURSOR2, &cur), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * fbdev emulation (Linux drm_fbdev_shmem): a KMS card is /dev/fb0 too,
 * "<driver>drmfb", with deferred I/O. The console shows its buffer on the
 * CRTC again once no one has the card open, and each write to a page
 * after a flush faults again, so the page is shown again.
 */
int drm_fbdev_emulation(void)
{
	struct drm_version v = { 0 };
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_crtc get = { 0 };
	struct fb_fix_screeninfo fix;
	struct rusage before;
	struct rusage after;
	char name[32];
	unsigned int crtc;
	volatile unsigned char *screen;
	long fd;
	long fb;

	fd = S4(SYS_openat, AT_FDCWD, "/dev/dri/card0", O_RDWR | O_CLOEXEC, 0);
	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	v.name = name;
	v.name_len = sizeof(name) - 1;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VERSION, &v), 0);
	CHECK(v.name_len > 0 && v.name_len < sizeof(name) - 6);
	name[v.name_len] = 0;
	/* The earlier cases closed the card: the console's buffer is back. */
	res.count_crtcs = 1;
	res.crtc_id_ptr = (unsigned long)&crtc;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETRESOURCES, &res), 0);
	get.crtc_id = crtc;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETCRTC, &get), 0);
	CHECK(get.mode_valid && get.fb_id != 0);
	EXPECT(S1(SYS_close, fd), 0);

	fb = S4(SYS_openat, AT_FDCWD, "/dev/fb0", O_RDWR | O_CLOEXEC, 0);
	CHECK(fb >= 0);
	EXPECT(S3(SYS_ioctl, fb, FBIOGET_FSCREENINFO, &fix), 0);
	CHECK(rt_memeq(fix.id, name, v.name_len));
	CHECK(rt_memeq(fix.id + v.name_len, "drmfb", 6));
	CHECK(fix.smem_len >= fix.line_length && fix.line_length >= 640 * 4);
	screen = (volatile unsigned char *)S6(SYS_mmap, 0, fix.smem_len,
					      PROT_READ | PROT_WRITE, MAP_SHARED, fb, 0);
	CHECK((long)screen > 0 || (long)screen < -4095);
	screen[0] = 0x11;
	/* Past a flush the page is read-only again: one more fault. */
	rt_sleep_ms(300);
	EXPECT(S2(SYS_getrusage, RUSAGE_SELF, &before), 0);
	screen[1] = 0x22;
	EXPECT(S2(SYS_getrusage, RUSAGE_SELF, &after), 0);
	CHECK(after.ru_minflt > before.ru_minflt);
	CHECK(screen[0] == 0x11 && screen[1] == 0x22);
	EXPECT(S2(SYS_munmap, (long)screen, fix.smem_len), 0);
	EXPECT(S1(SYS_close, fb), 0);
	return CONF_PASS;
}

/*
 * PRIME and the render node: a dumb buffer goes out as a dma-buf, which maps
 * the same pages, finds its size with lseek(2), keeps the object alive after
 * its handle goes, and comes back as the handle the file already has. A
 * render node imports it but runs no modesetting.
 */
int drm_prime_render(void)
{
	struct drm_get_cap cap = { DRM_CAP_PRIME, 0 };
	struct drm_mode_create_dumb create = { 0 };
	struct drm_mode_map_dumb map = { 0 };
	struct drm_mode_destroy_dumb destroy = { 0 };
	struct drm_mode_card_res res = { 0 };
	struct drm_prime_handle prime = { 0 };
	struct drm_prime_handle again = { 0 };
	struct drm_gem_close gclose = { 0 };
	struct dma_buf_sync sync = { 0 };
	struct stat a;
	struct stat b;
	char path[40];
	char link[64];
	char text[16];
	volatile unsigned int *card_map;
	volatile unsigned int *buf_map;
	long fd;
	long render;
	long sys;
	long n;

	fd = S4(SYS_openat, AT_FDCWD, "/dev/dri/card0", O_RDWR | O_CLOEXEC, 0);
	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_GET_CAP, &cap), 0);
	CHECK(cap.value == (DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT));
	create.width = 64;
	create.height = 64;
	create.bpp = 32;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CREATE_DUMB, &create), 0);
	map.handle = create.handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_MAP_DUMB, &map), 0);
	card_map = (volatile unsigned int *)S6(SYS_mmap, 0, create.size, PROT_READ | PROT_WRITE,
					       MAP_SHARED, fd, map.offset);
	CHECK((long)card_map > 0);
	card_map[0] = 0x12345678;

	prime.handle = create.handle;
	prime.flags = 0x4;	/* neither DRM_CLOEXEC nor DRM_RDWR */
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime), EINVAL);
	prime.flags = O_CLOEXEC | O_RDWR;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime), 0);
	CHECK(prime.fd >= 0);
	EXPECT(S3(SYS_fcntl, prime.fd, F_GETFD, 0), FD_CLOEXEC);
	EXPECT(S3(SYS_lseek, prime.fd, 0, SEEK_END), (long)create.size);
	EXPECT(S3(SYS_lseek, prime.fd, 0, SEEK_SET), 0);
	EXPECT_ERR(S3(SYS_lseek, prime.fd, 1, SEEK_SET), EINVAL);
	/* One export per object: the second descriptor names the same file. */
	again.handle = create.handle;
	again.flags = O_CLOEXEC;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &again), 0);
	EXPECT(S2(SYS_fstat, prime.fd, &a), 0);
	EXPECT(S2(SYS_fstat, again.fd, &b), 0);
	CHECK(a.st_ino == b.st_ino && a.st_dev == b.st_dev);
	EXPECT(S1(SYS_close, again.fd), 0);
	CHECK(prime.fd < 100);
	n = 0;
	for (; "/proc/self/fd/"[n]; n++)
		path[n] = "/proc/self/fd/"[n];
	if (prime.fd >= 10)
		path[n++] = (char)('0' + prime.fd / 10);
	path[n++] = (char)('0' + prime.fd % 10);
	path[n] = 0;
	n = S4(SYS_readlinkat, AT_FDCWD, path, link, sizeof(link));
	CHECK(n >= 8 && rt_memeq(link, "/dmabuf:", 8));

	/* The same pages, both ways. */
	buf_map = (volatile unsigned int *)S6(SYS_mmap, 0, create.size, PROT_READ | PROT_WRITE,
					      MAP_SHARED, prime.fd, 0);
	CHECK((long)buf_map > 0);
	CHECK(buf_map[0] == 0x12345678);
	buf_map[1] = 0x9abcdef0;
	CHECK(card_map[1] == 0x9abcdef0);
	sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ | DMA_BUF_SYNC_WRITE;
	EXPECT(S3(SYS_ioctl, prime.fd, DMA_BUF_IOCTL_SYNC, &sync), 0);
	sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ | DMA_BUF_SYNC_WRITE;
	EXPECT(S3(SYS_ioctl, prime.fd, DMA_BUF_IOCTL_SYNC, &sync), 0);
	sync.flags = 0;
	EXPECT_ERR(S3(SYS_ioctl, prime.fd, DMA_BUF_IOCTL_SYNC, &sync), EINVAL);

	/* Back on the same file: the handle it has. Not a dma-buf: EINVAL. */
	again.fd = (int)prime.fd;
	again.handle = 0;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &again), 0);
	CHECK(again.handle == create.handle);
	again.fd = (int)fd;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &again), EINVAL);
	again.fd = 999;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &again), EBADF);

	/* The render node: minor 128, in sysfs, imports, no modesetting. */
	render = S4(SYS_openat, AT_FDCWD, "/dev/dri/renderD128", O_RDWR | O_CLOEXEC, 0);
	CHECK(render >= 0);
	EXPECT(S2(SYS_fstat, render, &a), 0);
	CHECK(S_ISCHR(a.st_mode));
	CHECK(major(a.st_rdev) == DRM_MAJOR && minor(a.st_rdev) == 128);
	sys = S4(SYS_openat, AT_FDCWD, "/sys/class/drm/renderD128/dev", O_RDONLY, 0);
	CHECK(sys >= 0);
	n = S3(SYS_read, sys, text, sizeof(text));
	EXPECT(S1(SYS_close, sys), 0);
	CHECK(n == 8 && rt_memeq(text, "226:128\n", 8));
	again.fd = (int)prime.fd;
	again.handle = 0;
	EXPECT(S3(SYS_ioctl, render, DRM_IOCTL_PRIME_FD_TO_HANDLE, &again), 0);
	CHECK(again.handle != 0);
	EXPECT_ERR(S3(SYS_ioctl, render, DRM_IOCTL_MODE_GETRESOURCES, &res), EACCES);
	EXPECT_ERR(S3(SYS_ioctl, render, DRM_IOCTL_MODE_CREATE_DUMB, &create), EACCES);
	gclose.handle = again.handle;
	EXPECT(S3(SYS_ioctl, render, DRM_IOCTL_GEM_CLOSE, &gclose), 0);
	EXPECT(S1(SYS_close, render), 0);

	/* The handle and its mapping go; the dma-buf keeps the pages. */
	EXPECT(S2(SYS_munmap, (long)card_map, create.size), 0);
	destroy.handle = create.handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy), 0);
	EXPECT(S1(SYS_close, fd), 0);
	CHECK(buf_map[0] == 0x12345678 && buf_map[1] == 0x9abcdef0);
	EXPECT(S2(SYS_munmap, (long)buf_map, create.size), 0);
	EXPECT(S1(SYS_close, prime.fd), 0);
	return CONF_PASS;
}

/*
 * DRM master: the first open of the card may modeset, others get EACCES;
 * master moves with DROP_MASTER/SET_MASTER. GETFB and GETFB2 describe a
 * framebuffer and give the master a new handle of its buffer.
 */
int drm_master_getfb(void)
{
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_create_dumb create = { 0 };
	struct drm_mode_map_dumb map = { 0 };
	struct drm_mode_fb_cmd2 fb = { 0 };
	struct drm_mode_fb_cmd get = { 0 };
	struct drm_mode_fb_cmd2 get2 = { 0 };
	struct drm_gem_close gclose = { 0 };
	volatile unsigned int *pixels;
	volatile unsigned int *again;
	unsigned int crtc;
	long a;
	long b;

	a = S4(SYS_openat, AT_FDCWD, "/dev/dri/card0", O_RDWR | O_CLOEXEC, 0);
	if (a == -ENOENT)
		return CONF_TCONF;
	CHECK(a >= 0);
	OK(b, S4(SYS_openat, AT_FDCWD, "/dev/dri/card0", O_RDWR | O_CLOEXEC, 0));
	res.count_crtcs = 1;
	res.crtc_id_ptr = (unsigned long)&crtc;
	EXPECT(S3(SYS_ioctl, b, DRM_IOCTL_MODE_GETRESOURCES, &res), 0);
	/* Only the master modesets; the other may not take or drop it. */
	EXPECT_ERR(drm_crtc_off(b, crtc), EACCES);
	EXPECT_ERR(S3(SYS_ioctl, b, DRM_IOCTL_DROP_MASTER, 0), EINVAL);
	EXPECT_ERR(S3(SYS_ioctl, b, DRM_IOCTL_SET_MASTER, 0), EBUSY);
	EXPECT(S3(SYS_ioctl, a, DRM_IOCTL_SET_MASTER, 0), 0);

	create.width = 64;
	create.height = 32;
	create.bpp = 32;
	EXPECT(S3(SYS_ioctl, a, DRM_IOCTL_MODE_CREATE_DUMB, &create), 0);
	map.handle = create.handle;
	EXPECT(S3(SYS_ioctl, a, DRM_IOCTL_MODE_MAP_DUMB, &map), 0);
	pixels = (volatile unsigned int *)S6(SYS_mmap, 0, create.size, PROT_READ | PROT_WRITE,
					     MAP_SHARED, a, map.offset);
	CHECK((long)pixels > 0);
	pixels[5] = 0x00ff8800;
	fb.width = 64;
	fb.height = 32;
	fb.pixel_format = DRM_FORMAT_XRGB8888;
	fb.handles[0] = create.handle;
	fb.pitches[0] = create.pitch;
	EXPECT(S3(SYS_ioctl, a, DRM_IOCTL_MODE_ADDFB2, &fb), 0);

	get.fb_id = 0xdead;
	EXPECT_ERR(S3(SYS_ioctl, a, DRM_IOCTL_MODE_GETFB, &get), ENOENT);
	get.fb_id = fb.fb_id;
	EXPECT(S3(SYS_ioctl, a, DRM_IOCTL_MODE_GETFB, &get), 0);
	CHECK(get.width == 64 && get.height == 32 && get.pitch == create.pitch);
	CHECK(get.bpp == 32 && get.depth == 24);
	/* A handle of its own: the same pixels, and closing it keeps the first. */
	CHECK(get.handle != 0 && get.handle != create.handle);
	map.handle = get.handle;
	map.offset = 0;
	EXPECT(S3(SYS_ioctl, a, DRM_IOCTL_MODE_MAP_DUMB, &map), 0);
	again = (volatile unsigned int *)S6(SYS_mmap, 0, create.size, PROT_READ, MAP_SHARED, a,
					    map.offset);
	CHECK((long)again > 0);
	CHECK(again[5] == 0x00ff8800);
	EXPECT(S2(SYS_munmap, (long)again, create.size), 0);
	gclose.handle = get.handle;
	EXPECT(S3(SYS_ioctl, a, DRM_IOCTL_GEM_CLOSE, &gclose), 0);
	CHECK(pixels[5] == 0x00ff8800);

	get2.fb_id = fb.fb_id;
	EXPECT(S3(SYS_ioctl, a, DRM_IOCTL_MODE_GETFB2, &get2), 0);
	CHECK(get2.width == 64 && get2.height == 32);
	CHECK(get2.pixel_format == DRM_FORMAT_XRGB8888 && get2.flags == 0);
	CHECK(get2.pitches[0] == create.pitch && get2.offsets[0] == 0);
	CHECK(get2.handles[0] != 0 && get2.handles[1] == 0 && get2.modifier[0] == 0);
	gclose.handle = get2.handles[0];
	EXPECT(S3(SYS_ioctl, a, DRM_IOCTL_GEM_CLOSE, &gclose), 0);

	/* Master moves: dropped, taken by CAP_SYS_ADMIN, taken back by its first holder. */
	EXPECT(S3(SYS_ioctl, a, DRM_IOCTL_DROP_MASTER, 0), 0);
	EXPECT_ERR(drm_crtc_off(a, crtc), EACCES);
	EXPECT(S3(SYS_ioctl, b, DRM_IOCTL_SET_MASTER, 0), 0);
	EXPECT(drm_crtc_off(b, crtc), 0);
	EXPECT(S3(SYS_ioctl, b, DRM_IOCTL_DROP_MASTER, 0), 0);
	EXPECT(S3(SYS_ioctl, a, DRM_IOCTL_SET_MASTER, 0), 0);
	EXPECT(S2(SYS_munmap, (long)pixels, create.size), 0);
	EXPECT(S1(SYS_close, b), 0);
	EXPECT(S1(SYS_close, a), 0);
	return CONF_PASS;
}

/* The first entry of directory @path that starts with @prefix, into @out. */
static int drm_dir_find(const char *path, const char *prefix, char *out, size_t cap)
{
	char buf[2048];
	size_t plen = rt_strlen(prefix);
	int found = 0;
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	long n;

	if (fd < 0)
		return 0;
	while (!found && (n = S3(SYS_getdents64, fd, buf, sizeof(buf))) > 0)
	{
		long off;

		for (off = 0; off < n && !found; off += ((struct dirent *)(buf + off))->d_reclen)
		{
			const char *name = ((struct dirent *)(buf + off))->d_name;

			if (rt_memeq(name, prefix, plen) && rt_strlen(name) < cap)
			{
				out[0] = 0;
				rt_cat(out, cap, name);
				found = 1;
			}
		}
	}
	S1(SYS_close, fd);
	return found;
}

/* Whether sysfs file @dir/@name reads @want. */
static int drm_sysfs_is(const char *dir, const char *name, const char *want)
{
	char path[160] = "";
	char got[32];
	long fd;
	long n;

	rt_cat(path, sizeof(path), dir);
	rt_cat(path, sizeof(path), "/");
	rt_cat(path, sizeof(path), name);
	fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC, 0);
	if (fd < 0)
		return 0;
	n = S3(SYS_read, fd, got, sizeof(got) - 1);
	S1(SYS_close, fd);
	if (n < 0)
		return 0;
	got[n] = 0;
	return rt_streq(got, want);
}

/* The sysfs directory of QEMU's standard VGA, PCI 1234:1111; 0 if none. */
static int bochs_pci_dir(char *pci, size_t cap)
{
	char entry[32];
	char buf[2048];
	long d;
	long n;
	int found = 0;

	d = S4(SYS_openat, AT_FDCWD, "/sys/bus/pci/devices", O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	if (d < 0)
		return 0;
	while (!found && (n = S3(SYS_getdents64, d, buf, sizeof(buf))) > 0)
	{
		long off;

		for (off = 0; off < n && !found; off += ((struct dirent *)(buf + off))->d_reclen)
		{
			const char *e = ((struct dirent *)(buf + off))->d_name;

			if (e[0] == '.' || rt_strlen(e) >= sizeof(entry))
				continue;
			entry[0] = 0;
			rt_cat(entry, sizeof(entry), e);
			pci[0] = 0;
			rt_cat(pci, cap, "/sys/bus/pci/devices/");
			rt_cat(pci, cap, entry);
			found = drm_sysfs_is(pci, "vendor", "0x1234\n") &&
				drm_sysfs_is(pci, "device", "0x1111\n");
		}
	}
	S1(SYS_close, d);
	return found;
}

/*
 * QEMU's standard VGA, PCI 1234:1111 (Linux drivers/gpu/drm/tiny/bochs.c):
 * the DRM card below that function, as Xorg's platform probe looks for the
 * boot VGA's, modesets with one output and no cursor plane. TCONF without
 * such a function.
 */
int drm_bochs_vga(void)
{
	char pci[96] = "";
	char dir[128] = "";
	char card[16];
	char dev[32] = "/dev/dri/";
	char name[16] = { 0 };
	struct drm_version v = { 0 };
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_get_plane_res pres = { 0 };
	struct drm_set_client_cap cc = { DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1 };
	struct drm_mode_create_dumb create = { 0 };
	struct drm_mode_fb_cmd fb = { 0 };
	struct drm_mode_crtc set = { 0 };
	struct drm_mode_crtc get = { 0 };
	struct drm_mode_cursor2 cursor = { 0 };
	struct drm_clip_rect clip = { 0, 0, 16, 16 };
	struct drm_mode_fb_dirty_cmd dirty = { 0 };
	struct drm_mode_modeinfo mode;
	unsigned int crtc, connector, encoder, planes[4];
	long fd;

	if (!bochs_pci_dir(pci, sizeof(pci)))
		return CONF_TCONF;

	/* The function has a card, driven by bochs-drm. */
	rt_cat(dir, sizeof(dir), pci);
	rt_cat(dir, sizeof(dir), "/drm");
	CHECK(drm_dir_find(dir, "card", card, sizeof(card)));
	rt_cat(dev, sizeof(dev), card);
	OK(fd, S4(SYS_openat, AT_FDCWD, dev, O_RDWR | O_CLOEXEC, 0));
	v.name = name;
	v.name_len = sizeof(name) - 1;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VERSION, &v), 0);
	CHECK(v.name_len == 9 && rt_streq(name, "bochs-drm"));

	/* One CRTC, one connected connector with a preferred mode. */
	res.count_crtcs = res.count_connectors = res.count_encoders = 1;
	res.crtc_id_ptr = (unsigned long)&crtc;
	res.connector_id_ptr = (unsigned long)&connector;
	res.encoder_id_ptr = (unsigned long)&encoder;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETRESOURCES, &res), 0);
	CHECK(res.count_crtcs == 1 && res.count_connectors == 1);
	conn.connector_id = connector;
	EXPECT(drm_get_connector(fd, &conn, &mode), 0);
	CHECK(conn.connection == DRM_MODE_CONNECTED && conn.count_modes >= 1);
	CHECK(mode.type & DRM_MODE_TYPE_PREFERRED);

	/* The device has no cursor: only a primary plane, and no legacy cursor. */
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_SET_CLIENT_CAP, &cc), 0);
	pres.count_planes = 4;
	pres.plane_id_ptr = (unsigned long)planes;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres), 0);
	CHECK(pres.count_planes == 1);
	cursor.flags = DRM_MODE_CURSOR_MOVE;
	cursor.crtc_id = crtc;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CURSOR2, &cursor), ENXIO);

	/* A dumb buffer scanned out at that mode, then drawn into. */
	create.width = mode.hdisplay;
	create.height = mode.vdisplay;
	create.bpp = 32;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CREATE_DUMB, &create), 0);
	fb.width = mode.hdisplay;
	fb.height = mode.vdisplay;
	fb.pitch = create.pitch;
	fb.bpp = 32;
	fb.depth = 24;
	fb.handle = create.handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ADDFB, &fb), 0);
	set.crtc_id = crtc;
	set.fb_id = fb.fb_id;
	set.set_connectors_ptr = (unsigned long)&connector;
	set.count_connectors = 1;
	set.mode = mode;
	set.mode_valid = 1;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_SETCRTC, &set), 0);
	get.crtc_id = crtc;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETCRTC, &get), 0);
	CHECK(get.fb_id == fb.fb_id && get.mode_valid == 1);
	CHECK(get.mode.hdisplay == mode.hdisplay && get.mode.vdisplay == mode.vdisplay);
	dirty.fb_id = fb.fb_id;
	dirty.num_clips = 1;
	dirty.clips_ptr = (unsigned long)&clip;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_DIRTYFB, &dirty), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}


static long drm_mono_us(void)
{
	struct timespec ts;

	if (S2(SYS_clock_gettime, CLOCK_MONOTONIC, &ts) != 0)
		return -1;
	return ts.tv_sec * 1000000L + ts.tv_nsec / 1000L;
}

/*
 * What a shadow-framebuffer X server pays per frame on bochs: Xorg
 * modesetting draws into a dumb buffer and DIRTYFB copies the damage into
 * VRAM. Reports the cost of filling the mapping (first touch, then again),
 * of a whole-screen flush and of a cursor-sized one; a whole-screen flush
 * must stream into VRAM (write-combining, as Linux bochs maps it), not
 * crawl through uncached stores.
 */
int drm_bochs_flush_rate(void)
{
	char pci[96] = "";
	char dir[128] = "";
	char card[16];
	char dev[32] = "/dev/dri/";
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_create_dumb create = { 0 };
	struct drm_mode_map_dumb map = { 0 };
	struct drm_mode_fb_cmd fb = { 0 };
	struct drm_mode_crtc set = { 0 };
	struct drm_mode_fb_dirty_cmd dirty = { 0 };
	struct drm_clip_rect clip = { 0, 0, 64, 64 };
	struct drm_mode_modeinfo mode;
	unsigned int crtc, connector, encoder;
	unsigned int *px;
	unsigned long words;
	unsigned long w;
	long fd;
	long r;
	long t;
	long frame_us;
	long cursor_ns;
	int i;

	if (!bochs_pci_dir(pci, sizeof(pci)))
		return CONF_TCONF;
	rt_cat(dir, sizeof(dir), pci);
	rt_cat(dir, sizeof(dir), "/drm");
	CHECK(drm_dir_find(dir, "card", card, sizeof(card)));
	rt_cat(dev, sizeof(dev), card);
	OK(fd, S4(SYS_openat, AT_FDCWD, dev, O_RDWR | O_CLOEXEC, 0));
	res.count_crtcs = res.count_connectors = res.count_encoders = 1;
	res.crtc_id_ptr = (unsigned long)&crtc;
	res.connector_id_ptr = (unsigned long)&connector;
	res.encoder_id_ptr = (unsigned long)&encoder;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETRESOURCES, &res), 0);
	conn.connector_id = connector;
	EXPECT(drm_get_connector(fd, &conn, &mode), 0);
	CHECK(conn.count_modes >= 1);

	create.width = mode.hdisplay;
	create.height = mode.vdisplay;
	create.bpp = 32;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CREATE_DUMB, &create), 0);
	map.handle = create.handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_MAP_DUMB, &map), 0);
	r = S6(SYS_mmap, 0, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
	CHECK(r > 0);
	px = (unsigned int *)r;
	words = create.size / 4;
	t = drm_mono_us();
	for (w = 0; w < words; w++)
		px[w] = (unsigned int)w;
	rt_diag("fill_first_us", drm_mono_us() - t);
	t = drm_mono_us();
	for (w = 0; w < words; w++)
		px[w] = (unsigned int)~w;
	rt_diag("fill_again_us", drm_mono_us() - t);

	fb.width = mode.hdisplay;
	fb.height = mode.vdisplay;
	fb.pitch = create.pitch;
	fb.bpp = 32;
	fb.depth = 24;
	fb.handle = create.handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ADDFB, &fb), 0);
	set.crtc_id = crtc;
	set.fb_id = fb.fb_id;
	set.set_connectors_ptr = (unsigned long)&connector;
	set.count_connectors = 1;
	set.mode = mode;
	set.mode_valid = 1;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_SETCRTC, &set), 0);

	/* No clips: the whole framebuffer, as a full repaint. */
	dirty.fb_id = fb.fb_id;
	t = drm_mono_us();
	for (i = 0; i < BOCHS_FLUSH_FRAMES; i++)
		EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_DIRTYFB, &dirty), 0);
	frame_us = (drm_mono_us() - t) / BOCHS_FLUSH_FRAMES;
	rt_diag("width", mode.hdisplay);
	rt_diag("height", mode.vdisplay);
	rt_diag("full_flush_us", frame_us);
	rt_diag("full_flush_mib_s", frame_us > 0 ?
		(long)(create.size * 1000000UL / (unsigned long)frame_us >> 20) : -1);

	/* A cursor-sized damage rectangle, as a software cursor moves. */
	dirty.num_clips = 1;
	dirty.clips_ptr = (unsigned long)&clip;
	t = drm_mono_us();
	for (i = 0; i < BOCHS_CURSOR_FLUSHES; i++)
		EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_DIRTYFB, &dirty), 0);
	cursor_ns = (drm_mono_us() - t) * 1000L / BOCHS_CURSOR_FLUSHES;
	rt_diag("cursor_flush_ns", cursor_ns);
	CHECK(frame_us < BOCHS_FLUSH_MAX_US);

	EXPECT(S2(SYS_munmap, px, create.size), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* The card of virtio-gpu, or -ENOENT. */
static long drm_open_virtio(void)
{
	static const char *const cards[] = { "/dev/dri/card0", "/dev/dri/card1" };
	unsigned int i;

	for (i = 0; i < 2; i++)
	{
		struct drm_version v = { 0 };
		char name[16] = "";
		long fd = S4(SYS_openat, AT_FDCWD, cards[i], O_RDWR | O_CLOEXEC, 0);

		if (fd < 0)
			continue;
		v.name = name;
		v.name_len = sizeof(name) - 1;
		if (S3(SYS_ioctl, fd, DRM_IOCTL_VERSION, &v) == 0 && rt_streq(name, "virtio_gpu"))
			return fd;
		S1(SYS_close, fd);
	}
	return -ENOENT;
}

/* Wait for @fd to be readable: its poll events, 0 after @ms. */
static long drm_wait_in(long fd, long ms)
{
	struct pollfd p = { .fd = (int)fd, .events = POLLIN };
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };
	long n = S5(SYS_ppoll, &p, 1, &ts, 0, 8);

	return n < 0 ? n : p.revents & POLLIN;
}

/*
 * QEMU opens its VNC server after the port that connects to it, and tries
 * again a second later: a fast boot is here before that, and until then the
 * port hangs up on every read.
 */
static int vnc_wait_connected(long fd)
{
	struct pollfd p = { .fd = (int)fd, .events = POLLIN };
	struct timespec none = { 0, 0 };
	long end = rt_now_ms() + VNC_WAIT_MS;

	while (S5(SYS_ppoll, &p, 1, &none, 0, 8) >= 0 && (p.revents & POLLHUP))
	{
		if (rt_now_ms() >= end)
			return 0;
		rt_sleep_ms(10);
	}
	return 1;
}

/* All of @len bytes from the VNC server. */
static int vnc_read(long fd, void *buf, long len)
{
	long done = 0;
	long n;

	while (done < len)
	{
		if (drm_wait_in(fd, VNC_WAIT_MS) != POLLIN)
			return 0;
		n = S3(SYS_read, fd, (char *)buf + done, len - done);
		if (n <= 0)
			return 0;
		done += n;
	}
	return 1;
}

/* RFB 3.8 (RFC 6143) up to ServerInit, without a password. */
static int vnc_hello(long fd)
{
	static const unsigned char encodings[] = {
		2, 0, 0, 1, 0xff, 0xff, (VNC_ENC_DESKTOP_SIZE_EXT >> 8) & 0xff,
		VNC_ENC_DESKTOP_SIZE_EXT & 0xff,
	};
	static unsigned char b[256];

	if (!vnc_read(fd, b, 12) || !rt_memeq(b, "RFB 003.", 8) ||
	    S3(SYS_write, fd, "RFB 003.008\n", 12) != 12)
		return 0;
	/* Security types, "none" chosen, and its result. */
	if (!vnc_read(fd, b, 1) || !vnc_read(fd, b + 1, b[0]) ||
	    S3(SYS_write, fd, "\1", 1) != 1 || !vnc_read(fd, b, 4) || b[3] != 0)
		return 0;
	if (S3(SYS_write, fd, "\1", 1) != 1 || !vnc_read(fd, b, 24) || !vnc_read(fd, b + 24, b[23]))
		return 0;
	return S3(SYS_write, fd, encodings, sizeof(encodings)) == sizeof(encodings);
}

/* The viewer's window is @w x @h now, what QEMU tells the guest at once. */
static int vnc_resize(long fd, unsigned int w, unsigned int h)
{
	unsigned char m[24] = { VNC_SET_DESKTOP_SIZE };

	m[2] = m[16] = (unsigned char)(w >> 8);
	m[3] = m[17] = (unsigned char)w;
	m[4] = m[18] = (unsigned char)(h >> 8);
	m[5] = m[19] = (unsigned char)h;
	m[6] = 1;
	return S3(SYS_write, fd, m, sizeof(m)) == sizeof(m);
}

/* @len bytes of NUL-ended variables have @var. */
static int uevent_has(const char *buf, long len, const char *var)
{
	long at = 0;

	while (at < len)
	{
		if (rt_streq(buf + at, var))
			return 1;
		at += (long)rt_strlen(buf + at) + 1;
	}
	return 0;
}

/* The hotplug event of a DRM card, as Xorg and mutter ask udev for it. */
static int drm_wait_hotplug(long nl)
{
	static char buf[4096];
	long end = rt_now_ms() + VNC_WAIT_MS;
	long left;
	long n;

	while ((left = end - rt_now_ms()) > 0 && drm_wait_in(nl, left) == POLLIN)
	{
		n = S6(SYS_recvfrom, nl, buf, sizeof(buf) - 1, 0, 0, 0);
		if (n <= 0)
			return 0;
		buf[n] = 0;
		if (uevent_has(buf, n, "SUBSYSTEM=drm") && uevent_has(buf, n, "HOTPLUG=1"))
			return uevent_has(buf, n, "ACTION=change") &&
			       uevent_has(buf, n, "DEVTYPE=drm_minor");
	}
	return 0;
}

/*
 * The host's window changes size after the driver came up (Linux
 * virtio_gpu_config_changed_work_func()): a hotplug uevent follows and the
 * connector prefers the new size. It also offers standard sizes, so that a
 * small window does not leave the desktop with one mode.
 */
int drm_display_hotplug(void)
{
	static const unsigned int sizes[][2] = { { 1024, 768 }, { 1440, 896 } };
	struct
	{
		unsigned short family, pad;
		unsigned int pid, groups;
	} addr = { AF_NETLINK, 0, 0, UEVENT_KERNEL_GROUP };
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_modeinfo mode = { 0 };
	struct drm_mode_modeinfo first;
	unsigned int crtcs[4], connectors[4], encoders[4];
	unsigned int i;
	long fd, nl, vnc;

	fd = drm_open_virtio();
	vnc = S4(SYS_openat, AT_FDCWD, VNC_PORT, O_RDWR | O_CLOEXEC, 0);
	if (fd == -ENOENT || vnc == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0 && vnc >= 0);
	res.count_crtcs = res.count_connectors = res.count_encoders = 4;
	res.crtc_id_ptr = (unsigned long)crtcs;
	res.connector_id_ptr = (unsigned long)connectors;
	res.encoder_id_ptr = (unsigned long)encoders;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETRESOURCES, &res), 0);
	conn.connector_id = connectors[0];
	EXPECT(drm_get_connector(fd, &conn, &first), 0);

	OK(nl, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT_));
	EXPECT(S3(SYS_bind, nl, &addr, sizeof(addr)), 0);
	CHECK(vnc_wait_connected(vnc));
	CHECK(vnc_hello(vnc));
	for (i = 0; i < 2; i++)
	{
		CHECK(vnc_resize(vnc, sizes[i][0], sizes[i][1]));
		CHECK(drm_wait_hotplug(nl));
		conn.count_encoders = conn.count_props = 0;
		EXPECT(drm_get_connector(fd, &conn, &mode), 0);
		CHECK(conn.connection == DRM_MODE_CONNECTED);
		CHECK(mode.type & DRM_MODE_TYPE_PREFERRED);
		CHECK(mode.hdisplay == sizes[i][0] && mode.vdisplay == sizes[i][1]);
		CHECK(conn.count_modes > 1);
	}
	/* As it was, for the cases that follow. */
	CHECK(vnc_resize(vnc, first.hdisplay, first.vdisplay));
	CHECK(drm_wait_hotplug(nl));
	EXPECT(S1(SYS_close, vnc), 0);
	EXPECT(S1(SYS_close, nl), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* Linux include/uapi/drm/virtgpu_drm.h (musl ships no DRM headers). */
#define DRM_COMMAND_BASE 0x40
#define DRM_VIRTGPU_GETPARAM 0x03
#define VIRTGPU_PARAM_3D_FEATURES 1
#define VIRTGPU_PARAM_CAPSET_QUERY_FIX 2

struct drm_virtgpu_getparam
{
	unsigned long long param;
	unsigned long long value;
};

#define DRM_IOCTL_VIRTGPU_GETPARAM \
	_IOWR(DRM_IOCTL_BASE, DRM_COMMAND_BASE + DRM_VIRTGPU_GETPARAM, \
	      struct drm_virtgpu_getparam)

/* Open /dev/dri/renderD128 of the virtio-gpu card, or -ENOENT. */
static long drm_open_virtio_render(void)
{
	long card = drm_open_virtio();
	long fd;

	if (card < 0)
		return card;
	S1(SYS_close, card);
	fd = S4(SYS_openat, AT_FDCWD, "/dev/dri/renderD128", O_RDWR | O_CLOEXEC, 0);
	return fd;
}

/* The render node of a 2D virtio-gpu; -ENOENT when there is none or it is 3D. */
static long drm_open_virtio_2d(void)
{
	struct drm_virtgpu_getparam p = { 0 };
	int value = 0;
	long fd = drm_open_virtio_render();

	if (fd < 0)
		return fd;
	p.param = VIRTGPU_PARAM_3D_FEATURES;
	p.value = (unsigned long)&value;
	/* A failing ioctl leaves 0: the case itself reports it. */
	S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GETPARAM, &p);
	if (value == 0)
		return fd;
	S1(SYS_close, fd);
	return -ENOENT;
}

/*
 * DRM_VIRTGPU_GETPARAM on the 2D virtio-gpu of the default guest: Linux
 * answers even when the device has no virgl, with 3D_FEATURES 0
 * (virtgpu_ioctl.c virtio_gpu_getparam_ioctl()). CAPSET_QUERY_FIX is 1.
 * An unknown parameter is EINVAL; a null value pointer is EFAULT.
 */
int drm_virtgpu_getparam(void)
{
	struct drm_virtgpu_getparam p = { 0 };
	int value = -1;
	long fd = drm_open_virtio_2d();

	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);

	p.param = VIRTGPU_PARAM_3D_FEATURES;
	p.value = (unsigned long)&value;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GETPARAM, &p), 0);
	CHECK(value == 0);

	value = -1;
	p.param = VIRTGPU_PARAM_CAPSET_QUERY_FIX;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GETPARAM, &p), 0);
	CHECK(value == 1);

	p.param = 99;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GETPARAM, &p), EINVAL);
	p.param = VIRTGPU_PARAM_3D_FEATURES;
	p.value = 0;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GETPARAM, &p), EFAULT);

	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * The same GETPARAM on a 3D device (virtio-vga-gl): 3D_FEATURES is 1.
 * A 2D virtio-gpu answers 0, so this case is TCONF there.
 */
int drm_virtgpu_virgl(void)
{
	struct drm_virtgpu_getparam p = { 0 };
	int value = -1;
	long fd = drm_open_virtio_render();

	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);

	p.param = VIRTGPU_PARAM_3D_FEATURES;
	p.value = (unsigned long)&value;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GETPARAM, &p), 0);
	if (value == 0)
	{
		EXPECT(S1(SYS_close, fd), 0);
		return CONF_TCONF;
	}
	CHECK(value == 1);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

#define DRM_VIRTGPU_GET_CAPS 0x09
#define VIRTGPU_DRM_CAPSET_VIRGL 1

struct drm_virtgpu_get_caps
{
	unsigned int cap_set_id;
	unsigned int cap_set_ver;
	unsigned long long addr;
	unsigned int size;
	unsigned int pad;
};

#define DRM_IOCTL_VIRTGPU_GET_CAPS \
	_IOWR(DRM_IOCTL_BASE, DRM_COMMAND_BASE + DRM_VIRTGPU_GET_CAPS, \
	      struct drm_virtgpu_get_caps)

/*
 * GET_CAPS on the 2D guest: Linux returns ENOSYS when the device has no
 * capsets (virtio_gpu_get_caps_ioctl(): num_capsets == 0). size 0 is
 * EINVAL once capsets exist; on 2D the ENOSYS comes first.
 *
 * Mesa 25.0.7 (virgl_drm_get_caps): with CAPSET_QUERY_FIX it asks
 * cap_set_id 2 (VIRGL2) first, size of the caps union, version 0. Linux
 * returns EINVAL when that capset is missing; Mesa falls back to id 1
 * (VIRGL). The 2026-12-26 ioctl log printed arg0 0 for GET_CAPS because
 * the shim only decoded GETPARAM; the first of the two calls was EINVAL.
 * That is not a size-0 query.
 */
int drm_virtgpu_get_caps(void)
{
	struct drm_virtgpu_get_caps c = { 0 };
	unsigned char blob[64];
	long fd = drm_open_virtio_2d();

	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	c.cap_set_id = VIRTGPU_DRM_CAPSET_VIRGL;
	c.cap_set_ver = 1;
	c.addr = (unsigned long)blob;
	c.size = sizeof(blob);
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &c), ENOSYS);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * GET_CAPS of VIRGL on a 3D device: the blob is copied and has size > 0.
 * A 2D device has 3D_FEATURES 0, so this case is TCONF there.
 */
int drm_virtgpu_capset(void)
{
	struct drm_virtgpu_getparam p = { 0 };
	struct drm_virtgpu_get_caps c = { 0 };
	unsigned char blob[4096];
	unsigned int i, nonzero = 0;
	int value = -1;
	long fd = drm_open_virtio_render();

	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);

	p.param = VIRTGPU_PARAM_3D_FEATURES;
	p.value = (unsigned long)&value;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GETPARAM, &p), 0);
	if (value == 0)
	{
		EXPECT(S1(SYS_close, fd), 0);
		return CONF_TCONF;
	}

	c.cap_set_id = 0;
	c.cap_set_ver = 1;
	c.addr = (unsigned long)blob;
	c.size = sizeof(blob);
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &c), EINVAL);

	c.size = 0;
	c.cap_set_id = VIRTGPU_DRM_CAPSET_VIRGL;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &c), EINVAL);

	/* Mesa asks version 0 after memset of the ioctl argument. */
	c.cap_set_ver = 0;
	c.size = sizeof(blob);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &c), 0);
	for (i = 0; i < sizeof(blob); i++)
		nonzero |= blob[i];
	CHECK(nonzero != 0);

	value = -1;
	p.param = 7; /* VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs */
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GETPARAM, &p), 0);
	CHECK((value & (1 << VIRTGPU_DRM_CAPSET_VIRGL)) != 0);

	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

#define DRM_VIRTGPU_MAP 0x01
#define DRM_VIRTGPU_RESOURCE_CREATE 0x04
#define DRM_VIRTGPU_RESOURCE_INFO 0x05
/* Mesa p_defines.h / virgl_hw.h */
#define PIPE_TEXTURE_2D 2
#define PIPE_BIND_RENDER_TARGET 2
#define VIRGL_FORMAT_B8G8R8X8_UNORM 2

struct drm_virtgpu_map
{
	unsigned long long offset;
	unsigned int handle;
	unsigned int pad;
};

struct drm_virtgpu_resource_create
{
	unsigned int target, format, bind, width, height, depth;
	unsigned int array_size, last_level, nr_samples, flags;
	unsigned int bo_handle, res_handle, size, stride;
};

struct drm_virtgpu_resource_info
{
	unsigned int bo_handle, res_handle, size, blob_mem;
};

#define DRM_IOCTL_VIRTGPU_MAP \
	_IOWR(DRM_IOCTL_BASE, DRM_COMMAND_BASE + DRM_VIRTGPU_MAP, \
	      struct drm_virtgpu_map)
#define DRM_IOCTL_VIRTGPU_RESOURCE_CREATE \
	_IOWR(DRM_IOCTL_BASE, DRM_COMMAND_BASE + DRM_VIRTGPU_RESOURCE_CREATE, \
	      struct drm_virtgpu_resource_create)
#define DRM_IOCTL_VIRTGPU_RESOURCE_INFO \
	_IOWR(DRM_IOCTL_BASE, DRM_COMMAND_BASE + DRM_VIRTGPU_RESOURCE_INFO, \
	      struct drm_virtgpu_resource_info)

/* Fill a 64x64 B8G8R8X8 texture the way Mesa's virgl winsys does. */
static void virtgpu_fill_texture(struct drm_virtgpu_resource_create *rc)
{
	rc->target = PIPE_TEXTURE_2D;
	rc->format = VIRGL_FORMAT_B8G8R8X8_UNORM;
	rc->bind = PIPE_BIND_RENDER_TARGET;
	rc->width = 64;
	rc->height = 64;
	rc->depth = 1;
	rc->array_size = 1;
	rc->last_level = 0;
	rc->nr_samples = 0;
	rc->stride = 64 * 4;
	rc->size = 64 * 64 * 4;
}

/*
 * RESOURCE_CREATE, RESOURCE_INFO and MAP on the 2D guest. Linux still
 * creates a 2D resource when virgl is off, but rejects a 3D target
 * (virtio_gpu_resource_create_ioctl(): target != 2 is EINVAL). An unknown
 * handle is ENOENT (resource_info and map).
 */
int drm_virtgpu_resource(void)
{
	struct drm_virtgpu_resource_create rc = { 0 };
	struct drm_virtgpu_resource_info info = { 0 };
	struct drm_virtgpu_map map = { 0 };
	struct drm_gem_close gclose = { 0 };
	unsigned int *px;
	long fd = drm_open_virtio_2d();
	long r;

	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);

	virtgpu_fill_texture(&rc);
	rc.target = 1;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &rc), EINVAL);

	virtgpu_fill_texture(&rc);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &rc), 0);
	CHECK(rc.bo_handle != 0 && rc.res_handle != 0);

	info.bo_handle = rc.bo_handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &info), 0);
	CHECK(info.res_handle == rc.res_handle);
	CHECK(info.size >= rc.size);

	map.handle = rc.bo_handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_MAP, &map), 0);
	CHECK(map.offset != 0 && (map.offset & 4095) == 0);
	r = S6(SYS_mmap, 0, info.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
	CHECK(r > 0 && (r & 4095) == 0);
	px = (unsigned int *)r;
	px[0] = 0x00aabbcc;
	CHECK(px[0] == 0x00aabbcc);
	EXPECT(S2(SYS_munmap, px, info.size), 0);

	info.bo_handle = 0x7fffffff;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &info), ENOENT);
	map.handle = 0x7fffffff;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_MAP, &map), ENOENT);

	gclose.handle = rc.bo_handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_GEM_CLOSE, &gclose), 0);
	info.bo_handle = rc.bo_handle;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &info), ENOENT);

	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * The same create/map/close on a 3D device: RESOURCE_CREATE opens the
 * file's virgl context (Linux virtio_gpu_create_context()). A 2D device
 * has 3D_FEATURES 0, so this case is TCONF there.
 */
int drm_virtgpu_resource3d(void)
{
	struct drm_virtgpu_getparam p = { 0 };
	struct drm_virtgpu_resource_create rc = { 0 };
	struct drm_virtgpu_resource_info info = { 0 };
	struct drm_virtgpu_map map = { 0 };
	struct drm_gem_close gclose = { 0 };
	unsigned int *px;
	int value = -1;
	long fd = drm_open_virtio_render();
	long r;

	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	p.param = VIRTGPU_PARAM_3D_FEATURES;
	p.value = (unsigned long)&value;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GETPARAM, &p), 0);
	if (value == 0)
	{
		EXPECT(S1(SYS_close, fd), 0);
		return CONF_TCONF;
	}

	virtgpu_fill_texture(&rc);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &rc), 0);
	CHECK(rc.bo_handle != 0 && rc.res_handle != 0);

	info.bo_handle = rc.bo_handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &info), 0);
	CHECK(info.res_handle == rc.res_handle);
	CHECK(info.size >= rc.size);

	map.handle = rc.bo_handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_MAP, &map), 0);
	r = S6(SYS_mmap, 0, info.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
	CHECK(r > 0);
	px = (unsigned int *)r;
	px[0] = 0x00112233;
	CHECK(px[0] == 0x00112233);
	EXPECT(S2(SYS_munmap, px, info.size), 0);

	gclose.handle = rc.bo_handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_GEM_CLOSE, &gclose), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

#define DRM_VIRTGPU_EXECBUFFER 0x02
#define DRM_VIRTGPU_WAIT 0x08
#define VIRTGPU_EXECBUF_FENCE_FD_IN 0x01
#define VIRTGPU_EXECBUF_FENCE_FD_OUT 0x02
#define VIRTGPU_EXECBUF_RING_IDX 0x04
#define VIRTGPU_WAIT_NOWAIT 1

struct drm_virtgpu_execbuffer
{
	unsigned int flags, size;
	unsigned long long command, bo_handles;
	unsigned int num_bo_handles;
	int fence_fd;
	unsigned int ring_idx, syncobj_stride, num_in_syncobjs, num_out_syncobjs;
	unsigned long long in_syncobjs, out_syncobjs;
};

struct drm_virtgpu_3d_wait
{
	unsigned int handle, flags;
};

#define DRM_IOCTL_VIRTGPU_EXECBUFFER \
	_IOWR(DRM_IOCTL_BASE, DRM_COMMAND_BASE + DRM_VIRTGPU_EXECBUFFER, \
	      struct drm_virtgpu_execbuffer)
#define DRM_IOCTL_VIRTGPU_WAIT \
	_IOWR(DRM_IOCTL_BASE, DRM_COMMAND_BASE + DRM_VIRTGPU_WAIT, \
	      struct drm_virtgpu_3d_wait)

/*
 * EXECBUFFER and WAIT on the 2D guest. Linux virtio_gpu_execbuffer_ioctl()
 * returns ENOSYS without virgl. WAIT still looks the handle up (ENOENT)
 * and, with no fence, returns 0.
 */
int drm_virtgpu_exec(void)
{
	struct drm_virtgpu_resource_create rc = { 0 };
	struct drm_virtgpu_execbuffer eb = { 0 };
	struct drm_virtgpu_3d_wait wait = { 0 };
	struct drm_gem_close gclose = { 0 };
	unsigned int cmd = 0;
	long fd = drm_open_virtio_2d();

	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);

	virtgpu_fill_texture(&rc);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &rc), 0);

	eb.command = (unsigned long long)&cmd;
	eb.size = 0;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), ENOSYS);

	wait.handle = rc.bo_handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_WAIT, &wait), 0);
	wait.handle = 0x7fffffff;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_WAIT, &wait), ENOENT);

	gclose.handle = rc.bo_handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_GEM_CLOSE, &gclose), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * 3D EXECBUFFER of an empty command (size 0) and WAIT. Validation matches
 * Linux virtio_gpu_execbuffer_ioctl() / virtio_gpu_init_submit(): unknown
 * flags EINVAL, unknown BO ENOENT, FENCE_FD_IN of a bad fd EINVAL,
 * RING_IDX EINVAL while CONTEXT_INIT is off. FENCE_FD_OUT returns a
 * sync_file that is already signaled (the queue waited for the host);
 * FENCE_FD_IN of that fd is accepted. Then 32 empty submits, to time one
 * request in flight on the control queue.
 */
int drm_virtgpu_exec3d(void)
{
	struct drm_virtgpu_getparam p = { 0 };
	struct drm_virtgpu_resource_create rc = { 0 };
	struct drm_virtgpu_execbuffer eb = { 0 };
	struct drm_virtgpu_3d_wait wait = { 0 };
	struct drm_gem_close gclose = { 0 };
	unsigned int cmd = 0;
	unsigned int handle;
	int value = -1;
	int i;
	long fd = drm_open_virtio_render();
	struct timespec t0, t1;
	long ns;

	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	p.param = VIRTGPU_PARAM_3D_FEATURES;
	p.value = (unsigned long)&value;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GETPARAM, &p), 0);
	if (value == 0)
	{
		EXPECT(S1(SYS_close, fd), 0);
		return CONF_TCONF;
	}

	virtgpu_fill_texture(&rc);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &rc), 0);
	handle = rc.bo_handle;

	eb.flags = 0x80000000;
	eb.command = (unsigned long long)&cmd;
	eb.size = 0;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), EINVAL);

	eb.flags = 0;
	eb.num_bo_handles = 1;
	handle = 0x7fffffff;
	eb.bo_handles = (unsigned long long)&handle;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), ENOENT);

	handle = rc.bo_handle;
	eb.flags = VIRTGPU_EXECBUF_FENCE_FD_IN;
	eb.fence_fd = -1;
	eb.num_bo_handles = 1;
	eb.bo_handles = (unsigned long long)&handle;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), EINVAL);

	eb.flags = VIRTGPU_EXECBUF_RING_IDX;
	eb.ring_idx = 0;
	eb.fence_fd = 0;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), EINVAL);

	eb.flags = 0;
	eb.num_bo_handles = 0;
	eb.bo_handles = 0;
	eb.ring_idx = 0;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), 0);

	eb.num_bo_handles = 1;
	eb.bo_handles = (unsigned long long)&handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), 0);

	{
		struct pollfd pfd;
		struct timespec ts = { 0, 0 };
		int fence;

		eb.flags = VIRTGPU_EXECBUF_FENCE_FD_OUT;
		eb.fence_fd = -1;
		EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), 0);
		fence = eb.fence_fd;
		CHECK(fence >= 0);
		pfd.fd = fence;
		pfd.events = POLLIN;
		pfd.revents = 0;
		EXPECT(S5(SYS_ppoll, &pfd, 1, &ts, 0, 8), 1);
		eb.flags = VIRTGPU_EXECBUF_FENCE_FD_IN;
		eb.fence_fd = fence;
		EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), 0);
		EXPECT(S1(SYS_close, fence), 0);
		eb.flags = 0;
		eb.fence_fd = 0;
	}

	wait.handle = handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_WAIT, &wait), 0);
	wait.flags = VIRTGPU_WAIT_NOWAIT;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_WAIT, &wait), 0);
	wait.handle = 0x7fffffff;
	wait.flags = 0;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_WAIT, &wait), ENOENT);

	eb.num_bo_handles = 0;
	eb.bo_handles = 0;
	EXPECT(S2(SYS_clock_gettime, CLOCK_MONOTONIC, &t0), 0);
	for (i = 0; i < 32; i++)
		EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), 0);
	EXPECT(S2(SYS_clock_gettime, CLOCK_MONOTONIC, &t1), 0);
	ns = (t1.tv_sec - t0.tv_sec) * 1000000000L + (t1.tv_nsec - t0.tv_nsec);
	/* One request in flight on the control queue. Not a pass/fail bound. */
	rt_diag("exec32_ns", ns);

	gclose.handle = rc.bo_handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_GEM_CLOSE, &gclose), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

#define DRM_VIRTGPU_TRANSFER_FROM_HOST 0x06
#define DRM_VIRTGPU_TRANSFER_TO_HOST 0x07

struct drm_virtgpu_3d_box
{
	unsigned int x, y, z, w, h, d;
};

struct drm_virtgpu_3d_transfer
{
	unsigned int bo_handle;
	struct drm_virtgpu_3d_box box;
	unsigned int level, offset, stride, layer_stride;
};

#define DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST \
	_IOWR(DRM_IOCTL_BASE, DRM_COMMAND_BASE + DRM_VIRTGPU_TRANSFER_FROM_HOST, \
	      struct drm_virtgpu_3d_transfer)
#define DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST \
	_IOWR(DRM_IOCTL_BASE, DRM_COMMAND_BASE + DRM_VIRTGPU_TRANSFER_TO_HOST, \
	      struct drm_virtgpu_3d_transfer)

static void virtgpu_fill_box(struct drm_virtgpu_3d_transfer *t, unsigned int handle)
{
	t->bo_handle = handle;
	t->box.w = 64;
	t->box.h = 64;
	t->box.d = 1;
}

/*
 * 2D: TRANSFER_FROM_HOST is ENOSYS (Linux virtio_gpu_transfer_from_host_ioctl()).
 * TRANSFER_TO_HOST still copies a 2D resource. Unknown handle ENOENT.
 */
int drm_virtgpu_xfer(void)
{
	struct drm_virtgpu_resource_create rc = { 0 };
	struct drm_virtgpu_3d_transfer t = { 0 };
	struct drm_gem_close gclose = { 0 };
	long fd = drm_open_virtio_2d();

	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	virtgpu_fill_texture(&rc);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &rc), 0);

	virtgpu_fill_box(&t, rc.bo_handle);
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &t), ENOSYS);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &t), 0);
	t.bo_handle = 0x7fffffff;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &t), ENOENT);

	gclose.handle = rc.bo_handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_GEM_CLOSE, &gclose), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * 3D: write a pixel, TRANSFER_TO_HOST, clear the mapping, TRANSFER_FROM_HOST,
 * read the same pixel. stride on a non-blob is EINVAL. Unknown handle ENOENT.
 */
int drm_virtgpu_xfer3d(void)
{
	struct drm_virtgpu_getparam p = { 0 };
	struct drm_virtgpu_resource_create rc = { 0 };
	struct drm_virtgpu_resource_info info = { 0 };
	struct drm_virtgpu_map map = { 0 };
	struct drm_virtgpu_3d_transfer t = { 0 };
	struct drm_gem_close gclose = { 0 };
	unsigned int *px;
	int value = -1;
	long fd = drm_open_virtio_render();
	long r;

	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	p.param = VIRTGPU_PARAM_3D_FEATURES;
	p.value = (unsigned long)&value;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GETPARAM, &p), 0);
	if (value == 0)
	{
		EXPECT(S1(SYS_close, fd), 0);
		return CONF_TCONF;
	}

	virtgpu_fill_texture(&rc);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &rc), 0);
	info.bo_handle = rc.bo_handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &info), 0);
	map.handle = rc.bo_handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_MAP, &map), 0);
	r = S6(SYS_mmap, 0, info.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
	CHECK(r > 0);
	px = (unsigned int *)r;
	px[0] = 0xaabbccdd;

	virtgpu_fill_box(&t, rc.bo_handle);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &t), 0);
	px[0] = 0;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &t), 0);
	CHECK(px[0] == 0xaabbccdd);

	t.stride = 256;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &t), EINVAL);
	t.stride = 0;
	t.bo_handle = 0x7fffffff;
	EXPECT_ERR(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &t), ENOENT);

	EXPECT(S2(SYS_munmap, px, info.size), 0);
	gclose.handle = rc.bo_handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_GEM_CLOSE, &gclose), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* The render node of a 3D virtio-gpu; -ENOENT when there is none or it is 2D. */
static long drm_open_virtio_3d(void)
{
	struct drm_virtgpu_getparam p = { 0 };
	int value = 0;
	long fd = drm_open_virtio_render();

	if (fd < 0)
		return fd;
	p.param = VIRTGPU_PARAM_3D_FEATURES;
	p.value = (unsigned long)&value;
	S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GETPARAM, &p);
	if (value != 0)
		return fd;
	S1(SYS_close, fd);
	return -ENOENT;
}

/*
 * A buffer of one file imported by another with PRIME belongs to the second
 * one's 3D context too (Linux virtio_gpu_gem_object_open()): the host takes
 * its commands on it, also when the file that made it is gone. It is how a
 * GL client shows its pixels in the X server or a compositor.
 */
int drm_virtgpu_prime3d(void)
{
	struct drm_virtgpu_resource_create rc = { 0 };
	struct drm_virtgpu_resource_info info = { 0 };
	struct drm_virtgpu_map map = { 0 };
	struct drm_virtgpu_3d_transfer t = { 0 };
	struct drm_prime_handle prime = { 0 };
	struct drm_gem_close gclose = { 0 };
	unsigned int *px;
	long other;
	long r;
	long fd = drm_open_virtio_3d();

	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	OK(other, drm_open_virtio_3d());

	virtgpu_fill_texture(&rc);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &rc), 0);
	map.handle = rc.bo_handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_MAP, &map), 0);
	r = S6(SYS_mmap, 0, rc.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
	CHECK(r > 0);
	px = (unsigned int *)r;
	px[0] = 0x11223344;
	virtgpu_fill_box(&t, rc.bo_handle);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &t), 0);

	prime.handle = rc.bo_handle;
	prime.flags = O_CLOEXEC | O_RDWR;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime), 0);
	prime.handle = 0;
	EXPECT(S3(SYS_ioctl, other, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime), 0);
	EXPECT(S1(SYS_close, prime.fd), 0);
	info.bo_handle = prime.handle;
	EXPECT(S3(SYS_ioctl, other, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &info), 0);
	CHECK(info.res_handle == rc.res_handle);

	px[0] = 0;
	virtgpu_fill_box(&t, prime.handle);
	EXPECT(S3(SYS_ioctl, other, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &t), 0);
	CHECK(px[0] == 0x11223344);

	/* The maker's handle and context go; the importer's stay. */
	gclose.handle = rc.bo_handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_GEM_CLOSE, &gclose), 0);
	EXPECT(S1(SYS_close, fd), 0);
	px[0] = 0;
	EXPECT(S3(SYS_ioctl, other, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &t), 0);
	CHECK(px[0] == 0x11223344);

	EXPECT(S2(SYS_munmap, px, rc.size), 0);
	EXPECT(S1(SYS_close, other), 0);
	return CONF_PASS;
}

#define SYNC_IOC_MAGIC '>'

struct sync_merge_data
{
	char name[32];
	int fd2;
	int fence;
	unsigned int flags;
	unsigned int pad;
};

#define SYNC_IOC_MERGE _IOWR(SYNC_IOC_MAGIC, 3, struct sync_merge_data)

/*
 * SYNC_IOC_MERGE that cannot write its answer leaves no descriptor behind:
 * Linux sync_file_ioctl_merge() installs it after copy_to_user().
 */
int drm_virtgpu_sync_merge(void)
{
	struct drm_virtgpu_execbuffer eb = { 0 };
	struct sync_merge_data *m;
	long before;
	long after;
	long r;
	long fd = drm_open_virtio_3d();

	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	eb.flags = VIRTGPU_EXECBUF_FENCE_FD_OUT;
	eb.fence_fd = -1;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), 0);
	CHECK(eb.fence_fd >= 0);
	r = S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(r > 0);
	m = (struct sync_merge_data *)r;
	m->fd2 = eb.fence_fd;
	EXPECT(S3(SYS_ioctl, eb.fence_fd, SYNC_IOC_MERGE, m), 0);
	CHECK(m->fence >= 0 && m->fence != eb.fence_fd);
	EXPECT(S1(SYS_close, m->fence), 0);

	OK(before, S1(SYS_dup, fd));
	EXPECT(S1(SYS_close, before), 0);
	EXPECT(S3(SYS_mprotect, m, 4096, PROT_READ), 0);
	EXPECT_ERR(S3(SYS_ioctl, eb.fence_fd, SYNC_IOC_MERGE, m), EFAULT);
	OK(after, S1(SYS_dup, fd));
	CHECK(after == before);

	EXPECT(S1(SYS_close, after), 0);
	EXPECT(S2(SYS_munmap, m, 4096), 0);
	EXPECT(S1(SYS_close, eb.fence_fd), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

#define CAPSET_RACE_MS 400

/*
 * GET_CAPS of VIRGL, version 1 or, with @turns, 0 and 1 in turns, which
 * makes the kernel replace the blob it keeps: every one is @want. It
 * goes over the edge of two pages that are not there yet, so the kernel
 * sleeps or faults in the middle of its copy.
 */
static int virtgpu_capset_loop(long fd, const unsigned char *want, unsigned int size,
			       unsigned int turns)
{
	struct drm_virtgpu_get_caps c = { 0 };
	unsigned char *blob;
	long end = rt_now_ms() + CAPSET_RACE_MS;
	long pages = S6(SYS_mmap, 0, 8192, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (pages <= 0)
		return 0;
	blob = (unsigned char *)pages + 4096 - size / 2;
	c.cap_set_id = VIRTGPU_DRM_CAPSET_VIRGL;
	c.addr = (unsigned long)blob;
	c.size = size;
	while (rt_now_ms() < end)
	{
		c.cap_set_ver = turns ? c.cap_set_ver ^ 1 : 1;
		if (S3(SYS_madvise, pages, 8192, MADV_DONTNEED) != 0 ||
		    S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &c) != 0 ||
		    !rt_memeq(blob, want, size))
			return 0;
	}
	return S2(SYS_munmap, pages, 8192) == 0;
}

/*
 * Processes that ask for different versions of one capset at once each get
 * a whole blob: the kernel keeps the last one, and replacing it takes
 * nothing from a request that is reading it.
 */
int drm_virtgpu_capset_race(void)
{
	unsigned char want[308];
	struct drm_virtgpu_get_caps c = { 0 };
	long pids[3];
	int status;
	int ok;
	unsigned int i;
	long fd = drm_open_virtio_3d();

	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	c.cap_set_id = VIRTGPU_DRM_CAPSET_VIRGL;
	c.cap_set_ver = 1;
	c.addr = (unsigned long)want;
	c.size = sizeof(want);
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &c), 0);
	for (i = 0; i < 3; i++)
	{
		OK(pids[i], rt_fork());
		if (pids[i] == 0)
			rt_exit(virtgpu_capset_loop(fd, want, sizeof(want), i == 0) ? 0 : 1);
	}
	ok = virtgpu_capset_loop(fd, want, sizeof(want), 0);
	for (i = 0; i < 3; i++)
	{
		EXPECT(S4(SYS_wait4, pids[i], &status, 0, 0), pids[i]);
		ok = ok && status == 0;
	}
	CHECK(ok);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* The file @name of the connector directory @dir in @buf: its length. */
static long connector_read(const char *dir, const char *name, char *buf, size_t cap)
{
	char path[96] = "/sys/class/drm/";
	long fd;
	long n;

	rt_cat(path, sizeof(path), dir);
	rt_cat(path, sizeof(path), "/");
	rt_cat(path, sizeof(path), name);
	fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC, 0);
	if (fd < 0)
		return fd;
	n = S3(SYS_read, fd, buf, cap - 1);
	S1(SYS_close, fd);
	buf[n > 0 ? n : 0] = 0;
	return n;
}

static int connector_is(const char *dir, const char *name, const char *want)
{
	char buf[256];

	return connector_read(dir, name, buf, sizeof(buf)) > 0 && rt_streq(buf, want);
}

static long connector_force(const char *dir, const char *word)
{
	char path[96] = "/sys/class/drm/";
	long fd;
	long n;

	rt_cat(path, sizeof(path), dir);
	rt_cat(path, sizeof(path), "/status");
	fd = S4(SYS_openat, AT_FDCWD, path, O_WRONLY | O_CLOEXEC, 0);
	if (fd < 0)
		return fd;
	n = S3(SYS_write, fd, word, rt_strlen(word));
	S1(SYS_close, fd);
	return n;
}

/* The EDID of @dir is whole blocks that sum 0. */
static int connector_edid_good(const char *dir)
{
	static char edid[2048];
	long n = connector_read(dir, "edid", edid, sizeof(edid));
	unsigned char sum = 0;
	long i;

	if (n < 128 || n % 128 || !rt_memeq(edid, "\0\xff\xff\xff\xff\xff\xff\0", 8))
		return 0;
	for (i = 0; i < n; i++)
		sum = (unsigned char)(sum + (unsigned char)edid[i]);
	return sum == 0 && n == (edid[126] + 1) * 128;
}

/* What sysfs says of connector @id of card @card is what its ioctls say. */
static int connector_same(long fd, int card, unsigned int id)
{
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_modeinfo modes[DRM_MODES];
	char dir[32] = "card";
	char text[32] = "";
	static char want[4096];
	static char got[4096];
	char devt[16] = "226:";
	unsigned int i;

	conn.connector_id = id;
	conn.count_modes = DRM_MODES;
	conn.modes_ptr = (unsigned long)modes;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn), 0);
	CHECK(conn.count_modes <= DRM_MODES);
	EXPECT(conn.connector_type, 15 /* Virtual */);
	rt_catn(dir, sizeof(dir), card);
	rt_cat(dir, sizeof(dir), "-Virtual-");
	rt_catn(dir, sizeof(dir), (long)conn.connector_type_id);

	CHECK(connector_is(dir, "status", conn.connection == DRM_MODE_CONNECTED
						  ? "connected\n" : "disconnected\n"));
	CHECK(connector_is(dir, "enabled", conn.encoder_id ? "enabled\n" : "disabled\n"));
	rt_catn(text, sizeof(text), (long)id);
	rt_cat(text, sizeof(text), "\n");
	CHECK(connector_is(dir, "connector_id", text));
	want[0] = 0;
	for (i = 0; i < conn.count_modes; i++)
	{
		rt_cat(want, sizeof(want), modes[i].name);
		rt_cat(want, sizeof(want), "\n");
	}
	CHECK(connector_read(dir, "modes", got, sizeof(got)) >= 0);
	CHECK(rt_streq(got, want));

	/* udev's view: below its card, with a type of its own and no node. */
	CHECK(connector_is(dir, "uevent", "DEVTYPE=drm_connector\n"));
	EXPECT(connector_read(dir, "dev", got, sizeof(got)), -ENOENT);
	rt_catn(devt, sizeof(devt), card);
	rt_cat(devt, sizeof(devt), "\n");
	CHECK(connector_is(dir, "device/dev", devt));
	/* QEMU gives a display that is there an EDID. */
	if (conn.connection == DRM_MODE_CONNECTED)
		CHECK(connector_edid_good(dir));
	return CONF_PASS;
}

/* /sys/class/drm/card<N>-<connector> (Linux drm_sysfs.c) of every card. */
int drm_connector_sysfs(void)
{
	int seen = 0;
	int card;

	for (card = 0; card < 4; card++)
	{
		struct drm_mode_card_res res = { 0 };
		unsigned int crtcs[4], connectors[4], encoders[4];
		char path[32] = "/dev/dri/card";
		unsigned int i;
		long fd;

		rt_catn(path, sizeof(path), card);
		fd = S4(SYS_openat, AT_FDCWD, path, O_RDWR | O_CLOEXEC, 0);
		if (fd == -ENOENT)
			continue;
		CHECK(fd >= 0);
		res.count_crtcs = res.count_connectors = res.count_encoders = 4;
		res.crtc_id_ptr = (unsigned long)crtcs;
		res.connector_id_ptr = (unsigned long)connectors;
		res.encoder_id_ptr = (unsigned long)encoders;
		EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETRESOURCES, &res), 0);
		for (i = 0; i < res.count_connectors && i < 4; i++)
		{
			int rc = connector_same(fd, card, connectors[i]);

			if (rc != CONF_PASS)
				return rc;
			seen++;
		}
		EXPECT(S1(SYS_close, fd), 0);
	}
	return seen ? CONF_PASS : CONF_TCONF;
}

static int connector_states(long fd, long nl, const char *dir)
{
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_create_dumb create = { 0 };
	struct drm_mode_fb_cmd fb = { 0 };
	struct drm_mode_crtc set = { 0 };
	struct drm_mode_modeinfo mode;
	unsigned int crtcs[4], connectors[4], encoders[4];
	char buf[64];

	res.count_crtcs = res.count_connectors = res.count_encoders = 4;
	res.crtc_id_ptr = (unsigned long)crtcs;
	res.connector_id_ptr = (unsigned long)connectors;
	res.encoder_id_ptr = (unsigned long)encoders;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_GETRESOURCES, &res), 0);
	conn.connector_id = connectors[0];
	EXPECT(drm_get_connector(fd, &conn, &mode), 0);

	/* A CRTC on it or not. */
	EXPECT(drm_crtc_off(fd, crtcs[0]), 0);
	CHECK(connector_is(dir, "enabled", "disabled\n"));
	CHECK(connector_is(dir, "dpms", "Off\n"));
	create.width = mode.hdisplay;
	create.height = mode.vdisplay;
	create.bpp = 32;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_CREATE_DUMB, &create), 0);
	fb.width = mode.hdisplay;
	fb.height = mode.vdisplay;
	fb.pitch = create.pitch;
	fb.bpp = 32;
	fb.depth = 24;
	fb.handle = create.handle;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_ADDFB, &fb), 0);
	set.crtc_id = crtcs[0];
	set.fb_id = fb.fb_id;
	set.set_connectors_ptr = (unsigned long)connectors;
	set.count_connectors = 1;
	set.mode = mode;
	set.mode_valid = 1;
	EXPECT(S3(SYS_ioctl, fd, DRM_IOCTL_MODE_SETCRTC, &set), 0);
	CHECK(connector_is(dir, "enabled", "enabled\n"));
	CHECK(connector_is(dir, "dpms", "On\n"));

	/* status takes the word of the user, and says so to udev. */
	EXPECT(connector_force(dir, "maybe"), -EINVAL);
	EXPECT(connector_force(dir, "off\n"), 4);
	CHECK(drm_wait_hotplug(nl));
	CHECK(connector_is(dir, "status", "disconnected\n"));
	EXPECT(connector_read(dir, "modes", buf, sizeof(buf)), 0);
	conn.count_encoders = conn.count_props = 0;
	EXPECT(drm_get_connector(fd, &conn, &mode), 0);
	CHECK(conn.connection != DRM_MODE_CONNECTED && conn.count_modes == 0);
	EXPECT(connector_force(dir, "on"), 2);
	CHECK(drm_wait_hotplug(nl));
	CHECK(connector_is(dir, "status", "connected\n"));
	EXPECT(connector_force(dir, "detect"), 6);
	CHECK(connector_is(dir, "status", "connected\n"));
	conn.count_encoders = conn.count_props = 0;
	EXPECT(drm_get_connector(fd, &conn, &mode), 0);
	CHECK(conn.count_modes >= 1 && mode.hdisplay == set.mode.hdisplay);
	return CONF_PASS;
}

/* The files of a connector follow what happens to it. */
int drm_connector_sysfs_changes(void)
{
	struct
	{
		unsigned short family;
		unsigned short pad;
		unsigned int pid;
		unsigned int groups;
	} addr = { AF_NETLINK, 0, 0, UEVENT_KERNEL_GROUP };
	const char *dir = "card0-Virtual-1";
	long fd = S4(SYS_openat, AT_FDCWD, "/dev/dri/card0", O_RDWR | O_CLOEXEC, 0);
	long nl;
	int rc;

	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	OK(nl, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT_));
	EXPECT(S3(SYS_bind, nl, &addr, sizeof(addr)), 0);
	rc = connector_states(fd, nl, dir);
	/* As it was, for the cases that follow. */
	(void)connector_force(dir, "detect");
	EXPECT(S1(SYS_close, nl), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return rc;
}

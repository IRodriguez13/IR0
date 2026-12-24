/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fb.h
 * Description: Framebuffer class (Linux fbdev shape): struct fb_info plus
 * struct fb_ops. Drivers register through register_framebuffer(); the
 * console, /dev/fb0, mmap and boot reach a screen only through this API.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <ir0/mm.h>

struct device;

#define FBIOGET_VSCREENINFO 0x4600  /* Linux uapi/fb.h */
#define FBIOPUT_VSCREENINFO 0x4601
#define FBIOGET_FSCREENINFO 0x4602
#define FBIOGETCMAP         0x4604
#define FBIOPUTCMAP         0x4605
#define FBIOPAN_DISPLAY     0x4606
#define FBIOBLANK           0x4611

/* Linux uapi/linux/fb.h */
struct fb_bitfield {
    uint32_t offset;
    uint32_t length;
    uint32_t msb_right;
};

struct fb_var_screeninfo {
    uint32_t xres;           /* visible resolution */
    uint32_t yres;
    uint32_t xres_virtual;
    uint32_t yres_virtual;
    uint32_t xoffset;
    uint32_t yoffset;
    uint32_t bits_per_pixel;
    uint32_t grayscale;
    struct fb_bitfield red;
    struct fb_bitfield green;
    struct fb_bitfield blue;
    struct fb_bitfield transp;
    uint32_t nonstd;
    uint32_t activate;
    uint32_t height;
    uint32_t width;
    uint32_t accel_flags;
    uint32_t pixclock;
    uint32_t left_margin;
    uint32_t right_margin;
    uint32_t upper_margin;
    uint32_t lower_margin;
    uint32_t hsync_len;
    uint32_t vsync_len;
    uint32_t sync;
    uint32_t vmode;
    uint32_t rotate;
    uint32_t colorspace;
    uint32_t reserved[4];
};

/* Linux fb_fix_screeninfo (for mmap: line_length, smem_len) */
struct fb_fix_screeninfo {
    char id[16];
    unsigned long smem_start;
    uint32_t smem_len;
    uint32_t type;
    uint32_t type_aux;
    uint32_t visual;
    uint16_t xpanstep;
    uint16_t ypanstep;
    uint16_t ywrapstep;
    uint32_t line_length;
    unsigned long mmio_start;
    uint32_t mmio_len;
    uint32_t accel;
    uint16_t capabilities;
    uint16_t reserved[2];
};

#define FB_TYPE_PACKED_PIXELS 0
#define FB_TYPE_TEXT 3
#define FB_AUX_TEXT_CGA 1
#define FB_VISUAL_TRUECOLOR 2
#define FB_ACCEL_NONE 0

/* Maximum number of registered framebuffers (/dev/fb0 is node 0). */
#define FB_MAX 2

/* fb_info.flags: feature flags. */
#define FBINFO_VIRTFB 0x0004u	/* screen is system RAM: nothing to map */
/* Firmware's screen (VBE, EFI GOP): a real driver of the GPU replaces it. */
#define FBINFO_MISC_FIRMWARE 0x0008u

struct fb_info;
struct mmap_region;

/*
 * Deferred I/O (Linux struct fb_deferred_io): the screen is system RAM a
 * device copies from. Writes, by mmap(2) or by the kernel, mark pages;
 * every @delay the pages written since go to @deferred_io.
 */
struct fb_deferred_io
{
	unsigned int delay;		/* milliseconds between flushes */
	/* Show the pages [@first, @last] of the screen. Process context. */
	void (*deferred_io)(struct fb_info *info, uint64_t first, uint64_t last);
};

/*
 * Every operation is optional. NULL keeps the fixed-mode behaviour of Linux
 * efifb/simplefb: FBIOPUT_VSCREENINFO keeps the mode, FBIOPAN_DISPLAY and
 * FBIOBLANK succeed.
 */
struct fb_ops
{
	int (*fb_check_var)(struct fb_var_screeninfo *var, struct fb_info *info);
	int (*fb_pan_display)(struct fb_var_screeninfo *var,
			      struct fb_info *info);
	int (*fb_blank)(int blank, struct fb_info *info);
	/* Fill pseudo_palette[regno] from 16-bit components (truecolor). */
	int (*fb_setcolreg)(unsigned int regno, unsigned int red,
			    unsigned int green, unsigned int blue,
			    unsigned int transp, struct fb_info *info);
	/* mmap(2) of /dev/fbN; NULL maps screen_phys write-combining. */
	int (*fb_mmap)(struct fb_info *info, struct mmap_region *vma);
};

struct fb_info
{
	int node;			/* set by register_framebuffer() */
	unsigned int flags;		/* FBINFO_* */
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;	/* fix.smem_len: low 32 bits of size */
	uint8_t *screen_base;		/* kernel virtual address */
	uint64_t screen_phys;
	uint64_t screen_size;		/* bytes, page aligned */
	uint32_t pseudo_palette[16];	/* console colours, see fb_setcolreg */
	const struct fb_ops *fbops;
	/* The screen's device (Linux fb_info->device); NULL: a virtual one. */
	struct device *device;
	struct device *dev;		/* /sys/class/graphics/fbN */
	void *par;			/* the driver's */
	/* FBINFO_VIRTFB: the frame of each page of the screen. */
	const uintptr_t *pages;
	struct fb_deferred_io *fbdefio;
	uint64_t damage_first;		/* pages written, under fb_damage_lock */
	uint64_t damage_last;
};

/* Registration. Registering the same info again keeps its node. */
int register_framebuffer(struct fb_info *info);
void unregister_framebuffer(struct fb_info *info);
/*
 * Who follows screens coming and going (Linux fb_notifier with
 * FB_EVENT_FB_REGISTERED/UNREGISTERED): the console.
 */
struct fb_client
{
	void (*registered)(struct fb_info *info);
	void (*unregistered)(struct fb_info *info);
};

int fb_register_client(const struct fb_client *client);

/*
 * A GPU driver takes the display over: firmware screens go (Linux
 * aperture_remove_conflicting_devices()), the console leaves them.
 */
void remove_conflicting_framebuffers(void);

/*
 * Deferred I/O of @info (info->fbdefio set): start it before registering;
 * fb_deferred_io_mmap() is the fb_mmap of such a screen. Any write to the
 * screen by the kernel reports itself with fb_damage_range().
 */
int fb_deferred_io_init(struct fb_info *info);
int fb_deferred_io_mmap(struct fb_info *info, struct mmap_region *vma);
void fb_damage_range(struct fb_info *info, uint64_t offset, uint64_t len);
struct fb_info *registered_fb(int node);

/* Boot: run the platform's framebuffer drivers until one finds a screen. */
int fb_probe_drivers(void);

/*
 * The node as /dev/fbN serves it: a packed-pixel screen of at least 320x200
 * with a line length and memory. NULL otherwise (no screen, VGA text).
 */
struct fb_info *fb_open(int node);

/* Copy into screen memory at @offset; clipped at the end, 0 past it. */
int64_t fb_write(struct fb_info *info, const void *buf, size_t count,
		 size_t offset);

/* FBIO* requests on /dev/fbN; @arg is a user pointer. */
int64_t fb_ioctl(struct fb_info *info, uint64_t cmd, void *arg);

/* /dev/fb0. */
struct file_operations;
extern const struct file_operations fb_fops;

/* Ask the driver for the 16 console colours (pseudo_palette); 0 or -errno. */
int fb_set_console_palette(struct fb_info *info, const uint8_t rgb[16][3]);


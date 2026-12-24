/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: vbe.c
 * Description: Boot framebuffer driver of the fb class.
 */

/*
 * Firmware framebuffer: the linear screen the boot snapshot describes (VBE
 * through Multiboot on x86-64, the DTB simple-framebuffer on ARM64; Linux
 * vesafb/efifb/simplefb). It registers one fixed-mode struct fb_info.
 * Reference: https://wiki.osdev.org/VESA_Video_Modes
 * Multiboot framebuffer: https://wiki.osdev.org/Multiboot
 */
#include <stdint.h>
#include <stdbool.h>
#include <ir0/device.h>
#include <ir0/fb.h>
#include <ir0/boot_memory.h>
#include <string.h>
#include <ir0/kmem.h>
#include <ir0/resource_registry.h>
#include <ir0/errno.h>
#include <ir0/io.h>
#include <ir0/ktm/klog.h>
#include <config.h>
#include "fb_drivers.h"

/*
 * Largest framebuffer accepted from firmware. 8K at 32 bpp is ~127 MiB; a
 * bigger descriptor is corrupt and would make us map unrelated memory.
 */
#define VBE_FB_MAX_SIZE (512ULL * 1024ULL * 1024ULL)

/*
 * Firmware pixel layout, kept for the console palette: red_pos, red_size,
 * green_pos, green_size, blue_pos, blue_size.
 */
static struct
{
    uint8_t fb_type;
    uint8_t color_info[6];
} vbe_layout;

static int vbe_setcolreg(unsigned int regno, unsigned int red,
                         unsigned int green, unsigned int blue,
                         unsigned int transp, struct fb_info *info);

static const struct fb_ops vbe_fb_ops = {
    .fb_setcolreg = vbe_setcolreg,
};

/*
 * The firmware's linear screen is the platform device Linux's sysfb makes
 * of it on every architecture (simplefb, simpledrm).
 */
static struct platform_device sysfb_device = { .name = "simple-framebuffer", .id = 0 };

static struct fb_info vbe_fb = {
    .flags = FBINFO_MISC_FIRMWARE,
    .fbops = &vbe_fb_ops,
    .device = &sysfb_device.dev,
};

/*
 * The mode as FBIOGET_VSCREENINFO reports it. The default layout matches
 * the console palette's BGR888 with alpha in the high byte (common
 * QEMU/PC framebuffer layout).
 */
static void vbe_fill_var(struct fb_var_screeninfo *var, uint32_t w,
                         uint32_t h, uint32_t bpp)
{
    memset(var, 0, sizeof(*var));
    var->xres = w;
    var->yres = h;
    var->xres_virtual = w;
    var->yres_virtual = h;
    var->bits_per_pixel = bpp;
    if (bpp == 32 || bpp == 24)
    {
        var->red.offset = 16;
        var->red.length = 8;
        var->green.offset = 8;
        var->green.length = 8;
        var->blue.offset = 0;
        var->blue.length = 8;
        if (bpp == 32)
        {
            var->transp.offset = 24;
            var->transp.length = 8;
        }
    }
    else if (bpp == 16)
    {
        var->red.offset = 11;
        var->red.length = 5;
        var->green.offset = 5;
        var->green.length = 6;
        var->blue.offset = 0;
        var->blue.length = 5;
    }
}

/*
 * vbe_setup - Describe the boot snapshot framebuffer in vbe_fb
 * @bfb: Firmware framebuffer in neutral form (filled by the ISA boot port
 *       from Multiboot on x86-64 or the DTB on ARM64).
 * @reason: 0, or why it was refused (1=no descriptor, 2=no framebuffer,
 *          3=bad geometry or range, 4=map_fail).
 *
 * A refused descriptor leaves vbe_fb as it was.
 */
static int vbe_setup(const struct ir0_boot_framebuffer *bfb, int *reason)
{
    *reason = 0;
    if (!bfb)
    {
        *reason = 1;
        return -1;
    }

    if (bfb->width == 0)
    {
        *reason = 2;
        return -1;
    }

    uint64_t fb_phys = bfb->base;
    uint32_t pitch = bfb->pitch;
    uint32_t w = bfb->width;
    uint32_t h = bfb->height;
    uint8_t bpp = bfb->bpp;
    uint64_t fb_size;
    uint64_t fb_end;
    uint8_t *fb;

    if (w == 0 || h == 0 || bpp == 0)
    {
        *reason = 3;
        return -1;
    }

    /*
     * Size the mapping in 64 bits: pitch * h and base + size used to wrap
     * in 32 bits, which skipped the mapping or mapped the wrong frames.
     */
    fb_size = (uint64_t)pitch * h;
    if ((uint64_t)pitch * 8U < (uint64_t)w * bpp || fb_size > VBE_FB_MAX_SIZE)
    {
        *reason = 3;
        return -1;
    }
    if (fb_size < 4096)
        fb_size = 4096;
    fb_size = (fb_size + 4095U) & ~4095ULL;
    fb_end = fb_phys + fb_size;
    if (fb_end < fb_phys || (uint64_t)(uintptr_t)(fb_end - 1U) != fb_end - 1U)
    {
        *reason = 3;
        return -1;
    }

    fb = ioremap_wc((uintptr_t)fb_phys, (size_t)fb_size);
    if (!fb)
    {
        *reason = 4;  /* the framebuffer could not be mapped */
        return -1;
    }

    vbe_fill_var(&vbe_fb.var, w, h, bpp);
    memset(&vbe_fb.fix, 0, sizeof(vbe_fb.fix));
    strncpy(vbe_fb.fix.id, "IR0 FB", sizeof(vbe_fb.fix.id) - 1);
    vbe_fb.fix.smem_start = (unsigned long)fb_phys;
    /*
     * smem_len is 32-bit in the Linux ABI; the framebuffer is capped at
     * 512 MiB, so the size always fits.
     */
    vbe_fb.fix.smem_len = (uint32_t)fb_size;
    vbe_fb.fix.type = FB_TYPE_PACKED_PIXELS;
    vbe_fb.fix.visual = FB_VISUAL_TRUECOLOR;
    vbe_fb.fix.line_length = pitch;
    vbe_fb.fix.accel = FB_ACCEL_NONE;
    vbe_fb.screen_base = fb;
    vbe_fb.screen_phys = fb_phys;
    vbe_fb.screen_size = fb_size;
    vbe_layout.fb_type = bfb->type;
    vbe_layout.color_info[0] = bfb->red_pos;
    vbe_layout.color_info[1] = bfb->red_size;
    vbe_layout.color_info[2] = bfb->green_pos;
    vbe_layout.color_info[3] = bfb->green_size;
    vbe_layout.color_info[4] = bfb->blue_pos;
    vbe_layout.color_info[5] = bfb->blue_size;

    resource_register_mmio(fb_phys, fb_end - 1U, "vbe_fb");

    return 0;
}

static int vbe_probe(void)
{
    const struct ir0_boot_snapshot *snapshot = boot_memory_snapshot();
    int reason;

    if (vbe_setup(snapshot ? &snapshot->framebuffer : NULL, &reason) != 0)
    {
#if DEBUG_BOOT
        klog_info_fmt("BOOT", "vbe: no boot framebuffer, reason=%u",
                      (unsigned)reason);
#endif
        return -ENODEV;
    }
    if (platform_device_register(&sysfb_device) != 0)
        vbe_fb.device = NULL;
    return register_framebuffer(&vbe_fb);
}

const struct fb_driver vbe_fb_driver = {
    .name = "vbe",
    .probe = vbe_probe,
};

/*
 * vbe_rgb_to_pixel - Convert R,G,B to framebuffer format.
 * Uses the firmware RGB field layout when valid; otherwise BGR (0xBBGGRR) which is
 * common on PC/QEMU/VirtualBox.
 */
static uint32_t vbe_rgb_to_pixel(const struct fb_info *info, uint8_t r,
                                 uint8_t g, uint8_t b)
{
    if (info->var.bits_per_pixel != 32)
    {
        return 0xFF000000U | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
    }

    if (vbe_layout.fb_type != IR0_BOOT_FB_TYPE_RGB)
    {
        return 0xFF000000U | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
    }

    uint8_t rp = vbe_layout.color_info[0];
    uint8_t rs = vbe_layout.color_info[1];
    uint8_t gp = vbe_layout.color_info[2];
    uint8_t gs = vbe_layout.color_info[3];
    uint8_t bp = vbe_layout.color_info[4];
    uint8_t bs = vbe_layout.color_info[5];

    /* If color_info is all zeros, use BGR (common on PC) */
    if (rp == 0 && gp == 0 && bp == 0)
    {
        return 0xFF000000U | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
    }

    if (rs == 0)
        rs = 8;
    if (gs == 0)
        gs = 8;
    if (bs == 0)
        bs = 8;

    uint32_t rv = (uint32_t)r >> (8 - rs);
    uint32_t gv = (uint32_t)g >> (8 - gs);
    uint32_t bv = (uint32_t)b >> (8 - bs);

    return (rv << rp) | (gv << gp) | (bv << bp);
}

static int vbe_setcolreg(unsigned int regno, unsigned int red,
                         unsigned int green, unsigned int blue,
                         unsigned int transp, struct fb_info *info)
{
    (void)transp;
    if (regno >= 16)
        return -EINVAL;
    info->pseudo_palette[regno] = vbe_rgb_to_pixel(info, (uint8_t)(red >> 8),
                                                   (uint8_t)(green >> 8),
                                                   (uint8_t)(blue >> 8));
    return 0;
}

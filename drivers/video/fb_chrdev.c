/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fb_chrdev.c
 * Description: FBIO* requests of the framebuffer class (Linux
 * drivers/video/fbdev/core/fb_chrdev.c), on the registered fb_info.
 */

#include <ir0/fb.h>
#include <ir0/errno.h>
#include <ir0/copy_user.h>
#include <ir0/file.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/vma.h>
#include <string.h>

int64_t fb_ioctl(struct fb_info *info, uint64_t cmd, void *arg)
{
	const struct fb_ops *ops;

	if (!info)
		return -ENODEV;
	ops = info->fbops;
	if (cmd == FBIOGET_VSCREENINFO)
	{
		if (copy_to_user(arg, &info->var, sizeof(info->var)) != 0)
			return -EFAULT;
		return 0;
	}
	/*
	 * Without fb_check_var the mode is fixed: like Linux fb_set_var() on
	 * efifb or simplefb, FBIOPUT_VSCREENINFO keeps the current mode and
	 * succeeds; FBIOGET_* keep reporting it.
	 */
	if (cmd == FBIOPUT_VSCREENINFO)
	{
		struct fb_var_screeninfo var;

		if (copy_from_user(&var, arg, sizeof(var)) != 0)
			return -EFAULT;
		if (ops && ops->fb_check_var)
			return ops->fb_check_var(&var, info);
		return 0;
	}
	if (cmd == FBIOGET_FSCREENINFO)
	{
		struct fb_fix_screeninfo fix = info->fix;

		/*
		 * IR0 mmap(/dev/fb0) maps the screen at offset 0 of the returned
		 * VA (see sys_mmap fb path). Clients locate the pixels at
		 *   mmap_base + (smem_start % pagesize),
		 * so smem_start must agree with that mapping: report 0. Linux
		 * reports the physical address and maps from its page instead;
		 * IR0 diverges until mmap(/dev/fb0) does the same.
		 */
		fix.smem_start = 0;
		if (copy_to_user(arg, &fix, sizeof(fix)) != 0)
			return -EFAULT;
		return 0;
	}
	if (cmd == FBIOPAN_DISPLAY)
	{
		/* No hardware pan without fb_pan_display: succeed (KDrive). */
		return 0;
	}
	if (cmd == FBIOBLANK)
	{
		if (ops && ops->fb_blank)
			return ops->fb_blank((int)(uintptr_t)arg, info);
		return 0;
	}
	/*
	 * Colormap put/get: a TrueColor framebuffer has no hardware palette;
	 * accept the call as Linux drivers with a pseudo palette do.
	 */
	if (cmd == FBIOPUTCMAP || cmd == FBIOGETCMAP)
		return 0;
	return -ENOTTY;
}

/*
 * A device is registered once, at boot, and its geometry never changes:
 * nothing here needs a lock. Two writers of one pixel race as on Linux.
 */
static int fb_chr_open(struct file *f)
{
	f->private_data = fb_open(0);
	return f->private_data ? 0 : -ENODEV;
}

/* @count bytes between the screen, at @pos, and the user. */
static int64_t fb_chr_copy(struct fb_info *info, void *buf, size_t count,
			   uint64_t pos, int write)
{
	uint8_t bounce[512];
	size_t done = 0;

	if (count > info->screen_size - pos)
		count = (size_t)(info->screen_size - pos);
	while (done < count)
	{
		uint8_t *user = (uint8_t *)buf + done;
		size_t n = count - done;

		if (n > sizeof(bounce))
			n = sizeof(bounce);
		if (write)
		{
			if (copy_from_user(bounce, user, n) != 0)
				break;
			(void)fb_write(info, bounce, n, (size_t)(pos + done));
		}
		else
		{
			memcpy(bounce, info->screen_base + pos + done, n);
			if (copy_to_user(user, bounce, n) != 0)
				break;
		}
		done += n;
		if (done % PAGE_SIZE_4KB == 0 && done < count)
		{
			if (signal_pending(process_get_current()))
				break;
			cond_resched();
		}
	}
	return done || !count ? (int64_t)done : -EFAULT;
}

static int64_t fb_chr_pread(struct file *f, void *buf, size_t count,
			    uint64_t pos)
{
	struct fb_info *info = f->private_data;

	if (!info->screen_base)
		return -ENODEV;
	if (pos >= info->screen_size)
		return 0;
	return fb_chr_copy(info, buf, count, pos, 0);
}

static int64_t fb_chr_pwrite(struct file *f, const void *buf, size_t count,
			     uint64_t pos)
{
	struct fb_info *info = f->private_data;

	if (!info->screen_base)
		return -ENODEV;
	if (pos > info->screen_size)
		return -EFBIG;
	if (count == 0)
		return 0;
	if (pos == info->screen_size)
		return -ENOSPC;
	return fb_chr_copy(info, (void *)(uintptr_t)buf, count, pos, 1);
}

static int64_t fb_chr_ioctl(struct file *f, uint32_t request, void *arg)
{
	return fb_ioctl(f->private_data, request, arg);
}

/* Linux default_llseek(): the inode of a device has size 0. */
static int64_t fb_chr_llseek(struct file *f, off_t offset, int whence)
{
	int64_t ret;

	mutex_lock(&f->f_pos_lock);
	ret = file_seek(f, 0, offset, whence);
	mutex_unlock(&f->f_pos_lock);
	return ret;
}

/* Linux fb_mmap(): the screen from its offset on, mapped write-combining. */
static int fb_chr_mmap(struct file *f, struct mmap_region *vma)
{
	struct fb_info *info = f->private_data;
	uint64_t pages = (info->screen_size + PAGE_SIZE_4KB - 1) / PAGE_SIZE_4KB;

	if (info->fbops && info->fbops->fb_mmap)
		return info->fbops->fb_mmap(info, vma);
	if (!info->screen_phys)
		return -ENODEV;
	if (vma->pgoff > pages || vma->length / PAGE_SIZE_4KB > pages - vma->pgoff)
		return -EINVAL;
	return remap_pfn_range(vma, info->screen_phys + vma->pgoff * PAGE_SIZE_4KB,
			       PAGE_WRITECOMBINE);
}

const struct file_operations fb_fops = {
	.type = FILE_DEVFS,
	.name = "fb",
	.open = fb_chr_open,
	.read = file_pos_read,
	.write = file_pos_write,
	.pread = fb_chr_pread,
	.pwrite = fb_chr_pwrite,
	.ioctl = fb_chr_ioctl,
	.llseek = fb_chr_llseek,
	.mmap = fb_chr_mmap,
};

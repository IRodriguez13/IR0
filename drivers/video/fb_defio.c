/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fb_defio.c
 * Description: Deferred I/O for screens in system RAM (Linux
 *              drivers/video/fbdev/core/fb_defio.c): mmap(2) maps the pages
 *              read-only, the first write to one marks it, and a kernel
 *              thread hands what was written to the driver every
 *              delay, after making those pages read-only again.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/fb.h>
#include <ir0/clock.h>
#include <ir0/errno.h>
#include <ir0/page.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/spinlock.h>
#include <ir0/vma.h>

/* No page written: damage_first past damage_last. */
#define FB_DAMAGE_NONE UINT64_MAX

/*
 * Every screen with deferred I/O, served by one thread. It polls: fbcon
 * marks damage under the console lock, where waking a task is not allowed.
 */
static struct fb_info *defio_screens[FB_MAX];
static unsigned int defio_delay_ms;
static ir0_spinlock_t fb_damage_lock = IR0_SPINLOCK_INIT(IR0_LOCK_FB_DAMAGE);

static uint64_t fb_screen_pages(const struct fb_info *info)
{
	return (info->screen_size + PAGE_SIZE_4KB - 1) / PAGE_SIZE_4KB;
}

static void fb_damage_pages(struct fb_info *info, uint64_t first, uint64_t last)
{
	unsigned long flags = ir0_spin_lock_irqsave(&fb_damage_lock);

	if (first < info->damage_first)
		info->damage_first = first;
	if (info->damage_first == FB_DAMAGE_NONE || last > info->damage_last)
		info->damage_last = last;
	ir0_spin_unlock_irqrestore(&fb_damage_lock, flags);
}

void fb_damage_range(struct fb_info *info, uint64_t offset, uint64_t len)
{
	if (!info || !info->fbdefio || len == 0 || offset >= info->screen_size)
		return;
	if (len > info->screen_size - offset)
		len = info->screen_size - offset;
	fb_damage_pages(info, offset / PAGE_SIZE_4KB,
			(offset + len - 1) / PAGE_SIZE_4KB);
}

/* Write back what @info's pages took since the last time. */
static void fb_defio_flush(struct fb_info *info)
{
	unsigned long flags = ir0_spin_lock_irqsave(&fb_damage_lock);
	uint64_t first = info->damage_first;
	uint64_t last = info->damage_last;

	info->damage_first = FB_DAMAGE_NONE;
	info->damage_last = 0;
	ir0_spin_unlock_irqrestore(&fb_damage_lock, flags);
	if (first == FB_DAMAGE_NONE)
		return;
	/* Read-only first: a write after this marks the page again. */
	mapping_wrprotect_range(info, first, last - first + 1);
	info->fbdefio->deferred_io(info, first, last);
}

static void fb_defio_thread(void)
{
	for (;;)
	{
		unsigned int i;

		(void)clock_sleep(defio_delay_ms);
		for (i = 0; i < FB_MAX; i++)
		{
			if (defio_screens[i])
				fb_defio_flush(defio_screens[i]);
		}
	}
}

int fb_deferred_io_init(struct fb_info *info)
{
	unsigned int i;
	int first_screen = 1;

	if (!info || !info->fbdefio || !info->fbdefio->deferred_io || !info->pages)
		return -EINVAL;
	info->damage_first = FB_DAMAGE_NONE;
	info->damage_last = 0;
	for (i = 0; i < FB_MAX; i++)
		first_screen &= defio_screens[i] == NULL;
	for (i = 0; i < FB_MAX && defio_screens[i]; i++)
		;
	if (i == FB_MAX)
		return -ENOSPC;
	if (!defio_delay_ms || info->fbdefio->delay < defio_delay_ms)
		defio_delay_ms = info->fbdefio->delay ? info->fbdefio->delay : 50;
	defio_screens[i] = info;
	if (first_screen && spawn_kernel(fb_defio_thread, "fb_defio") <= 0)
	{
		defio_screens[i] = NULL;
		return -ENOMEM;
	}
	return 0;
}

/* The frame of page @pgoff of the screen, with a reference for the entry. */
static int fb_defio_fault(struct mmap_region *vma, uint64_t pgoff,
			  unsigned int flags, uintptr_t *phys)
{
	struct fb_info *info = vma->vm_private_data;

	(void)flags;
	if (pgoff >= fb_screen_pages(info))
		return -EFAULT;
	*phys = info->pages[pgoff];
	pmm_frame_get(*phys);
	return 0;
}

static int fb_defio_mkwrite(struct mmap_region *vma, uint64_t pgoff)
{
	fb_damage_pages(vma->vm_private_data, pgoff, pgoff);
	return 0;
}

static const struct vm_operations fb_defio_vm_ops = {
	.fault = fb_defio_fault,
	.page_mkwrite = fb_defio_mkwrite,
};

int fb_deferred_io_mmap(struct fb_info *info, struct mmap_region *vma)
{
	uint64_t pages = fb_screen_pages(info);

	if (vma->pgoff > pages || vma->length / PAGE_SIZE_4KB > pages - vma->pgoff)
		return -EINVAL;
	vma->vm_ops = &fb_defio_vm_ops;
	vma->vm_private_data = info;
	vma->mapping = info;
	return 0;
}

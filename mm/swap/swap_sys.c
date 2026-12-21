/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: swap_sys.c
 * Description: swapon(2) / swapoff(2) syscall entry points.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <mm/mm_syscalls.h>
#include <ir0/vfs.h>
#include <ir0/process.h>
#include <ir0/path_user.h>
#include <ir0/cred.h>
#include <ir0/blockdev.h>
#include <ir0/buffer.h>
#include <ir0/filemap.h>
#include <ir0/kmem.h>
#include <string.h>

/* The header of the file @path, with all that was written to it on the disk. */
static int swap_file_header(const char *path, struct ir0_swap_header_info *info)
{
	struct vfs_file *file = NULL;
	char *page;
	int rc;

	page = kmalloc(IR0_SWAP_PAGE_SIZE);
	if (!page)
		return -ENOMEM;
	rc = vfs_open(path, IR0_O_RDWR, 0, &file);
	if (rc == 0)
	{
		filemap_writeback(file->inode);
		rc = vfs_pread(file, page, IR0_SWAP_PAGE_SIZE, 0);
		vfs_close(file);
		if (rc >= 0)
			rc = rc == (int)IR0_SWAP_PAGE_SIZE ?
				     ir0_swap_parse_header(page, IR0_SWAP_PAGE_SIZE,
							   info) :
				     -EINVAL;
	}
	kfree(page);
	return rc;
}

static int swap_disk_header(dev_t dev, struct ir0_swap_header_info *info)
{
	char *page = kmalloc(IR0_SWAP_PAGE_SIZE);
	int rc;

	if (!page)
		return -ENOMEM;
	rc = ir0_block_read(dev, 0, 8, page);
	if (rc >= 0)
		rc = ir0_swap_parse_header(page, IR0_SWAP_PAGE_SIZE, info);
	kfree(page);
	return rc;
}

/* Linux setup_swap_map_and_extents(): the pages the file has together. */
static int swap_file_on(const char *path, const stat_t *st, int flags)
{
	struct ir0_swap_header_info hdr;
	struct ir0_swap_extents extents;
	dev_t dev = 0;
	int rc;

	rc = swap_file_header(path, &hdr);
	if (rc < 0)
		return rc;
	if ((uint64_t)st->st_size / IR0_SWAP_PAGE_SIZE <= hdr.last_page)
		return -EINVAL;
	rc = vfs_map_swap_extents(path, &extents, &dev);
	if (rc < 0)
		return rc;
	if (extents.pages <= hdr.last_page)
		hdr.last_page = extents.pages ? (uint32_t)extents.pages - 1U : 0;
	/* From here on the pages of the area go past the cache. */
	rc = invalidate_bdev(dev);
	if (rc >= 0)
		rc = ir0_swap_area_install(path, IR0_SWAP_KIND_FILE, flags, dev,
					   extents.list, extents.count,
					   hdr.last_page);
	ir0_swap_extents_free(&extents);
	return rc;
}

static const char *swap_block_name(const char *path)
{
	if (strncmp(path, "/dev/", 5) == 0)
		return path + 5;
	return path;
}

int64_t sys_swapon(const char *user_path, int flags)
{
	char resolved[256];
	stat_t st;
	struct ir0_swap_header_info hdr;
	struct ir0_swap_extent whole = { 0, 0, 0 };
	dev_t dev;
	int rc;

	if (!process_get_current() || process_get_current()->euid != ROOT_UID)
		return -EPERM;
	if (!user_path)
		return -EFAULT;
	rc = ir0_resolve_user_path(user_path, resolved, sizeof(resolved));
	if (rc >= 0)
		rc = vfs_follow_symlinks(resolved, sizeof(resolved));
	if (rc < 0)
		return rc;
	if (vfs_stat(resolved, &st) != 0)
		return -ENOENT;
	if (S_ISBLK(st.st_mode))
	{
		struct ir0_block_info binfo;
		uint64_t device_pages;

		dev = ir0_block_lookup_by_name(swap_block_name(resolved));
		if (!dev)
			return -ENODEV;
		if (ir0_block_get_info(dev, &binfo) != 0)
			return -ENODEV;
		rc = invalidate_bdev(dev);
		if (rc >= 0)
			rc = swap_disk_header(dev, &hdr);
		if (rc < 0)
			return rc;
		device_pages = binfo.sector_count / 8ULL;
		if (device_pages <= hdr.last_page)
			return -EINVAL;
		whole.nr_pages = hdr.last_page + 1U;
		return ir0_swap_area_install(resolved, IR0_SWAP_KIND_BLOCK, flags,
					     dev, &whole, 1, hdr.last_page);
	}
	if (S_ISREG(st.st_mode))
		return swap_file_on(resolved, &st, flags);
	return -EINVAL;
}

int64_t sys_swapoff(const char *user_path)
{
	char resolved[256];
	int rc;

	if (!process_get_current() || process_get_current()->euid != ROOT_UID)
		return -EPERM;
	if (!user_path)
		return -EFAULT;
	rc = ir0_resolve_user_path(user_path, resolved, sizeof(resolved));
	if (rc >= 0)
		rc = vfs_follow_symlinks(resolved, sizeof(resolved));
	if (rc < 0)
		return rc;
	return ir0_swap_area_remove(resolved);
}

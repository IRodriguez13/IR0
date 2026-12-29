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
#include <ir0/capability.h>
#include <ir0/blockdev.h>
#include <ir0/buffer.h>
#include <ir0/dcache.h>
#include <ir0/fcntl.h>
#include <ir0/filemap.h>
#include <ir0/fs_struct.h>
#include <ir0/inode.h>
#include <ir0/kmem.h>
#include <string.h>

/*
 * The header of @inode, called @path, with all that was written to it on the
 * disk. -EINVAL when another file took the name meanwhile.
 */
static int swap_file_header(const char *path, struct inode *inode,
			    struct ir0_swap_header_info *info)
{
	struct vfs_file *file = NULL;
	char *page;
	int rc;

	page = kmalloc(IR0_SWAP_PAGE_SIZE);
	if (!page)
		return -ENOMEM;
	rc = vfs_open(NULL, path, IR0_O_RDWR, 0, &file, NULL);
	if (rc == 0)
	{
		/* Pages that wait to be written would go over the area later. */
		rc = file->inode == inode ? filemap_writeback(inode) : -EINVAL;
		if (rc == 0)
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

/* Linux setup_swap_map_and_extents(): the pages @inode, marked, has together. */
static int swap_file_install(const char *path, struct inode *inode, int flags)
{
	struct ir0_swap_header_info hdr;
	struct ir0_swap_extents extents;
	dev_t dev = 0;
	stat_t st;
	int rc;

	rc = swap_file_header(path, inode, &hdr);
	if (rc >= 0)
		rc = inode_stat(inode, &st);
	if (rc < 0)
		return rc;
	if ((uint64_t)st.st_size / IR0_SWAP_PAGE_SIZE <= hdr.last_page)
		return -EINVAL;
	rc = inode_map_swap_extents(inode, &extents, &dev);
	if (rc < 0)
		return rc;
	if (extents.pages <= hdr.last_page)
		hdr.last_page = extents.pages ? (uint32_t)extents.pages - 1U : 0;
	/* From here on the pages of the area go past the cache. */
	rc = invalidate_bdev(dev);
	if (rc >= 0)
		rc = ir0_swap_area_install(path, inode, flags, dev, extents.list,
					   extents.count, hdr.last_page);
	ir0_swap_extents_free(&extents);
	return rc;
}

/* Marked first: its size and its blocks stay from before they are looked at. */
static int swap_file_on(const char *path, struct inode *inode, int flags)
{
	int rc = inode_set_swapfile(inode);

	if (rc != 0)
		return rc;
	rc = swap_file_install(path, inode, flags);
	if (rc < 0)
		inode_clear_swapfile(inode);
	return rc;
}

static const char *swap_block_name(const char *path)
{
	if (strncmp(path, "/dev/", 5) == 0)
		return path + 5;
	return path;
}

/* The file @user_path is, and in @name what it is called. */
static int swap_path_at(const char *user_path, struct path *file, char *name,
			size_t size)
{
	int rc = user_path_at(IR0_AT_FDCWD, user_path, 0, file);

	if (rc == 0)
		rc = d_absolute_path(file, name, size);
	return rc < 0 ? rc : 0;
}

/* @name is the disk @file. */
static int swap_disk_on(const char *name, int flags)
{
	struct ir0_swap_extent whole = { 0, 0, 0 };
	struct ir0_swap_header_info hdr;
	struct ir0_block_info binfo;
	uint64_t device_pages;
	dev_t dev;
	int rc;

	dev = ir0_block_lookup_by_name(swap_block_name(name));
	if (!dev || ir0_block_get_info(dev, &binfo) != 0)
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
	return ir0_swap_area_install(name, NULL, flags, dev, &whole, 1,
				     hdr.last_page);
}

int64_t sys_swapon(const char *user_path, int flags)
{
	char name[256];
	struct path file;
	stat_t st;
	int rc;

	if (!process_get_current() || !capable(CAP_SYS_ADMIN))
		return -EPERM;
	rc = swap_path_at(user_path, &file, name, sizeof(name));
	if (rc == 0)
		rc = inode_stat(file.dentry->d_inode, &st);
	if (rc == 0 && S_ISBLK(st.st_mode))
		rc = swap_disk_on(name, flags);
	else if (rc == 0)
		rc = S_ISREG(st.st_mode)
			     ? swap_file_on(name, file.dentry->d_inode, flags)
			     : -EINVAL;
	path_put(&file);
	return rc;
}

int64_t sys_swapoff(const char *user_path)
{
	struct inode *inode = NULL;
	char name[256];
	struct path file;
	int rc;

	if (!process_get_current() || !capable(CAP_SYS_ADMIN))
		return -EPERM;
	rc = swap_path_at(user_path, &file, name, sizeof(name));
	if (rc == 0)
	{
		if (S_ISREG(file.dentry->d_inode->i_mode))
			inode = file.dentry->d_inode;
		rc = ir0_swap_area_remove(name, inode);
	}
	/* Only one swapoff(2) of an area removes it. */
	if (rc == 0 && inode)
		inode_clear_swapfile(inode);
	path_put(&file);
	return rc;
}

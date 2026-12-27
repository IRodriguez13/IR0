/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: ext2_shim.c
 * Description: what the ext2 driver needs of the kernel, on an image file
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "ext2_shim.h"

#include <fs/vfs.h>
#include <ir0/blockdev.h>
#include <ir0/buffer.h>
#include <ir0/capability.h>
#include <ir0/cred.h>
#include <ir0/errno.h>
#include <ir0/inode.h>
#include <ir0/statfs.h>
#include <ir0/swap.h>
#include <string.h>

/*
 * permissions.c is linked for generic_permission(). inode_permission()
 * asks the VFS for an access ACL; this host test has no xattr store, so
 * there is never one and the check stays on the mode bits.
 */
ssize_t vfs_getxattr_kernel(const char *path, const char *name, void *value,
			    size_t size)
{
	(void)path;
	(void)name;
	(void)value;
	(void)size;
	return -ENODATA;
}

#define SECTOR 512

extern struct vfs_fstype ext2_fs_type;

/* libc; its headers and those of the kernel define the same types. */
extern int open(const char *path, int flags, ...);
extern int close(int fd);
extern long pread(int fd, void *buf, size_t count, long offset);
extern long pwrite(int fd, const void *buf, size_t count, long offset);

/* The tests run as any user; the driver sees a writer with CAP_SYS_RESOURCE. */
static struct ir0_task_cred host_cred = {
	.cap_effective = 1ULL << CAP_SYS_RESOURCE,
};
static int image;

int bdev_read(dev_t dev, uint64_t lba, uint32_t count, void *buf)
{
	(void)dev;
	return pread(image, buf, (size_t)count * SECTOR, (long)(lba * SECTOR)) ==
	       (long)count * SECTOR ? 0 : -EIO;
}

int bdev_write(dev_t dev, uint64_t lba, uint32_t count, const void *buf)
{
	(void)dev;
	return pwrite(image, buf, (size_t)count * SECTOR, (long)(lba * SECTOR)) ==
	       (long)count * SECTOR ? 0 : -EIO;
}

dev_t ir0_block_lookup_by_name(const char *name)
{
	(void)name;
	return 1;
}

bool ir0_block_is_present(dev_t dev)
{
	return dev == 1;
}

const struct ir0_task_cred *ir0_current_cred(void)
{
	return &host_cred;
}

bool capable(int cap)
{
	return (host_cred.cap_effective & (1ULL << cap)) != 0;
}

void e2_be(unsigned int euid, unsigned int egid, int resource)
{
	host_cred.euid = euid;
	host_cred.egid = egid;
	host_cred.cap_effective = resource ? 1ULL << CAP_SYS_RESOURCE : 0;
}

int e2_bfree(uint32_t *free_blocks, uint32_t *reserved)
{
	struct ir0_statfs sfs;

	if (ext2_fs_type.statfs("/", &sfs) != 0)
		return -EIO;
	*free_blocks = (uint32_t)sfs.f_bfree;
	/* What is left for a user: f_bavail leaves the reserve out. */
	*reserved = (uint32_t)(sfs.f_bfree - sfs.f_bavail);
	return 0;
}

struct inode *inode_orphan(struct super_block *sb, ino_t ino)
{
	(void)sb;
	(void)ino;
	return NULL;
}

int e2_mount(const char *path)
{
	image = open(path, 2);
	return image < 0 ? -EIO : ext2_fs_type.mount("/dev/hdb", "/");
}

/* -EIO when the free counts make no sense. */
int e2_umount(void)
{
	struct ir0_statfs sfs;
	int ret = ext2_fs_type.statfs("/", &sfs);

	if (ret == 0 && (sfs.f_bfree > sfs.f_blocks || sfs.f_ffree > sfs.f_files))
		ret = -EIO;
	if (ext2_fs_type.umount("/") != 0)
		ret = -EIO;
	return close(image) != 0 ? -EIO : ret;
}

int e2_stat(const char *path, struct e2_stat *out)
{
	stat_t st;
	int ret = ext2_fs_type.ops->stat(path, &st);

	if (ret == 0)
	{
		out->size = (uint64_t)st.st_size;
		out->nlink = st.st_nlink;
	}
	return ret;
}

_Static_assert(sizeof(struct e2_dirent) == sizeof(struct vfs_dirent),
	       "e2_dirent is vfs_dirent");

int e2_readdir(const char *path, struct e2_dirent *entries, int max)
{
	return ext2_fs_type.ops->readdir(path, (struct vfs_dirent *)entries, max);
}

int e2_mkdir(const char *path, unsigned int mode)
{
	return ext2_fs_type.ops->mkdir(path, mode);
}

int e2_create(const char *path, unsigned int mode)
{
	return ext2_fs_type.ops->create(path, mode);
}

int e2_unlink(const char *path)
{
	return ext2_fs_type.ops->unlink(path);
}

int e2_rmdir(const char *path)
{
	return ext2_fs_type.ops->rmdir(path);
}

int e2_link(const char *path, const char *name)
{
	return ext2_fs_type.ops->link(path, name);
}

int e2_rename(const char *path, const char *name)
{
	return ext2_fs_type.ops->rename(path, name);
}

int e2_symlink(const char *target, const char *path)
{
	return ext2_fs_type.ops->symlink(target, path);
}

int e2_readlink(const char *path, char *buf, size_t size)
{
	return ext2_fs_type.ops->readlink(path, buf, size);
}

int e2_read(const char *path, void *buf, size_t count, size_t *done, long at)
{
	return ext2_fs_type.ops->read(path, buf, count, done, at);
}

int e2_write(const char *path, const void *buf, size_t count, size_t *done,
	     long at)
{
	return ext2_fs_type.ops->write(path, buf, count, done, at);
}

int e2_truncate(const char *path, size_t length)
{
	return ext2_fs_type.ops->truncate(path, length);
}

int e2_swap_pages(const char *path)
{
	struct ir0_swap_extents extents;
	uint8_t want[4096];
	uint8_t have[4096];
	dev_t dev = 0;
	long at = 0;
	int ret = ext2_fs_type.ops->map_swap_extents(path, &extents, &dev);

	if (ret != 0)
		return ret;
	for (size_t i = 0; ret == 0 && i < extents.count; i++)
	{
		const struct ir0_swap_extent *e = &extents.list[i];

		for (uint32_t page = 0; ret == 0 && page < e->nr_pages; page++)
		{
			size_t done = 0;

			ret = bdev_read(dev, e->phys_lba + page * 8ULL, 8, want);
			do
			{
				if (ext2_fs_type.ops->read(path, (char *)have, sizeof(have),
					      &done, at) != 0 ||
				    done != sizeof(have))
					ret = -EIO;
				at += 1024;
			} while (ret == 0 && memcmp(have, want, sizeof(want)));
			at += 3072;
		}
	}
	if (ret == 0)
		ret = (int)extents.pages;
	ir0_swap_extents_free(&extents);
	return ret;
}

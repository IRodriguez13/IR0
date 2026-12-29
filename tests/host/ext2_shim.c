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
#include <ir0/mutex.h>
#include <ir0/statfs.h>
#include <ir0/swap.h>
#include <ir0/user_namespace.h>
#include <string.h>

/* One thread: a lock taken twice, or left taken, is a bug of the driver. */
static const struct mutex *held;

void mutex_init(struct mutex *lock)
{
	memset(lock, 0, sizeof(*lock));
}

void mutex_lock(struct mutex *lock)
{
	if (held)
		__builtin_trap();
	held = lock;
}

void mutex_unlock(struct mutex *lock)
{
	if (held != lock)
		__builtin_trap();
	held = NULL;
}

/*
 * permissions.c is linked for generic_permission(). inode_permission()
 * asks the VFS for an access ACL; this host test has no xattr store, so
 * there is never one and the check stays on the mode bits.
 */
ssize_t inode_getxattr(struct inode *inode, const char *name, void *value,
			    size_t size)
{
	(void)inode;
	(void)name;
	(void)value;
	(void)size;
	return -ENODATA;
}

#define SECTOR 512

extern struct file_system_type ext2_fs_type;

/* libc; its headers and those of the kernel define the same types. */
extern int open(const char *path, int flags, ...);
extern int close(int fd);
extern long pread(int fd, void *buf, size_t count, long offset);
extern long pwrite(int fd, const void *buf, size_t count, long offset);

/* The tests run as any user; the driver sees a writer with CAP_SYS_RESOURCE. */
static struct ir0_task_cred host_cred = {
	.cap_effective = 1ULL << CAP_SYS_RESOURCE,
};
/* The namespace of every id, which permissions.c translates to. */
uint32_t from_kuid(const struct user_namespace *ns, uint32_t id)
{
	(void)ns;
	return id;
}

uint32_t from_kgid(const struct user_namespace *ns, uint32_t id)
{
	(void)ns;
	return id;
}

static int image;
static struct super_block sb;
/* The disk takes this many writes more; negative: all. */
static int writes_left = -1;

void e2_cut_after(int writes)
{
	writes_left = writes;
}

int bdev_read(dev_t dev, uint64_t pos, void *buf, size_t len)
{
	(void)dev;
	return pread(image, buf, len, (long)pos) == (long)len ? 0 : -EIO;
}

int bdev_read_direct(dev_t dev, uint64_t pos, void *buf, size_t len)
{
	return bdev_read(dev, pos, buf, len);
}

int bdev_write(dev_t dev, uint64_t pos, const void *buf, size_t len)
{
	(void)dev;
	if (writes_left == 0)
		return -EIO;
	if (writes_left > 0)
		writes_left--;
	return pwrite(image, buf, len, (long)pos) == (long)len ? 0 : -EIO;
}

int bdev_write_direct(dev_t dev, uint64_t pos, const void *buf, size_t len)
{
	return bdev_write(dev, pos, buf, len);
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

	if (ext2_fs_type.s_op->statfs(&sb, &sfs) != 0)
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
	const struct fs_context fc = { .source = "/dev/hdb" };
	int ret;

	image = open(path, 2);
	if (image < 0)
		return -EIO;
	memset(&sb, 0, sizeof(sb));
	sb.s_op = ext2_fs_type.s_op;
	sb.i_op = ext2_fs_type.i_op;
	sb.io_op = ext2_fs_type.io_op;
	ret = ext2_fs_type.fill_super(&sb, &fc);
	if (ret != 0)
		sb.s_fs_info = NULL;
	return ret;
}

/* -EIO when the free counts make no sense. */
int e2_umount(void)
{
	struct ir0_statfs sfs;
	int ret = ext2_fs_type.s_op->statfs(&sb, &sfs);

	if (ret == 0 && (sfs.f_bfree > sfs.f_blocks || sfs.f_ffree > sfs.f_files))
		ret = -EIO;
	ext2_fs_type.kill_sb(&sb);
	return close(image) != 0 ? -EIO : ret;
}

/* The inode of @path, as the walk of the VFS finds it. */
static int inode_at(const char *path, struct inode *inode)
{
	char name[256];
	stat_t st;
	int ret;

	memset(inode, 0, sizeof(*inode));
	inode->i_sb = &sb;
	inode->i_ino = sb.s_root_ino;
	inode->i_mode = S_IFDIR;
	for (;;)
	{
		size_t len;

		path += strspn(path, "/");
		len = strcspn(path, "/");
		if (len == 0)
			return 0;
		if (len >= sizeof(name))
			return -ENAMETOOLONG;
		if (!S_ISDIR(inode->i_mode))
			return -ENOTDIR;
		memcpy(name, path, len);
		name[len] = '\0';
		ret = ext2_fs_type.i_op->lookup(inode, name, &st);
		if (ret != 0)
			return ret;
		inode->i_ino = st.st_ino;
		inode->i_mode = st.st_mode & S_IFMT;
		path += len;
	}
}

/* The directory that holds @path; *@name: its last component. */
static int parent_at(const char *path, struct inode *dir, const char **name)
{
	const char *slash = strrchr(path, '/');
	char parent[4096];
	size_t len = slash > path ? (size_t)(slash - path) : 1;
	int ret;

	if (len >= sizeof(parent))
		return -ENAMETOOLONG;
	memcpy(parent, path, len);
	parent[len] = '\0';
	*name = slash + 1;
	ret = inode_at(parent, dir);
	return ret == 0 && !S_ISDIR(dir->i_mode) ? -ENOTDIR : ret;
}

int e2_stat(const char *path, struct e2_stat *out)
{
	struct inode inode;
	stat_t st;
	int ret = inode_at(path, &inode);

	if (ret == 0)
		ret = ext2_fs_type.i_op->stat(&inode, &st);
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
	struct inode inode;
	int ret = inode_at(path, &inode);

	return ret != 0 ? ret : ext2_fs_type.i_op->readdir(&inode, (struct vfs_dirent *)entries, max);
}

int e2_mkdir(const char *path, unsigned int mode)
{
	const char *name;
	struct inode dir;
	int ret = parent_at(path, &dir, &name);

	return ret != 0 ? ret : ext2_fs_type.i_op->mkdir(&dir, name, mode);
}

int e2_create(const char *path, unsigned int mode)
{
	const char *name;
	struct inode dir;
	int ret = parent_at(path, &dir, &name);

	return ret != 0 ? ret : ext2_fs_type.i_op->create(&dir, name, mode);
}

int e2_unlink(const char *path)
{
	const char *name;
	struct inode dir;
	int ret = parent_at(path, &dir, &name);

	return ret != 0 ? ret : ext2_fs_type.i_op->unlink(&dir, name);
}

int e2_rmdir(const char *path)
{
	const char *name;
	struct inode dir;
	int ret = parent_at(path, &dir, &name);

	return ret != 0 ? ret : ext2_fs_type.i_op->rmdir(&dir, name);
}

int e2_link(const char *path, const char *newpath)
{
	const char *name;
	struct inode inode;
	struct inode dir;
	int ret = inode_at(path, &inode);

	/* vfs_link_inode() refuses a directory. */
	if (ret == 0 && S_ISDIR(inode.i_mode))
		ret = -EPERM;
	if (ret == 0)
		ret = parent_at(newpath, &dir, &name);
	return ret != 0 ? ret : ext2_fs_type.i_op->link(&inode, &dir, name);
}

int e2_rename(const char *path, const char *newpath)
{
	const char *old_name;
	const char *new_name;
	struct inode old_dir;
	struct inode new_dir;
	int ret = parent_at(path, &old_dir, &old_name);

	if (ret == 0)
		ret = parent_at(newpath, &new_dir, &new_name);
	return ret != 0 ? ret : ext2_fs_type.i_op->rename(&old_dir, old_name,
							     &new_dir, new_name);
}

int e2_symlink(const char *target, const char *path)
{
	const char *name;
	struct inode dir;
	int ret = parent_at(path, &dir, &name);

	return ret != 0 ? ret : ext2_fs_type.i_op->symlink(&dir, name, target);
}

int e2_readlink(const char *path, char *buf, size_t size)
{
	struct inode inode;
	int ret = inode_at(path, &inode);

	return ret != 0 ? ret : ext2_fs_type.i_op->readlink(&inode, buf, size);
}

int e2_read(const char *path, void *buf, size_t count, size_t *done, long at)
{
	struct inode inode;
	int ret = inode_at(path, &inode);

	return ret != 0 ? ret : ext2_fs_type.io_op->read(&inode, buf, count, done, at);
}

int e2_write(const char *path, const void *buf, size_t count, size_t *done,
	     long at)
{
	struct inode inode;
	int ret = inode_at(path, &inode);

	return ret != 0 ? ret : ext2_fs_type.io_op->write(&inode, buf, count, done, at);
}

int e2_truncate(const char *path, size_t length)
{
	struct inode inode;
	int ret = inode_at(path, &inode);

	return ret != 0 ? ret : ext2_fs_type.io_op->truncate(&inode, length);
}

int e2_swap_pages(const char *path)
{
	struct ir0_swap_extents extents;
	uint8_t want[4096];
	uint8_t have[4096];
	dev_t dev = 0;
	long at = 0;
	struct inode inode;
	int ret = inode_at(path, &inode);

	if (ret == 0)
		ret = ext2_fs_type.io_op->map_swap_extents(&inode, &extents, &dev);
	if (ret != 0)
		return ret;
	for (size_t i = 0; ret == 0 && i < extents.count; i++)
	{
		const struct ir0_swap_extent *e = &extents.list[i];

		for (uint32_t page = 0; ret == 0 && page < e->nr_pages; page++)
		{
			size_t done = 0;

			ret = bdev_read(dev, (e->phys_lba + page * 8ULL) * SECTOR, want,
					8 * SECTOR);
			do
			{
				if (e2_read(path, have, sizeof(have), &done,
					    at) != 0 ||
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

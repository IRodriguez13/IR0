/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: hostshare_9p.c
 * Description: VFS fstype 9p: mount and path operations
 */

#include "hostshare_internal.h"

char g_mount_point[VFS_PATH_MAX];
int g_mounted;

const char *rel_of(const char *path)
{
	size_t mlen;

	if (!path || !g_mounted)
		return NULL;
	mlen = strlen(g_mount_point);
	if (strncmp(path, g_mount_point, mlen) != 0)
		return NULL;
	if (path[mlen] == '\0')
		return "";
	if (path[mlen] != '/')
		return NULL;
	return path + mlen + 1;
}

/*
 * The server's qid.path names the file; folded to ino_t like Linux v9fs
 * does where ino_t is 32 bits (QEMU derives it from the host inode).
 */
ino_t hs_qid_ino(uint64_t qid)
{
	uint32_t ino = (uint32_t)(qid ^ (qid >> 32));

	return (ino_t)(ino ? ino : 1);
}

void hs_fill_stat(stat_t *buf, uint64_t size, uint32_t mode,
			 uint64_t qid, uint64_t nlink)
{
	memset(buf, 0, sizeof(*buf));
	buf->st_ino = hs_qid_ino(qid);
	buf->st_nlink = (nlink_t)nlink;
	if (mode != 0)
		buf->st_mode = (mode_t)mode;
	else
		buf->st_mode = S_IFREG | 0755;
	if (S_ISLNK(buf->st_mode))
	{
		/* Keep host symlink type; liberal perms for path checks. */
		buf->st_mode = S_IFLNK | 0777;
	}
	else if (S_ISDIR(buf->st_mode))
		buf->st_mode = S_IFDIR | 0777;
	else if ((buf->st_mode & 0777) == 0)
		buf->st_mode |= 0755;
	buf->st_uid = 0;
	buf->st_gid = 0;
	buf->st_size = (off_t)size;
}

/* The share root, as its path stat reports it (number 0). */
void hs_root_stat(stat_t *buf)
{
	memset(buf, 0, sizeof(*buf));
	buf->st_mode = S_IFDIR | 0777;
}

int hs_stat(const char *path, stat_t *buf)
{
	uint64_t size = 0;
	uint64_t qid = 0;
	uint32_t mode = 0;
	int rc;
	const char *rel = rel_of(path);

	if (!buf)
		return -EFAULT;
	if (!rel)
		return -ENOENT;
	if (rel[0] == '\0')
	{
		hs_root_stat(buf);
		return 0;
	}
	rc = virtio_9p_stat_file(rel, &size, &mode, &qid);
	if (rc < 0)
		return rc;
	hs_fill_stat(buf, size, mode, qid, 1);
	return 0;
}

int hs_mkdir_one(const char *rel, mode_t mode)
{
	uint64_t size = 0;
	uint32_t stmode = 0;
	int rc;

	if (!rel || !rel[0])
		return -EINVAL;
	rc = virtio_9p_stat_file(rel, &size, &stmode, NULL);
	if (rc == 0)
	{
		if (S_ISDIR(stmode))
			return 0;
		return -EEXIST;
	}
	return virtio_9p_mkdir(rel, (uint32_t)(mode ? (mode & 0777) : 0755));
}

/* vfs_inode_ops: a file through the fid its inode holds (Linux v9fs). */
int hs_iopen(struct inode *inode, const char *path)
{
	const char *rel = rel_of(path);
	struct hs_node *node;
	uint32_t fid;
	int rc;

	if (!rel)
		return -ENOENT;
	/* Only a regular file is opened for I/O; 9P walks from unopened fids. */
	if (S_ISREG(inode->i_mode))
		rc = virtio_9p_open(rel, &fid);
	else
		rc = virtio_9p_walk(rel, &fid);
	if (rc < 0)
		return rc;
	node = kmalloc(sizeof(*node));
	if (!node)
	{
		(void)virtio_9p_close(fid);
		return -ENOMEM;
	}
	node->fid = fid;
	node->rel = kmalloc(strlen(rel) + 1);
	if (!node->rel)
	{
		(void)virtio_9p_close(fid);
		kfree(node);
		return -ENOMEM;
	}
	memcpy(node->rel, rel, strlen(rel) + 1);
	inode->i_private = node;
	return 0;
}

struct vfs_ops hs_ops = {
	.stat = hs_stat,
	.iops = &hs_inode_ops,
};

int hs_mount(const char *dev, const char *dir)
{
	(void)dev;
	if (!dir || !virtio_9p_ready())
		return -ENODEV;
	strncpy(g_mount_point, dir, sizeof(g_mount_point) - 1);
	g_mount_point[sizeof(g_mount_point) - 1] = '\0';
	g_mounted = 1;
	return 0;
}

int hs_umount(const char *dir)
{
	(void)dir;
	g_mounted = 0;
	g_mount_point[0] = '\0';
	return 0;
}

int hs_statfs(const char *path, struct ir0_statfs *buf)
{
	struct virtio_9p_statfs h;

	(void)path;
	buf->f_type = IR0_9P_MAGIC;
	buf->f_bsize = 4096;
	buf->f_frsize = 4096;
	buf->f_blocks = 0;
	buf->f_bfree = 0;
	buf->f_bavail = 0;
	buf->f_namelen = 255;

	/*
	 * Ask the host. Falling back to the zeros above keeps df working
	 * against a server without Tstatfs instead of failing the whole call.
	 */
	if (virtio_9p_statfs(&h) == 0 && h.bsize != 0)
	{
		buf->f_bsize = h.bsize;
		buf->f_frsize = h.bsize;
		buf->f_blocks = h.blocks;
		buf->f_bfree = h.bfree;
		buf->f_bavail = h.bavail;
		buf->f_files = h.files;
		buf->f_ffree = h.ffree;
		if (h.namelen)
			buf->f_namelen = h.namelen;
	}
	return 0;
}

struct vfs_fstype v9fs_fs_type = {
	.name = "9p",
	.fs_flags = FS_NO_DCACHE,
	.ops = &hs_ops,
	.mount = hs_mount,
	.umount = hs_umount,
	.statfs = hs_statfs,
	.next = NULL,
};

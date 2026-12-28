/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: super.c
 * Description: 9p: mounting, the device and the tables.
 */

#include "hostshare_internal.h"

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

static int hs_fill_super(struct super_block *sb, const struct fs_context *fc)
{
	(void)sb;
	(void)fc;
	return virtio_9p_ready() ? 0 : -ENODEV;
}

static int hs_statfs(struct super_block *sb, struct ir0_statfs *buf)
{
	struct virtio_9p_statfs h;

	(void)sb;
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

static const struct super_operations hs_super_ops = {
	.open_inode = hs_iopen,
	.free_inode = hs_irelease,
	.statfs = hs_statfs,
};

struct file_system_type v9fs_fs_type = {
	.name = "9p",
	.fs_flags = FS_NO_DCACHE,
	.s_op = &hs_super_ops,
	.i_op = &hs_inode_ops,
	.io_op = &hs_io_ops,
	.fill_super = hs_fill_super,
};

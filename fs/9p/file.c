/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: file.c
 * Description: 9p: the contents of a file.
 */

#include "hostshare_internal.h"

int hs_iread(struct inode *inode, void *buf, size_t count,
		    size_t *done, off_t offset)
{
	size_t got = 0;
	int rc;

	if (offset < 0)
		return -EINVAL;
	rc = virtio_9p_fid_read(hs_fid(inode), buf, count, (uint64_t)offset, &got);
	if (rc < 0)
		return rc;
	if (done)
		*done = got;
	return 0;
}

int hs_iwrite(struct inode *inode, const void *buf, size_t count,
		     size_t *done, off_t offset)
{
	int rc;

	if (offset < 0)
		return -EINVAL;
	rc = virtio_9p_fid_write(hs_fid(inode), buf, count, (uint64_t)offset);
	if (rc < 0)
		return rc;
	if (done)
		*done = count;
	return 0;
}

int hs_itruncate(struct inode *inode, size_t length)
{
	return virtio_9p_fid_truncate(hs_fid(inode), (uint64_t)length);
}

const struct inode_io_operations hs_io_ops = {
	.read = hs_iread,
	.write = hs_iwrite,
	.truncate = hs_itruncate,
};

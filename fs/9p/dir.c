/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: dir.c
 * Description: 9p: the entries of a directory.
 */

#include "hostshare_internal.h"

int hs_ireaddir(struct inode *dir, struct vfs_dirent *entries, int max)
{
	struct hs_node *node = hs_node(dir);
	virtio_9p_dirent_t *buf;
	int n;
	int i;
	int out = 0;

	if (!node || !node->rel || !entries || max <= 0)
		return -EINVAL;
	if (!S_ISDIR(dir->i_mode))
		return -ENOTDIR;
	buf = kcalloc(64, sizeof(*buf));
	if (!buf)
		return -ENOMEM;
	n = virtio_9p_readdir(node->rel, buf, 64);
	if (n < 0)
	{
		kfree(buf);
		return n;
	}
	for (i = 0; i < n && out < max; i++)
	{
		strncpy(entries[out].name, buf[i].name, sizeof(entries[out].name) - 1);
		entries[out].name[sizeof(entries[out].name) - 1] = '\0';
		entries[out].type = buf[i].type;
		out++;
	}
	kfree(buf);
	return out;
}

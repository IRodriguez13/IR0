/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: namei.c
 * Description: 9p: names, made, moved and removed.
 */

#include "hostshare_internal.h"

int hs_icreate(struct inode *dir, const char *name, mode_t mode)
{
	char rel[VFS_PATH_MAX];
	int ret = hs_child_rel(dir, name, rel, sizeof(rel));

	(void)mode;
	return ret != 0 ? ret : virtio_9p_write_file(rel, "", 0);
}

int hs_imkdir(struct inode *dir, const char *name, mode_t mode)
{
	char rel[VFS_PATH_MAX];
	int ret = hs_child_rel(dir, name, rel, sizeof(rel));

	return ret != 0 ? ret : hs_mkdir_one(rel, mode);
}

int hs_iunlink(struct inode *dir, const char *name)
{
	char rel[VFS_PATH_MAX];
	int ret = hs_child_rel(dir, name, rel, sizeof(rel));

	return ret != 0 ? ret : virtio_9p_unlink(rel, 0);
}

int hs_irmdir(struct inode *dir, const char *name)
{
	char rel[VFS_PATH_MAX];
	int ret = hs_child_rel(dir, name, rel, sizeof(rel));

	return ret != 0 ? ret : virtio_9p_unlink(rel, 1);
}

int hs_irename(struct inode *old_dir, const char *old_name,
		      struct inode *new_dir, const char *new_name)
{
	char old_rel[VFS_PATH_MAX];
	char new_rel[VFS_PATH_MAX];
	int ret = hs_child_rel(old_dir, old_name, old_rel, sizeof(old_rel));

	if (ret == 0)
		ret = hs_child_rel(new_dir, new_name, new_rel, sizeof(new_rel));
	return ret != 0 ? ret : virtio_9p_rename(old_rel, new_rel);
}

int hs_ilink(struct inode *inode, struct inode *dir, const char *name)
{
	struct hs_node *node = hs_node(inode);
	char rel[VFS_PATH_MAX];
	int ret = hs_child_rel(dir, name, rel, sizeof(rel));

	if (ret == 0 && (!node || !node->rel))
		ret = -ENOENT;
	return ret != 0 ? ret : virtio_9p_link(node->rel, rel);
}

int hs_isymlink(struct inode *dir, const char *name, const char *target)
{
	char rel[VFS_PATH_MAX];
	int ret = hs_child_rel(dir, name, rel, sizeof(rel));

	return ret != 0 ? ret : virtio_9p_symlink(rel, target);
}

int hs_ireadlink(struct inode *inode, char *buf, size_t buflen)
{
	struct hs_node *node = hs_node(inode);

	if (!node || !node->rel || !buf || buflen == 0)
		return -EINVAL;
	return virtio_9p_readlink(node->rel, buf, buflen);
}

/* inode_operations.lookup: walk one name from the directory's fid. */
int hs_ilookup(struct inode *dir, const char *name, stat_t *buf)
{
	uint64_t size = 0;
	uint64_t qid = 0;
	uint64_t nlink = 0;
	uint32_t mode = 0;
	int rc;

	if (!S_ISDIR(dir->i_mode))
		return -ENOTDIR;
	rc = virtio_9p_fid_lookup(hs_fid(dir), name, &size, &mode, &qid, &nlink);
	if (rc < 0)
		return rc;
	hs_fill_stat(buf, size, mode, qid, 1);
	return 0;
}

const struct inode_operations hs_inode_ops = {
	.lookup = hs_ilookup,
	.stat = hs_istat,
	.readdir = hs_ireaddir,
	.create = hs_icreate,
	.mkdir = hs_imkdir,
	.unlink = hs_iunlink,
	.rmdir = hs_irmdir,
	.rename = hs_irename,
	.link = hs_ilink,
	.symlink = hs_isymlink,
	.readlink = hs_ireadlink,
};

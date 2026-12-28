/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: inode.c
 * Description: 9p inode operations
 */

#include "hostshare_internal.h"

struct hs_node *hs_node(const struct inode *inode)
{
	return inode->i_private;
}

uint32_t hs_fid(const struct inode *inode)
{
	struct hs_node *node = hs_node(inode);

	return node ? node->fid : 0;
}

int hs_child_rel(struct inode *dir, const char *name, char *out, size_t out_sz)
{
	struct hs_node *node = hs_node(dir);
	size_t plen;
	size_t nlen;

	if (!node || !node->rel || !name || !name[0])
		return -ENOENT;
	plen = strlen(node->rel);
	nlen = strlen(name);
	if (plen == 0)
	{
		if (nlen + 1 > out_sz)
			return -ENAMETOOLONG;
		memcpy(out, name, nlen + 1);
		return 0;
	}
	if (plen + 1 + nlen + 1 > out_sz)
		return -ENAMETOOLONG;
	memcpy(out, node->rel, plen);
	out[plen] = '/';
	memcpy(out + plen + 1, name, nlen + 1);
	return 0;
}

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

int hs_istat(struct inode *inode, stat_t *buf)
{
	uint64_t size = 0;
	uint64_t qid = 0;
	uint64_t nlink = 0;
	uint32_t mode = 0;
	int rc;

	if (inode->i_ino == 0)
	{
		hs_root_stat(buf);
		return 0;
	}
	rc = virtio_9p_fid_getattr(hs_fid(inode), &size, &mode, &qid, &nlink);
	if (rc < 0)
		return rc;
	hs_fill_stat(buf, size, mode, qid, nlink);
	return 0;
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

void hs_irelease(struct inode *inode)
{
	struct hs_node *node = hs_node(inode);

	if (!node)
		return;
	(void)virtio_9p_close(node->fid);
	kfree(node->rel);
	kfree(node);
	inode->i_private = NULL;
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

const struct inode_io_operations hs_io_ops = {
	.read = hs_iread,
	.write = hs_iwrite,
	.truncate = hs_itruncate,
};

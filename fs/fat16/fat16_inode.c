/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fat16_inode.c
 * Description: FAT16 inode operations
 */

#include "fat16_internal.h"

/* Bring a named inode's copy of its directory entry up to date. */
int fat16_inode_ref(struct fat16_inode *fi)
{
	uint8_t *buf = NULL;
	uint32_t bytes = 0;
	int ret;

	if (fi->root)
		return -EISDIR;
	if (fi->ref.detached)
		return 0;
	ret = fat16_load_dir_buf(fi->v, fi->ref.at_root, fi->ref.dir_cluster, &buf,
				 &bytes);
	if (ret != 0)
		return ret;
	if ((fi->ref.index + 1U) * 32U > bytes)
		ret = -ENOENT;
	else
		memcpy(&fi->ref.de, buf + fi->ref.index * 32U, sizeof(fi->ref.de));
	kfree(buf);
	if (ret == 0 && (fi->ref.de.name[0] == 0 || fi->ref.de.name[0] == 0xE5))
		ret = -ENOENT;
	return ret;
}

int fat16_iopen(struct inode *inode, const char *path)
{
	char rel[FAT16_MAX_PATH];
	int at_root = 0;
	struct fat16_vol *v;
	struct fat16_inode *fi;
	int ret;

	v = fat16_find_mount(path, rel, sizeof(rel), &at_root);
	if (!v)
		return -ENOENT;
	fi = kcalloc(1, sizeof(*fi));
	if (!fi)
		return -ENOMEM;
	fi->v = v;
	if (at_root)
	{
		fi->root = 1;
		inode->i_private = fi;
		return 0;
	}
	ret = fat16_resolve_path(v, rel, 0, NULL, 0, &fi->ref, NULL, NULL);
	if (ret != 0)
	{
		kfree(fi);
		return ret;
	}
	inode->i_private = fi;
	return 0;
}

int fat16_istat(struct inode *inode, stat_t *buf)
{
	struct fat16_inode *fi = inode->i_private;
	int ret;

	if (fi->root)
	{
		memset(buf, 0, sizeof(*buf));
		buf->st_mode = S_IFDIR | 0777;
		buf->st_nlink = 1;
		return 0;
	}
	ret = fat16_inode_ref(fi);

	if (ret == 0)
		fat16_fill_stat(&fi->ref, buf);
	return ret;
}

int fat16_iread(struct inode *inode, void *buf, size_t count,
		       size_t *done, off_t offset)
{
	struct fat16_inode *fi = inode->i_private;
	int ret = fat16_inode_ref(fi);

	if (ret != 0)
		return ret;
	if (fi->ref.de.attr & FAT_ATTR_DIR)
		return -EISDIR;
	return fat16_read_file(fi->v, &fi->ref.de, buf, count, done, offset);
}

int fat16_iwrite(struct inode *inode, const void *buf, size_t count,
			size_t *done, off_t offset)
{
	struct fat16_inode *fi = inode->i_private;
	int ret = fat16_inode_ref(fi);

	if (ret != 0)
		return ret;
	if (fi->ref.de.attr & FAT_ATTR_DIR)
		return -EISDIR;
	return fat16_write_file(fi->v, &fi->ref, buf, count, done, offset);
}

int fat16_itruncate(struct inode *inode, size_t length)
{
	struct fat16_inode *fi = inode->i_private;
	int ret = fat16_inode_ref(fi);

	if (ret != 0)
		return ret;
	if (fi->ref.de.attr & FAT_ATTR_DIR)
		return -EISDIR;
	return fat16_ensure_size(fi->v, &fi->ref, length);
}

/* vfs_inode_ops.lookup: the entry @name of directory @dir. */
int fat16_ilookup(struct inode *dir, const char *name, stat_t *st)
{
	struct fat16_inode *fi = dir->i_private;
	struct fat16_ent_ref ref;
	int ret;

	if (!fi)
		return -ENOENT;
	if (fi->root)
	{
		ret = fat16_find_in_dir(fi->v, 1, 0, name, &ref);
	}
	else
	{
		ret = fat16_inode_ref(fi);
		if (ret != 0)
			return ret;
		if (!(fi->ref.de.attr & FAT_ATTR_DIR))
			return -ENOTDIR;
		ret = fat16_find_in_dir(fi->v, 0, fi->ref.de.cluster_lo, name, &ref);
	}
	if (ret != 0)
		return -ENOENT;
	fat16_fill_stat(&ref, st);
	return 0;
}

void fat16_ievict(struct inode *inode)
{
	struct fat16_inode *fi = inode->i_private;

	if (fi && fi->ref.detached && fi->ref.de.cluster_lo >= 2)
		(void)fat16_free_chain(fi->v, fi->ref.de.cluster_lo);
}

void fat16_irelease(struct inode *inode)
{
	kfree(inode->i_private);
	inode->i_private = NULL;
}

/* FAT keeps no owner and no mode: a change is taken and forgotten. */
static int fat16_isetattr(struct inode *inode, const struct iattr *ia)
{
	(void)inode;
	return ia->ia_valid & (ATTR_ATIME | ATTR_MTIME) ? -ENOSYS : 0;
}

const struct vfs_inode_ops fat16_inode_ops = {
	.lookup = fat16_ilookup,
	.open_inode = fat16_iopen,
	.stat = fat16_istat,
	.read = fat16_iread,
	.write = fat16_iwrite,
	.truncate = fat16_itruncate,
	.evict = fat16_ievict,
	.release = fat16_irelease,
	.readdir = fat16_ireaddir,
	.create = fat16_icreate,
	.mkdir = fat16_imkdir,
	.unlink = fat16_iunlink,
	.rmdir = fat16_irmdir,
	.setattr = fat16_isetattr,
	.rename = fat16_irename,
};

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: inode.c
 * Description: FAT16: inodes and their attributes.
 */

#include "fat16_internal.h"

/*
 * The inode number of a file is its directory slot (Linux i_pos): the
 * containing directory's first cluster (0 for the root) and the index.
 */
ino_t fat16_ref_ino(const struct fat16_ent_ref *ref)
{
	uint32_t dir = ref->at_root ? 0U : ref->dir_cluster;

	return (ino_t)(((dir << 16) | (ref->index & 0xFFFFU)) + 1U);
}

void fat16_fill_stat(const struct fat16_ent_ref *ref, stat_t *buf)
{
	memset(buf, 0, sizeof(*buf));
	buf->st_mode = (ref->de.attr & FAT_ATTR_DIR) ? (S_IFDIR | 0777)
						     : (S_IFREG | 0666);
	buf->st_size = ref->de.size;
	buf->st_nlink = ref->detached ? 0 : 1;
	buf->st_ino = fat16_ref_ino(ref);
}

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

int fat16_iopen(struct inode *inode, struct inode *dir, const char *name)
{
	const struct fat16_inode *parent = dir ? dir->i_private : NULL;
	struct fat16_inode *fi = kcalloc(1, sizeof(*fi));
	int ret = 0;

	if (!fi)
		return -ENOMEM;
	fi->v = inode->i_sb->s_fs_info;
	if (!dir)
		fi->root = 1;
	else
		ret = fat16_find_in_dir(fi->v, parent->root,
					parent->root ? 0 : parent->ref.de.cluster_lo,
					name, &fi->ref);
	if (ret != 0)
	{
		kfree(fi);
		return -ENOENT;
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
int fat16_isetattr(struct inode *inode, const struct iattr *ia)
{
	(void)inode;
	return ia->ia_valid & (ATTR_ATIME | ATTR_MTIME) ? -ENOSYS : 0;
}

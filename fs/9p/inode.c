/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: inode.c
 * Description: 9p: inodes and their attributes.
 */

#include "hostshare_internal.h"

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

/* inode_operations: a file through the fid its inode holds (Linux v9fs). */
int hs_iopen(struct inode *inode, struct inode *dir, const char *name)
{
	const struct hs_node *parent = dir ? dir->i_private : NULL;
	const char *base = parent ? parent->rel : "";
	size_t size = strlen(base) + 1 + strlen(name) + 1;
	struct hs_node *node = kcalloc(1, sizeof(*node));
	char *rel = kmalloc(size);
	uint32_t fid;
	int rc = -ENOMEM;

	if (!node || !rel)
		goto fail;
	(void)snprintf(rel, size, "%s%s%s", base, *base ? "/" : "", name);
	/* Only a regular file is opened for I/O; 9P walks from unopened fids. */
	if (S_ISREG(inode->i_mode))
		rc = virtio_9p_open(rel, &fid);
	else
		rc = virtio_9p_walk(rel, &fid);
	if (rc < 0)
		goto fail;
	node->fid = fid;
	node->rel = rel;
	inode->i_private = node;
	return 0;
fail:
	kfree(rel);
	kfree(node);
	return rc;
}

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

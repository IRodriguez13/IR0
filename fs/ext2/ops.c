/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: ops.c
 * Description: ext2 inode operations the VFS calls
 */

#include "ext2.h"

#include <ir0/errno.h>
#include <string.h>

struct ext2_vol *ext2_vol_of(const struct inode *inode)
{
	return inode->i_sb->s_fs_info;
}

int ext2_ilookup(struct inode *dir, const char *name, stat_t *st)
{
	struct ext2_vol *v = ext2_vol_of(dir);
	uint32_t ino;
	int ret = ext2_dir_find(v, (uint32_t)dir->i_ino, name, strlen(name),
				&ino);

	return ret == 0 ? ext2_stat_inode(v, ino, st) : ret;
}

int ext2_istat(struct inode *inode, stat_t *st)
{
	return ext2_stat_inode(ext2_vol_of(inode), (uint32_t)inode->i_ino, st);
}

int ext2_iread(struct inode *inode, void *buf, size_t count,
		      size_t *done, off_t offset)
{
	return ext2_file_read(ext2_vol_of(inode), (uint32_t)inode->i_ino, buf,
			      count, done, offset);
}

int ext2_iwrite(struct inode *inode, const void *buf, size_t count,
		       size_t *done, off_t offset)
{
	return ext2_file_write(ext2_vol_of(inode), (uint32_t)inode->i_ino, buf,
			       count, done, offset);
}

int ext2_itruncate(struct inode *inode, size_t length)
{
	return ext2_file_truncate(ext2_vol_of(inode), (uint32_t)inode->i_ino,
				  length);
}

void ext2_ievict(struct inode *inode)
{
	struct ext2_vol *v = ext2_vol_of(inode);
	uint32_t ino = (uint32_t)inode->i_ino;
	struct ext2_inode disk;

	if (ext2_read_inode(v, ino, &disk) == 0 && disk.i_links_count == 0 &&
	    disk.i_dtime == 0)
		ext2_delete_inode(v, ino, &disk);
}

int ext2_itmpfile(struct inode *dir, mode_t mode, stat_t *st)
{
	struct ext2_vol *v = ext2_vol_of(dir);
	uint32_t ino;
	int ret = ext2_new_inode(v, (uint32_t)dir->i_ino, mode, 0, 0, NULL, &ino);

	return ret == 0 ? ext2_stat_inode(v, ino, st) : ret;
}

int ext2_ilink(struct inode *inode, struct inode *dir, const char *name)
{
	if (strlen(name) > EXT2_NAME_MAX)
		return -ENAMETOOLONG;
	return ext2_add_link(ext2_vol_of(inode), (uint32_t)inode->i_ino,
			     (uint32_t)dir->i_ino, name);
}

int ext2_isetattr(struct inode *inode, const struct iattr *ia)
{
	struct ext2_vol *v = ext2_vol_of(inode);
	struct ext2_inode disk;
	int ret = ext2_read_inode(v, (uint32_t)inode->i_ino, &disk);

	return ret != 0 ? ret : ext2_setattr_ino(v, (uint32_t)inode->i_ino, &disk, ia);
}

static int ext2_imap_swap_extents(struct inode *inode,
				  struct ir0_swap_extents *out, dev_t *dev)
{
	struct ext2_vol *v = ext2_vol_of(inode);

	*dev = v->dev;
	return ext2_swap_extents(v, (uint32_t)inode->i_ino, out);
}

int ext2_ireaddir(struct inode *dir, struct vfs_dirent *entries, int max)
{
	return ext2_dir_list(ext2_vol_of(dir), (uint32_t)dir->i_ino, entries, max);
}

int ext2_icreate(struct inode *dir, const char *name, mode_t mode)
{
	return ext2_create_in(ext2_vol_of(dir), (uint32_t)dir->i_ino, name,
			      S_IFREG | ext2_masked(mode), 0, NULL);
}

int ext2_imkdir(struct inode *dir, const char *name, mode_t mode)
{
	return ext2_create_in(ext2_vol_of(dir), (uint32_t)dir->i_ino, name,
			      S_IFDIR | ext2_masked(mode), 0, NULL);
}

int ext2_iunlink(struct inode *dir, const char *name)
{
	return ext2_unlink_in(ext2_vol_of(dir), (uint32_t)dir->i_ino, name);
}

int ext2_irmdir(struct inode *dir, const char *name)
{
	return ext2_rmdir_in(ext2_vol_of(dir), (uint32_t)dir->i_ino, name);
}

int ext2_irename(struct inode *old_dir, const char *old_name,
			struct inode *new_dir, const char *new_name)
{
	if (ext2_vol_of(old_dir) != ext2_vol_of(new_dir))
		return -EXDEV;
	return ext2_rename_in(ext2_vol_of(old_dir), (uint32_t)old_dir->i_ino,
			      old_name, (uint32_t)new_dir->i_ino, new_name);
}

int ext2_isymlink(struct inode *dir, const char *name, const char *target)
{
	struct ext2_vol *v = ext2_vol_of(dir);

	if (strlen(target) >= v->block_size)
		return -ENAMETOOLONG;
	return ext2_create_in(v, (uint32_t)dir->i_ino, name, S_IFLNK | 0777, 0,
			      target);
}

int ext2_ireadlink(struct inode *inode, char *buf, size_t buflen)
{
	return ext2_readlink_ino(ext2_vol_of(inode), (uint32_t)inode->i_ino, buf,
				 buflen);
}

int ext2_imknod(struct inode *dir, const char *name, mode_t mode,
		       dev_t rdev)
{
	return ext2_create_in(ext2_vol_of(dir), (uint32_t)dir->i_ino, name,
			      mode & (S_IFMT | 07777), rdev, NULL);
}

const struct inode_operations ext2_inode_ops = {
	.lookup = ext2_ilookup,
	.stat = ext2_istat,
	.tmpfile = ext2_itmpfile,
	.link = ext2_ilink,
	.setattr = ext2_isetattr,
	.readdir = ext2_ireaddir,
	.create = ext2_icreate,
	.mkdir = ext2_imkdir,
	.unlink = ext2_iunlink,
	.rmdir = ext2_irmdir,
	.rename = ext2_irename,
	.symlink = ext2_isymlink,
	.readlink = ext2_ireadlink,
	.mknod = ext2_imknod,
};

const struct inode_io_operations ext2_io_ops = {
	.read = ext2_iread,
	.write = ext2_iwrite,
	.truncate = ext2_itruncate,
	.map_swap_extents = ext2_imap_swap_extents,
};

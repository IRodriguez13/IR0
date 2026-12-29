/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: namei.c
 * Description: ext2: names, made, moved and removed.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "ext2.h"
#include <ir0/cred.h>
#include <string.h>

/* -EEXIST when @dir has @name, 0 when it does not. */
static int ext2_name_free(struct ext2_vol *v, uint32_t dir, const char *name)
{
	uint32_t ino;
	int ret = ext2_dir_find(v, dir, name, strlen(name), &ino);

	if (ret == 0)
		return -EEXIST;
	return ret == -ENOENT ? 0 : ret;
}

void ext2_set_owner(struct ext2_inode *inode, uid_t uid, gid_t gid)
{
	inode->i_uid = (uint16_t)uid;
	inode->i_uid_high = (uint16_t)(uid >> 16);
	inode->i_gid = (uint16_t)gid;
	inode->i_gid_high = (uint16_t)(gid >> 16);
}

/*
 * @delta more names of @ino, or none: its change time moves too. Returns how
 * many it has then, never less than none: of two unlinks one sees 0. A file
 * that lost its last name has no other, unless it is @nameless by birth.
 */
static int ext2_change_links(struct ext2_vol *v, uint32_t ino, int delta,
			     int nameless)
{
	struct ext2_inode inode;
	int links = 0;
	int ret;

	mutex_lock(&v->inode_lock);
	ret = ext2_read_inode(v, ino, &inode);
	if (ret == 0 && delta > 0 && inode.i_links_count >= EXT2_LINK_MAX)
		ret = -EMLINK;
	if (ret == 0 && delta > 0 && inode.i_links_count == 0 && !nameless)
		ret = -ENOENT;
	if (ret == 0)
	{
		links = inode.i_links_count + delta;
		if (links < 0)
			links = 0;
		inode.i_links_count = (uint16_t)links;
		inode.i_ctime = ext2_now();
		ret = ext2_write_inode(v, ino, &inode);
	}
	mutex_unlock(&v->inode_lock);
	return ret != 0 ? ret : links;
}

/*
 * A new file of @mode with @nlink links and no name, near directory
 * @parent. @rdev is the number of a device, @target what a symlink holds.
 */
int ext2_new_inode(struct ext2_vol *v, uint32_t parent, mode_t mode,
			  uint16_t nlink, dev_t rdev, const char *target,
			  uint32_t *out)
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	size_t len = target ? strlen(target) : 0;
	struct ext2_inode inode;
	uint32_t ino;
	int ret = ext2_alloc_inode(v, parent, S_ISDIR(mode), &ino);

	if (ret != 0)
		return ret;
	memset(&inode, 0, sizeof(inode));
	inode.i_mode = (uint16_t)mode;
	inode.i_links_count = nlink;
	ext2_set_owner(&inode, cred ? cred->euid : 0, cred ? cred->egid : 0);
	inode.i_atime = ext2_now();
	inode.i_ctime = inode.i_atime;
	inode.i_mtime = inode.i_atime;
	if (S_ISCHR(mode) || S_ISBLK(mode))
		inode.i_block[rdev > 0xFFFF] = (uint32_t)rdev;
	if (S_ISDIR(mode))
		ret = ext2_dir_init(v, ino, &inode, parent);
	if (len > 0 && len < EXT2_FAST_SYMLINK_MAX)
	{
		memcpy(inode.i_block, target, len);
		inode.i_size = (uint32_t)len;
	}
	if (ret == 0)
		ret = ext2_init_inode(v, ino, &inode);
	if (ret == 0 && len >= EXT2_FAST_SYMLINK_MAX)
	{
		size_t done;

		ret = ext2_file_write(v, ino, target, len, &done, 0);
		if (ret == 0 && done != len)
			ret = -ENOSPC;
		if (ext2_read_inode(v, ino, &inode) != 0)
			ret = -EIO;
	}
	if (ret != 0)
		ext2_delete_inode(v, ino, &inode);
	*out = ino;
	return ret;
}

int ext2_create_in(struct ext2_vol *v, uint32_t parent, const char *name,
			  mode_t mode, dev_t rdev, const char *target)
{
	uint32_t ino;
	int ret = 0;

	if (strlen(name) > EXT2_NAME_MAX)
		return -ENAMETOOLONG;
	ret = ext2_name_free(v, parent, name);
	if (ret == 0 && S_ISDIR(mode))
		ret = ext2_change_links(v, parent, 1, 0); /* its ".." */
	if (ret < 0)
		return ret;
	ret = ext2_new_inode(v, parent, mode, S_ISDIR(mode) ? 2 : 1, rdev, target,
			     &ino);
	if (ret == 0)
	{
		ret = ext2_dir_add(v, parent, name, ino, mode);
		if (ret != 0)
		{
			struct ext2_inode inode;

			if (ext2_read_inode(v, ino, &inode) == 0)
				ext2_delete_inode(v, ino, &inode);
		}
	}
	if (ret != 0 && S_ISDIR(mode))
		(void)ext2_change_links(v, parent, -1, 0);
	return ret;
}

mode_t ext2_masked(mode_t mode)
{
	const struct ir0_task_cred *cred = ir0_current_cred();

	return mode & 07777 & ~(cred ? cred->umask : 0);
}

int ext2_readlink_ino(struct ext2_vol *v, uint32_t ino, char *buf,
			     size_t buflen)
{
	struct ext2_inode inode;
	size_t len;
	int ret = ext2_read_inode(v, ino, &inode);

	if (ret != 0)
		return ret;
	if (!S_ISLNK(inode.i_mode) || buflen == 0)
		return -EINVAL;
	len = inode.i_size < buflen - 1 ? inode.i_size : buflen - 1;
	if (inode.i_size < EXT2_FAST_SYMLINK_MAX)
		memcpy(buf, inode.i_block, len);
	else
		ret = ext2_file_read(v, ino, buf, len, &len, 0);
	if (ret != 0)
		return ret;
	buf[len] = '\0';
	return (int)inode.i_size;
}

/* @ino has @count names less; without any it goes. */
static int ext2_lost_names(struct ext2_vol *v, uint32_t ino, int count)
{
	struct ext2_inode inode;
	int links = ext2_change_links(v, ino, -count, 0);
	int ret;

	/* What is still in use stays until ext2_ievict() (Linux evict()). */
	if (links != 0 || inode_orphan(v->sb, ino))
		return links < 0 ? links : 0;
	ret = ext2_read_inode(v, ino, &inode);
	if (ret == 0)
		ext2_delete_inode(v, ino, &inode);
	return ret;
}

int ext2_unlink_in(struct ext2_vol *v, uint32_t parent, const char *name)
{
	struct ext2_inode inode;
	uint32_t ino;
	int ret = ext2_dir_find(v, parent, name, strlen(name), &ino);
	if (ret == 0)
		ret = ext2_read_inode(v, ino, &inode);
	if (ret != 0)
		return ret;
	if (S_ISDIR(inode.i_mode))
		return -EISDIR;
	ret = ext2_dir_remove(v, parent, name);
	if (ret != 0)
		return ret;
	return ext2_lost_names(v, ino, 1);
}

int ext2_rmdir_in(struct ext2_vol *v, uint32_t parent, const char *name)
{
	struct ext2_inode inode;
	uint32_t ino;
	int ret = ext2_dir_find(v, parent, name, strlen(name), &ino);
	if (ret == 0)
		ret = ext2_dir_empty(v, ino);
	if (ret == 0)
		ret = ext2_read_inode(v, ino, &inode);
	if (ret == 0)
		ret = ext2_dir_remove(v, parent, name);
	if (ret != 0)
		return ret;
	/* Its name and its "." */
	ret = ext2_lost_names(v, ino, inode.i_links_count);
	if (ret == 0)
		ret = ext2_change_links(v, parent, -1, 0);
	return ret < 0 ? ret : 0;
}

/* One more name for the file @ino, which @dir does not have. */
int ext2_add_link(struct ext2_vol *v, uint32_t ino, uint32_t dir,
			 const char *name, int nameless)
{
	struct ext2_inode inode;
	int ret = ext2_name_free(v, dir, name);

	if (ret == 0)
		ret = ext2_change_links(v, ino, 1, nameless);
	if (ret < 0)
		return ret;
	ret = ext2_read_inode(v, ino, &inode);
	if (ret == 0)
		ret = ext2_dir_add(v, dir, name, ino, inode.i_mode);
	/* An O_TMPFILE file waits for another try, or for its last close. */
	if (ret != 0 && nameless)
		(void)ext2_change_links(v, ino, -1, 0);
	else if (ret != 0)
		(void)ext2_lost_names(v, ino, 1);
	return ret;
}

/*
 * The new name is there all along: one write makes it refer to the file in
 * place of what it had, which goes last (Linux ext2_rename()). The VFS
 * refused a directory moved below itself and a target of another kind. A
 * directory that changes parent takes its ".." with it, and the link that is
 * on the parent.
 */
int ext2_rename_in(struct ext2_vol *v, uint32_t old_dir,
			  const char *old_name, uint32_t new_dir,
			  const char *new_name)
{
	struct ext2_inode inode;
	struct ext2_inode gone;
	uint32_t ino;
	uint32_t victim = 0;
	int moves;
	int links; /* what @new_dir gains */
	int ret = ext2_dir_find(v, old_dir, old_name, strlen(old_name), &ino);

	if (ret == 0)
		ret = ext2_read_inode(v, ino, &inode);
	if (ret != 0)
		return ret;
	ret = ext2_dir_find(v, new_dir, new_name, strlen(new_name), &victim);
	if (ret == -ENOENT)
		ret = strlen(new_name) > EXT2_NAME_MAX ? -ENAMETOOLONG : 0;
	else if (ret == 0)
		ret = ext2_read_inode(v, victim, &gone);
	if (ret == 0 && victim && S_ISDIR(gone.i_mode))
		ret = ext2_dir_empty(v, victim);
	if (ret != 0 || victim == ino)
		return ret;
	moves = S_ISDIR(inode.i_mode) && old_dir != new_dir;
	links = moves - (victim && S_ISDIR(gone.i_mode));
	if (links > 0)
		ret = ext2_change_links(v, new_dir, links, 0);
	if (ret < 0)
		return ret;
	ret = victim ? ext2_dir_set(v, new_dir, new_name, ino, inode.i_mode)
		     : ext2_dir_add(v, new_dir, new_name, ino, inode.i_mode);
	if (ret != 0)
	{
		if (links > 0)
			(void)ext2_change_links(v, new_dir, -links, 0);
		return ret;
	}
	ret = ext2_change_links(v, ino, 0, 0);
	if (ret >= 0)
		ret = ext2_dir_remove(v, old_dir, old_name);
	if (ret == 0 && moves)
		ret = ext2_dir_set(v, ino, "..", new_dir, S_IFDIR);
	if (ret == 0 && moves)
		ret = ext2_change_links(v, old_dir, -1, 0);
	if (ret >= 0 && links < 0)
		ret = ext2_change_links(v, new_dir, links, 0);
	if (ret < 0 || !victim)
		return ret < 0 ? ret : 0;
	return ext2_lost_names(v, victim,
			       S_ISDIR(gone.i_mode) ? gone.i_links_count : 1);
}

int ext2_ilookup(struct inode *dir, const char *name, stat_t *st)
{
	struct ext2_vol *v = ext2_vol_of(dir);
	uint32_t ino;
	int ret = ext2_dir_find(v, (uint32_t)dir->i_ino, name, strlen(name),
				&ino);

	return ret == 0 ? ext2_stat_inode(v, ino, st) : ret;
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
			     (uint32_t)dir->i_ino, name,
			     (inode->i_state & I_LINKABLE) != 0);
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
	.own_locks = true,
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

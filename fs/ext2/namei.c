/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: namei.c
 * Description: ext2 names, and the operations the VFS calls
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "ext2.h"

#include <ir0/cred.h>
#include <ir0/errno.h>
#include <ir0/swap.h>
#include <string.h>

/*
 * Follow @path from the root of its volume; the VFS has followed the
 * symlinks. With @last the final name is copied there, NAME_MAX + 1 bytes,
 * and @ino is its directory.
 */
static int ext2_walk(const char *path, struct ext2_vol **vol, uint32_t *ino,
		     char *last)
{
	const char *p;
	struct ext2_vol *v = ext2_vol_of_path(path, &p);
	uint32_t at = EXT2_ROOT_INO;

	if (!v)
		return -ENOENT;
	*vol = v;
	while (*p == '/')
		p++;
	if (last && *p == '\0')
		return -EBUSY;
	while (*p != '\0')
	{
		const char *end = strchr(p, '/');
		size_t len = end ? (size_t)(end - p) : strlen(p);
		const char *next = p + len;
		int ret;

		while (*next == '/')
			next++;
		if (len > EXT2_NAME_MAX)
			return -ENAMETOOLONG;
		if (last && *next == '\0')
		{
			memcpy(last, p, len);
			last[len] = '\0';
			break;
		}
		ret = ext2_dir_find(v, at, p, len, &at);
		if (ret != 0)
			return ret;
		p = next;
	}
	*ino = at;
	return 0;
}

/* The inode @path names. */
static int ext2_lookup_path(const char *path, struct ext2_vol **v,
			    uint32_t *ino, struct ext2_inode *inode)
{
	int ret = ext2_walk(path, v, ino, NULL);

	return ret == 0 ? ext2_read_inode(*v, *ino, inode) : ret;
}

/* -EEXIST when @dir has @name, 0 when it does not. */
static int ext2_name_free(struct ext2_vol *v, uint32_t dir, const char *name)
{
	uint32_t ino;
	int ret = ext2_dir_find(v, dir, name, strlen(name), &ino);

	if (ret == 0)
		return -EEXIST;
	return ret == -ENOENT ? 0 : ret;
}

static void ext2_set_owner(struct ext2_inode *inode, uid_t uid, gid_t gid)
{
	inode->i_uid = (uint16_t)uid;
	inode->i_uid_high = (uint16_t)(uid >> 16);
	inode->i_gid = (uint16_t)gid;
	inode->i_gid_high = (uint16_t)(gid >> 16);
}

static int ext2_change_links(struct ext2_vol *v, uint32_t ino, int delta)
{
	struct ext2_inode inode;
	int ret = ext2_read_inode(v, ino, &inode);

	if (ret != 0)
		return ret;
	if (delta > 0 && inode.i_links_count >= EXT2_LINK_MAX)
		return -EMLINK;
	if (delta < 0 && inode.i_links_count == 0)
		return -EIO;
	inode.i_links_count = (uint16_t)(inode.i_links_count + delta);
	inode.i_ctime = ext2_now();
	return ext2_write_inode(v, ino, &inode);
}

/*
 * A new file of @mode with @nlink links and no name, near directory
 * @parent. @rdev is the number of a device, @target what a symlink holds.
 */
static int ext2_new_inode(struct ext2_vol *v, uint32_t parent, mode_t mode,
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

static int ext2_create_at(const char *path, mode_t mode, dev_t rdev,
			  const char *target)
{
	char name[EXT2_NAME_MAX + 1];
	struct ext2_vol *v;
	uint32_t parent;
	uint32_t ino;
	int ret = ext2_walk(path, &v, &parent, name);

	if (ret == 0)
		ret = ext2_name_free(v, parent, name);
	if (ret == 0 && S_ISDIR(mode))
		ret = ext2_change_links(v, parent, 1); /* its ".." */
	if (ret != 0)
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
		(void)ext2_change_links(v, parent, -1);
	return ret;
}

static mode_t ext2_masked(mode_t mode)
{
	const struct ir0_task_cred *cred = ir0_current_cred();

	return mode & 07777 & ~(cred ? cred->umask : 0);
}

static int ext2_mkdir(const char *path, mode_t mode)
{
	return ext2_create_at(path, S_IFDIR | ext2_masked(mode), 0, NULL);
}

static int ext2_create(const char *path, mode_t mode)
{
	return ext2_create_at(path, S_IFREG | ext2_masked(mode), 0, NULL);
}

static int ext2_mknod(const char *path, mode_t mode, dev_t rdev)
{
	return ext2_create_at(path, mode & (S_IFMT | 07777), rdev, NULL);
}

static int ext2_symlink(const char *target, const char *linkpath)
{
	const char *rel;
	const struct ext2_vol *v = ext2_vol_of_path(linkpath, &rel);

	if (v && strlen(target) >= v->block_size)
		return -ENAMETOOLONG;
	return ext2_create_at(linkpath, S_IFLNK | 0777, 0, target);
}

static int ext2_readlink(const char *path, char *buf, size_t buflen)
{
	struct ext2_inode inode;
	struct ext2_vol *v;
	uint32_t ino;
	size_t len;
	int ret = ext2_lookup_path(path, &v, &ino, &inode);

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

static int ext2_unlink(const char *path)
{
	char name[EXT2_NAME_MAX + 1];
	struct ext2_inode inode;
	struct ext2_vol *v;
	uint32_t parent;
	uint32_t ino;
	int ret = ext2_walk(path, &v, &parent, name);

	if (ret == 0)
		ret = ext2_dir_find(v, parent, name, strlen(name), &ino);
	if (ret == 0)
		ret = ext2_read_inode(v, ino, &inode);
	if (ret != 0)
		return ret;
	if (S_ISDIR(inode.i_mode))
		return -EISDIR;
	ret = ext2_dir_remove(v, parent, name);
	if (ret != 0)
		return ret;
	if (inode.i_links_count > 0)
		inode.i_links_count--;
	inode.i_ctime = ext2_now();
	/* A file still open stays until ext2_ievict() (Linux evict()). */
	if (inode.i_links_count == 0 && !inode_orphan(v->sb, ino))
	{
		ext2_delete_inode(v, ino, &inode);
		return 0;
	}
	return ext2_write_inode(v, ino, &inode);
}

static int ext2_rmdir(const char *path)
{
	char name[EXT2_NAME_MAX + 1];
	struct ext2_inode inode;
	struct ext2_vol *v;
	uint32_t parent;
	uint32_t ino;
	int ret = ext2_walk(path, &v, &parent, name);

	if (ret == 0)
		ret = ext2_dir_find(v, parent, name, strlen(name), &ino);
	if (ret == 0)
		ret = ext2_dir_empty(v, ino);
	if (ret == 0)
		ret = ext2_read_inode(v, ino, &inode);
	if (ret == 0)
		ret = ext2_dir_remove(v, parent, name);
	if (ret != 0)
		return ret;
	ext2_delete_inode(v, ino, &inode);
	return ext2_change_links(v, parent, -1);
}

/* One more name for the file @ino, which @dir does not have. */
static int ext2_add_link(struct ext2_vol *v, uint32_t ino, uint32_t dir,
			 const char *name)
{
	struct ext2_inode inode;
	int ret = ext2_change_links(v, ino, 1);

	if (ret != 0)
		return ret;
	ret = ext2_read_inode(v, ino, &inode);
	if (ret == 0)
		ret = ext2_dir_add(v, dir, name, ino, inode.i_mode);
	if (ret != 0)
		(void)ext2_change_links(v, ino, -1);
	return ret;
}

static int ext2_link(const char *oldpath, const char *newpath)
{
	char name[EXT2_NAME_MAX + 1];
	struct ext2_inode inode;
	struct ext2_vol *v;
	struct ext2_vol *to;
	uint32_t parent;
	uint32_t ino;
	int ret = ext2_lookup_path(oldpath, &v, &ino, &inode);

	if (ret == 0)
		ret = ext2_walk(newpath, &to, &parent, name);
	if (ret != 0)
		return ret;
	if (to != v)
		return -EXDEV;
	if (S_ISDIR(inode.i_mode))
		return -EPERM;
	ret = ext2_name_free(v, parent, name);
	return ret == 0 ? ext2_add_link(v, ino, parent, name) : ret;
}

/*
 * The VFS has removed the target, and refused a directory moved below
 * itself. A directory that changes parent takes its ".." with it, and the
 * link that is on the parent.
 */
static int ext2_rename(const char *oldpath, const char *newpath)
{
	char old_name[EXT2_NAME_MAX + 1];
	char new_name[EXT2_NAME_MAX + 1];
	struct ext2_inode inode;
	struct ext2_vol *v;
	struct ext2_vol *to;
	uint32_t old_dir;
	uint32_t new_dir;
	uint32_t ino;
	int moves;
	int ret = ext2_walk(oldpath, &v, &old_dir, old_name);

	if (ret == 0)
		ret = ext2_walk(newpath, &to, &new_dir, new_name);
	if (ret != 0)
		return ret;
	if (to != v)
		return -EXDEV;
	ret = ext2_dir_find(v, old_dir, old_name, strlen(old_name), &ino);
	if (ret == 0)
		ret = ext2_read_inode(v, ino, &inode);
	if (ret == 0)
		ret = ext2_name_free(v, new_dir, new_name);
	if (ret != 0)
		return ret;
	moves = S_ISDIR(inode.i_mode) && old_dir != new_dir;
	if (moves)
		ret = ext2_change_links(v, new_dir, 1);
	if (ret != 0)
		return ret;
	ret = ext2_dir_add(v, new_dir, new_name, ino, inode.i_mode);
	if (ret != 0)
	{
		if (moves)
			(void)ext2_change_links(v, new_dir, -1);
		return ret;
	}
	inode.i_ctime = ext2_now();
	ret = ext2_write_inode(v, ino, &inode);
	if (ret == 0)
		ret = ext2_dir_remove(v, old_dir, old_name);
	if (ret == 0 && moves)
		ret = ext2_dir_set_parent(v, ino, new_dir);
	if (ret == 0 && moves)
		ret = ext2_change_links(v, old_dir, -1);
	return ret;
}

/* What @ia names on inode @ino, and its change time (Linux ext2_setattr()). */
static int ext2_setattr_ino(struct ext2_vol *v, uint32_t ino,
			    struct ext2_inode *inode, const struct iattr *ia)
{
	uid_t owner = inode->i_uid | (uid_t)inode->i_uid_high << 16;
	gid_t group = inode->i_gid | (gid_t)inode->i_gid_high << 16;

	if (ia->ia_valid & ATTR_UID)
		owner = ia->ia_uid;
	if (ia->ia_valid & ATTR_GID)
		group = ia->ia_gid;
	ext2_set_owner(inode, owner, group);
	if (ia->ia_valid & ATTR_MODE)
		inode->i_mode = (uint16_t)((inode->i_mode & S_IFMT) | (ia->ia_mode & 07777));
	inode->i_ctime = ext2_now();
	return ext2_write_inode(v, ino, inode);
}

static int ext2_chown(const char *path, uid_t owner, gid_t group)
{
	struct iattr ia = { .ia_uid = owner, .ia_gid = group };
	struct ext2_inode inode;
	struct ext2_vol *v;
	uint32_t ino;
	int ret = ext2_lookup_path(path, &v, &ino, &inode);

	if (ret != 0)
		return ret;
	/* chown(2): -1 leaves that owner as it is. */
	if (owner != (uid_t)-1)
		ia.ia_valid |= ATTR_UID;
	if (group != (gid_t)-1)
		ia.ia_valid |= ATTR_GID;
	return ext2_setattr_ino(v, ino, &inode, &ia);
}

static int ext2_chmod(const char *path, mode_t mode)
{
	struct iattr ia = { .ia_valid = ATTR_MODE, .ia_mode = mode };
	struct ext2_inode inode;
	struct ext2_vol *v;
	uint32_t ino;
	int ret = ext2_lookup_path(path, &v, &ino, &inode);

	return ret != 0 ? ret : ext2_setattr_ino(v, ino, &inode, &ia);
}

/* Linux setattr_prepare(): who may write a file may only set both to now. */
static int ext2_utimens(const char *path, const struct timespec times[2])
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	struct ext2_inode inode;
	struct ext2_vol *v;
	uint32_t ino;
	stat_t st;
	int ret = ext2_lookup_path(path, &v, &ino, &inode);

	if (ret == 0)
		ret = ext2_stat_inode(v, ino, &st);
	if (ret != 0)
		return ret;
	if (!ir0_cred_is_root() && (!cred || cred->euid != st.st_uid) &&
	    (times || generic_permission(cred, &st, ACCESS_WRITE) != 0))
		return times ? -EPERM : -EACCES;
	inode.i_ctime = ext2_now();
	inode.i_atime = times ? (uint32_t)times[0].tv_sec : inode.i_ctime;
	inode.i_mtime = times ? (uint32_t)times[1].tv_sec : inode.i_ctime;
	return ext2_write_inode(v, ino, &inode);
}

static int ext2_stat(const char *path, stat_t *st)
{
	struct ext2_vol *v;
	uint32_t ino;
	int ret = ext2_walk(path, &v, &ino, NULL);

	return ret == 0 ? ext2_stat_inode(v, ino, st) : ret;
}

static int ext2_readdir(const char *path, struct vfs_dirent *entries, int max)
{
	struct ext2_vol *v;
	uint32_t ino;
	int ret = ext2_walk(path, &v, &ino, NULL);

	return ret == 0 ? ext2_dir_list(v, ino, entries, max) : ret;
}

static int ext2_read(const char *path, void *buf, size_t count, size_t *done,
		     off_t offset)
{
	struct ext2_vol *v;
	uint32_t ino;
	int ret = ext2_walk(path, &v, &ino, NULL);

	return ret == 0 ? ext2_file_read(v, ino, buf, count, done, offset) : ret;
}

static int ext2_write(const char *path, const void *buf, size_t count,
		      size_t *done, off_t offset)
{
	struct ext2_vol *v;
	uint32_t ino;
	int ret = ext2_walk(path, &v, &ino, NULL);

	return ret == 0 ? ext2_file_write(v, ino, buf, count, done, offset) : ret;
}

static int ext2_truncate(const char *path, size_t length)
{
	struct ext2_vol *v;
	uint32_t ino;
	int ret = ext2_walk(path, &v, &ino, NULL);

	return ret == 0 ? ext2_file_truncate(v, ino, length) : ret;
}

static int ext2_map_swap_extents(const char *path, struct ir0_swap_extents *out,
				 dev_t *dev)
{
	struct ext2_vol *v;
	uint32_t ino;
	int ret = ext2_walk(path, &v, &ino, NULL);

	if (ret != 0)
		return ret;
	*dev = v->dev;
	return ext2_swap_extents(v, ino, out);
}

static struct ext2_vol *ext2_vol_of(const struct inode *inode)
{
	return inode->i_sb->s_fs_info;
}

static int ext2_ilookup(struct inode *dir, const char *name, stat_t *st)
{
	struct ext2_vol *v = ext2_vol_of(dir);
	uint32_t ino;
	int ret = ext2_dir_find(v, (uint32_t)dir->i_ino, name, strlen(name),
				&ino);

	return ret == 0 ? ext2_stat_inode(v, ino, st) : ret;
}

static int ext2_istat(struct inode *inode, stat_t *st)
{
	return ext2_stat_inode(ext2_vol_of(inode), (uint32_t)inode->i_ino, st);
}

static int ext2_iread(struct inode *inode, void *buf, size_t count,
		      size_t *done, off_t offset)
{
	return ext2_file_read(ext2_vol_of(inode), (uint32_t)inode->i_ino, buf,
			      count, done, offset);
}

static int ext2_iwrite(struct inode *inode, const void *buf, size_t count,
		       size_t *done, off_t offset)
{
	return ext2_file_write(ext2_vol_of(inode), (uint32_t)inode->i_ino, buf,
			       count, done, offset);
}

static int ext2_itruncate(struct inode *inode, size_t length)
{
	return ext2_file_truncate(ext2_vol_of(inode), (uint32_t)inode->i_ino,
				  length);
}

static void ext2_ievict(struct inode *inode)
{
	struct ext2_vol *v = ext2_vol_of(inode);
	uint32_t ino = (uint32_t)inode->i_ino;
	struct ext2_inode disk;

	if (ext2_read_inode(v, ino, &disk) == 0 && disk.i_links_count == 0 &&
	    disk.i_dtime == 0)
		ext2_delete_inode(v, ino, &disk);
}

static int ext2_itmpfile(struct inode *dir, mode_t mode, stat_t *st)
{
	struct ext2_vol *v = ext2_vol_of(dir);
	uint32_t ino;
	int ret = ext2_new_inode(v, (uint32_t)dir->i_ino, mode, 0, 0, NULL, &ino);

	return ret == 0 ? ext2_stat_inode(v, ino, st) : ret;
}

static int ext2_ilink(struct inode *inode, struct inode *dir, const char *name)
{
	if (strlen(name) > EXT2_NAME_MAX)
		return -ENAMETOOLONG;
	return ext2_add_link(ext2_vol_of(inode), (uint32_t)inode->i_ino,
			     (uint32_t)dir->i_ino, name);
}

static int ext2_isetattr(struct inode *inode, const struct iattr *ia)
{
	struct ext2_vol *v = ext2_vol_of(inode);
	struct ext2_inode disk;
	int ret = ext2_read_inode(v, (uint32_t)inode->i_ino, &disk);

	return ret != 0 ? ret : ext2_setattr_ino(v, (uint32_t)inode->i_ino, &disk, ia);
}

static const struct vfs_inode_ops ext2_inode_ops = {
	.lookup = ext2_ilookup,
	.stat = ext2_istat,
	.read = ext2_iread,
	.write = ext2_iwrite,
	.truncate = ext2_itruncate,
	.evict = ext2_ievict,
	.tmpfile = ext2_itmpfile,
	.link = ext2_ilink,
	.setattr = ext2_isetattr,
};

struct vfs_ops ext2_ops = {
	.stat = ext2_stat,
	.mkdir = ext2_mkdir,
	.create = ext2_create,
	.unlink = ext2_unlink,
	.rmdir = ext2_rmdir,
	.link = ext2_link,
	.rename = ext2_rename,
	.mknod = ext2_mknod,
	.symlink = ext2_symlink,
	.readlink = ext2_readlink,
	.chown = ext2_chown,
	.chmod = ext2_chmod,
	.readdir = ext2_readdir,
	.read = ext2_read,
	.write = ext2_write,
	.truncate = ext2_truncate,
	.utimens = ext2_utimens,
	.map_swap_extents = ext2_map_swap_extents,
	.iops = &ext2_inode_ops,
};

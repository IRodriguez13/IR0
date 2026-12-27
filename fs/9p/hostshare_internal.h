
/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <ir0/kmem.h>
#include <fs/vfs.h>
#include <ir0/errno.h>
#include <ir0/inode.h>
#include <ir0/virtio_9p.h>
#include <ir0/stat.h>
#include <string.h>
#include <stddef.h>

extern char g_mount_point[VFS_PATH_MAX];
extern int g_mounted;


struct hs_node
{
	uint32_t fid;
	char *rel;
};

extern const struct vfs_inode_ops hs_inode_ops;
extern struct vfs_ops hs_ops;

const char *rel_of(const char *path);
ino_t hs_qid_ino(uint64_t qid);
void hs_root_stat(stat_t *buf);
int hs_stat(const char *path, stat_t *buf);
int hs_mkdir_one(const char *rel, mode_t mode);
int hs_mkdir(const char *path, mode_t mode);
int hs_create(const char *path, mode_t mode);
int hs_truncate(const char *path, size_t length);
int hs_readdir(const char *path, struct vfs_dirent *entries, int max);
int hs_unlink(const char *path);
int hs_rmdir(const char *path);
int hs_link(const char *oldpath, const char *newpath);
int hs_rename(const char *oldpath, const char *newpath);
int hs_symlink(const char *target, const char *linkpath);
int hs_readlink(const char *path, char *buf, size_t buflen);
int hs_iopen(struct inode *inode, const char *path);
int hs_mount(const char *dev, const char *dir);
int hs_umount(const char *dir);
int hs_statfs(const char *path, struct ir0_statfs *buf);
struct hs_node *hs_node(const struct inode *inode);
uint32_t hs_fid(const struct inode *inode);
int hs_child_rel(struct inode *dir, const char *name, char *out, size_t out_sz);
int hs_ireaddir(struct inode *dir, struct vfs_dirent *entries, int max);
int hs_icreate(struct inode *dir, const char *name, mode_t mode);
int hs_imkdir(struct inode *dir, const char *name, mode_t mode);
int hs_iunlink(struct inode *dir, const char *name);
int hs_irmdir(struct inode *dir, const char *name);
int hs_isymlink(struct inode *dir, const char *name, const char *target);
int hs_ireadlink(struct inode *inode, char *buf, size_t buflen);
int hs_istat(struct inode *inode, stat_t *buf);
int hs_ilookup(struct inode *dir, const char *name, stat_t *buf);
int hs_itruncate(struct inode *inode, size_t length);
void hs_irelease(struct inode *inode);
void hs_fill_stat(stat_t *buf, uint64_t size, uint32_t mode, uint64_t qid, uint64_t nlink);
void hs_root_stat(stat_t *buf);
int hs_read(const char *path, void *buf, size_t count, size_t *bytes_read, off_t offset);
int hs_write(const char *path, const void *buf, size_t count, size_t *bytes_written, off_t offset);
int hs_iopen(struct inode *inode, const char *path);
int hs_irename(struct inode *old_dir, const char *old_name, struct inode *new_dir, const char *new_name);
int hs_iread(struct inode *inode, void *buf, size_t count, size_t *done, off_t offset);
int hs_iwrite(struct inode *inode, const void *buf, size_t count, size_t *done, off_t offset);

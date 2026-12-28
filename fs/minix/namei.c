/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: namei.c
 * Description: MINIX v1: names, made, moved and removed.
 */

#include "minix_fs_internal.h"

int minix_imkdir(struct inode *dir, const char *name, mode_t mode)
{
  static const char *blocked[] = {
    "pid.new", "pid", "lock", "stat.new", "status.new", NULL
  };
  minix_inode_t parent;
  minix_inode_t created;
  uint16_t existing;
  uint16_t ino;
  uint32_t zone;
  uint8_t block[MINIX_BLOCK_SIZE] = {0};
  minix_dir_entry_t *entries = (minix_dir_entry_t *)block;
  const struct ir0_task_cred *cr = ir0_current_cred();
  int ret;
  int bi;
  size_t i;

  if (!minix_fs.initialized)
    return -ENODEV;
  if (!name || !name[0] || strlen(name) > MINIX_NAME_LEN)
    return -EINVAL;
  for (bi = 0; blocked[bi]; bi++)
  {
    if (strcmp(name, blocked[bi]) == 0)
      return -EEXIST;
  }
  ret = minix_parent_dir(dir, &parent);
  if (ret != 0)
    return ret;
  existing = minix_fs_find_dir_entry(&parent, name);
  if (existing != 0)
    return -EEXIST;
  ino = minix_alloc_inode();
  if (ino == 0)
    return -ENOSPC;
  memset(&created, 0, sizeof(created));
  created.i_mode = MINIX_IFDIR | ((mode & ~(cr ? cr->umask : (mode_t)0)) & 01777);
  created.i_uid = cr ? (uint16_t)cr->euid : 0;
  created.i_gid = cr ? (uint8_t)cr->egid : 0;
  created.i_size = MINIX_BLOCK_SIZE;
  created.i_time = minix_now_seconds();
  created.i_nlinks = 2;
  zone = minix_alloc_zone();
  if (zone == 0)
  {
    minix_fs_free_inode(ino);
    return -ENOSPC;
  }
  created.i_zone[0] = zone;
  entries[0].inode = ino;
  strncpy(entries[0].name, ".", MINIX_NAME_LEN);
  entries[1].inode = (uint16_t)dir->i_ino;
  strncpy(entries[1].name, "..", MINIX_NAME_LEN);
  for (i = 2; i < MINIX_BLOCK_SIZE / sizeof(minix_dir_entry_t); i++)
    entries[i].inode = 0;
  if (minix_write_block(zone, block) != 0 ||
      minix_fs_write_inode(ino, &created) != 0 ||
      minix_fs_add_dir_entry(&parent, name, ino) != 0)
  {
    minix_free_zone(zone);
    minix_fs_free_inode(ino);
    return -EIO;
  }
  parent.i_nlinks++;
  parent.i_time = minix_now_seconds();
  if (minix_fs_write_inode((uint16_t)dir->i_ino, &parent) != 0)
    return -EIO;
  return minix_sync_zone_bitmap() != 0 ? -EIO : 0;
}

/* The file @ino, no directory, has one name less; the last one frees it. */
static int minix_lost_name(uint16_t ino, minix_inode_t *file)
{
  if (file->i_nlinks > 0)
    file->i_nlinks--;
  if (file->i_nlinks == 0 && !inode_orphan(minix_sb, ino))
    return minix_inode_release(ino, file);
  return minix_fs_write_inode(ino, file);
}

/* 0, or -ENOTEMPTY when @dir has more than "." and "..". */
static int minix_dir_empty(const minix_inode_t *dir)
{
  int z;

  for (z = 0; z < MINIX_DIRECT_ZONES; z++)
  {
    uint8_t block[MINIX_BLOCK_SIZE];
    minix_dir_entry_t *entries = (minix_dir_entry_t *)block;
    int n = MINIX_BLOCK_SIZE / (int)sizeof(minix_dir_entry_t);
    int j;

    if (dir->i_zone[z] == 0)
      continue;
    if (minix_read_block(dir->i_zone[z], block) != 0)
      return -EIO;
    for (j = 0; j < n; j++)
    {
      char shown[MINIX_NAME_LEN + 1];

      if (entries[j].inode == 0)
        continue;
      minix_dirent_name(&entries[j], shown);
      if (strcmp(shown, ".") != 0 && strcmp(shown, "..") != 0)
        return -ENOTEMPTY;
    }
  }
  return 0;
}

static int minix_free_dir(uint16_t ino, const minix_inode_t *dir)
{
  int z;

  for (z = 0; z < MINIX_DIRECT_ZONES; z++)
  {
    if (dir->i_zone[z] != 0)
      minix_free_zone(dir->i_zone[z]);
  }
  return minix_fs_free_inode(ino);
}

int minix_iunlink(struct inode *dir, const char *name)
{
  minix_inode_t parent;
  minix_inode_t file;
  uint16_t ino;
  int ret = minix_parent_dir(dir, &parent);

  if (ret != 0)
    return ret;
  ino = minix_fs_find_dir_entry(&parent, name);
  if (ino == 0)
    return -ENOENT;
  if (minix_read_inode(ino, &file) != 0)
    return -EIO;
  if ((file.i_mode & MINIX_IFMT) == MINIX_IFDIR)
    return -EISDIR;
  if (minix_fs_remove_dir_entry(&parent, name) != 0)
    return -EIO;
  if (minix_lost_name(ino, &file) != 0)
    return -EIO;
  parent.i_time = minix_now_seconds();
  return minix_fs_write_inode((uint16_t)dir->i_ino, &parent) != 0 ? -EIO : 0;
}

int minix_irmdir(struct inode *dir, const char *name)
{
  minix_inode_t parent;
  minix_inode_t victim;
  uint16_t ino;
  int ret = minix_parent_dir(dir, &parent);

  if (ret != 0)
    return ret;
  ino = minix_fs_find_dir_entry(&parent, name);
  if (ino == 0 || ino == 1)
    return -ENOENT;
  if (minix_read_inode(ino, &victim) != 0)
    return -EIO;
  if ((victim.i_mode & MINIX_IFMT) != MINIX_IFDIR)
    return -ENOTDIR;
  ret = minix_dir_empty(&victim);
  if (ret != 0)
    return ret;
  if (minix_fs_remove_dir_entry(&parent, name) != 0)
    return -EIO;
  if (minix_free_dir(ino, &victim) != 0)
    return -EIO;
  if (parent.i_nlinks > 2)
    parent.i_nlinks--;
  parent.i_time = minix_now_seconds();
  return minix_fs_write_inode((uint16_t)dir->i_ino, &parent) != 0 ? -EIO : 0;
}

int minix_ilink(struct inode *inode, struct inode *dir, const char *name)
{
  minix_inode_t node;
  minix_inode_t parent;
  uint16_t ino = (uint16_t)inode->i_ino;
  int ret;

  if (strlen(name) > MINIX_NAME_LEN)
    return -ENAMETOOLONG;
  ret = minix_parent_dir(dir, &parent);
  if (ret != 0)
    return ret;
  if (minix_read_inode(ino, &node) != 0)
    return -EIO;
  if (minix_fs_find_dir_entry(&parent, name) != 0)
    return -EEXIST;
  if (node.i_nlinks == UINT8_MAX)
    return -EMLINK;
  ret = minix_fs_add_dir_entry(&parent, name, ino);
  if (ret != 0)
    return ret;
  parent.i_time = minix_now_seconds();
  if (minix_fs_write_inode((uint16_t)dir->i_ino, &parent) != 0)
    return -EIO;
  node.i_nlinks++;
  return minix_fs_write_inode(ino, &node) != 0 ? -EIO : 0;
}

int minix_irename(struct inode *old_dir, const char *old_name,
		  struct inode *new_dir, const char *new_name)
{
  minix_inode_t node;
  minix_inode_t npar;
  minix_inode_t opar;
  minix_inode_t gone;
  uint16_t ino;
  uint16_t victim;
  uint16_t oino = (uint16_t)old_dir->i_ino;
  uint16_t nino = (uint16_t)new_dir->i_ino;
  int isdir;
  int links; /* what the new directory gains */
  int ret;

  if (!new_name || strlen(new_name) > MINIX_NAME_LEN)
    return -ENAMETOOLONG;
  ret = minix_parent_dir(new_dir, &npar);
  if (ret != 0)
    return ret;
  ret = minix_parent_dir(old_dir, &opar);
  if (ret != 0)
    return ret;
  ino = minix_fs_find_dir_entry(&opar, old_name);
  if (ino == 0)
    return -ENOENT;
  if (minix_read_inode(ino, &node) != 0)
    return -EIO;
  isdir = (node.i_mode & MINIX_IFMT) == MINIX_IFDIR;
  victim = minix_fs_find_dir_entry(&npar, new_name);
  if (victim == ino)
    return 0;
  if (victim != 0 && minix_read_inode(victim, &gone) != 0)
    return -EIO;
  if (victim != 0 && isdir)
  {
    ret = minix_dir_empty(&gone);
    if (ret != 0)
      return ret;
  }
  links = (isdir && oino != nino) - (isdir && victim != 0);
  if (links > 0 && npar.i_nlinks == UINT8_MAX)
    return -EMLINK;
  /* The new name is there all along: one write changes what it refers to. */
  ret = victim != 0 ? minix_dir_set_entry(&npar, new_name, ino)
                    : minix_fs_add_dir_entry(&npar, new_name, ino);
  if (ret != 0)
    return ret;
  npar.i_nlinks = (uint8_t)(npar.i_nlinks + links);
  npar.i_time = minix_now_seconds();
  if (minix_fs_write_inode(nino, &npar) != 0)
    return -EIO;
  if (minix_read_inode(oino, &opar) != 0)
    return -EIO;
  ret = minix_fs_remove_dir_entry(&opar, old_name);
  if (ret != 0)
    return ret;
  if (isdir && oino != nino)
  {
    if (opar.i_nlinks > 2)
      opar.i_nlinks--;
    ret = minix_dir_set_entry(&node, "..", nino);
    if (ret != 0)
      return ret;
  }
  opar.i_time = minix_now_seconds();
  if (minix_fs_write_inode(oino, &opar) != 0)
    return -EIO;
  if (victim == 0)
    return 0;
  ret = isdir ? minix_free_dir(victim, &gone) : minix_lost_name(victim, &gone);
  return ret != 0 ? -EIO : 0;
}

static int minix_new_at(struct inode *dir, const char *name, mode_t mode,
			dev_t rdev, uint16_t *ino_out)
{
  minix_inode_t parent;
  minix_inode_t created;
  uint16_t ino;
  const struct ir0_task_cred *cr = ir0_current_cred();

  if (!minix_fs.initialized || !minix_root_block_present())
    return -ENODEV;
  if (!name || !name[0] || strlen(name) > MINIX_NAME_LEN)
    return -EINVAL;
  if (!dir || dir->i_ino == 0 || dir->i_ino > UINT16_MAX)
    return -EINVAL;
  if (minix_read_inode((uint32_t)dir->i_ino, &parent) != 0)
    return -EIO;
  if ((parent.i_mode & MINIX_IFMT) != MINIX_IFDIR)
    return -ENOTDIR;
  if (minix_fs_find_dir_entry(&parent, name) != 0)
    return -EEXIST;
  ino = minix_alloc_inode();
  if (ino == 0)
    return -ENOSPC;
  if (minix_sync_inode_bitmap() != 0)
  {
    minix_fs_free_inode(ino);
    return -EIO;
  }
  memset(&created, 0, sizeof(created));
  created.i_mode = (uint16_t)((mode & MINIX_IFMT) | (mode & 07777));
  created.i_uid = cr ? (uint16_t)cr->euid : 0;
  created.i_gid = cr ? (uint8_t)cr->egid : 0;
  created.i_time = minix_now_seconds();
  created.i_nlinks = 1;
  if (S_ISCHR(mode) || S_ISBLK(mode))
    created.i_zone[0] = (uint16_t)rdev;
  if (minix_fs_write_inode(ino, &created) != 0 ||
      minix_fs_add_dir_entry(&parent, name, ino) != 0)
  {
    minix_fs_free_inode(ino);
    (void)minix_sync_inode_bitmap();
    return -EIO;
  }
  parent.i_time = minix_now_seconds();
  (void)minix_fs_write_inode((uint16_t)dir->i_ino, &parent);
  if (ino_out)
    *ino_out = ino;
  return 0;
}

int minix_icreate(struct inode *dir, const char *name, mode_t mode)
{
  const struct ir0_task_cred *cr = ir0_current_cred();
  mode_t effective = mode & ~(cr ? cr->umask : (mode_t)0);

  return minix_new_at(dir, name, MINIX_IFREG | (effective & 07777), 0, NULL);
}

int minix_imknod(struct inode *dir, const char *name, mode_t mode, dev_t rdev)
{
  if ((S_ISCHR(mode) || S_ISBLK(mode)) && rdev > 0xFFFF)
    return -EINVAL;
  return minix_new_at(dir, name, mode, rdev, NULL);
}

int minix_isymlink(struct inode *dir, const char *name, const char *target)
{
  size_t len = strlen(target);
  size_t done = 0;
  uint16_t ino = 0;
  int ret;

  if (len >= MINIX_BLOCK_SIZE)
    return -ENAMETOOLONG;
  ret = minix_new_at(dir, name, MINIX_IFLNK | 0777, 0, &ino);
  if (ret != 0 || len == 0)
    return ret;
  ret = minix_write_ino(ino, target, len, &done, 0);
  if (ret == 0 && done != len)
    ret = -ENOSPC;
  if (ret != 0)
    (void)minix_iunlink(dir, name);
  return ret;
}

int minix_ireadlink(struct inode *inode, char *buf, size_t buflen)
{
  minix_inode_t disk;
  size_t done = 0;
  int ret;

  if (!inode || inode->i_ino == 0 || inode->i_ino > UINT16_MAX)
    return -ENOENT;
  if (minix_read_inode((uint32_t)inode->i_ino, &disk) != 0)
    return -EIO;
  if ((disk.i_mode & MINIX_IFMT) != MINIX_IFLNK)
    return -EINVAL;
  ret = minix_read_ino(inode->i_ino, buf, buflen - 1, &done, 0);
  if (ret != 0)
    return ret;
  buf[done] = '\0';
  return (int)disk.i_size;
}

/* inode_operations.lookup: the entry @name of directory @dir. */
static int minix_ilookup(struct inode *dir, const char *name, stat_t *st)
{
	minix_inode_t dinode;
	uint16_t ino;

	if (dir->i_ino == 0 || dir->i_ino > UINT16_MAX)
		return -EINVAL;
	if (minix_read_inode((uint32_t)dir->i_ino, &dinode) != 0)
		return -EIO;
	if ((dinode.i_mode & MINIX_IFMT) != MINIX_IFDIR)
		return -ENOTDIR;
	ino = minix_fs_find_dir_entry(&dinode, name);
	if (ino == 0)
		return -ENOENT;
	return minix_stat_ino(ino, st);
}

const struct inode_operations minix_inode_ops = {
	.lookup = minix_ilookup,
	.stat = minix_istat,
	.readdir = minix_ireaddir,
	.create = minix_icreate,
	.mkdir = minix_imkdir,
	.unlink = minix_iunlink,
	.rmdir = minix_irmdir,
	.rename = minix_irename,
	.symlink = minix_isymlink,
	.readlink = minix_ireadlink,
	.mknod = minix_imknod,
	.link = minix_ilink,
	.setattr = minix_isetattr,
};

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fs/minix/minix_dir.c
 * Description: MINIX directory operations: mkdir/rmdir/unlink/link/ls/readdir.
 */

#include "minix_fs_internal.h"
#include <ir0/kmem.h>

/* Free inode @inode_num (on-disk copy @inode) and every zone it owns. */
int minix_inode_release(uint16_t inode_num, minix_inode_t *inode)
{
  minix_inode_truncate_zones(inode, inode_num, inode->i_size, 0);
  inode->i_size = 0;
  if (minix_fs_write_inode(inode_num, inode) != 0)
    return -EIO;
  if (minix_fs_free_inode(inode_num) != 0)
  {
    klog_error("MINIX", "Could not free inode");
    return -EIO;
  }
  return 0;
}

/* super_operations.evict_inode: the last reference to an unlinked file went. */
void minix_evict_ino(ino_t ino)
{
  minix_inode_t inode;

  if (!minix_fs.initialized || ino == 0 || ino > UINT16_MAX)
    return;
  if (minix_read_inode((uint32_t)ino, &inode) != 0 || inode.i_nlinks != 0)
    return;
  (void)minix_inode_release((uint16_t)ino, &inode);
}

/* The entries of a directory, "." and ".." included. */
static int minix_list_dir(const minix_inode_t *dir_inode,
			  struct vfs_dirent *entries, int max_entries)
{
	int entry_count = 0;

  for (int i = 0; i < MINIX_DIRECT_ZONES && entry_count < max_entries; i++) {

    if (dir_inode->i_zone[i] == 0)
			continue;
		uint8_t block_buffer[MINIX_BLOCK_SIZE];

    if (minix_read_block(dir_inode->i_zone[i], block_buffer) != 0)
			continue;

    minix_dir_entry_t *minix_entries = (minix_dir_entry_t *)block_buffer;

    int num_entries = MINIX_BLOCK_SIZE / sizeof(minix_dir_entry_t);

		for (int j = 0; j < num_entries && entry_count < max_entries; j++) {
			if (minix_entries[j].inode == 0)
				continue;

			if (minix_entries[j].name[0] == '\0')
				continue;

			if ((unsigned char)minix_entries[j].name[0] <= ' ')
				continue;

			minix_dirent_name(&minix_entries[j],
					  entries[entry_count].name);

			minix_inode_t target_inode;
			entries[entry_count].ino = minix_entries[j].inode;
			if (minix_read_inode(minix_entries[j].inode, &target_inode) != 0) {
				entries[entry_count].type = DT_UNKNOWN;
			} else {
				entries[entry_count].type = S_DT(target_inode.i_mode);
			}
			entry_count++;
		}
	}
	return entry_count;
}

int minix_ireaddir(struct inode *dir, struct vfs_dirent *entries, int max)
{
	minix_inode_t dinode;

	if (dir->i_ino == 0 || dir->i_ino > UINT16_MAX)
		return -EINVAL;
	if (minix_read_inode((uint32_t)dir->i_ino, &dinode) != 0)
		return -EIO;
	if (!minix_is_dir(&dinode))
		return -ENOTDIR;
	return minix_list_dir(&dinode, entries, max);
}

/* Point the entry @name of directory @dir at inode @ino. */
static int minix_dir_set_entry(const minix_inode_t *dir, const char *name,
                               uint16_t ino)
{
  uint8_t block[MINIX_BLOCK_SIZE];
  int z;

  for (z = 0; z < MINIX_DIRECT_ZONES; z++)
  {
    minix_dir_entry_t *e = (minix_dir_entry_t *)block;
    int n = MINIX_BLOCK_SIZE / (int)sizeof(minix_dir_entry_t);
    int i;

    if (dir->i_zone[z] == 0 || minix_read_block(dir->i_zone[z], block) != 0)
      continue;
    for (i = 0; i < n; i++)
    {
      if (e[i].inode != 0 && strncmp(e[i].name, name, MINIX_NAME_LEN) == 0)
      {
        e[i].inode = ino;
        return minix_write_block(dir->i_zone[z], block) == 0 ? 0 : -EIO;
      }
    }
  }
  return -ENOENT;
}

static int minix_parent_dir(struct inode *dir, minix_inode_t *out)
{
  if (!dir || dir->i_ino == 0 || dir->i_ino > UINT16_MAX)
    return -EINVAL;
  if (minix_read_inode((uint32_t)dir->i_ino, out) != 0)
    return -EIO;
  if ((out->i_mode & MINIX_IFMT) != MINIX_IFDIR)
    return -ENOTDIR;
  return 0;
}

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
  if (file.i_nlinks > 0)
    file.i_nlinks--;
  if (file.i_nlinks == 0 && !inode_orphan(minix_sb, ino))
  {
    if (minix_inode_release(ino, &file) != 0)
      return -EIO;
  }
  else if (minix_fs_write_inode(ino, &file) != 0)
    return -EIO;
  parent.i_time = minix_now_seconds();
  return minix_fs_write_inode((uint16_t)dir->i_ino, &parent) != 0 ? -EIO : 0;
}

int minix_irmdir(struct inode *dir, const char *name)
{
  minix_inode_t parent;
  minix_inode_t victim;
  uint16_t ino;
  int z;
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
  for (z = 0; z < MINIX_DIRECT_ZONES; z++)
  {
    uint8_t block[MINIX_BLOCK_SIZE];
    minix_dir_entry_t *entries = (minix_dir_entry_t *)block;
    int n = MINIX_BLOCK_SIZE / (int)sizeof(minix_dir_entry_t);
    int j;

    if (victim.i_zone[z] == 0)
      continue;
    if (minix_read_block(victim.i_zone[z], block) != 0)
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
  if (minix_fs_remove_dir_entry(&parent, name) != 0)
    return -EIO;
  for (z = 0; z < MINIX_DIRECT_ZONES; z++)
  {
    if (victim.i_zone[z] != 0)
      minix_free_zone(victim.i_zone[z]);
  }
  if (minix_fs_free_inode(ino) != 0)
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
  uint16_t ino;
  uint16_t oino = (uint16_t)old_dir->i_ino;
  uint16_t nino = (uint16_t)new_dir->i_ino;
  int isdir;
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
  if (minix_fs_find_dir_entry(&npar, new_name) != 0)
    return -EEXIST;
  isdir = (node.i_mode & MINIX_IFMT) == MINIX_IFDIR;
  if (isdir && oino != nino && npar.i_nlinks == UINT8_MAX)
    return -EMLINK;
  ret = minix_fs_add_dir_entry(&npar, new_name, ino);
  if (ret != 0)
    return ret;
  if (isdir && oino != nino)
    npar.i_nlinks++;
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
  return minix_fs_write_inode(oino, &opar) != 0 ? -EIO : 0;
}

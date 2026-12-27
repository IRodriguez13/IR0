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

int minix_fs_mkdir(const char *path, mode_t mode)
{
  if (!minix_fs.initialized)
  {
    return -ENODEV;
  }

  if (!path || strlen(path) == 0)
  {
    return -EINVAL;
  }

  if (strcmp(path, "/") == 0)
  {
    return -EEXIST;
  }

  if (!minix_root_block_present())
  {
    return -EIO;
  }

  char *parent_path __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!parent_path)
    return -ENOMEM;
  char dirname[64];

  int rc_split = minix_fs_split_path(path, parent_path, dirname);
  if (rc_split != 0)
  {
    return rc_split;
  }

  {
    static const char *blocked[] = {
      "pid.new", "pid", "lock", "stat.new", "status.new", NULL
    };
    int bi;

    for (bi = 0; blocked[bi]; bi++)
    {
      if (strcmp(dirname, blocked[bi]) == 0)
        return -EEXIST;
    }
  }

  minix_inode_t parent_inode;
  minix_inode_t *parent_inode_ptr = minix_fs_find_inode(parent_path);
  if (!parent_inode_ptr)
  {
    return -ENOENT;
  }

  memcpy(&parent_inode, parent_inode_ptr, sizeof(minix_inode_t));

  if ((parent_inode.i_mode & MINIX_IFMT) != MINIX_IFDIR)
  {
    return -ENOTDIR;
  }

  uint16_t existing_inode = minix_fs_find_dir_entry(&parent_inode, dirname);
  if (existing_inode != 0)
  {
    minix_inode_t existing;

    if (minix_read_inode(existing_inode, &existing) == 0 &&
        (existing.i_mode & MINIX_IFMT) == 0)
    {
      if (minix_fs_remove_dir_entry(&parent_inode, dirname) != 0)
        return -EIO;
      minix_fs_free_inode(existing_inode);
    }
    else
    {
      return -EEXIST;
    }
  }

  uint16_t new_inode_num = minix_alloc_inode();
  if (new_inode_num == 0)
  {
    return -ENOSPC;
  }
  uint16_t parent_inode_num = minix_fs_get_inode_number(parent_path);
  if (parent_inode_num == 0)
  {
    minix_fs_free_inode(new_inode_num);
    return -EIO;
  }

  minix_inode_t new_inode;
  memset(&new_inode, 0, sizeof(minix_inode_t));

  // Apply umask to mode
  {
    const struct ir0_task_cred *cr = ir0_current_cred();

    mode_t effective_mode = mode & ~(cr ? cr->umask : (mode_t)0);
    /* POSIX: a new directory is owned by the creator's effective IDs. */
    /* Linux vfs_mkdir(): S_IRWXUGO | S_ISVTX of the requested mode. */
    new_inode.i_mode = MINIX_IFDIR | (effective_mode & 01777);
    new_inode.i_uid = cr ? (uint16_t)cr->euid : (uint16_t)0;
    new_inode.i_gid = cr ? (uint8_t)cr->egid : (uint8_t)0;
  }
  new_inode.i_size = MINIX_BLOCK_SIZE; // One block for . and ..
  new_inode.i_time = minix_now_seconds();
  new_inode.i_nlinks = 2; // . and ..

  // Allocate and initialize directory block
  uint32_t zone = minix_alloc_zone();
  if (zone == 0)
  {
    minix_fs_free_inode(new_inode_num);
    return -ENOSPC;
  }
  new_inode.i_zone[0] = zone;

  // Initialize directory block with . and ..
  uint8_t block_buffer[MINIX_BLOCK_SIZE] = {0};
  minix_dir_entry_t *entries = (minix_dir_entry_t *)block_buffer;

  // Add . entry (self)
  entries[0].inode = new_inode_num;
  strncpy(entries[0].name, ".", MINIX_NAME_LEN);

  // Add .. entry (parent)
  entries[1].inode = parent_inode_num;
  strncpy(entries[1].name, "..", MINIX_NAME_LEN);

  // Clear remaining entries
  size_t max_entries = MINIX_BLOCK_SIZE / sizeof(minix_dir_entry_t);
  for (size_t i = 2; i < max_entries; i++)
  {
    entries[i].inode = 0;
    memset(entries[i].name, 0, MINIX_NAME_LEN);
  }

  if (minix_write_block(zone, block_buffer) != 0)
  {
    minix_free_zone(zone);
    minix_fs_free_inode(new_inode_num);
    return -EIO;
  }

  if (minix_fs_write_inode(new_inode_num, &new_inode) != 0)
  {
    minix_free_zone(zone);
    minix_fs_free_inode(new_inode_num);
    return -EIO;
  }

  if (minix_fs_add_dir_entry(&parent_inode, dirname, new_inode_num) != 0)
  {
    minix_free_zone(zone);
    minix_fs_free_inode(new_inode_num);
    return -EIO;
  }

  parent_inode.i_nlinks++;
  parent_inode.i_time = minix_now_seconds();

  if (minix_fs_write_inode(parent_inode_num, &parent_inode) != 0)
  {
    return -EIO;
  }

  if (minix_sync_zone_bitmap() != 0)
    return -EIO;

  return 0;
}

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

/* vfs_inode_ops.evict: the last reference to an unlinked file went. */
void minix_evict_ino(ino_t ino)
{
  minix_inode_t inode;

  if (!minix_fs.initialized || ino == 0 || ino > UINT16_MAX)
    return;
  if (minix_read_inode((uint32_t)ino, &inode) != 0 || inode.i_nlinks != 0)
    return;
  (void)minix_inode_release((uint16_t)ino, &inode);
}

int minix_fs_rm(const char *path)
{
  if (!minix_fs.initialized)
  {
    klog_error("MINIX", "MINIX filesystem not initialized");
    return -ENODEV;
  }
  if (ir0_swap_path_busy(path))
    return -ETXTBSY;

  if (!path || strlen(path) == 0)
  {
    klog_error("MINIX", "No file path specified");
    return -EINVAL;
  }

  if (strcmp(path, "/") == 0)
  {
    klog_error("MINIX", "Cannot remove root directory");
    return -EPERM;
  }

  /*
   * Snapshot child + parent: find_inode() returns a shared static buffer.
   * vfs_rename is link()+unlink(); unlink must decrement i_nlinks and only
   * free the inode at 0. Freeing while another name still points at the
   * inode (the rename destination) lets the next creat() reuse it — firstboot
   * then left /etc/shadow,/etc/group,/etc/fb.done as hardlinks to "ok\n".
   */
  uint16_t file_inode_num = minix_fs_get_inode_number(path);
  if (file_inode_num == 0)
  {
    klog_error_fmt("MINIX", "rm: '%s': No such file", path);
    return -ENOENT;
  }

  minix_inode_t file_inode;
  if (minix_read_inode(file_inode_num, &file_inode) != 0)
    return -EIO;

  if ((file_inode.i_mode & MINIX_IFMT) == MINIX_IFDIR)
    return -EISDIR;

  char *parent_path __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!parent_path)
    return -ENOMEM;
  char filename[64];

  int rc_split = minix_fs_split_path(path, parent_path, filename);
  if (rc_split != 0)
  {
    klog_error("MINIX", "Invalid path");
    return rc_split;
  }

  minix_inode_t *parent_inode_ptr = minix_fs_find_inode(parent_path);
  if (!parent_inode_ptr)
  {
    klog_error("MINIX", "Parent directory not found");
    return -ENOENT;
  }

  minix_inode_t parent_inode;
  memcpy(&parent_inode, parent_inode_ptr, sizeof(minix_inode_t));

  if (minix_fs_remove_dir_entry(&parent_inode, filename) != 0)
  {
    klog_error("MINIX", "Could not remove directory entry");
    return -EIO;
  }

  if (file_inode.i_nlinks > 0)
    file_inode.i_nlinks--;

  /*
   * The last name is gone. A file the VFS still holds open stays, blocks
   * and all, until minix_ievict() at its last close (Linux evict()).
   */
  if (file_inode.i_nlinks == 0 && !inode_orphan(minix_sb, file_inode_num))
  {
    int rc_release = minix_inode_release(file_inode_num, &file_inode);

    if (rc_release != 0)
      return rc_release;
  }
  else if (minix_fs_write_inode(file_inode_num, &file_inode) != 0)
  {
    return -EIO;
  }

  uint16_t parent_inode_num = minix_fs_get_inode_number(parent_path);
  if (parent_inode_num != 0)
  {
    if (minix_fs_write_inode(parent_inode_num, &parent_inode) != 0)
    {
      klog_warn("MINIX", "Could not update parent directory");
      return -EIO;
    }
  }

  return 0;
}

int minix_fs_link(const char *oldpath, const char *newpath)
{
  if (!minix_fs.initialized)
  {
    klog_error("MINIX", "MINIX filesystem not initialized");
    return -ENODEV;
  }

  if (!oldpath || !newpath || strlen(oldpath) == 0 || strlen(newpath) == 0)
  {
    klog_error("MINIX", "Invalid path specified");
    return -EINVAL;
  }

  /*
   * Snapshot the old inode immediately: minix_fs_find_inode() returns a
   * pointer into a shared static buffer that every later lookup clobbers.
   * Holding the raw pointer across find_inode(newpath)/find_inode(parent)
   * would alias the parent directory inode onto old_inode and write its
   * IFDIR contents back to old_inode_num — corrupting the renamed file into
   * a directory (a later open reported "is a directory" for a file).
   */
  minix_inode_t *old_inode_ptr = minix_fs_find_inode(oldpath);
  if (!old_inode_ptr)
  {
    klog_error_fmt("MINIX", "ln: '%s': No such file", oldpath);
    return -ENOENT;
  }

  minix_inode_t old_inode;
  memcpy(&old_inode, old_inode_ptr, sizeof(minix_inode_t));

  // Cannot create hard link to a directory
  if ((old_inode.i_mode & MINIX_IFMT) == MINIX_IFDIR)
  {
    klog_error("MINIX", "ln: cannot create hard link to directory");
    return -EPERM;
  }

  // Check if new path already exists
  if (minix_fs_find_inode(newpath) != NULL)
  {
    klog_error_fmt("MINIX", "ln: '%s': File exists", newpath);
    return -EEXIST;
  }

  // Get the inode number of the old file
  uint16_t old_inode_num = minix_fs_get_inode_number(oldpath);
  if (old_inode_num == 0)
  {
    klog_error("MINIX", "Could not get inode number");
    return -EIO;
  }

  // Split new path into parent directory and filename
  char *parent_path __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!parent_path)
    return -ENOMEM;
  char filename[64];
  int rc_split = minix_fs_split_path(newpath, parent_path, filename);
  if (rc_split != 0)
  {
    klog_error("MINIX", "Invalid new path");
    return rc_split;
  }

  // Get parent directory inode (snapshot before any further lookups)
  minix_inode_t *parent_inode_ptr = minix_fs_find_inode(parent_path);
  if (!parent_inode_ptr)
  {
    klog_error_fmt("MINIX", "ln: '%s': No such directory", parent_path);
    return -ENOENT;
  }

  minix_inode_t parent_inode;
  memcpy(&parent_inode, parent_inode_ptr, sizeof(minix_inode_t));

  // Verify parent is a directory
  if ((parent_inode.i_mode & MINIX_IFMT) != MINIX_IFDIR)
  {
    klog_error("MINIX", "ln: parent is not a directory");
    return -ENOTDIR;
  }

  // Add new directory entry pointing to the old inode
  if (minix_fs_add_dir_entry(&parent_inode, filename, old_inode_num) != 0)
  {
    klog_error("MINIX", "Could not add directory entry");
    return -EIO;
  }

  // Increment link count on the (snapshotted) inode and persist it
  old_inode.i_nlinks++;
  if (minix_fs_write_inode(old_inode_num, &old_inode) != 0)
  {
    klog_error("MINIX", "Could not update inode");
    return -EIO;
  }

  // Write updated parent directory
  uint16_t parent_inode_num = minix_fs_get_inode_number(parent_path);
  if (parent_inode_num != 0)
  {
    if (minix_fs_write_inode(parent_inode_num, &parent_inode) != 0)
    {
      klog_warn("MINIX", "Could not update parent directory");
    }
  }

  return 0;
}

/**
 * Remove a directory
 * @param path Path to the directory to remove
 * @return 0 on success, -1 on error
 */
int minix_fs_rmdir(const char *path)
{
  if (!minix_fs.initialized)
  {
    klog_error("MINIX", "MINIX filesystem not initialized");
    return -ENODEV;
  }

  if (!path || *path == '\0')
  {
    klog_error("MINIX", "No directory path specified");
    return -EINVAL;
  }

  if (strcmp(path, "/") == 0)
  {
    klog_error("MINIX", "Cannot remove root directory");
    return -EPERM;
  }

  /* Get inode number first */
  uint16_t dir_inode_num = minix_fs_get_inode_number(path);
  if (dir_inode_num == 0)
    return -ENOENT;

  /* Read inode directly from disk to ensure we have latest version */
  minix_inode_t dir_inode;
  if (minix_read_inode(dir_inode_num, &dir_inode) != 0)
    return -EIO;

  if ((dir_inode.i_mode & MINIX_IFMT) != MINIX_IFDIR)
    return -ENOTDIR;

  // Check if directory is empty (only . and .. allowed)
  bool is_empty = true;

  for (int i = 0; i < MINIX_DIRECT_ZONES && is_empty; i++)
  {
    uint32_t zone = dir_inode.i_zone[i];
    if (zone == 0)
    {
      continue; // No more zones
    }

    uint8_t block_buffer[MINIX_BLOCK_SIZE] = {0};
    if (minix_read_block(zone, block_buffer) != 0)
    {
      klog_error("MINIX", "Could not read directory block");
      return -EIO;
    }

    minix_dir_entry_t *entries = (minix_dir_entry_t *)block_buffer;
    int num_entries = MINIX_BLOCK_SIZE / sizeof(minix_dir_entry_t);

    for (int j = 0; j < num_entries; j++)
    {
      // Skip empty entries
      if (entries[j].inode == 0)
      {
        continue;
      }

      // Only allow . and ..
      if (strcmp(entries[j].name, ".") != 0 &&
          strcmp(entries[j].name, "..") != 0)
      {
        is_empty = false;
        break;
      }
    }
  }

  if (!is_empty)
    return -ENOTEMPTY;

  char *parent_path __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!parent_path)
    return -ENOMEM;
  char dirname[64] = {0};

  int rc_split = minix_fs_split_path(path, parent_path, dirname);
  if (rc_split != 0)
    return rc_split;

  minix_inode_t *parent_inode_ptr = minix_fs_find_inode(parent_path);
  if (!parent_inode_ptr)
    return -ENOENT;

  minix_inode_t parent_inode;
  memcpy(&parent_inode, parent_inode_ptr, sizeof(minix_inode_t));

  if (minix_fs_remove_dir_entry(&parent_inode, dirname) != 0)
    return -EIO;

  /* Free all zones used by the directory */
  for (int i = 0; i < MINIX_DIRECT_ZONES; i++)
  {
    if (dir_inode.i_zone[i] != 0)
    {
      minix_free_zone(dir_inode.i_zone[i]);
      dir_inode.i_zone[i] = 0;
    }
  }

  if (minix_fs_free_inode(dir_inode_num) != 0)
    return -EIO;

  uint16_t parent_inode_num = minix_fs_get_inode_number(parent_path);
  if (parent_inode_num != 0)
  {
    if (parent_inode.i_nlinks > 2)
      parent_inode.i_nlinks--;
    parent_inode.i_time = minix_now_seconds();
    if (minix_fs_write_inode(parent_inode_num, &parent_inode) != 0)
      return -EIO;
  }

  return 0;
}

static int minix_backend_classified;

/*
 * minix_create - VFS create backend (path + mode only; no open flags).
 */
int minix_create(const char *path, mode_t mode)
{
  int ret;

  ret = minix_fs_touch(path, mode);
  if (ret == 0 && !minix_backend_classified)
  {
    minix_backend_classified = 1;
    if (DEBUG_VFS)
      klog_info("MINIX", "CLASSIFY MINIX_BACKEND_ONLY_CONFIRMED");
  }
  return ret;
}

/*
 * minix_fs_readdir - Read directory entries for VFS readdir
 */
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

int minix_fs_readdir(const char *path, struct vfs_dirent *entries, int max_entries)
{
	minix_inode_t *dir_inode = minix_fs_find_inode(path);

	if (!dir_inode)
		return -ENOENT;
	if (!minix_is_dir(dir_inode))
		return -ENOTDIR;
	return minix_list_dir(dir_inode, entries, max_entries);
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

/*
 * vfs_ops.rename: move the name @oldpath to @newpath, which the VFS has
 * made free (Linux minix_rename()). A directory that changes parent
 * takes its ".." along: the old parent loses a link, the new one gains it.
 */
int minix_fs_rename(const char *oldpath, const char *newpath)
{
  char *old_parent __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!old_parent)
    return -ENOMEM;
  char *new_parent __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!new_parent)
    return -ENOMEM;
  char old_name[64];
  char new_name[64];
  minix_inode_t node;
  minix_inode_t opar;
  minix_inode_t npar;
  minix_inode_t *found;
  uint16_t ino;
  uint16_t oino;
  uint16_t nino;
  int isdir;
  int ret;

  if (!minix_fs.initialized)
    return -ENODEV;
  ret = minix_fs_split_path(oldpath, old_parent, old_name);
  if (ret == 0)
    ret = minix_fs_split_path(newpath, new_parent, new_name);
  if (ret != 0)
    return ret;
  if (strlen(new_name) > MINIX_NAME_LEN)
    return -ENAMETOOLONG;
  ino = minix_fs_get_inode_number(oldpath);
  oino = minix_fs_get_inode_number(old_parent);
  nino = minix_fs_get_inode_number(new_parent);
  if (ino == 0 || oino == 0 || nino == 0)
    return -ENOENT;
  if (minix_read_inode(ino, &node) != 0)
    return -EIO;
  found = minix_fs_find_inode(new_parent);
  if (!found)
    return -ENOENT;
  memcpy(&npar, found, sizeof(npar));
  if ((npar.i_mode & MINIX_IFMT) != MINIX_IFDIR)
    return -ENOTDIR;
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

  /* Read the old parent after the add: it may be the same directory. */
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
  return 0;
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

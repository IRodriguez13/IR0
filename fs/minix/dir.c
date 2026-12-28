/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: dir.c
 * Description: MINIX v1: the entries of a directory.
 */

#include "minix_fs_internal.h"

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
int minix_dir_set_entry(const minix_inode_t *dir, const char *name,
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

int minix_parent_dir(struct inode *dir, minix_inode_t *out)
{
  if (!dir || dir->i_ino == 0 || dir->i_ino > UINT16_MAX)
    return -EINVAL;
  if (minix_read_inode((uint32_t)dir->i_ino, out) != 0)
    return -EIO;
  if ((out->i_mode & MINIX_IFMT) != MINIX_IFDIR)
    return -ENOTDIR;
  return 0;
}

/*
 * MINIX i_time is a POSIX time_t (seconds); the kernel clock counts
 * milliseconds since boot.
 */
/*
 * MINIX i_time is a Unix epoch, not an uptime. Seeding it from milliseconds
 * since boot dated every file on the root volume to a few seconds after
 * 1970-01-01, which is what ls -l showed. The wall clock comes from the RTC
 * at boot and ticks once a second.
 */
/*
 * Copy an on-disk directory name into a NUL-terminated buffer.
 *
 * MINIX stores names in a fixed 14-byte field with no terminator when the
 * name uses the whole field. Treating that field as a C string reads into
 * the next directory entry: a directory walk reported a 14-character name
 * with trailing garbage as "Invalid argument", and a lookup of any such
 * name compared past the field and never matched.
 */
void minix_dirent_name(const minix_dir_entry_t *e,
			      char out[MINIX_NAME_LEN + 1])
{
	int k;

	for (k = 0; k < MINIX_NAME_LEN; k++)
	{
		out[k] = e->name[k];
		if (out[k] == '\0')
			return;
	}
	out[MINIX_NAME_LEN] = '\0';
}

uint16_t minix_fs_find_dir_entry(const minix_inode_t *dir_inode,
                                 const char *name)
{
  if (!dir_inode || !name || (dir_inode->i_mode & MINIX_IFMT) != MINIX_IFDIR)
  {
    return 0;
  }

  // Leer todas las zonas del directorio
  for (int i = 0; i < MINIX_DIRECT_ZONES; i++)
  {
    if (dir_inode->i_zone[i] == 0)
    {
      continue; // Zona vacía
    }

    uint8_t block_buffer[MINIX_BLOCK_SIZE];
    if (minix_read_block(dir_inode->i_zone[i], block_buffer) != 0)
    {
      continue;
    }

    // Buscar en las entradas del directorio
    minix_dir_entry_t *entries = (minix_dir_entry_t *)block_buffer;
    int num_entries = MINIX_BLOCK_SIZE / sizeof(minix_dir_entry_t);

    for (int j = 0; j < num_entries; j++)
    {
      if (entries[j].inode == 0)
      {
        continue; // Entrada vacía
      }

      char ename[MINIX_NAME_LEN + 1];

      minix_dirent_name(&entries[j], ename);
      if (strcmp(ename, name) == 0)
      {
        return entries[j].inode;
      }
    }
  }

  return 0;
}

/**
 * Add a directory entry to the parent directory
 * @param parent_inode Parent directory inode (will be modified)
 * @param filename Name of the new entry
 * @param inode_num Inode number of the new entry
 * @return 0 on success, -1 on failure
 */
int minix_fs_add_dir_entry(minix_inode_t *parent_inode, const char *filename,
                           uint16_t inode_num)
{
  if (!parent_inode || !filename || inode_num == 0 || inode_num >= 65535)
  {
    return -EINVAL; // Invalid parameters
  }

  /*
   * Classic MINIX v1: name field is 14 bytes (may be unterminated if full).
   * Reject only names longer than MINIX_NAME_LEN (not >=).
   */
  size_t name_len = strlen(filename);
  if (name_len == 0 || name_len > MINIX_NAME_LEN)
  {
    return -EINVAL; // Invalid filename length
  }

  // Try to find a free entry in existing zones
  for (int zone_index = 0; zone_index < MINIX_DIRECT_ZONES; zone_index++)
  {
    if (parent_inode->i_zone[zone_index] == 0)
    {
      break; // No more allocated zones
    }

    uint32_t zone = parent_inode->i_zone[zone_index];
    uint8_t block_buffer[MINIX_BLOCK_SIZE] = {0};

    // Read the zone
    if (minix_read_block(zone, block_buffer) != 0)
    {
      continue; // Skip bad blocks
    }

    minix_dir_entry_t *entries = (minix_dir_entry_t *)block_buffer;
    int num_entries = MINIX_BLOCK_SIZE / sizeof(minix_dir_entry_t);

    // Look for a free entry or check for duplicate filename
    for (int i = 0; i < num_entries; i++)
    {
      // Check for duplicate filename
      if (entries[i].inode != 0 && strncmp(entries[i].name, filename, MINIX_NAME_LEN) == 0)
      {
        return -EEXIST; // Entry with this name already exists
      }

      // Found a free entry
      if (entries[i].inode == 0)
      {
        // Initialize the entry
        entries[i].inode = inode_num;
        memcpy(entries[i].name, filename, name_len);
        if (name_len < MINIX_NAME_LEN)
          memset(entries[i].name + name_len, 0, MINIX_NAME_LEN - name_len);

        // Write the updated block back
        if (minix_write_block(zone, block_buffer) != 0)
        {
          return -EIO; // Failed to write block
        }

        // Update directory size if needed
        size_t entry_offset = (zone_index * MINIX_BLOCK_SIZE) + (i * sizeof(minix_dir_entry_t));
        if (entry_offset + sizeof(minix_dir_entry_t) > parent_inode->i_size)
        {
          parent_inode->i_size = entry_offset + sizeof(minix_dir_entry_t);
        }

        return 0; // Success
      }
    }
  }

  // No space in existing zones, allocate a new one
  for (int zone_index = 0; zone_index < MINIX_DIRECT_ZONES; zone_index++)
  {
    if (parent_inode->i_zone[zone_index] == 0)
    {
      // Allocate a new zone
      uint32_t new_zone = minix_alloc_zone();
      if (new_zone == 0)
      {
        return -ENOSPC; // No free zones
      }

      // Initialize the new zone with zeros
      uint8_t block_buffer[MINIX_BLOCK_SIZE] = {0};
      minix_dir_entry_t *entries = (minix_dir_entry_t *)block_buffer;

      // Add the new entry as the first one
      entries[0].inode = inode_num;
      memcpy(entries[0].name, filename, name_len);
      if (name_len < MINIX_NAME_LEN)
        memset(entries[0].name + name_len, 0, MINIX_NAME_LEN - name_len);

      // Write the new zone
      if (minix_write_block(new_zone, block_buffer) != 0)
      {
        minix_free_zone(new_zone); // Clean up
        return -EIO;
      }

      // Update parent inode
      parent_inode->i_zone[zone_index] = new_zone;
      parent_inode->i_size = (zone_index + 1) * MINIX_BLOCK_SIZE;

      return 0; // Success
    }
  }

  return -ENOSPC;
}

/**
 * Remove a directory entry from a directory
 * @param parent_inode Parent directory inode (will be modified)
 * @param filename Name of the entry to remove
 * @return 0 on success, -1 on failure
 */
int minix_fs_remove_dir_entry(minix_inode_t *parent_inode, const char *filename)
{
  if (!parent_inode || !filename || !*filename)
  {
    return -EINVAL; // Invalid parameters
  }

  // Search for the entry in all directory zones
  for (int zone_idx = 0; zone_idx < MINIX_DIRECT_ZONES; zone_idx++)
  {
    uint32_t zone = parent_inode->i_zone[zone_idx];
    if (zone == 0)
    {
      continue; // No more allocated zones
    }

    uint8_t block_buffer[MINIX_BLOCK_SIZE] = {0};
    if (minix_read_block(zone, block_buffer) != 0)
    {
      continue; // Skip bad blocks
    }

    minix_dir_entry_t *entries = (minix_dir_entry_t *)block_buffer;
    int num_entries = MINIX_BLOCK_SIZE / sizeof(minix_dir_entry_t);
    bool entry_found = false;

    // First pass: find the entry
    for (int i = 0; i < num_entries; i++)
    {
      if (entries[i].inode == 0)
      {
        continue; // Skip empty entries
      }

      if (strncmp(entries[i].name, filename, MINIX_NAME_LEN) == 0)
      {
        // Found the entry, mark it as free
        entries[i].inode = 0;
        memset(entries[i].name, 0, MINIX_NAME_LEN);
        entry_found = true;
        break;
      }
    }

    if (entry_found)
    {
      // Write the updated block back
      if (minix_write_block(zone, block_buffer) != 0)
      {
        return -EIO; // Failed to write block
      }

      // Update directory size if needed
      size_t entry_size = sizeof(minix_dir_entry_t);
      size_t current_size = parent_inode->i_size;
      if (current_size > 0)
      {
        // Only shrink the directory if this was the last entry
        bool is_last_entry = true;
        for (int i = 0; i < num_entries; i++)
        {
          if (entries[i].inode != 0)
          {
            is_last_entry = false;
            break;
          }
        }

        if (is_last_entry)
        {
          // This was the last entry in this block
          if (parent_inode->i_size >= entry_size)
          {
            parent_inode->i_size -= entry_size;
          }
          else
          {
            parent_inode->i_size = 0;
          }
        }
      }

      return 0; // Success
    }
  }

  return -ENOENT;
}

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fat16_disk.c
 * Description: FAT16 block I/O, the FAT and mount
 */

#include "fat16_internal.h"

struct fat16_vol g_vols[FAT16_MAX_MOUNTS];

struct fat16_vol *fat16_find_mount(const char *vfs_path, char *rel, size_t rel_sz,
					  int *at_root)
{
	size_t best = 0;
	struct fat16_vol *best_vol = NULL;

	if (!vfs_path || !rel || rel_sz == 0)
		return NULL;

	for (int i = 0; i < FAT16_MAX_MOUNTS; i++)
	{
		struct fat16_vol *v = &g_vols[i];
		size_t mlen;

		if (!v->in_use)
			continue;
		mlen = strlen(v->mount_path);
		if (strncmp(vfs_path, v->mount_path, mlen) != 0)
			continue;
		if (!ir0_mount_prefix_boundary_ok(vfs_path, v->mount_path, mlen))
			continue;
		if (mlen >= best)
		{
			best = mlen;
			best_vol = v;
		}
	}

	if (!best_vol)
		return NULL;

	if (vfs_path[best] == '\0')
	{
		rel[0] = '\0';
		*at_root = 1;
		return best_vol;
	}

	if (vfs_path[best] == '/')
		best++;

	{
		size_t rlen = strlen(vfs_path + best);

		if (rlen >= rel_sz)
			return NULL;
		memcpy(rel, vfs_path + best, rlen + 1);
	}
	*at_root = 0;
	return best_vol;
}

int fat16_read_sectors(struct fat16_vol *v, uint32_t rel_lba, uint8_t count,
			      void *buf)
{
	if (!v || !buf || count == 0)
		return -EINVAL;
	if (bdev_read(v->dev, v->base_lba + rel_lba, count, buf))
		return -EIO;
	return 0;
}

int fat16_write_sectors(struct fat16_vol *v, uint32_t rel_lba, uint8_t count,
			       const void *buf)
{
	if (!v || !buf || count == 0)
		return -EINVAL;
	if (bdev_write(v->dev, v->base_lba + rel_lba, count, buf))
		return -EIO;
	return 0;
}

int fat16_read_sector(struct fat16_vol *v, uint32_t rel_lba, void *buf)
{
	return fat16_read_sectors(v, rel_lba, 1, buf);
}

int fat16_write_sector(struct fat16_vol *v, uint32_t rel_lba, const void *buf)
{
	return fat16_write_sectors(v, rel_lba, 1, buf);
}

int fat16_disk_probe_bpb(const uint8_t sector[512], uint16_t *bytes_per_sector_out)
{
	uint16_t bps;
	uint16_t fat_sectors;
	uint16_t root_cnt;
	uint32_t root_secs;
	uint32_t data_secs;
	uint32_t total_sec;

	if (!sector)
		return -EINVAL;

	if (sector[510] != 0x55 || sector[511] != 0xAA)
		return -EINVAL;

	bps = (uint16_t)sector[0x0B] | ((uint16_t)sector[0x0C] << 8);
	if (bps != 512)
		return -ENOTSUPP;

	if (memcmp(&sector[0x36], "FAT16   ", 8) != 0 &&
	    memcmp(&sector[0x36], "FAT     ", 8) != 0)
		return -ENOTSUPP;

	fat_sectors = (uint16_t)sector[0x16] | ((uint16_t)sector[0x17] << 8);
	if (fat_sectors == 0)
	{
		fat_sectors = (uint16_t)sector[0x24] | ((uint16_t)sector[0x25] << 8);
		if (fat_sectors == 0)
			return -EINVAL;
	}

	root_cnt = (uint16_t)sector[0x11] | ((uint16_t)sector[0x12] << 8);
	root_secs = ((uint32_t)root_cnt * 32U + (uint32_t)bps - 1U) / (uint32_t)bps;

	total_sec = (uint16_t)sector[0x13] | ((uint16_t)sector[0x14] << 8);
	if (total_sec == 0)
		total_sec = (uint32_t)sector[0x20] | ((uint32_t)sector[0x21] << 8) |
			    ((uint32_t)sector[0x22] << 16) | ((uint32_t)sector[0x23] << 24);

	data_secs = total_sec - (uint32_t)sector[0x0E] -
		    (uint32_t)sector[0x10] * (uint32_t)fat_sectors - root_secs;
	if (data_secs == 0)
		return -EINVAL;

	if (bytes_per_sector_out)
		*bytes_per_sector_out = bps;
	return 0;
}

int fat16_load_bpb(struct fat16_vol *v, const uint8_t *sector)
{
	uint16_t total16;
	uint32_t total32;
	uint32_t root_secs;

	if (fat16_disk_probe_bpb(sector, &v->bytes_per_sector) != 0)
		return -EINVAL;

	v->sectors_per_cluster = sector[0x0D];
	if (v->sectors_per_cluster == 0 ||
	    (v->sectors_per_cluster & (v->sectors_per_cluster - 1)) != 0)
		return -EINVAL;

	v->reserved_sectors = (uint16_t)sector[0x0E] | ((uint16_t)sector[0x0F] << 8);
	v->num_fats = sector[0x10];
	if (v->num_fats == 0)
		return -EINVAL;

	v->root_entry_count = (uint16_t)sector[0x11] | ((uint16_t)sector[0x12] << 8);
	v->fat_sectors = (uint16_t)sector[0x16] | ((uint16_t)sector[0x17] << 8);
	if (v->fat_sectors == 0)
		v->fat_sectors = (uint16_t)sector[0x24] | ((uint16_t)sector[0x25] << 8);

	total16 = (uint16_t)sector[0x13] | ((uint16_t)sector[0x14] << 8);
	total32 = (uint32_t)sector[0x20] | ((uint32_t)sector[0x21] << 8) |
		  ((uint32_t)sector[0x22] << 16) | ((uint32_t)sector[0x23] << 24);
	v->total_sectors = total16 ? total16 : total32;

	root_secs = ((uint32_t)v->root_entry_count * 32U + 511U) / 512U;
	v->root_dir_sectors = root_secs;
	v->first_data_sector = (uint32_t)v->reserved_sectors +
			       (uint32_t)v->num_fats * (uint32_t)v->fat_sectors +
			       root_secs;

	{
		uint32_t data_secs = v->total_sectors - v->first_data_sector;

		v->data_clusters = data_secs / (uint32_t)v->sectors_per_cluster;
	}
	return 0;
}

int fat16_find_fat16_partition(dev_t dev, uint32_t *lba_out)
{
	uint8_t mbr[512];
	int i;

	if (bdev_read(dev, 0, 1, mbr))
		return -EIO;
	if (mbr[510] != 0x55 || mbr[511] != 0xAA)
		return -ENOENT;

	for (i = 0; i < 4; i++)
	{
		const uint8_t *ent = &mbr[0x1BE + i * 16];
		uint8_t sys = ent[4];
		uint32_t start = (uint32_t)ent[8] | ((uint32_t)ent[9] << 8) |
				 ((uint32_t)ent[10] << 16) | ((uint32_t)ent[11] << 24);

		if (sys == 0x04 || sys == 0x06 || sys == 0x0E)
		{
			*lba_out = start;
			return 0;
		}
	}
	return -ENOENT;
}

/* Linux msdos_format_name(): control bytes and *?<>|":\\ are not 8.3. */
int fat16_bad_83_char(char c)
{
	return (unsigned char)c < 0x20 || c == 0x7f ||
	       (c && strchr("*?<>|\":\\", c) != NULL);
}

uint32_t fat16_cluster_lba(struct fat16_vol *v, uint16_t cluster)
{
	return v->first_data_sector +
	       (uint32_t)(cluster - 2) * (uint32_t)v->sectors_per_cluster;
}

uint16_t fat16_get_fat(struct fat16_vol *v, uint16_t cluster)
{
	uint32_t fat_offset = (uint32_t)cluster * 2U;
	uint32_t fat_sector = v->reserved_sectors + fat_offset / 512U;
	uint32_t ent_offset = fat_offset % 512U;
	uint8_t sec[512];

	if (fat16_read_sector(v, fat_sector, sec) != 0)
		return 0;
	return (uint16_t)sec[ent_offset] | ((uint16_t)sec[ent_offset + 1] << 8);
}

int fat16_set_fat(struct fat16_vol *v, uint16_t cluster, uint16_t value)
{
	uint32_t fat_offset = (uint32_t)cluster * 2U;
	uint32_t ent_offset = fat_offset % 512U;
	uint8_t sec[512];
	uint8_t fi;
	int ret;

	for (fi = 0; fi < v->num_fats; fi++)
	{
		uint32_t fat_sector = v->reserved_sectors +
				      (uint32_t)fi * (uint32_t)v->fat_sectors +
				      fat_offset / 512U;

		ret = fat16_read_sector(v, fat_sector, sec);
		if (ret != 0)
			return ret;
		sec[ent_offset] = (uint8_t)(value & 0xFF);
		sec[ent_offset + 1] = (uint8_t)((value >> 8) & 0xFF);
		ret = fat16_write_sector(v, fat_sector, sec);
		if (ret != 0)
			return ret;
	}
	return 0;
}

uint16_t fat16_next_cluster(struct fat16_vol *v, uint16_t cluster)
{
	return fat16_get_fat(v, cluster);
}

int fat16_alloc_cluster(struct fat16_vol *v, uint16_t *out)
{
	uint16_t c;

	if (!out)
		return -EINVAL;
	for (c = 2; c < 2 + v->data_clusters; c++)
	{
		uint16_t val = fat16_get_fat(v, c);

		if (val == FAT16_CLUSTER_FREE)
		{
			int ret = fat16_set_fat(v, c, FAT16_CLUSTER_EOF);

			if (ret != 0)
				return ret;
			*out = c;
			return 0;
		}
	}
	return -ENOSPC;
}

int fat16_free_chain(struct fat16_vol *v, uint16_t start)
{
	uint16_t c = start;

	while (c >= 2 && c < FAT16_CLUSTER_EOF && c != FAT16_CLUSTER_BAD)
	{
		uint16_t next = fat16_get_fat(v, c);
		int ret = fat16_set_fat(v, c, FAT16_CLUSTER_FREE);

		if (ret != 0)
			return ret;
		c = next;
	}
	return 0;
}

int fat16_zero_cluster(struct fat16_vol *v, uint16_t cluster)
{
	uint32_t bytes = (uint32_t)v->sectors_per_cluster * 512U;
	uint8_t *buf;
	int ret;

	buf = (uint8_t *)kmalloc(bytes);
	if (!buf)
		return -ENOMEM;
	memset(buf, 0, bytes);
	ret = fat16_write_sectors(v, fat16_cluster_lba(v, cluster),
				  v->sectors_per_cluster, buf);
	kfree(buf);
	return ret;
}

/*
 * Resolve relative path under mount. If want_parent, fill leaf + parent dir
 * without requiring the leaf to exist (for create/mkdir).
 */
int fat16_resolve_path(struct fat16_vol *v, const char *rel, int want_parent,
			      char *leaf_out, size_t leaf_sz, struct fat16_ent_ref *out,
			      int *parent_at_root, uint16_t *parent_cluster)
{
	char path[FAT16_MAX_PATH];
	char *save = NULL;
	char *tok;
	int at_root = 1;
	uint16_t cur_cluster = 0;
	struct fat16_ent_ref cur;
	int have = 0;
	char *tokens[32];
	int ntok = 0;
	int i;

	if (!rel || rel[0] == '\0')
		return -EISDIR;
	strncpy(path, rel, sizeof(path) - 1);
	path[sizeof(path) - 1] = '\0';

	tok = fat16_strtok(path, &save);
	while (tok != NULL && ntok < 32)
	{
		tokens[ntok++] = tok;
		tok = fat16_strtok(NULL, &save);
	}

	if (ntok == 0)
		return -EISDIR;

	for (i = 0; i < ntok; i++)
	{
		int last = (i == ntok - 1);

		if (want_parent && last)
		{
			if (leaf_out && leaf_sz)
			{
				strncpy(leaf_out, tokens[i], leaf_sz - 1);
				leaf_out[leaf_sz - 1] = '\0';
			}
			if (parent_at_root)
				*parent_at_root = at_root;
			if (parent_cluster)
				*parent_cluster = cur_cluster;
			return 0;
		}

		if (fat16_find_in_dir(v, at_root, cur_cluster, tokens[i], &cur) != 0)
			return -ENOENT;
		have = 1;
		if (cur.de.attr & FAT_ATTR_DIR)
		{
			at_root = 0;
			cur_cluster = cur.de.cluster_lo;
		}
		else if (!last)
			return -ENOTDIR;
	}

	if (!have)
		return -ENOENT;
	if (out)
		*out = cur;
	return 0;
}

int fat16_disk_mount(const char *dev, const char *mount_dir)
{
	struct fat16_vol *slot = NULL;
	struct vfs_bdev bdev;
	dev_t disk;
	uint32_t part_lba = 0;
	uint8_t boot[512];
	int ret;
	char mount_norm[FAT16_MAX_PATH];

	if (!dev || !mount_dir)
		return -EINVAL;

	for (int i = 0; i < FAT16_MAX_MOUNTS; i++)
	{
		if (!g_vols[i].in_use)
		{
			slot = &g_vols[i];
			break;
		}
	}
	if (!slot)
		return -ENOSPC;

	ret = lookup_bdev(dev, &bdev);
	if (ret != 0)
		return ret;
	disk = bdev.dev;

	/* A whole disk with no BPB: use its first FAT partition. */
	if (bdev_read(disk, 0, 1, boot))
		return -EIO;
	if (fat16_disk_probe_bpb(boot, NULL) != 0 &&
	    fat16_find_fat16_partition(disk, &part_lba) != 0)
		return -EINVAL;

	memset(slot, 0, sizeof(*slot));
	slot->dev = disk;
	slot->base_lba = part_lba;

	if (bdev_read(disk, part_lba, 1, boot))
		return -EIO;
	ret = fat16_load_bpb(slot, boot);
	if (ret != 0)
		return ret;

	strncpy(mount_norm, mount_dir, sizeof(mount_norm) - 1);
	mount_norm[sizeof(mount_norm) - 1] = '\0';
	if (mount_norm[0] != '/')
		return -EINVAL;
	strncpy(slot->mount_path, mount_norm, sizeof(slot->mount_path) - 1);
	slot->mount_path[sizeof(slot->mount_path) - 1] = '\0';
	slot->in_use = 1;
	return 0;
}

int fat16_disk_umount(const char *mount_dir)
{
	if (!mount_dir)
		return -EINVAL;
	for (int i = 0; i < FAT16_MAX_MOUNTS; i++)
	{
		if (g_vols[i].in_use && strcmp(g_vols[i].mount_path, mount_dir) == 0)
		{
			memset(&g_vols[i], 0, sizeof(g_vols[i]));
			return 0;
		}
	}
	return -ENOENT;
}

/*
 * The inode number of a file is its directory slot (Linux i_pos): the
 * containing directory's first cluster (0 for the root) and the index.
 */
ino_t fat16_ref_ino(const struct fat16_ent_ref *ref)
{
	uint32_t dir = ref->at_root ? 0U : ref->dir_cluster;

	return (ino_t)(((dir << 16) | (ref->index & 0xFFFFU)) + 1U);
}

int fat16_disk_fill_super(struct super_block *sb, const char *dir)
{
	for (int i = 0; i < FAT16_MAX_MOUNTS; i++)
	{
		if (g_vols[i].in_use && strcmp(g_vols[i].mount_path, dir) == 0)
		{
			g_vols[i].sb = sb;
			sb->s_fs_info = &g_vols[i];
			return 0;
		}
	}
	return -ENODEV;
}

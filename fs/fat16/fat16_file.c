/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fat16_file.c
 * Description: FAT16 file contents
 */

#include "fat16_internal.h"



int fat16_read_file(struct fat16_vol *v, const struct fat16_dirent *de,
			   void *buf, size_t count, size_t *nread, off_t offset)
{
	uint16_t cluster;
	uint32_t cluster_bytes;
	uint8_t *cluster_buf;
	size_t done = 0;
	size_t file_size = de->size;
	size_t skip = (size_t)offset;
	int ret = 0;

	if (!buf || !nread)
		return -EINVAL;
	*nread = 0;
	if (offset < 0)
		return -EINVAL;
	if ((size_t)offset >= file_size)
		return 0;
	if (count > file_size - (size_t)offset)
		count = file_size - (size_t)offset;

	cluster = de->cluster_lo;
	cluster_bytes = (uint32_t)v->sectors_per_cluster * 512U;
	cluster_buf = (uint8_t *)kmalloc(cluster_bytes);
	if (!cluster_buf)
		return -ENOMEM;

	while (cluster >= 2 && cluster < FAT16_CLUSTER_EOF && done < count)
	{
		uint32_t rel = fat16_cluster_lba(v, cluster);
		size_t coff;

		ret = fat16_read_sectors(v, rel, v->sectors_per_cluster, cluster_buf);
		if (ret != 0)
			break;

		for (coff = 0; coff < cluster_bytes && done < count; coff++)
		{
			if (skip > 0)
			{
				skip--;
				continue;
			}
			((uint8_t *)buf)[done++] = cluster_buf[coff];
		}
		cluster = fat16_next_cluster(v, cluster);
	}

	kfree(cluster_buf);
	if (ret != 0)
		return ret;
	*nread = done;
	return 0;
}

int fat16_ensure_size(struct fat16_vol *v, struct fat16_ent_ref *ref, size_t need)
{
	uint32_t cluster_bytes = (uint32_t)v->sectors_per_cluster * 512U;
	uint16_t cluster = ref->de.cluster_lo;
	uint16_t last = 0;
	size_t have = 0;
	int ret;

	if (need == 0)
	{
		if (ref->de.cluster_lo >= 2)
		{
			ret = fat16_free_chain(v, ref->de.cluster_lo);
			if (ret != 0)
				return ret;
		}
		ref->de.cluster_lo = 0;
		ref->de.cluster_hi = 0;
		ref->de.size = 0;
		return fat16_write_dirent_at(v, ref);
	}

	if (cluster < 2)
	{
		ret = fat16_alloc_cluster(v, &cluster);
		if (ret != 0)
			return ret;
		ret = fat16_zero_cluster(v, cluster);
		if (ret != 0)
			return ret;
		ref->de.cluster_lo = cluster;
		ref->de.cluster_hi = 0;
		last = cluster;
		have = cluster_bytes;
	}
	else
	{
		while (cluster >= 2 && cluster < FAT16_CLUSTER_EOF)
		{
			last = cluster;
			have += cluster_bytes;
			cluster = fat16_next_cluster(v, cluster);
		}
	}

	while (have < need)
	{
		uint16_t neu;

		ret = fat16_alloc_cluster(v, &neu);
		if (ret != 0)
			return ret;
		ret = fat16_zero_cluster(v, neu);
		if (ret != 0)
			return ret;
		ret = fat16_set_fat(v, last, neu);
		if (ret != 0)
			return ret;
		last = neu;
		have += cluster_bytes;
	}

	/* Shrink: free excess clusters beyond need. */
	if (ref->de.size > need || have > need)
	{
		size_t keep = (need + cluster_bytes - 1) / cluster_bytes;
		size_t idx = 0;
		uint16_t c = ref->de.cluster_lo;
		uint16_t prev = 0;

		while (c >= 2 && c < FAT16_CLUSTER_EOF)
		{
			uint16_t next = fat16_next_cluster(v, c);

			idx++;
			if (idx == keep)
			{
				ret = fat16_set_fat(v, c, FAT16_CLUSTER_EOF);
				if (ret != 0)
					return ret;
				if (next >= 2 && next < FAT16_CLUSTER_EOF)
					fat16_free_chain(v, next);
				break;
			}
			prev = c;
			(void)prev;
			c = next;
		}
	}

	ref->de.size = (uint32_t)need;
	return fat16_write_dirent_at(v, ref);
}

int fat16_write_file(struct fat16_vol *v, struct fat16_ent_ref *ref,
			    const void *buf, size_t count, size_t *nwrote, off_t offset)
{
	uint32_t cluster_bytes;
	uint8_t *cluster_buf;
	size_t done = 0;
	size_t end;
	uint16_t cluster;
	size_t skip;
	int ret = 0;

	if (!buf || !nwrote || offset < 0)
		return -EINVAL;
	*nwrote = 0;
	if ((uint64_t)offset > UINT32_MAX ||
	    count > (size_t)(UINT32_MAX - (uint64_t)offset))
		return -EFBIG;
	end = (size_t)offset + count;
	if (end > ref->de.size)
	{
		ret = fat16_ensure_size(v, ref, end);
		if (ret != 0)
			return ret;
	}

	cluster = ref->de.cluster_lo;
	cluster_bytes = (uint32_t)v->sectors_per_cluster * 512U;
	cluster_buf = (uint8_t *)kmalloc(cluster_bytes);
	if (!cluster_buf)
		return -ENOMEM;
	skip = (size_t)offset;

	while (cluster >= 2 && cluster < FAT16_CLUSTER_EOF && done < count)
	{
		size_t coff;
		int dirty = 0;

		ret = fat16_read_sectors(v, fat16_cluster_lba(v, cluster),
					 v->sectors_per_cluster, cluster_buf);
		if (ret != 0)
			break;

		for (coff = 0; coff < cluster_bytes && done < count; coff++)
		{
			if (skip > 0)
			{
				skip--;
				continue;
			}
			cluster_buf[coff] = ((const uint8_t *)buf)[done++];
			dirty = 1;
		}
		if (dirty)
		{
			ret = fat16_write_sectors(v, fat16_cluster_lba(v, cluster),
						  v->sectors_per_cluster, cluster_buf);
			if (ret != 0)
				break;
		}
		cluster = fat16_next_cluster(v, cluster);
	}

	kfree(cluster_buf);
	if (ret != 0)
		return ret;
	*nwrote = done;
	ref->de.attr |= FAT_ATTR_ARCH;
	return fat16_write_dirent_at(v, ref);
}

void fat16_fill_stat(const struct fat16_ent_ref *ref, stat_t *buf)
{
	memset(buf, 0, sizeof(*buf));
	buf->st_mode = (ref->de.attr & FAT_ATTR_DIR) ? (S_IFDIR | 0777)
						     : (S_IFREG | 0666);
	buf->st_size = ref->de.size;
	buf->st_nlink = ref->detached ? 0 : 1;
	buf->st_ino = fat16_ref_ino(ref);
}

int fat16_disk_stat(const char *path, stat_t *buf)
{
	char rel[FAT16_MAX_PATH];
	int at_root = 0;
	struct fat16_vol *v;
	struct fat16_ent_ref ref;
	int ret;

	if (!buf)
		return -EFAULT;
	v = fat16_find_mount(path, rel, sizeof(rel), &at_root);
	if (!v)
		return -ENODEV;
	memset(buf, 0, sizeof(*buf));
	if (at_root)
	{
		buf->st_mode = S_IFDIR | 0777;
		buf->st_nlink = 1;
		return 0;
	}
	ret = fat16_resolve_path(v, rel, 0, NULL, 0, &ref, NULL, NULL);
	if (ret != 0)
		return ret;
	fat16_fill_stat(&ref, buf);
	return 0;
}

int fat16_disk_read(const char *path, void *buf, size_t count, size_t *bytes_read,
		    off_t offset)
{
	char rel[FAT16_MAX_PATH];
	int at_root = 0;
	struct fat16_vol *v;
	struct fat16_ent_ref ref;
	int ret;

	if (!buf || !bytes_read)
		return -EINVAL;
	v = fat16_find_mount(path, rel, sizeof(rel), &at_root);
	if (!v)
		return -ENODEV;
	if (at_root)
		return -EISDIR;
	ret = fat16_resolve_path(v, rel, 0, NULL, 0, &ref, NULL, NULL);
	if (ret != 0)
		return ret;
	if (ref.de.attr & FAT_ATTR_DIR)
		return -EISDIR;
	return fat16_read_file(v, &ref.de, buf, count, bytes_read, offset);
}

int fat16_disk_chown(const char *path, uid_t owner, gid_t group)
{
	(void)path;
	(void)owner;
	(void)group;
	return 0;
}

int fat16_disk_chmod(const char *path, mode_t mode)
{
	(void)path;
	(void)mode;
	return 0;
}

int fat16_disk_write(const char *path, const void *buf, size_t count,
		     size_t *bytes_written, off_t offset)
{
	char rel[FAT16_MAX_PATH];
	int at_root = 0;
	struct fat16_vol *v;
	struct fat16_ent_ref ref;
	int ret;

	if (!buf || !bytes_written)
		return -EINVAL;
	v = fat16_find_mount(path, rel, sizeof(rel), &at_root);
	if (!v)
		return -ENODEV;
	if (at_root)
		return -EISDIR;
	ret = fat16_resolve_path(v, rel, 0, NULL, 0, &ref, NULL, NULL);
	if (ret != 0)
		return ret;
	if (ref.de.attr & FAT_ATTR_DIR)
		return -EISDIR;
	return fat16_write_file(v, &ref, buf, count, bytes_written, offset);
}

int fat16_disk_truncate(const char *path, size_t length)
{
	char rel[FAT16_MAX_PATH];
	int at_root = 0;
	struct fat16_vol *v;
	struct fat16_ent_ref ref;
	int ret;

	v = fat16_find_mount(path, rel, sizeof(rel), &at_root);
	if (!v)
		return -ENODEV;
	if (at_root)
		return -EISDIR;
	ret = fat16_resolve_path(v, rel, 0, NULL, 0, &ref, NULL, NULL);
	if (ret != 0)
		return ret;
	if (ref.de.attr & FAT_ATTR_DIR)
		return -EISDIR;
	return fat16_ensure_size(v, &ref, length);
}

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: dir.c
 * Description: FAT16: the entries of a directory.
 */

#include "fat16_internal.h"

void fat16_format_dirent_name(const struct fat16_dirent *de, char *out, size_t out_sz)
{
	char base[9];
	char ext[4];
	int bi = 0;
	int ei = 0;
	int i;

	for (i = 0; i < 8; i++)
	{
		if (de->name[i] == ' ')
			break;
		base[bi++] = (char)de->name[i];
	}
	base[bi] = '\0';

	for (i = 8; i < 11; i++)
	{
		if (de->name[i] == ' ')
			break;
		ext[ei++] = (char)de->name[i];
	}
	ext[ei] = '\0';

	if (ext[0])
	{
		size_t bl = strlen(base);
		size_t el = strlen(ext);

		if (bl + 1 + el >= out_sz)
			return;
		memcpy(out, base, bl);
		out[bl] = '.';
		memcpy(out + bl + 1, ext, el + 1);
	}
	else
	{
		strncpy(out, base, out_sz - 1);
		out[out_sz - 1] = '\0';
	}
}

int fat16_name_match(const char *want, const struct fat16_dirent *de)
{
	char formatted[FAT16_MAX_NAME];
	char a[FAT16_MAX_NAME];
	char b[FAT16_MAX_NAME];
	size_t i;

	if (de->name[0] == 0x00 || de->name[0] == (uint8_t)0xE5)
		return 0;
	if (de->attr == FAT_ATTR_LFN)
		return 0;
	fat16_format_dirent_name(de, formatted, sizeof(formatted));
	for (i = 0; i < FAT16_MAX_NAME; i++)
	{
		char c = want[i];

		if (c >= 'a' && c <= 'z')
			c = (char)(c - 'a' + 'A');
		a[i] = c;
		if (want[i] == '\0')
			break;
	}
	a[FAT16_MAX_NAME - 1] = '\0';
	for (i = 0; i < FAT16_MAX_NAME; i++)
	{
		char c = formatted[i];

		if (c >= 'a' && c <= 'z')
			c = (char)(c - 'a' + 'A');
		b[i] = c;
		if (formatted[i] == '\0')
			break;
	}
	b[FAT16_MAX_NAME - 1] = '\0';
	return strcmp(a, b) == 0;
}

int fat16_encode_83(const char *name, uint8_t out[11])
{
	const char *dot;
	const char *p;
	size_t base_len;
	size_t ext_len;
	size_t i;

	if (!name || !out || name[0] == '\0' || strcmp(name, ".") == 0 ||
	    strcmp(name, "..") == 0)
		return -EINVAL;
	for (p = name; *p; p++)
		if (fat16_bad_83_char(*p))
			return -EINVAL;

	memset(out, ' ', 11);
	dot = strchr(name, '.');
	if (dot)
	{
		base_len = (size_t)(dot - name);
		ext_len = strlen(dot + 1);
		if (base_len == 0 || base_len > 8 || ext_len > 3)
			return -EINVAL;
		for (i = 0; i < base_len; i++)
		{
			char c = name[i];

			if (c >= 'a' && c <= 'z')
				c = (char)(c - 'a' + 'A');
			out[i] = (uint8_t)c;
		}
		for (i = 0; i < ext_len; i++)
		{
			char c = dot[1 + i];

			if (c >= 'a' && c <= 'z')
				c = (char)(c - 'a' + 'A');
			out[8 + i] = (uint8_t)c;
		}
	}
	else
	{
		base_len = strlen(name);
		if (base_len == 0 || base_len > 8)
			return -EINVAL;
		for (i = 0; i < base_len; i++)
		{
			char c = name[i];

			if (c >= 'a' && c <= 'z')
				c = (char)(c - 'a' + 'A');
			out[i] = (uint8_t)c;
		}
	}
	return 0;
}

int fat16_read_root_raw(struct fat16_vol *v, uint8_t **buf_out, uint32_t *bytes_out)
{
	uint32_t root_bytes = v->root_dir_sectors * 512U;
	uint8_t *buf;
	int ret;

	buf = (uint8_t *)kmalloc(root_bytes);
	if (!buf)
		return -ENOMEM;
	ret = fat16_read_sectors(v,
				 v->reserved_sectors +
					 (uint32_t)v->num_fats * v->fat_sectors,
				 (uint8_t)v->root_dir_sectors, buf);
	if (ret != 0)
	{
		kfree(buf);
		return ret;
	}
	*buf_out = buf;
	*bytes_out = root_bytes;
	return 0;
}

int fat16_write_root_raw(struct fat16_vol *v, const uint8_t *buf)
{
	return fat16_write_sectors(v,
				   v->reserved_sectors +
					   (uint32_t)v->num_fats * v->fat_sectors,
				   (uint8_t)v->root_dir_sectors, buf);
}

int fat16_load_dir_buf(struct fat16_vol *v, int at_root, uint16_t dir_cluster,
			      uint8_t **buf_out, uint32_t *bytes_out)
{
	if (at_root)
		return fat16_read_root_raw(v, buf_out, bytes_out);

	{
		uint32_t cluster_bytes = (uint32_t)v->sectors_per_cluster * 512U;
		uint16_t c = dir_cluster;
		uint32_t total = 0;
		uint32_t nclusters = 0;
		uint8_t *buf;
		uint32_t off = 0;

		while (c >= 2 && c < FAT16_CLUSTER_EOF && nclusters < 64)
		{
			nclusters++;
			c = fat16_next_cluster(v, c);
		}
		if (nclusters == 0)
			return -ENOENT;
		total = nclusters * cluster_bytes;
		buf = (uint8_t *)kmalloc(total);
		if (!buf)
			return -ENOMEM;
		c = dir_cluster;
		while (c >= 2 && c < FAT16_CLUSTER_EOF && off < total)
		{
			int ret = fat16_read_sectors(v, fat16_cluster_lba(v, c),
						     v->sectors_per_cluster, buf + off);

			if (ret != 0)
			{
				kfree(buf);
				return ret;
			}
			off += cluster_bytes;
			c = fat16_next_cluster(v, c);
		}
		*buf_out = buf;
		*bytes_out = total;
		return 0;
	}
}

int fat16_store_dir_buf(struct fat16_vol *v, int at_root, uint16_t dir_cluster,
			       const uint8_t *buf, uint32_t bytes)
{
	if (at_root)
		return fat16_write_root_raw(v, buf);

	{
		uint32_t cluster_bytes = (uint32_t)v->sectors_per_cluster * 512U;
		uint16_t c = dir_cluster;
		uint32_t off = 0;

		while (c >= 2 && c < FAT16_CLUSTER_EOF && off < bytes)
		{
			int ret = fat16_write_sectors(v, fat16_cluster_lba(v, c),
						      v->sectors_per_cluster, buf + off);

			if (ret != 0)
				return ret;
			off += cluster_bytes;
			c = fat16_next_cluster(v, c);
		}
		return 0;
	}
}

int fat16_write_dirent_at(struct fat16_vol *v, const struct fat16_ent_ref *ref)
{
	uint8_t *buf = NULL;
	uint32_t bytes = 0;
	int ret;

	/* An unlinked open file keeps its chain; its old slot is not its own. */
	if (ref->detached)
		return 0;

	ret = fat16_load_dir_buf(v, ref->at_root, ref->dir_cluster, &buf, &bytes);
	if (ret != 0)
		return ret;
	if ((ref->index + 1U) * 32U > bytes)
	{
		kfree(buf);
		return -ENOSPC;
	}
	memcpy(buf + ref->index * 32U, &ref->de, 32);
	ret = fat16_store_dir_buf(v, ref->at_root, ref->dir_cluster, buf, bytes);
	kfree(buf);
	return ret;
}

int fat16_find_in_dir(struct fat16_vol *v, int at_root, uint16_t dir_cluster,
			     const char *name, struct fat16_ent_ref *out)
{
	uint8_t *buf = NULL;
	uint32_t bytes = 0;
	uint32_t i;
	uint32_t nent;
	int ret;

	ret = fat16_load_dir_buf(v, at_root, dir_cluster, &buf, &bytes);
	if (ret != 0)
		return ret;
	nent = bytes / 32U;
	for (i = 0; i < nent; i++)
	{
		struct fat16_dirent *de = (struct fat16_dirent *)(buf + i * 32U);

		if (de->name[0] == 0x00)
			break;
		if (fat16_name_match(name, de))
		{
			out->at_root = at_root;
			out->dir_cluster = dir_cluster;
			out->index = i;
			out->detached = 0;
			out->de = *de;
			kfree(buf);
			return 0;
		}
	}
	kfree(buf);
	return -ENOENT;
}

int fat16_find_free_slot(struct fat16_vol *v, int at_root, uint16_t dir_cluster,
				struct fat16_ent_ref *out)
{
	uint8_t *buf = NULL;
	uint32_t bytes = 0;
	uint32_t i;
	uint32_t nent;
	int ret;

	ret = fat16_load_dir_buf(v, at_root, dir_cluster, &buf, &bytes);
	if (ret != 0)
		return ret;
	nent = bytes / 32U;
	for (i = 0; i < nent; i++)
	{
		struct fat16_dirent *de = (struct fat16_dirent *)(buf + i * 32U);

		if (de->name[0] == 0x00 || de->name[0] == (uint8_t)0xE5)
		{
			out->at_root = at_root;
			out->dir_cluster = dir_cluster;
			out->index = i;
			out->detached = 0;
			memset(&out->de, 0, sizeof(out->de));
			kfree(buf);
			return 0;
		}
	}
	kfree(buf);
	return -ENOSPC;
}

int fat16_dir_is_empty(struct fat16_vol *v, uint16_t dir_cluster)
{
	uint8_t *buf = NULL;
	uint32_t bytes = 0;
	uint32_t i;
	uint32_t nent;
	int ret;

	ret = fat16_load_dir_buf(v, 0, dir_cluster, &buf, &bytes);
	if (ret != 0)
		return ret;
	nent = bytes / 32U;
	for (i = 0; i < nent; i++)
	{
		struct fat16_dirent *de = (struct fat16_dirent *)(buf + i * 32U);
		char name[FAT16_MAX_NAME];

		if (de->name[0] == 0x00)
			break;
		if (de->name[0] == (uint8_t)0xE5 || de->attr == FAT_ATTR_LFN)
			continue;
		fat16_format_dirent_name(de, name, sizeof(name));
		if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
			continue;
		kfree(buf);
		return 0; /* not empty */
	}
	kfree(buf);
	return 1;
}

int fat16_init_subdir(struct fat16_vol *v, uint16_t cluster, uint16_t parent_cluster,
			     int parent_at_root)
{
	uint32_t bytes = (uint32_t)v->sectors_per_cluster * 512U;
	uint8_t *buf;
	struct fat16_dirent *dot;
	struct fat16_dirent *dotdot;
	int ret;

	buf = (uint8_t *)kmalloc(bytes);
	if (!buf)
		return -ENOMEM;
	memset(buf, 0, bytes);
	dot = (struct fat16_dirent *)buf;
	dotdot = (struct fat16_dirent *)(buf + 32);
	memset(dot->name, ' ', 11);
	dot->name[0] = '.';
	dot->attr = FAT_ATTR_DIR;
	dot->cluster_lo = cluster;
	memset(dotdot->name, ' ', 11);
	dotdot->name[0] = '.';
	dotdot->name[1] = '.';
	dotdot->attr = FAT_ATTR_DIR;
	dotdot->cluster_lo = parent_at_root ? 0 : parent_cluster;
	ret = fat16_write_sectors(v, fat16_cluster_lba(v, cluster), v->sectors_per_cluster,
				  buf);
	kfree(buf);
	return ret;
}

int fat16_ireaddir(struct inode *dir, struct vfs_dirent *entries, int max)
{
	struct fat16_inode *fi = dir->i_private;
	uint8_t *buf = NULL;
	uint32_t bytes = 0;
	uint32_t i;
	uint32_t nent;
	int out = 0;
	int ret;

	if (!fi || !entries || max <= 0)
		return -EINVAL;
	if (!fi->root)
	{
		ret = fat16_inode_ref(fi);
		if (ret != 0)
			return ret;
		if (!(fi->ref.de.attr & FAT_ATTR_DIR))
			return -ENOTDIR;
		ret = fat16_load_dir_buf(fi->v, 0, fi->ref.de.cluster_lo, &buf, &bytes);
	}
	else
		ret = fat16_load_dir_buf(fi->v, 1, 0, &buf, &bytes);
	if (ret != 0)
		return ret;
	nent = bytes / 32U;
	for (i = 0; i < nent && out < max; i++)
	{
		struct fat16_dirent *de = (struct fat16_dirent *)(buf + i * 32U);

		if (de->name[0] == 0x00)
			break;
		if (de->name[0] == (uint8_t)0xE5 || de->attr == FAT_ATTR_LFN)
			continue;
		fat16_format_dirent_name(de, entries[out].name, sizeof(entries[out].name));
		if (entries[out].name[0] == '\0')
			continue;
		entries[out].type = (de->attr & FAT_ATTR_DIR) ? DT_DIR : DT_REG;
		out++;
	}
	kfree(buf);
	return out;
}

int fat16_dir_where(struct fat16_inode *fi, int *at_root, uint16_t *cluster)
{
	int ret;

	if (!fi)
		return -ENOENT;
	if (fi->root)
	{
		*at_root = 1;
		*cluster = 0;
		return 0;
	}
	ret = fat16_inode_ref(fi);
	if (ret != 0)
		return ret;
	if (!(fi->ref.de.attr & FAT_ATTR_DIR))
		return -ENOTDIR;
	*at_root = 0;
	*cluster = fi->ref.de.cluster_lo;
	return 0;
}

/* The ".." of the directory at @cluster names its new parent. */
int fat16_set_parent(struct fat16_vol *v, uint16_t cluster, int at_root,
			    uint16_t parent)
{
	struct fat16_ent_ref dotdot;
	int ret = fat16_find_in_dir(v, 0, cluster, "..", &dotdot);

	if (ret != 0)
		return ret;
	dotdot.de.cluster_lo = at_root ? 0 : parent;
	return fat16_write_dirent_at(v, &dotdot);
}

/* Linux msdos_format_name(): control bytes and *?<>|":\\ are not 8.3. */
int fat16_bad_83_char(char c)
{
	return (unsigned char)c < 0x20 || c == 0x7f ||
	       (c && strchr("*?<>|\":\\", c) != NULL);
}

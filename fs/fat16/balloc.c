/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: balloc.c
 * Description: FAT16: free blocks and inodes.
 */

#include "fat16_internal.h"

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

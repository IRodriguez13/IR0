/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Where the pages of a swap file are on its disk
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: swap_extents.c
 */

#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/swap.h>
#include <string.h>

#define FIRST_ROOM 16U
#define PAGE_SECTORS (IR0_SWAP_PAGE_SIZE / 512U)

void ir0_swap_extents_free(struct ir0_swap_extents *extents)
{
	kfree(extents->list);
	memset(extents, 0, sizeof(*extents));
}

/* Page @extents->pages of the area is at @lba. */
static int extents_add(struct ir0_swap_extents *extents, uint64_t lba)
{
	struct ir0_swap_extent *last;

	if (extents->count > 0)
	{
		last = &extents->list[extents->count - 1];
		if (last->phys_lba + (uint64_t)last->nr_pages * PAGE_SECTORS == lba)
		{
			last->nr_pages++;
			extents->pages++;
			return 0;
		}
	}
	if (extents->count == extents->room)
	{
		size_t room = extents->room ? extents->room * 2 : FIRST_ROOM;
		struct ir0_swap_extent *list = kmalloc(room * sizeof(*list));

		if (!list)
			return -ENOMEM;
		if (extents->count > 0)
			memcpy(list, extents->list,
			       extents->count * sizeof(*list));
		kfree(extents->list);
		extents->list = list;
		extents->room = room;
	}
	last = &extents->list[extents->count++];
	last->file_page = extents->pages++;
	last->phys_lba = lba;
	last->nr_pages = 1;
	return 0;
}

/*
 * Linux generic_swapfile_activate(): a page of the area is the next blocks of
 * the file that are together on the disk. Those that are not, because a block
 * of the filesystem is between them, are left out, and the area is smaller.
 * A hole makes the file no swap area.
 */
int ir0_swap_extents_build(struct ir0_swap_extents *out,
			   const struct ir0_swap_file *file)
{
	const uint32_t per_page = IR0_SWAP_PAGE_SIZE / 512U / file->block_sectors;
	uint64_t block = 0;

	memset(out, 0, sizeof(*out));
	while (block + per_page <= file->blocks && out->pages < IR0_SWAP_MAX_PAGES)
	{
		uint64_t first = 0;
		uint32_t i;
		int ret = 0;

		for (i = 0; i < per_page; i++)
		{
			uint64_t lba = 0;

			ret = file->lba(file->ctx, block + i, &lba);
			if (ret == 0 && lba == 0)
				ret = -EINVAL;
			if (ret != 0)
				break;
			if (i == 0)
				first = lba;
			else if (lba != first + (uint64_t)i * file->block_sectors)
				break;
		}
		if (ret == 0 && i == per_page)
			ret = extents_add(out, first);
		if (ret != 0)
		{
			ir0_swap_extents_free(out);
			return ret;
		}
		block += i;
	}
	return 0;
}

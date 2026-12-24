/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: swap_io.c
 * Description: 64-bit LBA swap page I/O through the block facade.
 */

#include "swap_internal.h"
#include <ir0/errno.h>
#include <ir0/swap.h>

#define SWAP_SECTORS_PER_PAGE 8U
#define SWAP_PAGE_BYTES 4096U

/* @count pages from slot @offset, each run of adjacent sectors one request. */
static int swap_io(unsigned type, uint64_t offset, unsigned count, uint8_t *buf, int write)
{
	struct ir0_swap_area *area;
	unsigned done = 0;

	if (!buf || count == 0)
		return -EINVAL;
	area = ir0_swap_area_at(type);
	if (!area)
		return -ENODEV;
	while (done < count)
	{
		uint64_t lba;
		uint64_t next;
		unsigned run = 1;
		int rc;

		rc = ir0_swap_map_lba(area, offset + done, &lba);
		if (rc < 0)
			return rc;
		while (done + run < count &&
		       ir0_swap_map_lba(area, offset + done + run, &next) == 0 &&
		       next == lba + (uint64_t)run * SWAP_SECTORS_PER_PAGE)
			run++;
		rc = write ? ir0_block_write(area->dev, lba, run * SWAP_SECTORS_PER_PAGE,
					     buf + (size_t)done * SWAP_PAGE_BYTES)
			   : ir0_block_read(area->dev, lba, run * SWAP_SECTORS_PER_PAGE,
					    buf + (size_t)done * SWAP_PAGE_BYTES);
		if (rc < 0)
			return rc;
		done += run;
	}
	return 0;
}

int ir0_swap_read_pages(unsigned type, uint64_t offset, unsigned count, void *buf)
{
	return swap_io(type, offset, count, buf, 0);
}

int ir0_swap_write_pages(unsigned type, uint64_t offset, unsigned count, const void *buf)
{
	/* swap_io() only reads @buf when it writes. */
	return swap_io(type, offset, count, (uint8_t *)(uintptr_t)buf, 1);
}

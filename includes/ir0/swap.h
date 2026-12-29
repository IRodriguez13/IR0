/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: swap.h
 * Description: Portable swap areas, slots, and page I/O (Linux SWAPSPACE2).
 *
 * References:
 *   https://docs.kernel.org/mm/swap.html
 *   https://man7.org/linux/man-pages/man2/swapon.2.html
 *   include/uapi/linux/swap.h (SWAPSPACE2)
 */

#pragma once

#include <ir0/types.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct mm_struct;

#define IR0_SWAP_PAGE_SIZE 4096U
#define IR0_SWAP_MAX_AREAS 8U
/*
 * Pages of one area (4 GiB): its slot map costs about 3 bytes a page, sized
 * by the area's own length. The swap entry has room for many more.
 */
#define IR0_SWAP_MAX_PAGES (1U << 20)
#define IR0_SWAP_MAGIC "SWAPSPACE2"

#define SWAP_FLAG_PREFER 0x8000
#define SWAP_FLAG_PRIO_MASK 0x7fff
#define SWAP_FLAG_PRIO_SHIFT 0

/* @nr_pages pages of an area, from @file_page on, together on the disk. */
struct ir0_swap_extent
{
	uint64_t file_page;
	uint64_t phys_lba;
	uint32_t nr_pages;
};

/* All of them, in order and with no page missing. */
struct ir0_swap_extents
{
	struct ir0_swap_extent *list;
	size_t count;
	size_t room;
	uint64_t pages;
};

/* What a filesystem says of a file that is to be a swap area. */
struct ir0_swap_file
{
	/* Sector of the disk where @block of the file starts; 0 is a hole. */
	int (*lba)(void *ctx, uint64_t block, uint64_t *lba);
	void *ctx;
	uint64_t blocks;	/* whole blocks in the file */
	uint32_t block_sectors; /* 512-byte sectors in one, 8 at most */
};

struct ir0_swap_header_info
{
	uint32_t version;
	uint32_t last_page;
	uint32_t nr_badpages;
};

struct ir0_swap_stats
{
	uint64_t totalswap_pages;
	uint64_t freeswap_pages;
	uint32_t areas;
	/* Pages read from and written to swap since boot (Linux pswpin/out). */
	uint64_t pswpin;
	uint64_t pswpout;
};

void ir0_swap_init(void);

int ir0_swap_parse_header(const void *page, size_t page_size,
			  struct ir0_swap_header_info *out);

/* -EINVAL when the file has a hole. The caller frees @out after success. */
int ir0_swap_extents_build(struct ir0_swap_extents *out,
			   const struct ir0_swap_file *file);
void ir0_swap_extents_free(struct ir0_swap_extents *extents);

struct inode;
/*
 * An area on the swap file @file, which is what it is known by, or with NULL on
 * the disk @path. Copies @extents, that say where pages 0 to @last_page are.
 */
int ir0_swap_area_install(const char *path, const struct inode *file, int flags,
			  dev_t dev,
			  const struct ir0_swap_extent *extents, size_t nextent,
			  uint32_t last_page);
int ir0_swap_area_remove(const char *path, const struct inode *file);

/*
 * Up to @count free slots in a row of the highest-priority area: the
 * first at *@offset of area *@type. How many (at least one), or -ENOSPC.
 */
int ir0_swap_slot_alloc(unsigned *type, uint64_t *offset, unsigned count);
int ir0_swap_slot_get(unsigned type, uint64_t offset);
int ir0_swap_slot_put(unsigned type, uint64_t offset);
int ir0_swap_slot_busy(unsigned type);

/* @count pages from slot @offset on, to or from @buf, in as few requests as the disk allows. */
int ir0_swap_read_pages(unsigned type, uint64_t offset, unsigned count, void *buf);
int ir0_swap_write_pages(unsigned type, uint64_t offset, unsigned count, const void *buf);

/*
 * Write up to @count @frames to free slots in a row, from *@offset of area
 * *@type on: how many went, or -errno. Nobody writes to them meanwhile.
 */
int ir0_swap_out_frames(const uintptr_t *frames, unsigned count, unsigned *type,
			uint64_t *offset);
/* Count one page moved in (1) or out (0) of swap, for /proc/vmstat. */
void ir0_swap_count_page(int in);

/*
 * Bring the page at @va back from swap, and the pages after it below @end
 * that sit in the slots after its (readahead); the mmap_lock of @mm is
 * held. -ENOENT when it is not there, -ENOMEM, or the error of the disk.
 */
int ir0_swap_in_page(struct mm_struct *mm, uintptr_t va, uintptr_t end, uint64_t map_flags);
/*
 * Page out up to @target private pages of [start, end), likewise: how many. Of
 * those @old only, unused since the last look, which this is one of. Where it
 * stopped goes to *@stop.
 */
uint64_t ir0_swap_out_range(struct mm_struct *mm, uintptr_t start, uintptr_t end,
			    uint64_t target, bool old, uintptr_t *stop);
int ir0_swap_dup_pte(uint64_t pte);
int ir0_swap_drop_pte(uint64_t pte);
int ir0_swap_drain_area(unsigned type);

void ir0_swap_get_stats(struct ir0_swap_stats *out);
int ir0_swap_format_proc(char *buf, size_t count);

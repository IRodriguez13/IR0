/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: blk.h
 * Description: What blockdev.c (the registry and I/O) and genhd.c (device
 * numbers, partitions, /sys and statistics) share.
 */

#pragma once

#include <ir0/blockdev.h>
#include <ir0/device.h>
#include <ir0/mutex.h>
#include <stdbool.h>
#include <stdint.h>

/* "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx", without its NUL. */
#define PARTITION_UUID_LEN 36

/* Linux struct disk_stats: what the stat file and /proc/diskstats print. */
struct disk_stats
{
	uint64_t ios[2];		/* completed requests: read, write */
	uint64_t sectors[2];		/* 512-byte sectors moved */
	uint64_t ticks[2];		/* ms spent on them */
	uint64_t flush_ios;
	uint64_t flush_ticks;
	uint64_t io_ticks;		/* ms with a request in the driver */
	uint32_t in_flight;
};

struct blk_part
{
	struct device dev;
	dev_t id;			/* what the block layer's calls take */
	char name[IR0_BLOCKDEV_NAME_MAX + 4];
	char uuid[PARTITION_UUID_LEN + 1]; /* PARTUUID= */
	unsigned int partno;
	uint64_t start;			/* first sector of the disk's */
	uint64_t nr_sects;
	struct disk_stats stats;
	struct blk_part *next;
};

struct ir0_block_slot
{
	struct mutex io;		/* one request at a time reaches the driver */
	struct ir0_block_device dev;
	int used;
	int stopped;			/* ir0_block_shutdown_all() ran; @io */
	struct device gd;		/* the disk in /sys */
	struct disk_stats stats;
	struct blk_part *parts;		/* in partition order */
};

/* An id for a disk or a partition, never given before (blockdev.c). */
dev_t blk_new_id(void);
/* The slot at @index if it is in use (blockdev.c). */
struct ir0_block_slot *blk_slot_at(int index);
/* After the slot is in use: numbers, partitions and /sys (genhd.c). */
void blk_add_disk(struct ir0_block_slot *slot, int disk_id);
/* Account one request of @sectors at @lba that took @ms; @op 0 read, 1 write, 2 flush. */
void blk_account_io(struct ir0_block_slot *slot, int op, uint64_t lba, uint32_t sectors,
		    uint64_t ms);
/* The number of @partition (0: the disk) of @slot, as /dev names it. */
dev_t blk_devt(const struct ir0_block_slot *slot, unsigned int partition);

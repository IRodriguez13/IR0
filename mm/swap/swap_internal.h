/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: swap_internal.h
 * Description: Private swap-area table used by mm/swap modules.
 */

#pragma once

#include <ir0/swap.h>
#include <ir0/blockdev.h>

/* Slots per cluster (Linux SWAPFILE_CLUSTER); allocations stay within one. */
#define SWAP_CLUSTER_SLOTS 256U
/* No cluster: an empty list's ends, a list's last link, no current one. */
#define SWAP_CLUSTER_NIL UINT32_MAX

/* The lists a cluster of slots is on (Linux free_clusters, nonfull_clusters). */
enum ir0_swap_cluster_list
{
	SWAP_CLUSTER_ON_NONE,		/* full */
	SWAP_CLUSTER_ON_FREE,		/* no slot used */
	SWAP_CLUSTER_ON_NONFULL,
	SWAP_CLUSTER_LISTS,
};

/* SWAP_CLUSTER_SLOTS slots in a row (Linux struct swap_cluster_info). */
struct ir0_swap_cluster
{
	uint32_t prev;
	uint32_t next;
	uint16_t count;			/* slots used; the header and past the end count */
	uint8_t list;			/* enum ir0_swap_cluster_list */
};

struct ir0_swap_area
{
	int used;
	int draining; /* swapoff: no new slot (Linux !SWP_WRITEOK) */
	const struct inode *file; /* the swap file, or NULL: a disk */
	int prio;
	char path[256]; /* as /proc/swaps shows it; what a disk is known by */
	dev_t dev;
	uint32_t last_page;
	uint32_t inuse;
	uint32_t cluster_next;	/* next slot to try in cluster_cur */
	uint32_t cluster_cur;	/* the cluster being filled, or SWAP_CLUSTER_NIL */
	struct ir0_swap_cluster *clusters;
	uint32_t nr_clusters;
	uint32_t list_head[SWAP_CLUSTER_LISTS];
	uint32_t list_tail[SWAP_CLUSTER_LISTS];
	uint8_t *bitmap;
	uint16_t *refs;
	uint8_t *state;
	struct ir0_swap_extent *extents;
	size_t nextent;
};

/* Have the buffer the clusters of a request go through: 0 or -ENOMEM. */
int ir0_swap_cluster_init(void);
struct ir0_swap_area *ir0_swap_area_at(unsigned type);
unsigned ir0_swap_area_count(void);
/* Count one page moved in (1) or out (0) of swap, for /proc/vmstat. */
void ir0_swap_count_page(int in);
int ir0_swap_map_lba(const struct ir0_swap_area *area, uint64_t page,
		     uint64_t *lba_out);

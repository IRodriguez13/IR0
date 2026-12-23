/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: vmstat.h
 * Description: Global page counters, as Linux's node_stat_item: what
 * /proc/meminfo and /proc/vmstat report of the pages each cache holds.
 */

#pragma once

#include <ir0/atomic.h>
#include <stdint.h>

enum node_stat_item
{
	NR_FILE_PAGES,		/* page cache: file mappings, tmpfs and shmem */
	NR_SHMEM,		/* of those, tmpfs and shmem (memfd, SysV, GEM) */
	NR_VM_NODE_STAT_ITEMS
};

extern atomic64_t vm_node_stat[NR_VM_NODE_STAT_ITEMS];

static inline void mod_node_page_state(enum node_stat_item item, int64_t nr)
{
	atomic64_add(nr, &vm_node_stat[item]);
}

static inline uint64_t global_node_page_state(enum node_stat_item item)
{
	int64_t v = atomic64_read(&vm_node_stat[item]);

	return v > 0 ? (uint64_t)v : 0;
}

/* A shmem or tmpfs page enters (+1) or leaves (-1) its file. */
static inline void shmem_account_page(int64_t nr)
{
	mod_node_page_state(NR_FILE_PAGES, nr);
	mod_node_page_state(NR_SHMEM, nr);
}

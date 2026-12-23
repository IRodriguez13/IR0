/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cacheinfo.h
 * Description: The caches of each CPU (Linux cacheinfo.h), as the
 * architecture reads them from its registers at bring-up, for
 * /sys/devices/system/cpu/cpuN/cache and /proc/cpuinfo.
 */

#pragma once

#include <stdint.h>

#define CACHE_MAX_LEAVES 8
/* cacheinfo.attributes: the id is known (Linux CACHE_ID). */
#define CACHE_ID (1u << 4)

enum cache_type
{
	CACHE_TYPE_NOCACHE = 0,
	CACHE_TYPE_INST = 1,
	CACHE_TYPE_DATA = 2,
	CACHE_TYPE_SEPARATE = 3,
	CACHE_TYPE_UNIFIED = 4,
};

struct cacheinfo
{
	/* CPUs sharing this cache have the same level, type and id. */
	unsigned int id;
	unsigned int attributes;	/* CACHE_ID */
	enum cache_type type;
	unsigned int level;
	unsigned int coherency_line_size;
	unsigned int number_of_sets;
	unsigned int ways_of_associativity;
	unsigned int physical_line_partition;
	unsigned int size;		/* bytes */
};

struct cpu_cacheinfo
{
	unsigned int num_leaves;
	struct cacheinfo info_list[CACHE_MAX_LEAVES];
};

/* @cpu's leaves, for its architecture to fill as it comes up; NULL past NR_CPUS. */
struct cpu_cacheinfo *get_cpu_cacheinfo(unsigned int cpu);
/* The possible CPUs that share @leaf of @cpu. */
uint64_t cache_shared_cpu_mask(unsigned int cpu, const struct cacheinfo *leaf);

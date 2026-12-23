/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cacheinfo.c
 * Description: The caches of each CPU (Linux drivers/base/cacheinfo.c):
 * what the architecture read at bring-up, the CPUs sharing each cache,
 * and cpuN/cache/indexK in /sys.
 */

#include <config.h>
#include <ir0/cacheinfo.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <string.h>

#include "base.h"

struct cache_index
{
	struct kobject kobj;
	unsigned int cpu;
	unsigned int leaf;
};

static struct cpu_cacheinfo caches[NR_CPUS];
static struct cache_index indexes[NR_CPUS][CACHE_MAX_LEAVES];

struct cpu_cacheinfo *get_cpu_cacheinfo(unsigned int cpu)
{
	return cpu < NR_CPUS ? &caches[cpu] : NULL;
}

uint64_t cache_shared_cpu_mask(unsigned int cpu, const struct cacheinfo *leaf)
{
	uint64_t mask = UINT64_C(1) << cpu;
	unsigned int other;
	unsigned int i;

	for (other = 0; other < NR_CPUS && other < 64; other++)
	{
		if (other == cpu || !cpu_is_possible(other))
			continue;
		for (i = 0; i < caches[other].num_leaves; i++)
		{
			const struct cacheinfo *c = &caches[other].info_list[i];

			if (c->level == leaf->level && c->type == leaf->type && c->id == leaf->id)
				mask |= UINT64_C(1) << other;
		}
	}
	return mask;
}

static ssize_t cache_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	static const char *const types[] = {
		[CACHE_TYPE_NOCACHE] = "NoCache", [CACHE_TYPE_INST] = "Instruction",
		[CACHE_TYPE_DATA] = "Data", [CACHE_TYPE_SEPARATE] = "Separate",
		[CACHE_TYPE_UNIFIED] = "Unified",
	};
	const struct cache_index *index = (const struct cache_index *)kobj;
	const struct cacheinfo *c = &caches[index->cpu].info_list[index->leaf];
	const char *n = attr->name;

	if (!strcmp(n, "id"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n", c->id);
	if (!strcmp(n, "level"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n", c->level);
	if (!strcmp(n, "type"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%s\n", types[c->type]);
	if (!strcmp(n, "size"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%uK\n", c->size >> 10);
	if (!strcmp(n, "coherency_line_size"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n", c->coherency_line_size);
	if (!strcmp(n, "number_of_sets"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n", c->number_of_sets);
	if (!strcmp(n, "ways_of_associativity"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n", c->ways_of_associativity);
	if (!strcmp(n, "physical_line_partition"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n", c->physical_line_partition);
	if (!strcmp(n, "shared_cpu_list"))
		return cpumap_print_list(buf, SYSFS_ATTR_SIZE, cache_shared_cpu_mask(index->cpu, c));
	return cpumap_print_mask(buf, SYSFS_ATTR_SIZE, cache_shared_cpu_mask(index->cpu, c));
}

#define CACHE_ATTR(_name) \
	static const struct attribute cache_##_name = { .name = #_name, .mode = 0444, .show = cache_show }

CACHE_ATTR(id);
CACHE_ATTR(level);
CACHE_ATTR(type);
CACHE_ATTR(size);
CACHE_ATTR(coherency_line_size);
CACHE_ATTR(number_of_sets);
CACHE_ATTR(ways_of_associativity);
CACHE_ATTR(physical_line_partition);
CACHE_ATTR(shared_cpu_map);
CACHE_ATTR(shared_cpu_list);

static const struct attribute *const cache_attrs[] = {
	&cache_id, &cache_level, &cache_type, &cache_size, &cache_coherency_line_size,
	&cache_number_of_sets, &cache_ways_of_associativity, &cache_physical_line_partition,
	&cache_shared_cpu_map, &cache_shared_cpu_list, NULL,
};

/* As Linux, what the architecture could not tell is left out. */
static uint16_t cache_is_visible(struct kobject *kobj, const struct attribute *attr)
{
	const struct cache_index *index = (const struct cache_index *)kobj;
	const struct cacheinfo *c = &caches[index->cpu].info_list[index->leaf];
	unsigned int value = 1;

	if (attr == &cache_id)
		value = c->attributes & CACHE_ID;
	else if (attr == &cache_size)
		value = c->size;
	else if (attr == &cache_coherency_line_size)
		value = c->coherency_line_size;
	else if (attr == &cache_number_of_sets)
		value = c->number_of_sets;
	else if (attr == &cache_ways_of_associativity)
		value = c->ways_of_associativity;
	else if (attr == &cache_physical_line_partition)
		value = c->physical_line_partition;
	return value ? attr->mode : 0;
}

static const struct attribute_group cache_group = {
	.attrs = cache_attrs,
	.is_visible = cache_is_visible,
};

int cache_add_dev(struct device *cpu_dev)
{
	unsigned int cpu = cpu_dev->id;
	struct kobject *dir;
	char name[12];
	unsigned int i;
	int ret = 0;

	if (cpu >= NR_CPUS || caches[cpu].num_leaves == 0)
		return 0;
	dir = kobject_create_and_add("cache", &cpu_dev->kobj);
	if (!dir)
		return -ENOMEM;
	for (i = 0; !ret && i < caches[cpu].num_leaves; i++)
	{
		struct cache_index *index = &indexes[cpu][i];

		index->cpu = cpu;
		index->leaf = i;
		snprintf(name, sizeof(name), "index%u", i);
		ret = kobject_add(&index->kobj, dir, name);
		if (!ret)
			ret = sysfs_create_group(&index->kobj, &cache_group);
	}
	return ret;
}

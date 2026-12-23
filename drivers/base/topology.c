/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: topology.c
 * Description: Where each CPU sits (Linux arch_topology.c and
 * drivers/base/topology.c): what the architecture stored at bring-up,
 * the sibling masks made from it, and cpuN/topology in /sys.
 */

#include <config.h>
#include <ir0/cpu.h>
#include <ir0/topology.h>
#include <string.h>

#include "base.h"

static struct cpu_topology topology[NR_CPUS];
static bool stored[NR_CPUS];

void store_cpu_topology(unsigned int cpu, int thread_id, int core_id, int package_id)
{
	if (cpu >= NR_CPUS)
		return;
	topology[cpu] = (struct cpu_topology){ thread_id, core_id, package_id };
	stored[cpu] = true;
}

struct cpu_topology cpu_topology_of(unsigned int cpu)
{
	if (cpu < NR_CPUS && stored[cpu])
		return topology[cpu];
	return (struct cpu_topology){ 0, (int)cpu, 0 };
}

/* Possible CPUs whose place matches @cpu's in the package and, if @core, the core. */
static uint64_t topology_mask(unsigned int cpu, bool core)
{
	struct cpu_topology me = cpu_topology_of(cpu);
	uint64_t mask = 0;
	unsigned int other;

	for (other = 0; other < NR_CPUS && other < 64; other++)
	{
		struct cpu_topology t = cpu_topology_of(other);

		if (cpu_is_possible(other) && t.package_id == me.package_id &&
		    (!core || t.core_id == me.core_id))
			mask |= UINT64_C(1) << other;
	}
	return mask;
}

uint64_t topology_sibling_mask(unsigned int cpu)
{
	return topology_mask(cpu, true);
}

uint64_t topology_core_mask(unsigned int cpu)
{
	return topology_mask(cpu, false);
}

static ssize_t topology_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	unsigned int cpu = kobj_to_dev(kobj)->id;
	struct cpu_topology t = cpu_topology_of(cpu);
	const char *n = attr->name;
	bool list = strstr(n, "_list") != NULL;
	uint64_t mask;

	if (!strcmp(n, "physical_package_id"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%d\n", t.package_id);
	if (!strcmp(n, "core_id"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%d\n", t.core_id);
	/* core_cpus and thread_siblings: the core; the rest: the package. */
	mask = strncmp(n, "core_cpus", 9) == 0 || strncmp(n, "thread", 6) == 0 ?
		       topology_sibling_mask(cpu) :
		       topology_core_mask(cpu);
	return list ? cpumap_print_list(buf, SYSFS_ATTR_SIZE, mask) :
		      cpumap_print_mask(buf, SYSFS_ATTR_SIZE, mask);
}

#define TOPOLOGY_ATTR(_name) \
	static const struct attribute topology_##_name = { .name = #_name, .mode = 0444, .show = topology_show }

TOPOLOGY_ATTR(physical_package_id);
TOPOLOGY_ATTR(core_id);
TOPOLOGY_ATTR(core_cpus);
TOPOLOGY_ATTR(core_cpus_list);
TOPOLOGY_ATTR(thread_siblings);
TOPOLOGY_ATTR(thread_siblings_list);
TOPOLOGY_ATTR(core_siblings);
TOPOLOGY_ATTR(core_siblings_list);
TOPOLOGY_ATTR(package_cpus);
TOPOLOGY_ATTR(package_cpus_list);

static const struct attribute *const topology_attrs[] = {
	&topology_physical_package_id, &topology_core_id, &topology_core_cpus,
	&topology_core_cpus_list, &topology_thread_siblings, &topology_thread_siblings_list,
	&topology_core_siblings, &topology_core_siblings_list, &topology_package_cpus,
	&topology_package_cpus_list, NULL,
};

const struct attribute_group topology_attr_group = { .name = "topology", .attrs = topology_attrs };

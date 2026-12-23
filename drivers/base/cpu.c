/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cpu.c
 * Description: /sys/devices/system/cpu (Linux drivers/base/cpu.c): the
 * online, possible and present lists and one cpuN device per possible
 * CPU on the cpu bus.
 */

#include <config.h>
#include <ir0/cpu.h>
#include <ir0/device.h>
#include <ir0/errno.h>
#include <string.h>

#include "base.h"

struct cpu_list_attribute
{
	struct attribute attr;
	uint64_t (*mask)(void);
};

static struct bus_type cpu_subsys = { .name = "cpu" };
static struct device system_root = { .init_name = "system" };
static struct device cpu_root = { .init_name = "cpu", .parent = &system_root };
static struct device cpu_devices[NR_CPUS];
static char cpu_names[NR_CPUS][12];

int cpumap_print_list(char *buf, size_t size, uint64_t mask)
{
	size_t off = 0;
	unsigned int cpu = 0;
	int n;

	while (cpu < 64)
	{
		unsigned int last;

		if (!(mask & (UINT64_C(1) << cpu)))
		{
			cpu++;
			continue;
		}
		last = cpu;
		while (last + 1 < 64 && (mask & (UINT64_C(1) << (last + 1))))
			last++;
		if (last == cpu)
			n = snprintf(buf + off, size - off, "%s%u", off ? "," : "", cpu);
		else
			n = snprintf(buf + off, size - off, "%s%u-%u", off ? "," : "", cpu, last);
		if (n < 0 || (size_t)n >= size - off)
			return -EIO;
		off += (size_t)n;
		cpu = last + 1;
	}
	n = snprintf(buf + off, size - off, "\n");
	if (n < 0 || (size_t)n >= size - off)
		return -EIO;
	return (int)(off + (size_t)n);
}

int cpumap_print_mask(char *buf, size_t size, uint64_t mask)
{
	unsigned int bits = 0;
	unsigned int cpu;
	size_t off = 0;
	int n;

	/* nr_cpu_ids: one past the last possible CPU. */
	for (cpu = 0; cpu < 64; cpu++)
	{
		if (cpu_is_possible(cpu))
			bits = cpu + 1;
	}
	if (bits > 32)
	{
		n = snprintf(buf, size, "%0*x,", (int)((bits - 32 + 3) / 4), (unsigned int)(mask >> 32));
		if (n < 0 || (size_t)n >= size)
			return -EIO;
		off = (size_t)n;
		bits = 32;
	}
	n = snprintf(buf + off, size - off, "%0*x\n", (int)((bits + 3) / 4),
		     (unsigned int)(mask & 0xffffffffu));
	if (n < 0 || (size_t)n >= size - off)
		return -EIO;
	return (int)(off + (size_t)n);
}

static ssize_t cpu_list_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	(void)kobj;
	return cpumap_print_list(buf, SYSFS_ATTR_SIZE,
				 ((const struct cpu_list_attribute *)attr)->mask());
}

#define CPU_LIST_ATTR(_name)                                                             \
	static const struct cpu_list_attribute cpu_attr_##_name = {                      \
		.attr = { .name = #_name, .mode = 0444, .show = cpu_list_show },         \
		.mask = cpu_##_name##_mask,                                              \
	}

CPU_LIST_ATTR(online);
CPU_LIST_ATTR(possible);
CPU_LIST_ATTR(present);

static const struct attribute *const cpu_root_attrs[] = {
	&cpu_attr_online.attr, &cpu_attr_possible.attr, &cpu_attr_present.attr, NULL,
};

static const struct attribute_group cpu_root_group = { .attrs = cpu_root_attrs };
static const struct attribute_group *const cpu_root_groups[] = { &cpu_root_group, NULL };

static ssize_t online_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	(void)attr;
	return snprintf(buf, SYSFS_ATTR_SIZE, "%d\n", cpu_is_online(kobj_to_dev(kobj)->id) ? 1 : 0);
}

/* CPUs do not go offline in IR0. */
static ssize_t online_store(struct kobject *kobj, const struct attribute *attr,
			    const char *buf, size_t count)
{
	(void)kobj;
	(void)attr;
	(void)buf;
	(void)count;
	return -EOPNOTSUPP;
}

static const struct attribute cpu_attr_cpu_online = {
	.name = "online", .mode = 0644, .show = online_show, .store = online_store,
};

static const struct attribute *const cpu_attrs[] = { &cpu_attr_cpu_online, NULL };
static const struct attribute_group cpu_group = { .attrs = cpu_attrs };
static const struct attribute_group *const cpu_groups[] = { &cpu_group, &topology_attr_group, NULL };

/* After smp_init(): every possible CPU is known by then. */
int cpu_dev_init(void)
{
	unsigned int cpu;
	int ret;

	ret = device_register(&system_root);
	if (!ret)
	{
		cpu_root.groups = cpu_root_groups;
		ret = device_register(&cpu_root);
	}
	for (cpu = 0; !ret && cpu < NR_CPUS; cpu++)
	{
		if (!cpu_is_possible(cpu))
			continue;
		snprintf(cpu_names[cpu], sizeof(cpu_names[cpu]), "cpu%u", cpu);
		cpu_devices[cpu].init_name = cpu_names[cpu];
		cpu_devices[cpu].id = cpu;
		cpu_devices[cpu].parent = &cpu_root;
		cpu_devices[cpu].bus = &cpu_subsys;
		cpu_devices[cpu].groups = cpu_groups;
		ret = device_register(&cpu_devices[cpu]);
		if (!ret)
			ret = cache_add_dev(&cpu_devices[cpu]);
	}
	return ret;
}

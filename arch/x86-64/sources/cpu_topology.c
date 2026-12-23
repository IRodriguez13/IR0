/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cpu_topology.c
 * Description: The place and caches of an x86 CPU from CPUID (Linux
 * arch/x86/kernel/cpu/topology.c and cacheinfo.c): the extended
 * topology leaf 0xB splits the x2APIC id into thread, core and package;
 * the deterministic cache leaf (4 on Intel, 0x8000001D on AMD) lists the
 * caches and how many logical CPUs share each.
 */

#include <asm/processor.h>
#include <stdbool.h>
#include <ir0/cacheinfo.h>
#include <ir0/topology.h>

#define CPUID_TOPOLOGY		0xbu
#define CPUID_CACHE_INTEL	0x4u
#define CPUID_CACHE_AMD		0x8000001du
#define CPUID_EXT_FEATURES	0x80000001u
#define CPUID_EXT_SIZES		0x80000008u
#define AMD_TOPOEXT		(1u << 22)	/* CPUID 0x80000001 ECX */
#define TOPOLOGY_LEVEL_SMT	1u
#define TOPOLOGY_LEVEL_CORE	2u

/* Bits enough to number @count things. */
static unsigned int count_order(unsigned int count)
{
	unsigned int bits = 0;

	while ((1u << bits) < count)
		bits++;
	return bits;
}

static uint32_t max_leaf(uint32_t base)
{
	uint32_t eax, ebx, ecx, edx;

	cpuid_count(base, 0, &eax, &ebx, &ecx, &edx);
	return eax;
}

static bool is_amd(void)
{
	uint32_t eax, ebx, ecx, edx;

	cpuid_count(0, 0, &eax, &ebx, &ecx, &edx);
	return ebx == 0x68747541u;	/* "Auth"enticAMD */
}

void x86_store_cpu_topology(unsigned int cpu, uint32_t apicid)
{
	uint32_t eax, ebx, ecx, edx;
	unsigned int smt_bits = 0;
	unsigned int pkg_bits = 0;
	unsigned int sub;

	if (max_leaf(0) >= CPUID_TOPOLOGY)
	{
		for (sub = 0; sub < 8; sub++)
		{
			unsigned int type;

			cpuid_count(CPUID_TOPOLOGY, sub, &eax, &ebx, &ecx, &edx);
			type = (ecx >> 8) & 0xffu;
			if (type == 0 || (ebx & 0xffffu) == 0)
				break;
			if (type == TOPOLOGY_LEVEL_SMT)
				smt_bits = eax & 0x1fu;
			/* The widest level below the package. */
			pkg_bits = eax & 0x1fu;
			apicid = edx;
		}
	}
	else if (max_leaf(0x80000000u) >= CPUID_EXT_SIZES)
	{
		/* AMD before leaf 0xB: ApicIdCoreIdSize or NC + 1 cores. */
		cpuid_count(CPUID_EXT_SIZES, 0, &eax, &ebx, &ecx, &edx);
		pkg_bits = (ecx >> 12) & 0xfu;
		if (pkg_bits == 0)
			pkg_bits = count_order((ecx & 0xffu) + 1);
	}
	store_cpu_topology(cpu, (int)(apicid & ((1u << smt_bits) - 1)),
			   (int)((apicid >> smt_bits) & ((1u << (pkg_bits - smt_bits)) - 1)),
			   (int)(apicid >> pkg_bits));
}

void x86_store_cacheinfo(unsigned int cpu, uint32_t apicid)
{
	static const enum cache_type types[] = {
		CACHE_TYPE_NOCACHE, CACHE_TYPE_DATA, CACHE_TYPE_INST, CACHE_TYPE_UNIFIED,
	};
	struct cpu_cacheinfo *info = get_cpu_cacheinfo(cpu);
	uint32_t eax, ebx, ecx, edx;
	uint32_t leaf = CPUID_CACHE_INTEL;
	unsigned int i;

	if (!info)
		return;
	info->num_leaves = 0;
	if (is_amd())
	{
		cpuid_count(CPUID_EXT_FEATURES, 0, &eax, &ebx, &ecx, &edx);
		if (max_leaf(0x80000000u) < CPUID_CACHE_AMD || !(ecx & AMD_TOPOEXT))
			return;
		leaf = CPUID_CACHE_AMD;
	}
	else if (max_leaf(0) < CPUID_CACHE_INTEL)
		return;
	for (i = 0; i < CACHE_MAX_LEAVES; i++)
	{
		struct cacheinfo *c = &info->info_list[i];
		unsigned int type;

		cpuid_count(leaf, i, &eax, &ebx, &ecx, &edx);
		type = eax & 0x1fu;
		if (type == 0 || type >= sizeof(types) / sizeof(types[0]))
			break;
		c->type = types[type];
		c->level = (eax >> 5) & 0x7u;
		c->coherency_line_size = (ebx & 0xfffu) + 1;
		c->physical_line_partition = ((ebx >> 12) & 0x3ffu) + 1;
		c->ways_of_associativity = ((ebx >> 22) & 0x3ffu) + 1;
		c->number_of_sets = ecx + 1;
		c->size = c->coherency_line_size * c->physical_line_partition *
			  c->ways_of_associativity * c->number_of_sets;
		/* The CPUs whose APIC ids differ only in the sharing bits. */
		c->id = apicid >> count_order(((eax >> 14) & 0xfffu) + 1);
		c->attributes = CACHE_ID;
		info->num_leaves = i + 1;
	}
}

unsigned int x86_cache_size_kb(unsigned int cpu)
{
	const struct cpu_cacheinfo *info = get_cpu_cacheinfo(cpu);
	unsigned int best = 0;
	unsigned int i;

	for (i = 0; info && i < info->num_leaves; i++)
	{
		if (info->info_list[i].level >= best && info->info_list[i].type != CACHE_TYPE_INST)
			best = info->info_list[i].level;
	}
	for (i = 0; info && i < info->num_leaves; i++)
	{
		if (info->info_list[i].level == best && info->info_list[i].type != CACHE_TYPE_INST)
			return info->info_list[i].size >> 10;
	}
	return 0;
}

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: topology.h
 * Description: Where each logical CPU sits (Linux arch_topology.h): its
 * thread within a core and its core within a package. Each architecture
 * records it from its own registers as the CPU comes up.
 */

#pragma once

#include <stdint.h>

struct cpu_topology
{
	int thread_id;
	int core_id;
	int package_id;
};

/* From cpuinfo_store_cpu(), on @cpu itself. */
void store_cpu_topology(unsigned int cpu, int thread_id, int core_id, int package_id);
/* @cpu's place; a core of package 0 of its own if never stored. */
struct cpu_topology cpu_topology_of(unsigned int cpu);
/* The possible CPUs in @cpu's core (Linux topology_sibling_cpumask()). */
uint64_t topology_sibling_mask(unsigned int cpu);
/* The possible CPUs in @cpu's package (Linux topology_core_cpumask()). */
uint64_t topology_core_mask(unsigned int cpu);

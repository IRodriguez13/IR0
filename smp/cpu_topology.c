/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: cpu_topology.c
 * Description: Architecture-neutral logical CPU topology.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/atomic.h>
#include <ir0/cpu.h>
#include <config.h>

/*
 * Linux cpu_possible_mask, cpu_present_mask and cpu_online_mask. The boot
 * CPU is in all three from the start. The ISA enumeration (ACPI MADT,
 * device tree /cpus) marks the others possible and present before
 * cpu_up(); each AP marks itself online once it reaches its idle loop.
 * A mask holds 64 CPUs; NR_CPUS stays below that.
 */
#define IR0_BOOT_CPU_BIT UINT64_C(1)

static atomic64_t possible_mask = ATOMIC_INIT((int64_t)IR0_BOOT_CPU_BIT);
static atomic64_t present_mask = ATOMIC_INIT((int64_t)IR0_BOOT_CPU_BIT);
static atomic64_t online_mask = ATOMIC_INIT((int64_t)IR0_BOOT_CPU_BIT);

static void cpu_mask_set(atomic64_t *mask, unsigned int cpu)
{
	int64_t old;

	if (cpu >= NR_CPUS || cpu >= 64)
		return;
	do
		old = atomic64_read(mask);
	while (atomic64_cmpxchg(mask, old,
				old | (int64_t)(UINT64_C(1) << cpu)) != old);
}

void set_cpu_possible(unsigned int cpu)
{
	cpu_mask_set(&possible_mask, cpu);
}

void set_cpu_present(unsigned int cpu)
{
	cpu_mask_set(&present_mask, cpu);
}

/* A CPU leaves only to stop for good (smp_send_stop()). */
void set_cpu_online(unsigned int cpu, int online)
{
	int64_t old;

	if (online)
	{
		cpu_mask_set(&online_mask, cpu);
		return;
	}
	do
		old = atomic64_read(&online_mask);
	while (atomic64_cmpxchg(&online_mask, old,
				old & ~(int64_t)(UINT64_C(1) << cpu)) != old);
}

uint64_t cpu_possible_mask(void)
{
	return (uint64_t)atomic64_read_acquire(&possible_mask);
}

uint64_t cpu_present_mask(void)
{
	return (uint64_t)atomic64_read_acquire(&present_mask);
}

uint64_t cpu_online_mask(void)
{
	return (uint64_t)atomic64_read_acquire(&online_mask);
}

/* No CPU leaves the scheduler domain yet (Linux cpu_active_mask). */
uint64_t cpu_active_mask(void)
{
	return cpu_online_mask();
}

unsigned int cpu_online_count(void)
{
	uint64_t mask = cpu_online_mask();
	unsigned int n = 0;

	while (mask)
	{
		n += (unsigned int)(mask & 1U);
		mask >>= 1;
	}
	return n;
}

static int cpu_mask_has(uint64_t mask, unsigned int cpu)
{
	if (cpu >= 64)
		return 0;
	return (mask & (UINT64_C(1) << cpu)) != 0;
}

int cpu_is_possible(unsigned int cpu)
{
	return cpu_mask_has(cpu_possible_mask(), cpu);
}

int cpu_is_present(unsigned int cpu)
{
	return cpu_mask_has(cpu_present_mask(), cpu);
}

int cpu_is_online(unsigned int cpu)
{
	return cpu_mask_has(cpu_online_mask(), cpu);
}

int cpu_is_active(unsigned int cpu)
{
	return cpu_mask_has(cpu_active_mask(), cpu);
}

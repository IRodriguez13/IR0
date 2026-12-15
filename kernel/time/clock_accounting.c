/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * File: clock_accounting.c
 * Description: Architecture-neutral IRQ and context-switch counters.
 */

#include <stdint.h>
#include <config.h>
#include <ir0/clock.h>
#include <ir0/timekeeping.h>
#include <ir0/percpu.h>
#include <ir0/cpu.h>
#include <ir0/smp.h>

/* Linux kstat_cpu_irqs_sum() and nr_context_switches(), over online CPUs. */
uint64_t clock_get_irq_count(void)
{
	uint64_t online = cpu_online_mask();
	uint64_t sum = 0;
	unsigned int cpu;

	for (cpu = 0; cpu < NR_CPUS; cpu++)
		if (online & ((uint64_t)1 << cpu))
			sum += cpu_local_by_id(cpu)->interrupts;
	return sum;
}

uint64_t clock_get_context_switch_count(void)
{
	uint64_t online = cpu_online_mask();
	uint64_t sum = 0;
	unsigned int cpu;

	for (cpu = 0; cpu < NR_CPUS; cpu++)
		if (online & ((uint64_t)1 << cpu))
			sum += cpu_local_by_id(cpu)->context_switches;
	return sum;
}

uint64_t jiffies_to_clock_t(uint64_t ticks)
{
	return ticks * USER_HZ / CONFIG_TICK_RATE_HZ;
}

uint64_t jiffies_to_usecs(uint64_t ticks)
{
	return ticks * 1000000ULL / CONFIG_TICK_RATE_HZ;
}

uint64_t jiffies_to_nsecs(uint64_t ticks)
{
	return ticks * TICK_NSEC;
}

uint64_t nsec_to_clock_t(uint64_t ns)
{
	return ns / (NSEC_PER_SEC / USER_HZ);
}

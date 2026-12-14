/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * ARM64 per-CPU register: TPIDR_EL1 holds this CPU's struct ir0_cpu_local,
 * as Linux keeps its per-CPU offset there. EL0 cannot read or write it
 * (user TLS is TPIDR_EL0), so no exception-entry swap is needed.
 */

#include <ir0/percpu.h>

struct ir0_cpu_local *cpu_local(void)
{
	struct ir0_cpu_local *cpu;

	__asm__ volatile("mrs %0, tpidr_el1" : "=r"(cpu));
	return cpu;
}

void cpu_local_install(struct ir0_cpu_local *cpu)
{
	__asm__ volatile("msr tpidr_el1, %0" : : "r"(cpu) : "memory");
}

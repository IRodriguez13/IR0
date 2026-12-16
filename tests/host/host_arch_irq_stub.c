/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * Host stubs for irq_save / irq_restore (ARCH-5 facade contract).
 * Simulates nested IRQ mask depth without real ISA asm.
 */

#include <stdint.h>

static unsigned long g_irq_depth;
static unsigned long g_saved_stack[8];
static unsigned g_saved_n;

unsigned long irq_save(void)
{
	unsigned long token = g_irq_depth;

	if (g_saved_n < 8)
	{
		g_saved_stack[g_saved_n++] = token;
	}
	g_irq_depth++;
	return token;
}

void irq_restore(unsigned long flags)
{
	(void)flags;
	if (g_irq_depth > 0)
	{
		g_irq_depth--;
	}
	if (g_saved_n > 0)
	{
		g_saved_n--;
	}
}

unsigned long host_arch_irq_depth(void)
{
	return g_irq_depth;
}

void smp_mb(void)
{
	__sync_synchronize();
}

void host_arch_irq_reset(void)
{
	g_irq_depth = 0;
	g_saved_n = 0;
}

/*
 * Host per-CPU register: one pointer stands in for the GS base / TPIDR_EL1.
 * The first cpu_local() installs the boot area, as kmain() does on boot.
 */
struct ir0_cpu_local;
void percpu_init_boot(void);

static struct ir0_cpu_local *host_cpu_area;

void cpu_local_install(struct ir0_cpu_local *cpu)
{
	host_cpu_area = cpu;
}

struct ir0_cpu_local *cpu_local(void)
{
	if (!host_cpu_area)
		percpu_init_boot();
	return host_cpu_area;
}

/* smp/kernel_lock.c: one host thread, nothing to exclude. */
void lock_kernel(void)
{
}

void add_interrupt_randomness(uint32_t irq)
{
	(void)irq;
}

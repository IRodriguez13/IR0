/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: irq_dispatch.c
 * Description: Portable IRQ handler table. Architecture backends enable lines.
 */

#include <config.h>
#include <ir0/errno.h>
#include <ir0/irq.h>
#include <ir0/percpu.h>
#include <ir0/cpu.h>
#include <ir0/random.h>
#include <string.h>

static ir0_irq_fn g_fn[IR0_NR_IRQS];
static void *g_data[IR0_NR_IRQS];
static const char *g_name[IR0_NR_IRQS];
/* Linux kstat_irqs: how often each line fired on each CPU. */
static unsigned int g_count[NR_CPUS][IR0_NR_IRQS];

int irq_request(uint32_t irq, ir0_irq_fn fn, void *data, const char *name)
{
	int rc;

	if (!fn || irq >= IR0_NR_IRQS)
		return -EINVAL;
	if (g_fn[irq])
		return -EBUSY;
	rc = irq_hw_enable(irq);
	if (rc < 0)
		return rc;
	g_data[irq] = data;
	g_name[irq] = name ? name : "?";
	g_fn[irq] = fn;
	return 0;
}

void irq_free(uint32_t irq)
{
	if (irq >= IR0_NR_IRQS)
		return;
	g_fn[irq] = NULL;
	g_data[irq] = NULL;
	g_name[irq] = NULL;
}

int irq_dispatch(uint32_t irq)
{
	if (irq >= IR0_NR_IRQS || !g_fn[irq])
		return -ENOENT;
	g_count[cpu_id()][irq]++;
	g_fn[irq](irq, g_data[irq]);
	add_interrupt_randomness(irq);
	return 0;
}

const char *irq_name(uint32_t irq)
{
	return irq < IR0_NR_IRQS ? g_name[irq] : NULL;
}

unsigned int irq_count_cpu(uint32_t irq, unsigned int cpu)
{
	if (irq >= IR0_NR_IRQS || cpu >= NR_CPUS)
		return 0;
	return g_count[cpu][irq];
}

int irq_show_cpu_row(char *buf, size_t count, const char *label,
		     size_t offset, const char *desc)
{
	size_t off;
	unsigned int cpu;
	int n;

	n = snprintf(buf, count, "%s:", label);
	if (n < 0 || (size_t)n >= count)
		return 0;
	off = (size_t)n;
	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		const char *area = (const char *)cpu_local_by_id(cpu);

		if (!cpu_is_online(cpu))
			continue;
		n = snprintf(buf + off, count - off, " %10llu",
			     *(const unsigned long long *)(const void *)(area + offset));
		if (n < 0 || (size_t)n >= count - off)
			return 0;
		off += (size_t)n;
	}
	n = snprintf(buf + off, count - off, "  %s\n", desc);
	if (n < 0 || (size_t)n >= count - off)
		return 0;
	return (int)(off + (size_t)n);
}

/* Install the ISA vector table, then bring up the interrupt controller. */
void irq_init(void)
{
	irq_tables_init();
	irq_controller_init();
}

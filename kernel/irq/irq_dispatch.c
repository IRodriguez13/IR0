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

/* Handlers after the first of their line, on all lines together. */
#define IRQ_NR_SHARED 32

/*
 * A handler of a line (Linux struct irqaction). fn NULL: free. A line grows
 * by linking a slot of g_shared, which stays with it from then on, so
 * irq_dispatch() walks it without a lock.
 */
struct irq_action
{
	ir0_irq_fn fn;
	void *data;
	const char *name;
	struct irq_action *next;
};

static struct irq_action g_action[IR0_NR_IRQS];
static struct irq_action g_shared[IRQ_NR_SHARED];
static unsigned int g_nr_shared;
/* Linux kstat_irqs: how often each line fired on each CPU. */
static unsigned int g_count[NR_CPUS][IR0_NR_IRQS];

int irq_request(uint32_t irq, ir0_irq_fn fn, void *data, const char *name)
{
	struct irq_action *slot = NULL;
	struct irq_action *last = NULL;
	struct irq_action *a;
	int rc;

	if (!fn || irq >= IR0_NR_IRQS)
		return -EINVAL;
	for (a = &g_action[irq]; a; a = a->next)
	{
		last = a;
		if (!a->fn)
		{
			if (!slot)
				slot = a;
		}
		else if (!data || !a->data || a->data == data)
			return -EBUSY;
	}
	if (!slot && g_nr_shared == IRQ_NR_SHARED)
		return -EBUSY;
	rc = irq_hw_enable(irq);
	if (rc < 0)
		return rc;
	if (!slot)
	{
		slot = &g_shared[g_nr_shared++];
		last->next = slot;
	}
	slot->data = data;
	slot->name = name ? name : "?";
	/* A shared line may fire on another CPU now: fn publishes the rest. */
	smp_wmb();
	slot->fn = fn;
	return 0;
}

void irq_free(uint32_t irq, void *data)
{
	struct irq_action *a;

	if (irq >= IR0_NR_IRQS)
		return;
	for (a = &g_action[irq]; a; a = a->next)
	{
		if (a->fn && a->data == data)
		{
			/* The rest stays: another CPU may be in the handler. */
			a->fn = NULL;
			return;
		}
	}
}

int irq_dispatch(uint32_t irq)
{
	const struct irq_action *a;
	unsigned int handled = 0;

	if (irq >= IR0_NR_IRQS)
		return -ENOENT;
	/* The line does not say which device raised it: ask each. */
	for (a = &g_action[irq]; a; a = a->next)
	{
		ir0_irq_fn fn = a->fn;

		if (!fn)
			continue;
		smp_rmb();
		if (!handled++)
			g_count[cpu_id()][irq]++;
		fn(irq, a->data);
	}
	if (!handled)
		return -ENOENT;
	add_interrupt_randomness(irq);
	return 0;
}

const char *irq_name(uint32_t irq, unsigned int n)
{
	const struct irq_action *a;

	if (irq >= IR0_NR_IRQS)
		return NULL;
	for (a = &g_action[irq]; a; a = a->next)
	{
		if (a->fn && n-- == 0)
			return a->name;
	}
	return NULL;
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

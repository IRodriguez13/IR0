/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: irq.c
 * Description: x86-64 irq_* facade → IDT / PIC.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <config.h>
#include <ir0/irq.h>
#include <interrupt/idt.h>
#include <drivers/irq/i8259.h>
#include <ir0/errno.h>
#include <ir0/cpu.h>
#include <ir0/percpu.h>
#include <string.h>
#include <stdint.h>

/*
 * Lines irq_request() enabled. Drivers request them before the PIC is
 * remapped, and the remap masks every line, so it unmasks these again.
 */
static uint16_t irq_enabled_lines;

void irq_tables_init(void)
{
	idt_init64();
	idt_load64();
}

void irq_controller_init(void)
{
	unsigned irq;

	pic_remap64();
	for (irq = 0; irq < 16; irq++)
	{
		if (irq_enabled_lines & (1U << irq))
			pic_unmask_irq((uint8_t)irq);
	}
}

const char *irq_chip_name(void)
{
	return "XT-PIC";
}

/* Linux x86 irq_show_cpu_rows(): the local APIC timer row (LOC). */
int irq_show_cpu_rows(char *buf, size_t count)
{
	uint64_t online = cpu_online_mask();
	size_t off;
	unsigned int cpu;
	int n;

	n = snprintf(buf, count, "LOC:");
	if (n < 0 || (size_t)n >= count)
		return 0;
	off = (size_t)n;
	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		if (!(online & ((uint64_t)1 << cpu)))
			continue;
		n = snprintf(buf + off, count - off, " %10llu",
			     (unsigned long long)cpu_local_by_id(cpu)->local_timer_ticks);
		if (n < 0 || (size_t)n >= count - off)
			return 0;
		off += (size_t)n;
	}
	n = snprintf(buf + off, count - off, "  Local timer interrupts\n");
	if (n < 0 || (size_t)n >= count - off)
		return 0;
	return (int)(off + (size_t)n);
}

/* irq_request() backend: the handler is installed, open its PIC line. */
int irq_hw_enable(uint32_t irq)
{
	if (irq >= 16)
		return -EINVAL;
	irq_enabled_lines |= (uint16_t)(1U << irq);
	pic_unmask_irq((uint8_t)irq);
	return 0;
}

void irq_unmask_line(unsigned irq)
{
	if (irq < 16)
		pic_unmask_irq((uint8_t)irq);
}

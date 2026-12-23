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
#include <stddef.h>
#include <stdint.h>
#include "msi.h"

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

/* Linux x86 arch_show_interrupts(): LOC and, with SMP, the IPIs. */
int irq_show_cpu_rows(char *buf, size_t count)
{
	size_t off;

	off = (size_t)irq_show_cpu_row(buf, count, "LOC",
				       offsetof(struct ir0_cpu_local, local_timer_ticks),
				       "Local timer interrupts");
	if (!CONFIG_SMP)
		return (int)off;
	off += (size_t)irq_show_cpu_row(buf + off, count - off, "RES",
					offsetof(struct ir0_cpu_local, resched_ipis),
					"Rescheduling interrupts");
	off += (size_t)irq_show_cpu_row(buf + off, count - off, "CAL",
					offsetof(struct ir0_cpu_local, call_function_ipis),
					"Function call interrupts");
	return (int)off;
}

/* irq_request() backend: the handler is installed, open its PIC line. */
int irq_hw_enable(uint32_t irq)
{
	/* An MSI IRQ has no line: the device unmasks it in its own table. */
	if (x86_msi_irq_owned(irq))
		return 0;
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

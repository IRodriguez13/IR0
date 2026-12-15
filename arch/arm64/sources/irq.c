/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: irq.c
 * Description: ARM64 irq_* facade → VBAR + GICv2 (no x86 interrupt backend).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <config.h>
#include <ir0/irq.h>
#include <ir0/percpu.h>
#include <stddef.h>
#include <stdint.h>

#include "exc_early.h"
#include "irq_backend.h"

void irq_tables_init(void)
{
	(void)arm64_vbar_early_install();
}

void irq_controller_init(void)
{
	(void)arm64_irq_backend_init();
}

void irq_unmask_line(unsigned irq)
{
	(void)arm64_irq_backend_enable((uint32_t)irq);
}

const char *irq_chip_name(void)
{
	return "GICv2";
}

/* The arch timer is a line of the table (its PPI): only the IPIs here. */
int irq_show_cpu_rows(char *buf, size_t count)
{
	size_t off;

	if (!CONFIG_SMP)
		return 0;
	off = (size_t)irq_show_cpu_row(buf, count, "IPI0",
				       offsetof(struct ir0_cpu_local, resched_ipis),
				       "Rescheduling interrupts");
	off += (size_t)irq_show_cpu_row(buf + off, count - off, "IPI1",
					offsetof(struct ir0_cpu_local, call_function_ipis),
					"Function call interrupts");
	return (int)off;
}

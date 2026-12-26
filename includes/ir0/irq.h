/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: irq.h
 * Description: Portable device IRQ request/dispatch facade.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

typedef void (*ir0_irq_fn)(uint32_t irq, void *data);

void irq_tables_init(void);
void irq_controller_init(void);
void irq_unmask_line(unsigned irq);
void irq_init(void);
int irq_hw_enable(uint32_t irq);
/*
 * irq_request - Run @fn(@irq, @data) whenever the line fires (Linux
 * request_irq()). As with Linux's dev_id, a non-NULL @data names the device:
 * handlers with different ones share the line, and each asks its device
 * whether it raised it. A NULL @data keeps the line for itself. Returns
 * -EBUSY when the line cannot be shared.
 */
int irq_request(uint32_t irq, ir0_irq_fn fn, void *data, const char *name);
int irq_dispatch(uint32_t irq);
/*
 * irq_free - Drop the handler requested with @data (Linux free_irq()).
 * The caller has stopped the source first (masked the line or the device's
 * vector), so no new interrupt reaches the handler.
 */
void irq_free(uint32_t irq, void *data);

/* Lines the portable table holds (Linux NR_IRQS). */
#define IR0_NR_IRQS 256U

/* The name of the line's @n-th handler, from 0, or NULL after the last. */
const char *irq_name(uint32_t irq, unsigned int n);

/* How often @irq fired on @cpu (Linux kstat_irqs_cpu()). */
unsigned int irq_count_cpu(uint32_t irq, unsigned int cpu);

/* The interrupt controller's name for /proc/interrupts ("XT-PIC", "GICv2"). */
const char *irq_chip_name(void);

/*
 * Linux arch_show_interrupts(): the ISA's /proc/interrupts rows for
 * interrupts outside the line table (x86 LOC). Writes at most @count bytes
 * to @buf; returns how many.
 */
int irq_show_cpu_rows(char *buf, size_t count);

/*
 * One such row: @label, the counter at @offset in each online CPU's
 * struct ir0_cpu_local, @desc. Returns the bytes written, 0 if it does not
 * fit.
 */
int irq_show_cpu_row(char *buf, size_t count, const char *label,
		     size_t offset, const char *desc);

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: gic_v2.c
 * Description: Minimal GICv2 bring-up from firmware-provided MMIO resources.
 *
 * Reference: ARM IHI 0048 (GIC architecture); Löwenware / OSDev virt timer notes.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <config.h>
#include <ir0/cpu.h>
#include <ir0/io.h>
#include "gic_v2.h"

#include <stdint.h>

#define GICD_MIN_SIZE 0x1000UL
#define GICC_MIN_SIZE 0x1000UL

#define GICD_REG32(off) (*(volatile uint32_t *)(uintptr_t)(g_gicd_base + (off)))
#define GICC_REG32(off) (*(volatile uint32_t *)(uintptr_t)(g_gicc_base + (off)))
#define GICD_REG8_PTR(off) ((volatile uint8_t *)(uintptr_t)(g_gicd_base + (off)))
#define GICD_REG32_PTR(off) ((volatile uint32_t *)(uintptr_t)(g_gicd_base + (off)))

#define GICD_CTLR_ENABLE 1U
#define GICC_CTLR_ENABLE 1U

static int g_gic_inited;
static uint64_t g_gicd_base;
static uint64_t g_gicc_base;
/* SGIs/PPIs enabled on the boot CPU; each AP enables them on its bank. */
static uint32_t g_banked_enabled;
/* GIC CPU interface of each logical CPU, one bit (Linux gic_cpu_map). */
static uint8_t g_cpu_map[NR_CPUS];

/*
 * Linux gic_get_cpumask(): the banked target registers of the private
 * interrupts read back the interface of the CPU that reads them.
 */
static void gic_map_this_cpu(void)
{
	unsigned int i;
	uint8_t mask = 0;

	for (i = 0; i < 32U && mask == 0; i++)
		mask = GICD_REG8_PTR(0x800UL)[i];
	g_cpu_map[cpu_id()] = mask ? mask : 1U;
}

void arm64_gic_v2_send_sgi(uint64_t cpus, uint32_t sgi)
{
	uint32_t targets = 0;
	unsigned int cpu;

	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		if (cpus & ((uint64_t)1 << cpu))
			targets |= g_cpu_map[cpu];
	}
	/* What the SGI announces is visible before it is raised. */
	mb();
	GICD_REG32(0xF00UL) = (targets << 16) | (sgi & 0xfU);
}

int arm64_gic_v2_configure(uint64_t distributor_base, uint64_t distributor_size,
			   uint64_t cpu_base, uint64_t cpu_size)
{
	uint64_t gicd;
	uint64_t gicc;

	if (distributor_base == 0U || cpu_base == 0U ||
	    distributor_size < GICD_MIN_SIZE || cpu_size < GICC_MIN_SIZE ||
	    distributor_base + distributor_size < distributor_base ||
	    cpu_base + cpu_size < cpu_base)
		return -1;
	/* ioremap() gives one address per physical range, so repeats match. */
	gicd = (uint64_t)(uintptr_t)ioremap(distributor_base, distributor_size);
	gicc = (uint64_t)(uintptr_t)ioremap(cpu_base, cpu_size);
	if (gicd == 0U || gicc == 0U)
		return -1;
	if (g_gic_inited && (g_gicd_base != gicd || g_gicc_base != gicc))
		return -1;
	g_gicd_base = gicd;
	g_gicc_base = gicc;
	return 0;
}

int arm64_gic_v2_init(void)
{
	if (g_gic_inited)
		return 0;
	if (g_gicd_base == 0U || g_gicc_base == 0U)
		return -1;

	GICD_REG32(0x000UL) = 0;
	GICC_REG32(0x000UL) = 0;
	GICC_REG32(0x004UL) = 0xffU;
	GICC_REG32(0x000UL) = GICC_CTLR_ENABLE;
	GICD_REG32(0x000UL) = GICD_CTLR_ENABLE;

	gic_map_this_cpu();
	mb();
	cpu_sync();
	g_gic_inited = 1;
	return 0;
}

int arm64_gic_v2_enable(uint32_t irq)
{
	uint32_t bit;
	uint32_t reg;
	uint32_t shift;
	uint32_t cfg;

	if (irq >= 1020U)
		return -1;
	if (arm64_gic_v2_init() != 0)
		return -1;

	GICD_REG8_PTR(0x400UL)[irq] = 0xa0;
	GICD_REG8_PTR(0x800UL)[irq] = 0x01;

	reg = irq / 16U;
	shift = (irq % 16U) * 2U;
	/*
	 * Level-sensitive, as the device tree declares the timer PPIs and
	 * virtio SPIs (Linux takes the type from the DT). The arch timer holds
	 * its output high until the compare value moves; as an edge PPI one
	 * lost rising edge left the line high with nothing pending and the
	 * tick stopped for good.
	 */
	cfg = 0U;
	GICD_REG32_PTR(0xC00UL)[reg] =
		(GICD_REG32_PTR(0xC00UL)[reg] & ~(3U << shift)) | (cfg << shift);

	bit = 1U << (irq % 32U);
	GICD_REG32_PTR(0x280UL)[irq / 32U] = bit;
	GICD_REG32_PTR(0x100UL)[irq / 32U] = bit;
	if (irq < 32U)
		g_banked_enabled |= bit;

	mb();
	cpu_sync();
	return 0;
}

uint32_t arm64_gic_v2_ack(void)
{
	return GICC_REG32(0x00CUL);
}

void arm64_gic_v2_eoi(uint32_t irq)
{
	GICC_REG32(0x010UL) = irq;
	mb();
}

/*
 * Linux gic_cpu_init(): the CPU interface and the banked SGI/PPI enables
 * are per CPU. An AP opens its interface and the PPIs the boot CPU
 * enabled (its timer), with their priority.
 */
int arm64_gic_v2_cpu_init(void)
{
	uint32_t irq;

	if (!g_gic_inited)
		return -1;
	GICC_REG32(0x004UL) = 0xffU;
	GICC_REG32(0x000UL) = GICC_CTLR_ENABLE;
	gic_map_this_cpu();
	for (irq = 0; irq < 32U; irq++)
	{
		if (!(g_banked_enabled & (1U << irq)))
			continue;
		GICD_REG8_PTR(0x400UL)[irq] = 0xa0;
		GICD_REG32_PTR(0x100UL)[0] = 1U << irq;
	}
	mb();
	cpu_sync();
	return 0;
}


/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: gic_v2.h
 * Description: QEMU virt GICv2 Dist/CPU iface (freestanding + irq facade).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

/** EL1 physical timer PPI (ARM Generic Timer). */
#define ARM64_GIC_PPI_PHYS_TIMER 30U

/** Configure validated distributor and CPU-interface MMIO resources. */
int arm64_gic_v2_configure(uint64_t distributor_base, uint64_t distributor_size,
			   uint64_t cpu_base, uint64_t cpu_size);

/**
 * Enable Dist+CPU and PMR once. Safe to call repeatedly (idempotent).
 * Returns 0 on success.
 */
int arm64_gic_v2_init(void);

/**
 * Enable IRQ line @irq (SGI/PPI/SPI, irq < 1020). Calls init if needed.
 * Returns 0 on success, -1 if out of range.
 */
int arm64_gic_v2_enable(uint32_t irq);

/** Raise software interrupt @sgi (0-15) on the logical CPUs of @cpus. */
void arm64_gic_v2_send_sgi(uint64_t cpus, uint32_t sgi);

/** Write GICC_EOIR after handling @irq. */
void arm64_gic_v2_eoi(uint32_t irq);

/** Read GICC_IAR (acknowledge). */
uint32_t arm64_gic_v2_ack(void);

/* This CPU (an AP): CPU interface on, the boot CPU's PPIs enabled. */
int arm64_gic_v2_cpu_init(void);

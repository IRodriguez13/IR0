/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: gdt.h
 * Description: The kernel GDT: flat segments, a TSS and an LDT.
 */

#pragma once

#include <asm/segment.h>
#include <config.h>
#include <stdint.h>

/*
 * One table per CPU, as in Linux: the TSS and the LDT descriptors are what
 * this CPU runs on. The kernel is in every address space, so the table and
 * what its descriptors point at are always mapped.
 */
void gdt_set_tss(unsigned int cpu, uint64_t tss_addr);
/* Boot CPU: build its table, load it and CPU 0's TSS. */
void gdt_install(void);
/* AP: load its table, reload the segments and @cpu's TSS. */
void gdt_load_secondary(unsigned int cpu);

/* The running CPU's LDT: @limit + 1 bytes at @entries, NULL for none. */
void gdt_load_ldt(const void *entries, uint32_t limit);
int gdt_ldt_loaded(void);
/* Descriptor @sel selects in the running CPU's GDT, 0 past its end. */
uint64_t gdt_descriptor(uint16_t sel);
/* The running thread's descriptors, into the running CPU's GDT. IRQs off. */
void gdt_load_tls(const uint64_t tls[GDT_ENTRY_TLS_ENTRIES]);

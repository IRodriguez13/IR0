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
 * Description: The kernel GDT: flat segments plus one TSS per CPU.
 */

#pragma once

#include <config.h>
#include <stdint.h>

// GDT entry (8 bytes)
struct gdt_entry
{
    uint16_t limit;
    uint16_t base_low;
    uint8_t base_mid;
    uint8_t access;
    uint8_t gran;
    uint8_t base_high;
} __attribute__((packed));

// TSS descriptor (16 bytes in long mode)
struct gdt_tss_entry
{
    uint16_t limit;
    uint16_t base_low;
    uint8_t base_mid;
    uint8_t access;
    uint8_t gran;
    uint8_t base_high;
    uint32_t base_long;
    uint32_t reserved;
} __attribute__((packed));

// GDTR structure
struct gdtr
{
    uint16_t size;
    uint64_t offset;
} __attribute__((packed));

/*
 * One table for every CPU (the flat segments are shared); each CPU loads
 * its own TSS descriptor into TR, since ltr marks the descriptor busy.
 */
struct gdt_table_struct
{
    struct gdt_entry entries[5];
    struct gdt_tss_entry tss_entry[NR_CPUS];
} __attribute__((packed));

/* TR selector of @cpu's TSS: descriptors start at index 5, two slots each. */
#define GDT_TSS_SELECTOR(cpu) ((uint16_t)(0x28U + 16U * (unsigned)(cpu)))

extern struct gdt_table_struct gdt_table;
extern struct gdtr gdt_descriptor;

void gdt_set_tss(unsigned int cpu, uint64_t tss_addr);
/* Boot CPU: build the table, load it and CPU 0's TSS. */
void gdt_install(void);
/* AP: load the shared table, reload the segments and @cpu's TSS. */
void gdt_load_secondary(unsigned int cpu);

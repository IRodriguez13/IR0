/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: gdt.c
 * Description: The kernel GDT: flat segments plus one TSS per CPU.
 */

#include <stdint.h>
#include <string.h>
#include "tss.h"
#include "gdt.h"

struct gdt_table_struct gdt_table;
struct gdtr gdt_descriptor;

static void gdt_flush(struct gdtr *gdtr, uint16_t tss_selector)
{
    asm volatile(
        "lgdt (%0)\n"
        "ltr %w1\n"
        :
        : "r"(gdtr), "r"(tss_selector)
        : "memory");
}

static void gdt_set_entry(int index, uint32_t base, uint32_t limit, uint8_t access, uint8_t gran)
{
    struct gdt_entry *e = &gdt_table.entries[index];

    e->limit = limit & 0xFFFF;
    e->base_low = base & 0xFFFF;
    e->base_mid = (base >> 16) & 0xFF;
    e->access = access;
    e->gran = ((limit >> 16) & 0x0F) | (gran & 0xF0);
    e->base_high = (base >> 24) & 0xFF;
}

void gdt_set_tss(unsigned int cpu, uint64_t base)
{
    struct gdt_tss_entry *e;

    if (cpu >= NR_CPUS)
        return;
    e = &gdt_table.tss_entry[cpu];
    e->limit = sizeof(tss_t) - 1;
    e->base_low = base & 0xFFFF;
    e->base_mid = (base >> 16) & 0xFF;
    e->access = 0x89; // Present, Available TSS
    e->gran = 0x00;
    e->base_high = (base >> 24) & 0xFF;
    e->base_long = (base >> 32) & 0xFFFFFFFF;
    e->reserved = 0;
}

void gdt_install(void)
{
    gdt_set_entry(0, 0, 0, 0x00, 0x00); // Null
    gdt_set_entry(1, 0, 0, 0x9A, 0x20); // Kernel code
    gdt_set_entry(2, 0, 0, 0x92, 0x00); // Kernel data
    gdt_set_entry(3, 0, 0, 0xFA, 0x20); // User code
    gdt_set_entry(4, 0, 0, 0xF2, 0x00); // User data
    gdt_set_tss(0, (uint64_t)(uintptr_t)tss_of_cpu(0));

    gdt_descriptor.size = sizeof(gdt_table) - 1;
    gdt_descriptor.offset = (uint64_t)&gdt_table;
    gdt_flush(&gdt_descriptor, GDT_TSS_SELECTOR(0));
}

/*
 * The AP arrives on the trampoline's GDT: load the kernel one, reload CS
 * with a far return and the data segments, then its own TSS. FS and GS
 * get the null selector; the per-CPU GS base is written after this.
 */
void gdt_load_secondary(unsigned int cpu)
{
    asm volatile(
        "lgdt (%0)\n"
        "pushq $0x08\n"
        "leaq 1f(%%rip), %%rax\n"
        "pushq %%rax\n"
        "lretq\n"
        "1:\n"
        "movw $0x10, %%ax\n"
        "movw %%ax, %%ds\n"
        "movw %%ax, %%es\n"
        "movw %%ax, %%ss\n"
        "xorl %%eax, %%eax\n"
        "movw %%ax, %%fs\n"
        "movw %%ax, %%gs\n"
        "ltr %w1\n"
        :
        : "r"(&gdt_descriptor), "r"(GDT_TSS_SELECTOR(cpu))
        : "rax", "memory");
}

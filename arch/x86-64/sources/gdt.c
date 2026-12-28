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
 * Description: The kernel GDT: flat segments, a TSS and an LDT.
 */

#include <ir0/cpu.h>
#include <asm/segment.h>
#include <config.h>
#include <stdint.h>
#include "tss.h"
#include "gdt.h"

/*
 * Flat descriptors, with the accessed bit set: the CPU has nothing to write
 * back. L is long mode code, D 32-bit code or stack, G a limit in pages.
 * Ring 0 ignores the limit and D of its data segment, but AMD's SYSRET leaves
 * them in the program's SS, where 32-bit code uses them.
 */
#define GDT_KERNEL_CS	0x00209b0000000000ULL
#define GDT_KERNEL_DS	0x00cf93000000ffffULL
#define GDT_USER32_CS	0x00cffb000000ffffULL
#define GDT_USER_DS	0x00cff3000000ffffULL
#define GDT_USER_CS	0x00affb000000ffffULL

/* Types of the two-slot system descriptors: present, ring 0. */
#define GDT_TYPE_TSS	0x89ULL
#define GDT_TYPE_LDT	0x82ULL

struct gdtr
{
	uint16_t size;
	uint64_t offset;
} __attribute__((packed));

static uint64_t cpu_gdt[NR_CPUS][GDT_ENTRIES] __attribute__((aligned(64)));

static void gdt_set_system(unsigned int cpu, unsigned int index, uint64_t type,
			   uint64_t base, uint32_t limit)
{
	cpu_gdt[cpu][index] = (limit & 0xffffULL) | (base & 0xffffffULL) << 16 |
			      type << 40 | (limit >> 16 & 0xfULL) << 48 |
			      (base >> 24 & 0xffULL) << 56;
	cpu_gdt[cpu][index + 1] = base >> 32;
}

void gdt_set_tss(unsigned int cpu, uint64_t base)
{
	if (cpu >= NR_CPUS)
		return;
	gdt_set_system(cpu, GDT_ENTRY_TSS, GDT_TYPE_TSS, base,
		       sizeof(tss_t) - 1);
}

static void gdt_load(unsigned int cpu)
{
	struct gdtr gdtr = {
		.size = sizeof(cpu_gdt[cpu]) - 1,
		.offset = (uint64_t)(uintptr_t)cpu_gdt[cpu],
	};

	cpu_gdt[cpu][GDT_ENTRY_KERNEL_CS] = GDT_KERNEL_CS;
	cpu_gdt[cpu][GDT_ENTRY_KERNEL_DS] = GDT_KERNEL_DS;
	cpu_gdt[cpu][GDT_ENTRY_DEFAULT_USER32_CS] = GDT_USER32_CS;
	cpu_gdt[cpu][GDT_ENTRY_DEFAULT_USER_DS] = GDT_USER_DS;
	cpu_gdt[cpu][GDT_ENTRY_DEFAULT_USER_CS] = GDT_USER_CS;
	__asm__ volatile("lgdt %0" : : "m"(gdtr) : "memory");
	__asm__ volatile("lldt %w0" : : "r"(0));
	__asm__ volatile("ltr %w0" : : "r"(GDT_ENTRY_TSS * 8) : "memory");
}

void gdt_install(void)
{
	gdt_set_tss(0, (uint64_t)(uintptr_t)tss_of_cpu(0));
	gdt_load(0);
}

/*
 * The AP arrives on the trampoline's GDT: load the kernel one, reload CS
 * with a far return and the data segments, with its own TSS. FS and GS
 * get the null selector; the per-CPU GS base is written after this.
 */
void gdt_load_secondary(unsigned int cpu)
{
	gdt_load(cpu);
	__asm__ volatile("pushq %0\n"
			 "leaq 1f(%%rip), %%rax\n"
			 "pushq %%rax\n"
			 "lretq\n"
			 "1:\n"
			 "movw %w1, %%ss\n"
			 "xorl %%eax, %%eax\n"
			 "movw %%ax, %%ds\n"
			 "movw %%ax, %%es\n"
			 "movw %%ax, %%fs\n"
			 "movw %%ax, %%gs\n"
			 :
			 : "i"(KERNEL_CODE_SEL), "r"(KERNEL_DATA_SEL)
			 : "rax", "memory");
}

void gdt_load_ldt(const void *entries, uint32_t limit)
{
	unsigned int cpu = cpu_id();

	if (!entries)
	{
		cpu_gdt[cpu][GDT_ENTRY_LDT] = 0;
		cpu_gdt[cpu][GDT_ENTRY_LDT + 1] = 0;
		__asm__ volatile("lldt %w0" : : "r"(0));
		return;
	}
	gdt_set_system(cpu, GDT_ENTRY_LDT, GDT_TYPE_LDT,
		       (uint64_t)(uintptr_t)entries, limit);
	__asm__ volatile("lldt %w0" : : "r"(GDT_ENTRY_LDT * 8) : "memory");
}

int gdt_ldt_loaded(void)
{
	return cpu_gdt[cpu_id()][GDT_ENTRY_LDT] != 0;
}

uint64_t gdt_descriptor(uint16_t sel)
{
	return (sel >> 3) < GDT_ENTRIES ? cpu_gdt[cpu_id()][sel >> 3] : 0;
}

void gdt_load_tls(const uint64_t tls[GDT_ENTRY_TLS_ENTRIES])
{
	unsigned int i;

	for (i = 0; i < GDT_ENTRY_TLS_ENTRIES; i++)
		cpu_gdt[cpu_id()][GDT_ENTRY_TLS_MIN + i] = tls[i];
}

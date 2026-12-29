/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: tss.c
 * Description: One TSS per CPU (Linux cpu_tss_rw): RSP0 and the #DF stack.
 */

#include <ir0/cpu.h>
#include <ir0/percpu.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "gdt.h"
#include "tss.h"

/* Of the stack of #DB. */
#define DB_STACK_WORDS 512

static tss_t cpu_tss[NR_CPUS] __attribute__((aligned(64)));

/* Ring 0 stack of the boot CPU until the first task switch sets RSP0. */
static uint8_t kernel_stack[32768] __attribute__((aligned(4096)));

/*
 * #DF runs on IST1 (idt.c) so a fault on a broken RSP0 still has a stack;
 * one per CPU, as two CPUs can fault at once.
 */
static uint8_t df_ist_stack[NR_CPUS][8192] __attribute__((aligned(16)));

/*
 * #DB runs on IST2 (isr_stubs_64.asm). Above its frame, that ends at a
 * multiple of 16, the GS base the kernel has on this CPU.
 */
static uint64_t db_ist_stack[NR_CPUS][DB_STACK_WORDS] __attribute__((aligned(16)));

tss_t *tss_of_cpu(unsigned int cpu)
{
    return &cpu_tss[cpu < NR_CPUS ? cpu : 0];
}

void tss_init_cpu(unsigned int cpu, uint64_t rsp0)
{
    tss_t *tss;

    if (cpu >= NR_CPUS)
        return;
    tss = &cpu_tss[cpu];
    memset(tss, 0, sizeof(*tss));
    tss->rsp0 = rsp0;
    tss->ist1 = (uint64_t)(uintptr_t)(df_ist_stack[cpu] + sizeof(df_ist_stack[cpu]) - 16);
    db_ist_stack[cpu][DB_STACK_WORDS - 2] =
        (uint64_t)(uintptr_t)cpu_local_by_id(cpu);
    tss->ist2 = (uint64_t)(uintptr_t)&db_ist_stack[cpu][DB_STACK_WORDS - 2];
    /* No I/O permission bitmap: the offset points past the TSS. */
    tss->iopb_offset = sizeof(tss_t);
    gdt_set_tss(cpu, (uint64_t)(uintptr_t)tss);
}

void setup_tss(void)
{
    tss_init_cpu(0, (uint64_t)(uintptr_t)(kernel_stack + sizeof(kernel_stack) - 16));
}

/* The switch sets the stack the next ring 3 -> ring 0 entry uses on this CPU. */
void tss_set_rsp0(uint64_t rsp0)
{
    tss_of_cpu(cpu_id())->rsp0 = rsp0;
}

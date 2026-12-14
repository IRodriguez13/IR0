/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: tss.h
 * Description: IR0 kernel source/header file
 */

#pragma once
#include <stdint.h>

// TSS structure for x86-64
typedef struct
{
    uint32_t reserved0;
    uint64_t rsp0; // Kernel stack pointer for Ring 0
    uint64_t rsp1; // Kernel stack pointer for Ring 1
    uint64_t rsp2; // Kernel stack pointer for Ring 2
    uint64_t reserved1;
    uint64_t ist1; // Interrupt stack table 1
    uint64_t ist2; // Interrupt stack table 2
    uint64_t ist3; // Interrupt stack table 3
    uint64_t ist4; // Interrupt stack table 4
    uint64_t ist5; // Interrupt stack table 5
    uint64_t ist6; // Interrupt stack table 6
    uint64_t ist7; // Interrupt stack table 7
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iopb_offset; // I/O permission bitmap offset
} __attribute__((packed)) tss_t;

/* Boot CPU: its TSS on the static boot stack. */
void setup_tss(void);
/* @cpu's TSS: RSP0, its own #DF stack, descriptor in the GDT. */
void tss_init_cpu(unsigned int cpu, uint64_t rsp0);
tss_t *tss_of_cpu(unsigned int cpu);
void tss_set_rsp0(uint64_t rsp0);

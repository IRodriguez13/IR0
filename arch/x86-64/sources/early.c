/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: early.c
 * Description: IR0 kernel source/header file
 */

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - x86-64 Early Architecture Initialization
 * Copyright (C) 2025 Iván Rodriguez
 *
 * This file implements the x86-64 specific early initialization
 * that is called through the portable architecture interface.
 */

#include <asm/setup.h>
#include <ir0/context.h>
#include <arch/x86-64/sources/gdt.h>
#include <arch/x86-64/sources/tss.h>
#include <ir0/irq.h>
#include <ir0/ktm/klog.h>
#include <ir0/fpu_backend.h>
#include <interrupt/idt.h> /* idt_early_install64 only */
#include <asm/msr.h>

#define MSR_IA32_CR_PAT 0x277U
/*
 * Linux pat_bp_init(): WB, WC, UC-, UC, WB, WP, UC-, WT. Slots 0, 2 and 3
 * keep their reset types (WB, UC-, UC), so PCD mappings mean what they did;
 * slot 1 (PWT alone) becomes write-combining.
 */
#define X86_PAT_LINUX 0x0407050600070106ULL

/*
 * x86_cpu_enable_sse - Allow SSE/x87 in ring 0/3 (user code may use XMM).
 * Clears CR0.EM, sets CR0.MP, CR0.NE, CR4.OSFXSR and CR4.OSXMMEXCPT.
 * CR0.NE reports x87 errors as #MF (Linux sets it in cpu_init()); without
 * it they went to the legacy FERR# line and no SIGFPE was ever sent.
 */
void x86_cpu_enable_sse(void)
{
	uint64_t cr0;
	uint64_t cr4;

	__asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
	cr0 &= ~(1ULL << 2);
	cr0 |= (1ULL << 1) | (1ULL << 5);
	__asm__ volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");

	__asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
	cr4 |= (1ULL << 9) | (1ULL << 10);
	__asm__ volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
}

/*
 * x86_cpu_init_pat - Program this CPU's PAT with the Linux layout. Every CPU
 * runs it before it touches a write-combining mapping: until then nothing
 * maps through slot 1, so no cached line or TLB entry has the old type.
 */
void x86_cpu_init_pat(void)
{
	wrmsr(MSR_IA32_CR_PAT, X86_PAT_LINUX);
}

/**
 * early_init_x86_64 - x86-64 early architecture initialization
 *
 * Sets up GDT (Global Descriptor Table) and TSS (Task State Segment)
 * required for x86-64 operation. Called before any other subsystems.
 * This function is called via early_init() wrapper.
 */
void early_init_x86_64(void)
{
    /* Power ops before anything can request reboot or power-off. */
    x86_platform_register();

    /* Initialize GDT (Global Descriptor Table) */
    gdt_install();
    
    /* Initialize TSS (Task State Segment) for user mode support */
    setup_tss();

    /* The boot GDT and the firmware tables were the last low addresses used. */
    x86_boot_identity_drop();

    /* Early exception table — diagnose PF/GPF before late irq_init(). */
    idt_early_install64();

    x86_cpu_enable_sse();
    x86_cpu_init_pat();
    fpu_init();
    
    klog_info("ARCH", "x86-64 early init: GDT, TSS, and early IDT");
}

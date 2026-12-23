/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
/*
 * User address-space layout of this ISA. Macros only: config.h, which
 * every C and assembly file includes, reads it.
 */

/*
 * Top of the user stack. Linux x86_64 puts it at TASK_SIZE (47-bit VAs,
 * 0x7ffffffff000 with the guard page); IR0 does the same. Only the first
 * user page (mm_user_va_start()) and below hold the kernel image.
 */
#define IR0_ARCH_USER_STACK_TOP 0x00007FFFFFFFF000UL

/* A kernel-half address never mapped (test faults): below the direct map. */
#define IR0_ARCH_UNMAPPED_KERNEL_VA 0xFFFF800000000000ULL

/* Where the slots of the kernel stacks start (config.h). */
#define IR0_KSTACK_VA_BASE 0xFFFFFE8000000000ULL

/*
 * vmap/vmalloc window (mm/vmalloc.c): one root slot, 512 GiB, its table
 * made at boot so every root copies it. Zero size: no window.
 */
#define IR0_VMALLOC_START 0xFFFFEC0000000000ULL
#define IR0_VMALLOC_SIZE  0x0000008000000000ULL

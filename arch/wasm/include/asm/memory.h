/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

/* The emulator walks four levels of 512 entries and takes 48-bit addresses. */
#define IR0_ARCH_USER_STACK_TOP 0x0000FFFFFFFFF000UL

/* Beyond any linear memory an engine gives: an access there traps. */
#define IR0_ARCH_UNMAPPED_KERNEL_VA 0x660000000000ULL
#define IR0_KSTACK_VA_BASE 0x670000000000ULL

/* No vmap window: the kernel's own accesses do not go through page tables. */
#define IR0_VMALLOC_START 0x0ULL
#define IR0_VMALLOC_SIZE  0x0ULL

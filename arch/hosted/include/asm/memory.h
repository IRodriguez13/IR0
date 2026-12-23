/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

/* Guests are processes of the host, with the address space it gives them. */
#define IR0_ARCH_USER_STACK_TOP 0x00004FFFFFFFF000UL

/* An address nothing maps, that the panic self-test writes to. */
#define IR0_ARCH_UNMAPPED_KERNEL_VA 0x660000000000ULL
/* Kernel stacks: slots with a guard, as on the ISAs. */
#define IR0_KSTACK_VA_BASE 0x670000000000ULL

/*
 * No vmap window: hosted kernel memory is the host process's, which
 * IR0's page tables do not map.
 */
#define IR0_VMALLOC_START 0x0ULL
#define IR0_VMALLOC_SIZE  0x0ULL

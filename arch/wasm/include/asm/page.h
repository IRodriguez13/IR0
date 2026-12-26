/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

/*
 * RAM is the module's linear memory, which starts at address 0: a physical
 * address and the kernel's pointer to it are the same number, for the image
 * too. Programs live in address spaces that only the emulator reads.
 */
#define IR0_ARCH_PAGE_OFFSET 0x0UL

static inline uintptr_t __virt_to_phys(uintptr_t va)
{
	return va;
}

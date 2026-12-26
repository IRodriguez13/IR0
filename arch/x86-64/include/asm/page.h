/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <stdint.h>

/*
 * Base of the x86-64 direct map, as in Linux with 4-level paging: PML4 slot
 * 273 of the kernel half, shared by every process root.
 */
#define IR0_ARCH_PAGE_OFFSET 0xffff888000000000UL

/*
 * Where the image runs: at this address plus the physical one (linker.ld,
 * KERNEL_MAP). Only the image is mapped there, and the first 2 MiB below it.
 */
#define __START_KERNEL_map 0xffffffff80000000UL

/* Linux __phys_addr(): an address of the image, else one of the direct map. */
static inline uintptr_t __virt_to_phys(uintptr_t va)
{
	if (va >= __START_KERNEL_map)
		return va - __START_KERNEL_map;
	return va - IR0_ARCH_PAGE_OFFSET;
}

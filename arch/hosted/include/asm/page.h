/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

/*
 * The direct map of hosted: the file that is RAM, mapped where a program can
 * have it. The kernel half of the address space belongs to the host. The
 * address sanitizer has its heap from 0x500000000000 or 0x600000000000 on,
 * by version, and the host maps libraries from the top down.
 */
#define IR0_ARCH_PAGE_OFFSET 0x680000000000UL

/* The image of the kernel is the program's, not RAM: it has no such address. */
static inline uintptr_t __virt_to_phys(uintptr_t va)
{
	return va - IR0_ARCH_PAGE_OFFSET;
}

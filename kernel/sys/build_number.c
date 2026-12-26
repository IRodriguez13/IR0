/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: build_number.c
 * Description: The number of this kernel image, that the linker of an ELF
 *              kernel gives. A platform whose linker cannot has its own.
 */

#include <ir0/utsname.h>
#include <stdint.h>

/*
 * Absolute value supplied by the linker for every concrete kernel image.
 * It is read through a data word: a PC-relative reference cannot reach a
 * small absolute value from a kernel linked in the upper half.
 */
extern char ir0_build_number[];
static char *const volatile ir0_build_number_ref = ir0_build_number;

unsigned long kernel_build_number(void)
{
	return (unsigned long)(uintptr_t)ir0_build_number_ref;
}

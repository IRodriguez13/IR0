/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: extable.h
 * Description: Instructions of the kernel that may fault, and where each goes on.
 */

#pragma once

#include <stdint.h>

/* Both are distances from the field itself (Linux struct exception_table_entry). */
struct exception_table_entry
{
	int32_t insn;
	int32_t fixup;
};

/* In the assembly of <asm/uaccess.h>: a fault at @from goes on at @to. */
#define _ASM_EXTABLE(from, to)                                                 \
	".pushsection __ex_table, \"a\"\n"                                     \
	".balign 4\n"                                                          \
	".long (" #from ") - .\n"                                              \
	".long (" #to ") - .\n"                                                \
	".popsection\n"

/* Where to go on after a fault at @ip, or 0: it was not expected. */
uintptr_t search_exception_tables(uintptr_t ip);

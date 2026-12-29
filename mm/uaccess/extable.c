/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: extable.c
 * Description: Lookup of the faults that the kernel expects.
 */

#include <ir0/extable.h>

/* The linker script keeps the section of every object together. */
extern const struct exception_table_entry __start___ex_table[];
extern const struct exception_table_entry __stop___ex_table[];

/* A dozen entries, all of copy_user.c: no order, no index. */
uintptr_t search_exception_tables(uintptr_t ip)
{
	const struct exception_table_entry *e;

	for (e = __start___ex_table; e < __stop___ex_table; e++)
	{
		if ((uintptr_t)&e->insn + (intptr_t)e->insn == ip)
			return (uintptr_t)&e->fixup + (intptr_t)e->fixup;
	}
	return 0;
}

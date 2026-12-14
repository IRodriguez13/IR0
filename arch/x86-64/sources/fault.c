/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fault.c
 * Description: x86-64 CPU exception entry; #PF decode dispatches to mm/fault/page_fault.c.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <stdint.h>
#include <ir0/oops.h>
#include <ir0/page_fault.h>
#include "fault.h"

void page_fault_handler_x64(uint64_t *stack)
{
	struct page_fault_info info;
	int ret;

	ret = page_fault_decode(&info, stack ? stack[1] : 0, stack);
	if (ret < 0)
		panic("page_fault_decode failed");

	mm_page_fault_handle(&info, stack);
}

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fault.c
 * Description: Helpers for the ISA-neutral struct ir0_fault.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/fault.h>
#include <ir0/page_fault.h>
#include <ir0/signals.h>
#include <string.h>

void ir0_fault_from_page_fault(struct ir0_fault *fault,
			       const struct page_fault_info *info)
{
	if (!fault)
		return;
	memset(fault, 0, sizeof(*fault));
	fault->kind = IR0_FAULT_PAGE;
	if (!info)
		return;
	fault->addr = info->address;
	fault->ip = info->ip;
	fault->sp = info->sp;
	fault->hw_code = info->hw_code;
	fault->syndrome = info->syndrome;
	fault->status = info->status;
	fault->code_seg = info->code_seg;
	fault->stack_seg = info->stack_seg;
	fault->present = info->present;
	fault->write = info->write;
	fault->exec = info->exec;
}

int fault_signal(const struct ir0_fault *fault)
{
	switch (fault ? fault->kind : IR0_FAULT_OTHER)
	{
	case IR0_FAULT_PAGE:
	case IR0_FAULT_PROTECTION:
		return SIGSEGV;
	case IR0_FAULT_STACK_SEGMENT:
	case IR0_FAULT_SEGMENT_NOT_PRESENT:
	case IR0_FAULT_ALIGNMENT:
		return SIGBUS;
	case IR0_FAULT_BREAKPOINT:
		return SIGTRAP;
	case IR0_FAULT_ARITHMETIC:
		return SIGFPE;
	case IR0_FAULT_MACHINE_CHECK:
	case IR0_FAULT_DOUBLE:
		return 0;
	case IR0_FAULT_ILLEGAL_INSN:
	case IR0_FAULT_OTHER:
	default:
		return SIGILL;
	}
}

const char *ir0_fault_kind_name(enum ir0_fault_kind kind)
{
	switch (kind)
	{
	case IR0_FAULT_PAGE:
		return "PAGE_FAULT";
	case IR0_FAULT_PROTECTION:
		return "GENERAL_PROTECTION";
	case IR0_FAULT_STACK_SEGMENT:
		return "STACK_SEGMENT";
	case IR0_FAULT_SEGMENT_NOT_PRESENT:
		return "SEGMENT_NOT_PRESENT";
	case IR0_FAULT_ILLEGAL_INSN:
		return "INVALID_OPCODE";
	case IR0_FAULT_ARITHMETIC:
		return "ARITHMETIC";
	case IR0_FAULT_ALIGNMENT:
		return "ALIGNMENT";
	case IR0_FAULT_BREAKPOINT:
		return "BREAKPOINT";
	case IR0_FAULT_DOUBLE:
		return "DOUBLE_FAULT";
	case IR0_FAULT_MACHINE_CHECK:
		return "MACHINE_CHECK";
	case IR0_FAULT_OTHER:
	default:
		return "CPU_EXCEPTION";
	}
}

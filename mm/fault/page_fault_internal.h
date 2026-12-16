/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: page_fault_internal.h
 * Description: Internal facade of the mm/fault/page_fault*.c units (dispatcher,
 *              user faults, COW write faults, kernel faults). Not public.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>
#include <ir0/page_fault.h>
#include <ir0/process.h>

/* handle_mm_fault(): what the access does; a read otherwise. */
#define PF_ACCESS_WRITE 0x1U
#define PF_ACCESS_EXEC	0x2U

/*
 * What became of a user fault (Linux vm_fault_t). The fault classes run under
 * mmap_lock; mm_page_fault_handle() drops it before it acts on the result,
 * since a signal may end the task and reclaim takes the lock of other mms.
 */
enum pf_result
{
	PF_DONE,	/* the access runs again */
	PF_SEGV,
	PF_SIGBUS,	/* past the end of a mapped object, or no way to read it */
	PF_OOM,
};

/*
 * Diagnostic hooks (mm/diag.c). They only report; the fault policy above
 * decides. @stack is the opaque ISA frame, decoded only by arch hooks.
 */
struct ir0_fault;
void pf_diag_fault_entry(const struct page_fault_info *info, uint64_t *stack);
void pf_diag_user_segv(process_t *p, uint64_t fault_addr,
		       const struct page_fault_info *info);
void pf_diag_kernel_uaccess(const struct ir0_fault *fault, unsigned int pid,
			    const char *comm);
void pf_diag_kernel_fault(const struct ir0_fault *fault,
			  const struct page_fault_info *info, unsigned int pid);

/*
 * Make the page of @addr in @p allow the access, as its mapping says (Linux
 * handle_mm_fault()): zeros, a page of a file or of swap, or a private copy.
 * mmap_lock held; may sleep. The copies to and from user space, the fault
 * handler and MAP_POPULATE come through here.
 */
enum pf_result handle_mm_fault(process_t *p, uintptr_t addr,
			       unsigned int access);
void pf_kernel_fault(const struct page_fault_info *info, uint64_t fault_addr);

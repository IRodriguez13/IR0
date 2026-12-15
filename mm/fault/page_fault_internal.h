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

/* The heap and the stack of @p (page_fault_user.c). */
int pf_addr_in_heap(process_t *p, uint64_t fa);
int pf_addr_in_stack(process_t *p, uint64_t fa);
/* Fault in a not-present anonymous page for a user copy (0 = mapped). */
int pf_fault_in_user(process_t *p, uintptr_t addr, int write);

/*
 * What became of a user fault (Linux vm_fault_t). The fault classes run under
 * mmap_lock; mm_page_fault_handle() drops it before it acts on the result,
 * since a signal may end the task and reclaim takes the lock of other mms.
 */
enum pf_result
{
	PF_DONE,	/* the access runs again */
	PF_SEGV,
	PF_SIGBUS,	/* past the end of a mapped file */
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

/* Fault classes of a user access by @p, called by mm_page_fault_handle(). */
enum pf_result pf_user_not_present(const struct page_fault_info *info,
				   process_t *p, uint64_t fault_addr);
enum pf_result pf_user_read_present(const struct page_fault_info *info,
				    process_t *p, uint64_t fault_addr);
enum pf_result pf_user_write_present(const struct page_fault_info *info,
				     process_t *p, uint64_t fault_addr);
void pf_kernel_fault(const struct page_fault_info *info, uint64_t fault_addr);

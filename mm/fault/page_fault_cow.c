/* SPDX-License-Identifier: GPL-3.0-only */

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: page_fault_cow.c
 * Description: User write to a present read-only page: copy-on-write break or SIGSEGV.
 */

#include <ir0/ktm/klog.h>
#include <ir0/paging.h>
#include "page_fault_internal.h"

enum pf_result pf_user_write_present(const struct page_fault_info *info,
				     process_t *p, uint64_t fault_addr)
{
	uint64_t *pte = paging_get_pte(process_pgd(p), fault_addr & ~0xFFFUL);

	/* No leaf, or a supervisor one: a hole, decided from the VMA. */
	if (!pte || !pte_user_page(*pte))
		return pf_user_not_present(info, p, fault_addr);
	if (!pte_user(*pte) || !pte_cow(*pte) || pte_write(*pte))
	{
		klog_info_fmt("PF",
			      "[PF] write-fault no-COW pid=%x addr=%llx pte=%llx\n",
			      (unsigned)((uint32_t)p->task.pid),
			      (unsigned long long)fault_addr,
			      (unsigned long long)*pte);
		return PF_SEGV;
	}
	return paging_cow_unshare(process_pgd(p), (uintptr_t)fault_addr, 1) == 0 ?
		       PF_DONE : PF_OOM;
}

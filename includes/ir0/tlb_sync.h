/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <ir0/mm.h>

/* Address-space-aware TLB coherence requested by common MM code. */
void mm_tlb_sync_page(address_space_root_t root, uintptr_t va);
/* The pages of [@start, @end), one request for all of them. */
void mm_tlb_sync_range(address_space_root_t root, uintptr_t start,
		       uintptr_t end);
void mm_tlb_sync_all(address_space_root_t root);
/*
 * Linux flush_tlb_fix_spurious_fault(): a page was mapped where none was, or
 * made more permissive, and this CPU may not see it yet. Another CPU that
 * does not takes a fault that comes back here.
 */
void mm_tlb_fix_spurious_page(uintptr_t va);
/* Linux flush_tlb_kernel_range(): kernel translations, on every CPU. */
void mm_tlb_sync_kernel(void);
/* This CPU is about to load @root; every path that loads one calls it. */
void mm_tlb_note_root(uintptr_t root);

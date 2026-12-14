/* SPDX-License-Identifier: GPL-3.0-only */
/* Common TLB-coherence policy; ISAs provide local invalidation mechanics. */

#include <ir0/page.h>
#include <ir0/tlb.h>
#include <ir0/tlb_sync.h>

/*
 * Local invalidation only. That is complete while the boot CPU is the only
 * one running user tasks; remote shootdown by IPI comes with stage S4 of
 * smp-scheduler-design.md, before user tasks run on other CPUs.
 */

static int mm_tlb_root_is_local(address_space_root_t root)
{
	return !root || virt_to_phys(root) == mm_current_root();
}

void mm_tlb_sync_page(address_space_root_t root, uintptr_t va)
{
	if (mm_tlb_root_is_local(root))
		tlb_invalidate_page(va);
}

void mm_tlb_sync_all(address_space_root_t root)
{
	if (mm_tlb_root_is_local(root))
		tlb_invalidate_all();
}

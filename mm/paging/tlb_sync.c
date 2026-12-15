/* SPDX-License-Identifier: GPL-3.0-only */
/* Common TLB-coherence policy; ISAs provide the invalidation mechanics. */

#include <ir0/cpu.h>
#include <ir0/page.h>
#include <ir0/paging.h>
#include <ir0/percpu.h>
#include <ir0/tlb.h>
#include <ir0/tlb_sync.h>
#include <config.h>

static int mm_tlb_root_is_local(address_space_root_t root)
{
	return !root || virt_to_phys(root) == mm_current_root();
}

/*
 * The other CPUs that may hold a translation of @root (Linux mm_cpumask()).
 * Loading a root drops the user translations of the one before it on both
 * ISAs (no PCID or ASID), so those are the CPUs running on @root now. One in
 * the middle of a task switch counts as well: which root it has loaded is
 * not known from here.
 *
 * The caller wrote its page table entry before this. A CPU that loads @root
 * records it first, with a barrier on both sides: either this sees the
 * record, or that CPU's first walk sees the new entry.
 */
static uint64_t mm_tlb_cpus(address_space_root_t root)
{
	uintptr_t phys = virt_to_phys(root);
	unsigned int self = cpu_id();
	uint64_t cpus = 0;
	unsigned int cpu;

	smp_mb();
	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		const struct ir0_cpu_local *area;

		if (cpu == self || !cpu_is_online(cpu))
			continue;
		area = cpu_local_by_id(cpu);
		if (atomic_read(&area->switch_pending) ||
		    (uintptr_t)atomic64_read(&area->active_root) == phys)
			cpus |= (uint64_t)1 << cpu;
	}
	return cpus;
}

/*
 * User pages only. A kernel address is in every root, and its owner calls
 * mm_tlb_sync_kernel() before it maps something else there.
 */
void mm_tlb_sync_page(address_space_root_t root, uintptr_t va)
{
	uint64_t cpus;

	if (mm_tlb_root_is_local(root))
		tlb_invalidate_page(va);
	if (!CONFIG_SMP || !root || va > mm_user_va_end())
		return;
	cpus = mm_tlb_cpus(root);
	if (cpus)
		tlb_shootdown_page(cpus, virt_to_phys(root), va);
}

void mm_tlb_sync_all(address_space_root_t root)
{
	uint64_t cpus;

	if (mm_tlb_root_is_local(root))
		tlb_invalidate_all();
	if (!CONFIG_SMP || !root)
		return;
	cpus = mm_tlb_cpus(root);
	if (cpus)
		tlb_shootdown_all(cpus);
}

void mm_tlb_fix_spurious_page(uintptr_t va)
{
	tlb_invalidate_page(va);
}

void mm_tlb_sync_kernel(void)
{
	uint64_t cpus;

	tlb_invalidate_all();
	if (!CONFIG_SMP)
		return;
	cpus = cpu_online_mask() & ~((uint64_t)1 << cpu_id());
	if (cpus)
		tlb_shootdown_all(cpus);
}

void mm_tlb_note_root(uintptr_t root)
{
	atomic64_set(&cpu_local()->active_root, (int64_t)root);
	smp_mb();
}

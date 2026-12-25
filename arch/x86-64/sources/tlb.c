/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * TLB shootdown (Linux arch/x86/mm/tlb.c flush_tlb_multi()): x86 cannot
 * invalidate another CPU's TLB, so it asks that CPU to do it.
 */

#include <ir0/paging.h>
#include <ir0/smp.h>
#include <ir0/tlb.h>

struct flush_tlb_info
{
	uintptr_t root;
	uintptr_t va;
	uintptr_t end;
};

static void flush_tlb_page_func(void *data)
{
	const struct flush_tlb_info *info = data;

	/* Loading another root has flushed the page already. */
	if (mm_current_root() == info->root)
		tlb_invalidate_page(info->va);
}

static void flush_tlb_range_func(void *data)
{
	const struct flush_tlb_info *info = data;
	uintptr_t va;

	if (mm_current_root() != info->root)
		return;
	for (va = info->va; va < info->end; va += PAGE_SIZE_4KB)
		tlb_invalidate_page(va);
}

static void flush_tlb_all_func(void *data)
{
	(void)data;
	tlb_invalidate_all();
}

void tlb_shootdown_page(uint64_t cpus, uintptr_t root, uintptr_t va)
{
	struct flush_tlb_info info = { .root = root, .va = va };

	smp_call_function_many(cpus, flush_tlb_page_func, &info, 1);
}

void tlb_shootdown_range(uint64_t cpus, uintptr_t root, uintptr_t start,
			 uintptr_t end)
{
	struct flush_tlb_info info = { .root = root, .va = start, .end = end };

	smp_call_function_many(cpus, flush_tlb_range_func, &info, 1);
}

void tlb_shootdown_all(uint64_t cpus)
{
	smp_call_function_many(cpus, flush_tlb_all_func, 0, 1);
}

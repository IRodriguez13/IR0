/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: memory
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: mm.c
 * Description: The kernel runs on the mappings of the host. The page tables are
 *              still built, in RAM, and say what the guest may be given.
 */

#include "host.h"

#include <asm/pgtable.h>
#include <ir0/cpu.h>
#include <ir0/mm_range.h>
#include <ir0/page.h>
#include <ir0/page_table_pool.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/smp.h>
#include <ir0/tlb.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* The first pages of RAM hold the root of the kernel, then the heap. */
#define HOSTED_KERNEL_ROOT_PHYS 0x00100000UL
#define HOSTED_HEAP_PHYS 0x00800000UL
#define HOSTED_HEAP_SIZE 0x01800000UL
#define HOSTED_ROOT_SLOTS 512U

/* The root each CPU has loaded: each CPU's guest is its TLB. */
static uintptr_t current_root[NR_CPUS];

static uintptr_t *this_root(void)
{
	uintptr_t *root = &current_root[host_cpu_self()];

	if (!*root)
		*root = HOSTED_KERNEL_ROOT_PHYS;
	return root;
}

/*
 * The guest keeps what it was given only while its CPU stays in one address
 * space, as a TLB with no tags: a switch, or a root made again from a frame
 * the current one had, starts it empty.
 */
/*
 * A new root at @phys: a CPU whose guest still holds pages of the root that
 * had that frame starts it empty when it loads this one (no root is 1).
 */
static void forget_root(uintptr_t phys)
{
	unsigned int cpu;

	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		if (current_root[cpu] == phys)
			current_root[cpu] = 1;
	}
}

void mm_activate(uintptr_t root)
{
	if (root != *this_root())
		host_guest_unmap_all();
	*this_root() = root;
}

uintptr_t mm_current_root(void)
{
	return *this_root();
}

void tlb_invalidate_page(uintptr_t va)
{
	if (va <= mm_user_va_end())
		host_guest_unmap(va & ~(uintptr_t)(PAGE_SIZE_4KB - 1),
				 PAGE_SIZE_4KB);
}

void tlb_invalidate_all(void)
{
	host_guest_unmap_all();
}

struct flush_tlb_info
{
	uintptr_t root;
	uintptr_t va;
	uintptr_t end;
};

static void flush_tlb_page_func(void *data)
{
	const struct flush_tlb_info *info = data;

	/* Loading another root has emptied that CPU's guest already. */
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

/* Each CPU of @cpus drops the page from its own guest, as x86 does its TLB. */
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

uintptr_t mm_kernel_heap_start(void)
{
	return (uintptr_t)phys_to_virt(HOSTED_HEAP_PHYS);
}

size_t mm_kernel_heap_size(void)
{
	return HOSTED_HEAP_SIZE;
}

uintptr_t mm_user_va_start(void)
{
	return 0x00400000UL;
}

/* Below what the kernel uses of the same address space (asm/memory.h). */
uintptr_t mm_user_va_end(void)
{
	return 0x00004FFFFFFFFFFFUL;
}

int mm_pud_leaf_supported(void)
{
	return 1;
}

uint64_t *mm_kernel_map_root(void)
{
	return phys_to_virt(HOSTED_KERNEL_ROOT_PHYS);
}

uint64_t *mm_kernel_half_root(void)
{
	return NULL;
}

uint64_t *mm_early_table(uintptr_t phys)
{
	return phys_to_virt(phys);
}

void mm_kernel_map_enable(void)
{
}

unsigned mm_user_root_slots(void)
{
	return HOSTED_ROOT_SLOTS / 2U;
}

unsigned mm_root_slots(void)
{
	return HOSTED_ROOT_SLOTS;
}

/* The kernel is not in the address space of a guest: nothing to copy. */
void mm_copy_kernel_half(uint64_t *dst_root, const uint64_t *src_root)
{
	(void)dst_root;
	(void)src_root;
}

address_space_root_t mm_create_user_root(void)
{
	address_space_root_t root;
	uintptr_t phys = page_table_frame_alloc(GFP_KERNEL);

	if (!phys)
	{
		paging_oom_note("mm_create_user_root",
				paging_oom_classify_current());
		return NULL;
	}
	forget_root(phys);
	root = phys_to_virt(phys);
	memset(root, 0, PAGE_SIZE_4KB);
	paging_ir0_mm_note_root_created(phys);
	return root;
}

void mm_prepare_root_activation(address_space_root_t root)
{
	(void)root;
}

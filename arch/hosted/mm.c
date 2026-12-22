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
#include <ir0/tlb.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* The first pages of RAM hold the root of the kernel, then the heap. */
#define HOSTED_KERNEL_ROOT_PHYS 0x00100000UL
#define HOSTED_HEAP_PHYS 0x00800000UL
#define HOSTED_HEAP_SIZE 0x01800000UL
#define HOSTED_ROOT_SLOTS 512U

static uintptr_t current_root = HOSTED_KERNEL_ROOT_PHYS;

/*
 * The guest keeps what it was given only while its CPU stays in one address
 * space, as a TLB with no tags: a switch, or a root made again from a frame
 * the current one had, starts it empty.
 */
void mm_activate(uintptr_t root)
{
	if (root != current_root)
		host_guest_unmap_all();
	current_root = root;
}

uintptr_t mm_current_root(void)
{
	return current_root;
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

/* One CPU: nobody else has a guest. */
void tlb_shootdown_page(uint64_t cpus, uintptr_t root, uintptr_t va)
{
	(void)cpus;
	if (root == current_root)
		tlb_invalidate_page(va);
}

void tlb_shootdown_all(uint64_t cpus)
{
	(void)cpus;
	host_guest_unmap_all();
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
	uintptr_t phys = page_table_frame_alloc(MM_ALLOC_DIRECT_RECLAIM);

	if (!phys)
	{
		paging_oom_note("mm_create_user_root",
				paging_oom_classify_current());
		return NULL;
	}
	if (phys == current_root)
		host_guest_unmap_all();
	root = phys_to_virt(phys);
	memset(root, 0, PAGE_SIZE_4KB);
	paging_ir0_mm_note_root_created(phys);
	return root;
}

void mm_prepare_root_activation(address_space_root_t root)
{
	(void)root;
}

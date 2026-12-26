/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: mm.c
 * Description: x86-64 PML4 user/kernel half helpers.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <asm/pgtable.h>
#include <asm/setup.h>
#include <ir0/mm_range.h>
#include <ir0/errno.h>
#include <ir0/page_table_pool.h>
#include <ir0/page.h>
#include <ir0/pmm.h>
#include <ir0/paging.h>
#include <ir0/tlb.h>
#include <string.h>

#define X86_KERNEL_HEAP_SIZE 0x01800000UL
#define X86_ROOT_SLOTS 512U

extern char _end[];

/*
 * Root the APs start on: the boot identity map, which the trampoline needs
 * while it turns paging on, and the kernel half.
 */
static uint64_t trampoline_root[X86_ROOT_SLOTS] __attribute__((aligned(4096)));

/* The heap follows the image in RAM, used through the direct map. */
uintptr_t mm_kernel_heap_start(void)
{
	return (uintptr_t)phys_to_virt((virt_to_phys(_end) + PAGE_SIZE_2MB - 1U) &
				       ~(uintptr_t)(PAGE_SIZE_2MB - 1U));
}

size_t mm_kernel_heap_size(void)
{
	return X86_KERNEL_HEAP_SIZE;
}

/* All of the low half but page 0, which catches null pointers. */
uintptr_t mm_user_va_start(void)
{
	return PAGE_SIZE_4KB;
}

uintptr_t mm_user_va_end(void)
{
	return 0x00007FFFFFFFFFFFUL;
}

/* CPUID.80000001h:EDX.Page1GB (Linux X86_FEATURE_GBPAGES). */
int mm_pud_leaf_supported(void)
{
	uint32_t eax = 0x80000000U;
	uint32_t ebx;
	uint32_t ecx = 0;
	uint32_t edx;

	__asm__ volatile("cpuid"
			 : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
	if (eax < 0x80000001U)
		return 0;
	eax = 0x80000001U;
	ecx = 0;
	__asm__ volatile("cpuid"
			 : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
	return (edx & (1U << 26)) != 0;
}

/*
 * The direct map lives in the kernel half of the boot PML4, still loaded
 * and identity mapped when it is built; mm_copy_kernel_half() hands its
 * slot to every process root.
 */
uint64_t *mm_kernel_map_root(void)
{
	return (uint64_t *)(mm_current_root() & ~(uintptr_t)(PAGE_SIZE_4KB - 1U));
}

uint64_t *mm_early_table(uintptr_t phys)
{
	return (uint64_t *)phys;
}

uint64_t *mm_kernel_half_root(void)
{
	uintptr_t root = paging_kernel_address_space();

	return root ? phys_to_virt(root) : NULL;
}

void mm_kernel_map_enable(void)
{
	tlb_invalidate_all();
}

unsigned mm_user_root_slots(void)
{
	return 256;
}

unsigned mm_root_slots(void)
{
	return X86_ROOT_SLOTS;
}

void x86_boot_identity_drop(void)
{
	uint64_t *root = phys_to_virt(mm_current_root());
	size_t idx[4];
	uint64_t *table;
	size_t i;

	trampoline_root[0] = root[0];
	root[0] = 0;

	mm_va_indices((uintptr_t)_end - 1U, idx);
	table = phys_to_virt(mm_pte_phys(root[idx[0]]));
	table = phys_to_virt(mm_pte_phys(table[idx[1]]));
	for (i = idx[2] + 1U; i < mm_table_entries(); i++)
		table[i] = 0;
	tlb_invalidate_all();
}

uintptr_t x86_trampoline_root(void)
{
	mm_copy_kernel_half(trampoline_root, mm_kernel_half_root());
	return virt_to_phys(trampoline_root);
}

void mm_copy_kernel_half(uint64_t *dst_root, const uint64_t *src_root)
{
	unsigned i;
	unsigned user_slots;
	unsigned total;

	if (!dst_root || !src_root)
		return;

	user_slots = mm_user_root_slots();
	total = mm_root_slots();
	for (i = user_slots; i < total; i++)
	{
		if (src_root[i] & PAGE_PRESENT)
			dst_root[i] = src_root[i];
	}
}

address_space_root_t mm_create_user_root(void)
{
	address_space_root_t root;
	uintptr_t root_phys;
	uintptr_t kernel_root_phys;
	address_space_root_t kernel_root;

	root_phys = page_table_frame_alloc(GFP_KERNEL);
	if (!root_phys)
	{
		paging_oom_note("mm_create_user_root", paging_oom_classify_current());
		return NULL;
	}
	root = phys_to_virt(root_phys);
	memset(root, 0, PAGE_SIZE_4KB);

	/* Use the pinned boot root: a switch runs briefly on the old stack. */
	kernel_root_phys = paging_kernel_address_space();
	if (!kernel_root_phys)
	{
		kernel_root_phys = paging_current_address_space();
		paging_pin_kernel_address_space(kernel_root_phys);
	}
	kernel_root = phys_to_virt(kernel_root_phys);
	mm_copy_kernel_half(root, kernel_root);

	paging_ir0_mm_note_root_created(root_phys);
	return root;
}

void mm_prepare_root_activation(address_space_root_t root)
{
	if (root)
		paging_sync_kernel_mappings(root);
}



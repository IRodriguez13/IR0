/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: test_vmalloc.c
 * Description: vmap() and vmalloc(): scattered frames at contiguous kernel
 * addresses, references held and dropped, areas reused.
 */

#include <tests/ktest/ktest_harness.h>
#include <ir0/mm_alloc.h>
#include <ir0/mm_port.h>
#include <ir0/page.h>
#include <ir0/pmm.h>
#include <ir0/vmalloc.h>
#include <config.h>
#include <string.h>

#define VM_TEST_PAGES 3

/*
 * Three frames taken apart from each other read and write through one
 * contiguous mapping; it holds a reference on each, gone after vunmap().
 */
void ktest_vmap_contract(void)
{
	uintptr_t pages[VM_TEST_PAGES];
	uintptr_t spacer;
	uint8_t *va;
	uint8_t *again;
	unsigned int i;

	KTEST_BEGIN("vmap_contract");
	if (!IR0_VMALLOC_SIZE)
	{
		/* No window on this platform: nothing maps. */
		uintptr_t frame = mm_alloc_frame(MM_ALLOC_DIRECT_RECLAIM);

		KASSERT(vmap(&frame, 1, VM_MAP, PAGE_KERNEL) == NULL);
		pmm_free_frame(frame);
		KTEST_END();
		return;
	}
	spacer = mm_alloc_frame(MM_ALLOC_DIRECT_RECLAIM);
	for (i = 0; i < VM_TEST_PAGES; i++)
	{
		pages[VM_TEST_PAGES - 1 - i] = mm_alloc_frame(MM_ALLOC_DIRECT_RECLAIM);
		KASSERT(pages[VM_TEST_PAGES - 1 - i] != 0);
		memset(phys_to_virt(pages[VM_TEST_PAGES - 1 - i]), 0x10 + (int)i, 4096);
	}
	va = vmap(pages, VM_TEST_PAGES, VM_MAP, PAGE_KERNEL);
	KASSERT(va != NULL);
	if (va)
	{
		/* What each frame holds, at its place in the mapping. */
		for (i = 0; i < VM_TEST_PAGES; i++)
		{
			KASSERT_EQ(va[i * 4096], *(uint8_t *)phys_to_virt(pages[i]));
			KASSERT_EQ(va[i * 4096 + 4095], *(uint8_t *)phys_to_virt(pages[i]));
			KASSERT_EQ(pmm_frame_refcount(pages[i]), 2u);
		}
		/* A write across a page boundary lands in both frames. */
		memset(va + 4096 - 8, 0xEE, 16);
		KASSERT_EQ(((uint8_t *)phys_to_virt(pages[0]))[4095], 0xEE);
		KASSERT_EQ(((uint8_t *)phys_to_virt(pages[1]))[7], 0xEE);
		KASSERT_EQ(((uint8_t *)phys_to_virt(pages[1]))[8], 0x10 + VM_TEST_PAGES - 2);
		vunmap(va);
		for (i = 0; i < VM_TEST_PAGES; i++)
			KASSERT_EQ(pmm_frame_refcount(pages[i]), 1u);
		/* The window is reused: the same address comes back. */
		again = vmap(pages, 1, VM_MAP, PAGE_KERNEL);
		KASSERT(again == va);
		vunmap(again);
	}
	KASSERT(vmap(pages, 0, VM_MAP, PAGE_KERNEL) == NULL);
	vunmap(NULL);
	for (i = 0; i < VM_TEST_PAGES; i++)
		pmm_free_frame(pages[i]);
	pmm_free_frame(spacer);
	KTEST_END();
}

/*
 * vzalloc() memory is zero and writable end to end; areas do not overlap,
 * and vfree() returns their frames.
 */
void ktest_vmalloc_contract(void)
{
	size_t free_before;
	size_t total;
	size_t used;
	size_t free_after;
	uint8_t *a;
	uint8_t *b;
	size_t i;

	KTEST_BEGIN("vmalloc_contract");
	if (!IR0_VMALLOC_SIZE)
	{
		KASSERT(vmalloc(4096) == NULL);
		KTEST_END();
		return;
	}
	ir0_mm_pmm_stats(&total, &used, &free_before);
	a = vzalloc(5 * 4096 + 100);
	b = vmalloc(4096);
	KASSERT(a != NULL && b != NULL);
	if (a && b)
	{
		for (i = 0; i < 6 * 4096; i++)
		{
			if (a[i] != 0)
				break;
		}
		KASSERT_EQ(i, (size_t)(6 * 4096));
		memset(a, 0x5A, 6 * 4096);
		memset(b, 0xA5, 4096);
		/* A guard page at least between them. */
		KASSERT(b >= a + 7 * 4096 || a >= b + 2 * 4096);
		KASSERT_EQ(a[6 * 4096 - 1], 0x5A);
	}
	vfree(a);
	vfree(b);
	vfree(NULL);
	ir0_mm_pmm_stats(&total, &used, &free_after);
	/* Frames come back; a new page table of the window may stay. */
	KASSERT(free_after + 2 >= free_before);
	KTEST_END();
}

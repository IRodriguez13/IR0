/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: ioremap.c
 * Description: x86-64 ioremap(): device memory mapped into a window of the
 *              kernel half, which every address space shares.
 */

#include <asm/pgtable.h>
#include <ir0/io.h>
#include <ir0/paging.h>
#include <ir0/page.h>
#include <ir0/spinlock.h>
#include <ir0/tlb.h>

/*
 * Linux's vmalloc/ioremap area. The window sits in the kernel half, whose
 * top-level entries every root copies from the kernel root
 * (paging_sync_kernel_mappings()), so a mapping made once is seen from
 * every address space; no per-root replay is needed.
 */
#define IOREMAP_START 0xffffc90000000000ULL
#define IOREMAP_END   0xffffe90000000000ULL

static uint64_t ioremap_next = IOREMAP_START;
static ir0_spinlock_t ioremap_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_INNER);

/*
 * Map @size bytes of device memory at @phys with @cache into fresh window
 * pages. The window is never reused: devices are mapped once, at probe.
 */
static void *ioremap_prot(uintptr_t phys, size_t size, uint64_t cache)
{
	uint64_t offset = phys & (PAGE_SIZE_4KB - 1U);
	uint64_t base = phys - offset;
	uint64_t len;
	uint64_t va;
	uint64_t off;
	uintptr_t kernel_root;
	uintptr_t current;
	unsigned long flags;

	if (size == 0 || phys + size < phys)
		return NULL;
	len = (offset + size + PAGE_SIZE_4KB - 1U) & ~(uint64_t)(PAGE_SIZE_4KB - 1U);
	current = paging_current_address_space();
	kernel_root = paging_kernel_address_space();
	if (!kernel_root)
		kernel_root = current;

	flags = ir0_spin_lock_irqsave(&ioremap_lock);
	if (len > IOREMAP_END - ioremap_next)
	{
		ir0_spin_unlock_irqrestore(&ioremap_lock, flags);
		return NULL;
	}
	va = ioremap_next;
	ioremap_next += len;
	for (off = 0; off < len; off += PAGE_SIZE_4KB)
	{
		if (map_page_in_directory(phys_to_virt(kernel_root), va + off,
					  base + off,
					  PAGE_PRESENT | PAGE_RW | cache) != 0)
		{
			ir0_spin_unlock_irqrestore(&ioremap_lock, flags);
			return NULL;
		}
	}
	ir0_spin_unlock_irqrestore(&ioremap_lock, flags);

	/* The first mapping in the window adds its top-level entry. */
	if (current != kernel_root)
		paging_sync_kernel_mappings(phys_to_virt(current));
	tlb_invalidate_all();
	return (void *)(uintptr_t)(va + offset);
}

void *ioremap(uintptr_t phys, size_t size)
{
	return ioremap_prot(phys, size, PAGE_CACHE_DISABLE);
}

void *ioremap_wc(uintptr_t phys, size_t size)
{
	return ioremap_prot(phys, size, PAGE_WRITECOMBINE);
}

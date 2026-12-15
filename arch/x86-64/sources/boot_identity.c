/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: boot_identity.c
 * Description: x86-64 boot page-table coverage: which physical ranges
 *              boot_x64.asm already identity-maps for the kernel, and the
 *              identity ioremap() built on it.
 */

#include <asm/pgtable.h>
#include <ir0/io.h>
#include <ir0/paging.h>
#include <ir0/tlb.h>
#include <ir0/kmem.h>
#include <ir0/errno.h>

/* boot_x64.asm identity-maps the low 32 MiB with 2 MiB pages. */
#define X86_BOOT_LOW_IDENTITY_END 0x2000000ULL

/*
 * GRUB framebuffer window: two 2 MiB pages at 0xFD000000 (pd_fb in
 * arch/x86-64/asm/boot/boot_x64.asm).
 */
#define X86_BOOT_FB_WINDOW_START 0xFD000000ULL
#define X86_BOOT_FB_WINDOW_END   0xFD400000ULL

int mm_boot_identity_covers(uint64_t phys, uint64_t size)
{
	uint64_t end = phys + size;

	if (end < phys)
		return 0;
	/*
	 * Only the start is checked against the low map, as the framebuffer
	 * code always did: a range that starts below 32 MiB and runs past it
	 * is reported covered.
	 */
	if (phys < X86_BOOT_LOW_IDENTITY_END)
		return 1;
	return phys >= X86_BOOT_FB_WINDOW_START &&
	       end <= X86_BOOT_FB_WINDOW_END;
}

/*
 * Every range ioremap() added. The identity mappings live in the low half,
 * which each user root builds for itself, so a root created later maps
 * them all again (ioremap_map_into()). Linux keeps ioremap space in the
 * shared kernel half instead; that is where these should move.
 */
struct ioremap_range
{
	struct ioremap_range *next;
	uint64_t phys;
	uint64_t size;
	uint64_t cache;
};

static struct ioremap_range *ioremap_ranges;

/*
 * Device memory the boot tables do not already identity-map gets identity
 * pages with the requested cache mode (which may allocate page tables).
 * The range may have been covered by a cacheable RAM block, so the TLB
 * is flushed.
 */
static void *ioremap_identity(uintptr_t phys, size_t size, uint64_t cache)
{
	struct ioremap_range *r;
	uint64_t off;

	if (mm_boot_identity_covers(phys, size))
		return (void *)phys;
	r = kmalloc(sizeof(*r));
	if (!r)
		return NULL;
	for (off = 0; off < size; off += 4096)
	{
		if (map_page(phys + off, phys + off,
			     PAGE_PRESENT | PAGE_RW | cache) != 0)
		{
			kfree(r);
			return NULL;
		}
	}
	tlb_invalidate_all();
	r->phys = phys;
	r->size = size;
	r->cache = cache;
	r->next = ioremap_ranges;
	ioremap_ranges = r;
	return (void *)phys;
}

int ioremap_map_into(address_space_root_t root)
{
	const struct ioremap_range *r;

	for (r = ioremap_ranges; r; r = r->next)
	{
		uint64_t off;

		for (off = 0; off < r->size; off += 4096)
			if (map_page_in_directory(root, r->phys + off, r->phys + off,
						  PAGE_PRESENT | PAGE_RW | r->cache) != 0)
				return -ENOMEM;
	}
	return 0;
}

/* Registers: uncached (Linux ioremap() is UC- on x86). */
void *ioremap(uintptr_t phys, size_t size)
{
	return ioremap_identity(phys, size, PAGE_CACHE_DISABLE);
}

/* Framebuffers: write-combining. */
void *ioremap_wc(uintptr_t phys, size_t size)
{
	return ioremap_identity(phys, size, PAGE_WRITECOMBINE);
}


/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: paging.c
 * Description: Page tables, 2 MiB identity split, and leaf install.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/page_table_pool.h>
#include <ir0/paging.h>
#include "paging_internal.h"
#include <string.h>
#include <ir0/atomic.h>
#include <ir0/cacheflush.h>
#include <ir0/pmm.h>
#include <ir0/tlb_sync.h>
#include <ir0/swap.h>
#include <ir0/tlb.h>

/* What one unmap gathers before it flushes and frees (Linux mmu_gather). */
#define UNMAP_BATCH_FRAMES 32
#define UNMAP_BATCH_TABLES 16

/*
 * Boot/kernel address-space root (Linux init_mm). Pinned once before any
 * process mm; its kernel half is the reference every process root copies.
 */
static uintptr_t paging_kernel_root;
void paging_pin_kernel_address_space(uintptr_t root)
{
	if (paging_kernel_root || !root)
		return;
	paging_kernel_root = root;
}

static int page_table_is_empty(const uint64_t *table)
{
    size_t entries = mm_table_entries();

    if (!table || entries == 0)
        return 1;
    /*
     * A swap or PROT_NONE entry is not present but still owns a slot or a
     * frame; freeing its table would leak (and lose) the page.
     */
    for (size_t i = 0; i < entries; i++)
    {
        if (table[i] != 0)
            return 0;
    }
    return 1;
}

/*
 * ktest hook: overwrite a table before freeing it so a walk that keeps using
 * the old pointer sees garbage instead of silently reading zeros. Disabled
 * outside the test that requests it.
 */
static int paging_test_poison_freed;

/* Fill byte used to make a stale page-table walk visible to a test. */
#define PAGING_TEST_POISON_BYTE 0xA5

void paging_test_poison_freed_tables(int enable)
{
    paging_test_poison_freed = !!enable;
}

void ir0_mm_free_table_frame(uint64_t frame)
{
    if (!frame)
        return;

    if (paging_test_poison_freed)
        memset(phys_to_virt(frame), PAGING_TEST_POISON_BYTE, PAGE_SIZE_4KB);

    ir0_mm_set_frame_type(frame, IR0_MM_FRAME_UNKNOWN);
    atomic64_add(1, &ir0_mm_frame_pt_free);
    ir0_mm_log_frame_type("FREE", frame, IR0_MM_FRAME_PT);
    page_table_frame_free((uintptr_t)frame);
}


void paging_sync_kernel_mappings(address_space_root_t root)
{
	uintptr_t kernel_root = paging_kernel_root;

	if (!root || !kernel_root)
		return;
	if (virt_to_phys(root) == kernel_root)
		return;
	mm_copy_kernel_half(root, phys_to_virt(kernel_root));
}

void paging_activate_address_space(uintptr_t root)
{
	/*
	 * Switch while the stack may sit on a per-task kstack: ensure this mm still
	 * links the ISA-defined shared translation subtree (new kstack slots).
	 */
	if (root)
		mm_prepare_root_activation(phys_to_virt(root));
	mm_tlb_note_root(root);
	mm_activate(root);
}

uintptr_t paging_current_address_space(void)
{
	return mm_current_root();
}

uintptr_t paging_kernel_address_space(void)
{
	/* Never lazy-capture from a process root: it may lack kernel mappings. */
	return paging_kernel_root;
}

/*
 * Phys-to-phys page copy (Linux copy_user_highpage): the direct map reaches
 * every frame from whichever root is loaded.
 */
void paging_copy_phys_page(uintptr_t dst_phys, uintptr_t src_phys)
{
	memcpy(phys_to_virt(dst_phys), phys_to_virt(src_phys), PAGE_SIZE_4KB);
}

void paging_zero_phys_page(uintptr_t phys)
{
	memset(phys_to_virt(phys), 0, PAGE_SIZE_4KB);
}

/*
 * Poison a page so unused kernel stack stays recognisable.
 *
 * Sampling headroom from the interrupt path only sees the depths an
 * interrupt happens to land on, and it missed a getdents chain that spent
 * 20 KiB. Filling the stack at allocation lets the untouched remainder be
 * measured directly, the way Linux DEBUG_STACK_USAGE does.
 */
void paging_poison_phys_page(uintptr_t phys, uint8_t pattern)
{
	memset(phys_to_virt(phys), (int)pattern, PAGE_SIZE_4KB);
}

/**
 * Check if a virtual address is mapped in a page directory
 * @root: address-space root table address (page directory)
 * @virt_addr: Virtual address to check
 * @flags_out: Optional output for page flags (can be NULL)
 * Returns: 1 if mapped, 0 if not mapped, -1 on error
 */
int is_page_mapped_in_directory(address_space_root_t root, uint64_t virt_addr,
				uint64_t *flags_out)
{
	size_t idx[4];
	uint64_t *level1_table;
	uint64_t *level2_table;
	uint64_t *level3_table;

	if (!root)
		return -1;

	mm_va_indices((uintptr_t)virt_addr, idx);

	if (!mm_pte_present(root[idx[0]]))
		return 0;
	if (paging_entry_large(root[idx[0]]))
	{
		if (flags_out)
			*flags_out = mm_pte_mapping_flags(root[idx[0]]);
		return 1;
	}

	level1_table = paging_entry_table(root[idx[0]]);
	if (!level1_table || !mm_pte_present(level1_table[idx[1]]))
		return 0;
	if (paging_entry_large(level1_table[idx[1]]))
	{
		if (flags_out)
			*flags_out = mm_pte_mapping_flags(level1_table[idx[1]]);
		return 1;
	}

	level2_table = paging_entry_table(level1_table[idx[1]]);
	if (!level2_table || !mm_pte_present(level2_table[idx[2]]))
		return 0;
	if (paging_entry_large(level2_table[idx[2]]))
	{
		/* Linux pmd_present && pmd_large: a 2 MiB leaf is mapped. */
		if (flags_out)
			*flags_out = mm_pte_mapping_flags(level2_table[idx[2]]);
		return 1;
	}

	level3_table = paging_entry_table(level2_table[idx[2]]);
	if (!level3_table || !mm_pte_present(level3_table[idx[3]]))
		return 0;

	if (flags_out)
		*flags_out = mm_pte_mapping_flags(level3_table[idx[3]]);

	return 1;
}

uint64_t *paging_get_pte(address_space_root_t root, uintptr_t vaddr)
{
	size_t idx[4];
	uint64_t *level1_table;
	uint64_t *level2_table;
	uint64_t *level3_table;

	if (!root)
		return NULL;

	mm_va_indices(vaddr, idx);

	if (!mm_pte_present(root[idx[0]]))
		return NULL;
	if (paging_entry_large(root[idx[0]]))
		return NULL;

	level1_table = paging_entry_table(root[idx[0]]);
	if (!level1_table || !mm_pte_present(level1_table[idx[1]]))
		return NULL;
	if (paging_entry_large(level1_table[idx[1]]))
		return NULL;

	level2_table = paging_entry_table(level1_table[idx[1]]);
	if (!level2_table || !mm_pte_present(level2_table[idx[2]]))
		return NULL;
	if (paging_entry_large(level2_table[idx[2]]))
		return NULL;

	level3_table = paging_entry_table(level2_table[idx[2]]);
	if (!level3_table)
		return NULL;
	return &level3_table[idx[3]];
}

/**
 * Simple page table getter - only returns existing tables
 * NO dynamic allocation to avoid complexity
 */
uint64_t *paging_existing_table(uint64_t *table, size_t index)
{
    if (!mm_pte_present(table[index]))
        return NULL;

    if (paging_entry_large(table[index]))
        return NULL;

    return paging_entry_table(table[index]);
}

/**
 * Allocate a new page table if it doesn't exist
 * Returns physical address of the table, or 0 on failure
 */
static uint64_t alloc_page_table(void)
{
    uintptr_t frame = page_table_frame_alloc(GFP_ATOMIC);
    paging_oom_class_t oom_cls;

    if (!frame)
    {
        oom_cls = paging_oom_classify_current();
        paging_oom_note("alloc_page_table", oom_cls);
        return 0;
    }
    
    /* Zero out the page */
    memset(phys_to_virt(frame), 0, PAGE_SIZE_4KB);

    ir0_mm_set_frame_type((uint64_t)frame, IR0_MM_FRAME_PT);
    atomic64_add(1, &ir0_mm_frame_pt_alloc);
    ir0_mm_log_frame_type("ALLOC", (uint64_t)frame, IR0_MM_FRAME_PT);

    return (uint64_t)frame;
}

/* The table @parent[@index] points at, made when there is none (Linux p?d_alloc()). */
static uint64_t *paging_table_alloc(uint64_t *parent, size_t index,
				    uint64_t map_flags)
{
	int user = !!(map_flags & PAGE_USER);

	if (!mm_pte_present(parent[index]))
	{
		uint64_t phys_addr;

		phys_addr = alloc_page_table();
		if (phys_addr == 0)
			return NULL;

		/*
		 * Linux: table entries use _KERNPG_TABLE / pgtable flags only — never
		 * execute-never on non-leaf levels.  Encode via mm_make_table_pte.
		 */
		parent[index] = mm_make_table_pte((uintptr_t)phys_addr, user);
		return phys_to_virt(paging_entry_pfn(phys_addr));
	}

	if (paging_entry_large(parent[index]))
		return NULL;

	/*
	 * Propagate PAGE_USER onto existing table levels (e.g. supervisor identity
	 * map created level1_table/level2_table/level3_table without U/S).  Linux requires user at all levels.
	 */
	if (user)
		mm_pte_set_user(&parent[index]);

	return paging_entry_table(parent[index]);
}

/**
 * Map a single 4KB page in a specific page directory
 * @root: address-space root table address (page directory)
 * @virt_addr: Virtual address to map
 * @phys_addr: Physical address to map to
 * @flags: Page flags (PAGE_USER, PAGE_RW, etc.)
 * Returns: 0 on success, -1 on failure
 */
int map_page_in_directory(address_space_root_t root, uint64_t virt_addr,
			  uint64_t phys_addr, uint64_t flags)
{
	size_t idx[4];
	uint64_t *level1_table;
	uint64_t *level2_table;
	uint64_t *level3_table;

	if (!root)
		return -1;

	mm_va_indices((uintptr_t)virt_addr, idx);

	level1_table = paging_table_alloc(root, idx[0], flags);
	if (!level1_table)
		return -1;

	level2_table = paging_table_alloc(level1_table, idx[1], flags);
	if (!level2_table)
		return -1;

	level3_table = paging_table_alloc(level2_table, idx[2], flags);
	if (!level3_table)
		return -1;

	{
		uint64_t entry;
		uint64_t old_entry;
		uint64_t old_phys;
		int had_leaf;

		old_entry = level3_table[idx[3]];
		had_leaf = mm_pte_present(old_entry);
		old_phys = had_leaf ? paging_entry_pfn(old_entry) : 0;
		entry = mm_make_leaf_pte((uintptr_t)phys_addr, flags & PAGE_MAP_FLAGS_MASK,
					     !!(flags & PAGE_EXEC));
		/*
		 * Another frame: no CPU may still reach the old one when it is
		 * dropped below, and arm64 forbids changing the output address
		 * of a live entry (break before make).
		 */
		if (had_leaf && old_phys != paging_entry_pfn(entry))
		{
			level3_table[idx[3]] = 0;
			mm_tlb_sync_page(root, virt_addr);
		}
		level3_table[idx[3]] = entry;
		/*
		 * Replacing a different PMM frame must drop the old one.
		 * mprotect rewrites the same frame and must not.
		 */
		if (had_leaf && old_phys != paging_entry_pfn(entry) &&
		    old_phys >= pmm_get_start() && old_phys < pmm_get_end())
			pmm_frame_put(old_phys);
		if (!had_leaf)
			atomic64_add(1, &ir0_mm_leaf_created);

		if (flags & PAGE_USER)
		{
			ir0_mm_set_frame_type(phys_addr, IR0_MM_FRAME_USER);
			atomic64_add(1, &ir0_mm_frame_user_alloc);
			ir0_mm_log_frame_type("ALLOC", phys_addr, IR0_MM_FRAME_USER);
		}
		else
		{
			ir0_mm_set_frame_type(phys_addr, IR0_MM_FRAME_KERNEL);
			atomic64_add(1, &ir0_mm_frame_kernel_alloc);
			ir0_mm_log_frame_type("ALLOC", phys_addr, IR0_MM_FRAME_KERNEL);
		}
	}

	/* Flush TLB — skip the local invalidate: mapping runs under kernel address-space root and foreign
	 * user VAs may be absent from the active page tables; address-space root reload on
	 * context switch flushes user TLB entries anyway.
	 */

	return 0;
}

int paging_install_pte(address_space_root_t root, uintptr_t virt_addr, uint64_t pte)
{
	size_t idx[4];
	uint64_t *level1_table;
	uint64_t *level2_table;
	uint64_t *level3_table;
	uint64_t flags = PAGE_USER;

	if (!root)
		return -1;
	mm_va_indices(virt_addr, idx);
	level1_table = paging_table_alloc(root, idx[0], flags);
	if (!level1_table)
		return -1;
	level2_table = paging_table_alloc(level1_table, idx[1], flags);
	if (!level2_table)
		return -1;
	level3_table = paging_table_alloc(level2_table, idx[2], flags);
	if (!level3_table)
		return -1;
	level3_table[idx[3]] = pte;
	return 0;
}

/**
 * Map a single 4KB page - SIMPLIFIED
 * Only works with existing page tables from boot
 * NO dynamic allocation (uses current address-space root)
 */
int map_page(uint64_t virt_addr, uint64_t phys_addr, uint64_t flags)
{
    /* Get current address-space root (address-space root address) */
    address_space_root_t root = phys_to_virt(paging_current_address_space());

    return map_page_in_directory(root, virt_addr, phys_addr, flags);
}

int protect_user_region_in_directory(address_space_root_t root,
				     uintptr_t start, size_t length, uint64_t flags)
{
	uintptr_t end;
	uintptr_t page;

	if (!root || length == 0 || (start & (PAGE_SIZE_4KB - 1U)) != 0)
		return -1;
	if (length > UINTPTR_MAX - (PAGE_SIZE_4KB - 1U))
		return -1;
	length = (length + PAGE_SIZE_4KB - 1U) & ~(PAGE_SIZE_4KB - 1U);
	if (start > UINTPTR_MAX - length)
		return -1;
	end = start + length;
	flags |= PAGE_USER;

	for (page = start; page < end; page += PAGE_SIZE_4KB)
	{
		uint64_t *pte = paging_get_pte(root, page);
		uint64_t page_flags = flags;

		if (!pte || !mm_pte_present(*pte))
		{
			mm_tlb_sync_range(root, start, page);
			return -1;
		}
		/* A shared COW frame must remain hardware read-only until its write fault. */
		if (pte_cow(*pte) && (page_flags & PAGE_RW))
		{
			page_flags &= ~PAGE_RW;
			page_flags |= PAGE_COW;
		}
		*pte = mm_make_leaf_pte(mm_pte_phys(*pte), page_flags,
					!!(page_flags & PAGE_EXEC));
	}
	/* Linux change_protection(): one flush for the whole range. */
	mm_tlb_sync_range(root, start, end);
	if (flags & PAGE_EXEC)
		paging_sync_icache_user(root, start, length);
	return 0;
}

void paging_sync_icache_user(address_space_root_t root, uintptr_t start,
			     size_t length)
{
	uintptr_t page;
	uintptr_t end;

	if (!ICACHE_NEEDS_SYNC || !root || length == 0 ||
	    start > UINTPTR_MAX - length)
		return;
	end = start + length;

	for (page = start & (uintptr_t)PAGE_FRAME_MASK; page < end;
	     page += PAGE_SIZE_4KB)
	{
		uint64_t *pte = paging_get_pte(root, page);
		uintptr_t phys;

		if (pte && mm_pte_present(*pte) && pte_user(*pte))
		{
			phys = mm_pte_phys(*pte);
			flush_icache_range((uintptr_t)phys_to_virt(phys),
					   (uintptr_t)phys_to_virt(phys) + PAGE_SIZE_4KB);
		}
		if (page > UINTPTR_MAX - PAGE_SIZE_4KB)
			break;
	}
}

/*
 * Linux mmu_gather: what an unmap took out of the page tables, given back
 * only after one TLB shootdown has covered all of it. Until then another
 * CPU may still reach a leaf frame through its TLB, or a freed table
 * through its paging-structure (walk) cache, and write to it.
 */
struct unmap_batch
{
	address_space_root_t root;
	uintptr_t start;
	uintptr_t end;
	unsigned int nframes;
	unsigned int ntables;
	uint64_t frames[UNMAP_BATCH_FRAMES];
	uint64_t tables[UNMAP_BATCH_TABLES];
};

static void unmap_batch_init(struct unmap_batch *batch,
			     address_space_root_t root)
{
	batch->root = root;
	batch->start = 0;
	batch->end = 0;
	batch->nframes = 0;
	batch->ntables = 0;
}

/* Drop the page table's reference to a leaf frame. */
static void unmap_release_frame(uint64_t phys_frame)
{
	ir0_mm_frame_type_t freed_type;

	/*
	 * Only return frames that the PMM allocated from RAM. MMIO and other
	 * identity-mapped device pages must not touch the bitmap.
	 */
	if (!phys_frame || phys_frame < pmm_get_start() ||
	    phys_frame >= pmm_get_end())
		return;
	if (pmm_frame_refcount(phys_frame) == 1)
	{
		freed_type = ir0_mm_get_frame_type(phys_frame);
		if (freed_type == IR0_MM_FRAME_USER)
			atomic64_add(1, &ir0_mm_frame_user_free);
		else if (freed_type == IR0_MM_FRAME_KERNEL)
			atomic64_add(1, &ir0_mm_frame_kernel_free);
		else if (freed_type == IR0_MM_FRAME_PT)
			atomic64_add(1, &ir0_mm_frame_pt_free);
		ir0_mm_set_frame_type(phys_frame, IR0_MM_FRAME_UNKNOWN);
		ir0_mm_log_frame_type("FREE", phys_frame, freed_type);
	}
	pmm_frame_put(phys_frame);
}

/* One shootdown for everything gathered, then the frames go back. */
static void unmap_batch_flush(struct unmap_batch *batch)
{
	unsigned int i;

	if (batch->start < batch->end)
		mm_tlb_sync_range(batch->root, batch->start, batch->end);
	for (i = 0; i < batch->nframes; i++)
		unmap_release_frame(batch->frames[i]);
	for (i = 0; i < batch->ntables; i++)
		ir0_mm_free_table_frame(batch->tables[i]);
	batch->start = 0;
	batch->end = 0;
	batch->nframes = 0;
	batch->ntables = 0;
}

/* Room for a frame, and for the three tables that may go after it. */
static void unmap_batch_reserve(struct unmap_batch *batch)
{
	if (batch->nframes == UNMAP_BATCH_FRAMES ||
	    batch->ntables + 3U > UNMAP_BATCH_TABLES)
		unmap_batch_flush(batch);
}

static void unmap_batch_cover(struct unmap_batch *batch, uintptr_t va)
{
	if (batch->start == batch->end)
	{
		batch->start = va;
		batch->end = va + PAGE_SIZE_4KB;
		return;
	}
	if (va < batch->start)
		batch->start = va;
	if (va + PAGE_SIZE_4KB > batch->end)
		batch->end = va + PAGE_SIZE_4KB;
}

/* Take a leaf that maps something, or a swap slot, out of its table. */
static void unmap_leaf(struct unmap_batch *batch, uint64_t *pte, uintptr_t va)
{
	const uint64_t entry = *pte;

	*pte = 0;
	unmap_batch_cover(batch, va);
	if (mm_pte_is_swap(entry))
	{
		(void)ir0_swap_drop_pte(entry);
		return;
	}
	atomic64_add(1, &ir0_mm_leaf_freed);
	batch->frames[batch->nframes++] = paging_entry_pfn(entry);
}

/*
 * The leaf table that @idx leads to in @tables[3], and those above it from the root in
 * @tables[0]. If one is missing, or a large leaf is there, 0; @span is how
 * much address space the entry looked at last covers.
 */
static int walk_to_leaf_table(address_space_root_t root, const size_t idx[4],
			      uint64_t *tables[4], uintptr_t *span)
{
	const size_t entries = mm_table_entries();
	int level;

	*span = PAGE_SIZE_4KB * entries * entries * entries;
	tables[0] = root;
	for (level = 0; level < 3; level++)
	{
		const uint64_t entry = tables[level][idx[level]];

		if (!mm_pte_present(entry) || paging_entry_large(entry))
			return 0;
		tables[level + 1] = paging_entry_table(entry);
		if (!tables[level + 1])
			return 0;
		*span /= entries;
	}
	return 1;
}

/*
 * Give the tables above a leaf that are empty now to @batch. Those of kernel
 * addresses stay (Linux vmap): every root shares them, another CPU may hold a
 * cached pointer to one or be filling it.
 */
static void unmap_empty_tables(struct unmap_batch *batch, const size_t idx[4],
			       uint64_t *tables[4])
{
	int level;

	if (!mm_user_root_slot((unsigned)idx[0]))
		return;
	for (level = 3; level > 0 && page_table_is_empty(tables[level]); level--)
	{
		batch->tables[batch->ntables++] =
			paging_entry_pfn(tables[level - 1][idx[level - 1]]);
		tables[level - 1][idx[level - 1]] = 0;
	}
}

/*
 * Drop what [start, end) maps, in RAM or swapped out: a table at a time, so
 * each is looked through for other entries once. With @process_only, leaves
 * of the kernel in the user half stay. How many pages went.
 */
static size_t unmap_range(address_space_root_t root, uintptr_t start,
			  uintptr_t end, int process_only)
{
	const size_t entries = mm_table_entries();
	struct unmap_batch batch;
	uintptr_t va = start & (uintptr_t)PAGE_FRAME_MASK;
	size_t gone = 0;

	if (!root || entries == 0)
		return 0;
	unmap_batch_init(&batch, root);
	while (va < end)
	{
		uint64_t *tables[4];
		uintptr_t span;
		uintptr_t next;
		size_t idx[4];
		size_t before = gone;

		mm_va_indices(va, idx);
		if (!walk_to_leaf_table(root, idx, tables, &span))
		{
			next = (va & ~(span - 1)) + span;
			if (next <= va)
				break;
			va = next;
			continue;
		}
		for (; idx[3] < entries && va < end; idx[3]++, va += PAGE_SIZE_4KB)
		{
			uint64_t *pte = &tables[3][idx[3]];

			if (*pte == 0 || (process_only && !mm_pte_is_swap(*pte) &&
					  !pte_user_page(*pte)))
				continue;
			unmap_batch_reserve(&batch);
			unmap_leaf(&batch, pte, va);
			gone++;
		}
		if (gone != before)
			unmap_empty_tables(&batch, idx, tables);
	}
	unmap_batch_flush(&batch);
	return gone;
}

/**
 * Unmap a single 4KB page in the page directory rooted at @root.
 * Safe when address-space root points at a different address space than @root.
 */
int unmap_page_in_directory(address_space_root_t root, uintptr_t virt_addr)
{
	const uintptr_t page = virt_addr & (uintptr_t)PAGE_FRAME_MASK;

	return unmap_range(root, page, page + PAGE_SIZE_4KB, 0) ? 0 : -1;
}

void ptep_set_young(uint64_t *pte)
{
	uint64_t old = ptep_get(pte);

	/* Changed meanwhile, it is not the entry that was used. */
	if (mm_pte_present(old) && !pte_young(old))
		(void)cmpxchg(pte, old, mm_pte_mkyoung(old));
}

int ptep_test_and_clear_young(uint64_t *pte)
{
	uint64_t old = ptep_get(pte);

	if (!mm_pte_present(old) || !pte_young(old))
		return 0;
	/* It fails when the CPU marks the page dirty now: it is in use. */
	(void)cmpxchg(pte, old, mm_pte_mkold(old));
	return 1;
}

/*
 * The first address at or after @va whose leaf table exists, so a walk
 * steps over absent subtrees (and large leaves) whole; 0 past the top of
 * the address space.
 */
uintptr_t paging_next_leaf_table(address_space_root_t root, uintptr_t va)
{
	size_t entries = mm_table_entries();
	size_t idx[4];
	uint64_t *table = root;
	uintptr_t span = PAGE_SIZE_4KB;
	uintptr_t next;
	int level;

	va &= (uintptr_t)PAGE_FRAME_MASK;
	if (!root || entries == 0)
		return 0;
	for (level = 0; level < 3; level++)
		span *= entries;
	mm_va_indices(va, idx);
	for (level = 0; level < 3; level++)
	{
		uint64_t entry = table[idx[level]];

		if (!mm_pte_present(entry) || paging_entry_large(entry))
		{
			next = (va & ~(span - 1)) + span;
			return next > va ? next : 0;
		}
		table = paging_entry_table(entry);
		span /= entries;
	}
	return va;
}

/*
 * Linux zap_page_range(): drop every 4 KiB leaf (present or swapped out) in
 * [start, end). The caller has checked that the range holds no kernel leaf.
 */
void unmap_user_region_in_directory(address_space_root_t root, uintptr_t start,
				    uintptr_t end)
{
	(void)unmap_range(root, start, end, 0);
}

size_t process_unmap_user_pages_all(address_space_root_t root)
{
	const size_t entries = mm_table_entries();
	const uintptr_t slot = PAGE_SIZE_4KB * entries * entries * entries;

	return unmap_range(root, 0, slot * mm_user_root_slots(), 1);
}

/* Map user page with U/S=1 permissions */
int map_user_page(uintptr_t virtual_addr, uintptr_t physical_addr, uint64_t flags)
{
    /* Add user flag (U/S=1) */
    flags |= PAGE_USER;

    /* Map the page */
    return map_page(virtual_addr, physical_addr, flags);
}

/* Map user memory region in a specific page directory */
int map_user_region_in_directory(address_space_root_t root,
				 uintptr_t virtual_start, size_t size,
				 uint64_t flags)
{
	if (!root)
		return -1;
	if (size == 0)
		return 0;
	if (size > SIZE_MAX - (PAGE_SIZE_4KB - 1U))
		return -1;

    /* Align to 4KB */
    virtual_start &= (uintptr_t)PAGE_FRAME_MASK;
	if (virtual_start > UINTPTR_MAX - size)
		return -1;
    size = (size + (PAGE_SIZE_4KB - 1U)) & (size_t)PAGE_FRAME_MASK;
	if (size == 0 || virtual_start > UINTPTR_MAX - size)
		return -1;

    /* Add user flag */
    flags |= PAGE_USER;

    /* Map each page; on failure, rollback all mappings we made */
    for (size_t offset = 0; offset < size; offset += PAGE_SIZE_4KB)
    {
        uintptr_t virt_addr = virtual_start + offset;

        uintptr_t phys_addr = mm_alloc_frame(GFP_KERNEL);
        if (phys_addr == 0)
        {
            /* Rollback: unmap everything we mapped so far */
            for (size_t rb = 0; rb < offset; rb += PAGE_SIZE_4KB)
                unmap_page_in_directory(root, virtual_start + rb);
            return -1;
        }

        /* Linux: clear_highpage() before exposing anonymous user pages */
        paging_zero_phys_page(phys_addr);

        if (map_page_in_directory(root, virt_addr, phys_addr, flags) != 0)
        {
            pmm_free_frame(phys_addr);
            for (size_t rb = 0; rb < offset; rb += PAGE_SIZE_4KB)
                unmap_page_in_directory(root, virtual_start + rb);
            return -1;
        }
    }

    return 0;
}


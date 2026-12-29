/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - WebAssembly: memory
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: mm.c
 * Description: The kernel's own accesses are to linear memory as it is; the tables of a program are read by the emulator only, which has RISC-V's Sv48 format whatever the program's ISA, with leaves at the last level.
 */

#include "wasm.h"

#include <asm/pgtable.h>
#include <ir0/cacheflush.h>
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

#define PTE_V		(1ULL << 0)
#define PTE_R		(1ULL << 1)
#define PTE_W		(1ULL << 2)
#define PTE_X		(1ULL << 3)
#define PTE_U		(1ULL << 4)
#define PTE_G		(1ULL << 5)
#define PTE_A		(1ULL << 6)
#define PTE_D		(1ULL << 7)
/* The two software bits. */
#define PTE_COW		(1ULL << 8)
#define PTE_PROTNONE	(1ULL << 9)
/* Of the kernel's direct map only, which no emulator walks. */
#define PTE_LARGE	(1ULL << 54)
#define PTE_PPN_SHIFT	10
#define PTE_PPN_MASK	(((1ULL << 44) - 1) << PTE_PPN_SHIFT)

#define TABLE_ENTRIES	512U
#define KERNEL_HEAP_SIZE 0x01800000UL

/* wasm-ld: the end of the image, its data and the boot stack. */
extern char __heap_base[];

static uint64_t kernel_root[TABLE_ENTRIES] __attribute__((aligned(4096)));
static uint8_t emulator_memory[NR_CPUS][KW_CPU_SIZE] __attribute__((aligned(4096)));

void wasm_emulator_init(void)
{
	struct wasm_cpu *c = this_wasm_cpu();
	unsigned int cpu = host_cpu_self();

	if (cpu >= NR_CPUS)
		cpu = 0;
	c->emulator = (struct kw_cpu *)emulator_memory[cpu];
	kw_cpu_init(c->emulator, sizeof(emulator_memory[cpu]));
	(void)kw_set_isa(c->emulator, kw_isa_supported());
	c->emulator->phys_base = 0;
	c->emulator->irq_pending =
		(const volatile uint32_t *)&c->shared.any;
	c->root = (uintptr_t)kernel_root;
	kw_set_pgd(c->emulator, c->root);
}

void mm_activate(uintptr_t root)
{
	struct wasm_cpu *c = this_wasm_cpu();

	if (root == c->root)
		return;
	c->root = root;
	kw_set_pgd(c->emulator, root);
}

uintptr_t mm_current_root(void)
{
	return this_wasm_cpu()->root;
}

void tlb_invalidate_page(uintptr_t va)
{
	uintptr_t page = va & ~(uintptr_t)(PAGE_SIZE_4KB - 1);

	kw_flush_tlb_range(this_wasm_cpu()->emulator, page, page + PAGE_SIZE_4KB);
}

void tlb_invalidate_all(void)
{
	kw_flush_tlb_all(this_wasm_cpu()->emulator);
}

struct flush_tlb_info
{
	uintptr_t root;
	uintptr_t start;
	uintptr_t end;
};

static void flush_tlb_range_func(void *data)
{
	const struct flush_tlb_info *info = data;

	/* Loading another root has emptied that CPU's already. */
	if (mm_current_root() == info->root)
		kw_flush_tlb_range(this_wasm_cpu()->emulator, info->start,
				   info->end);
}

static void flush_tlb_all_func(void *data)
{
	(void)data;
	tlb_invalidate_all();
}

void tlb_shootdown_range(uint64_t cpus, uintptr_t root, uintptr_t start,
			 uintptr_t end)
{
	struct flush_tlb_info info = { .root = root, .start = start, .end = end };

	smp_call_function_many(cpus, flush_tlb_range_func, &info, 1);
}

void tlb_shootdown_page(uint64_t cpus, uintptr_t root, uintptr_t va)
{
	uintptr_t page = va & ~(uintptr_t)(PAGE_SIZE_4KB - 1);

	tlb_shootdown_range(cpus, root, page, page + PAGE_SIZE_4KB);
}

void tlb_shootdown_all(uint64_t cpus)
{
	smp_call_function_many(cpus, flush_tlb_all_func, NULL, 1);
}

/* Code written through the kernel's pointer: decoded blocks are checked again. */
void flush_icache_range(uintptr_t start, uintptr_t end)
{
	if (start < end)
		tlb_invalidate_all();
}

uintptr_t mm_kernel_heap_start(void)
{
	return ((uintptr_t)__heap_base + PAGE_SIZE_4KB - 1) &
	       ~(uintptr_t)(PAGE_SIZE_4KB - 1);
}

size_t mm_kernel_heap_size(void)
{
	return KERNEL_HEAP_SIZE;
}

uintptr_t mm_user_va_start(void)
{
	return 0x00400000UL;
}

uintptr_t mm_user_va_end(void)
{
	return 0x0000FFFFFFFFFFFFUL;
}

/* Of the kernel's map, which only has to exist. */
int mm_pud_leaf_supported(void)
{
	return 1;
}

uint64_t *mm_kernel_map_root(void)
{
	return kernel_root;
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
	return TABLE_ENTRIES;
}

unsigned mm_root_slots(void)
{
	return TABLE_ENTRIES;
}

/* The kernel is in no program's address space: nothing to copy. */
void mm_copy_kernel_half(uint64_t *dst_root, const uint64_t *src_root)
{
	(void)dst_root;
	(void)src_root;
}

address_space_root_t mm_create_user_root(void)
{
	uintptr_t phys = page_table_frame_alloc(GFP_KERNEL);
	address_space_root_t root;

	if (!phys)
	{
		paging_oom_note("mm_create_user_root",
				paging_oom_classify_current());
		return NULL;
	}
	/* The last root that had this frame may be the one still loaded. */
	if (phys == mm_current_root())
		mm_activate((uintptr_t)kernel_root);
	root = phys_to_virt(phys);
	memset(root, 0, PAGE_SIZE_4KB);
	paging_ir0_mm_note_root_created(phys);
	return root;
}

void mm_prepare_root_activation(address_space_root_t root)
{
	(void)root;
}

void mm_va_indices(uintptr_t va, size_t idx[4])
{
	idx[0] = (va >> 39) & (TABLE_ENTRIES - 1);
	idx[1] = (va >> 30) & (TABLE_ENTRIES - 1);
	idx[2] = (va >> 21) & (TABLE_ENTRIES - 1);
	idx[3] = (va >> 12) & (TABLE_ENTRIES - 1);
}

uintptr_t mm_va_from_indices(const size_t idx[4])
{
	if (!idx)
		return 0;
	return ((uintptr_t)idx[0] << 39) | ((uintptr_t)idx[1] << 30) |
	       ((uintptr_t)idx[2] << 21) | ((uintptr_t)idx[3] << 12);
}

size_t mm_table_entries(void)
{
	return TABLE_ENTRIES;
}

uint64_t mm_large_leaf_pages(unsigned int level)
{
	return level == 1U ? (uint64_t)TABLE_ENTRIES * TABLE_ENTRIES :
			     TABLE_ENTRIES;
}

int mm_pte_present(uint64_t e)
{
	return (e & PTE_V) != 0;
}

int mm_pte_is_swap(uint64_t e)
{
	return !mm_pte_present(e) && e != 0;
}

void mm_pte_swap_decode(uint64_t e, unsigned *type, uint64_t *offset)
{
	if (type)
		*type = (unsigned)((e >> 2) & 0x3fULL);
	if (offset)
		*offset = e >> 8;
}

uint64_t mm_make_swap_pte(unsigned type, uint64_t offset)
{
	return (offset << 8) | (((uint64_t)type & 0x3fULL) << 2);
}

int mm_pte_large(uint64_t e)
{
	return mm_pte_present(e) && (e & PTE_LARGE) != 0;
}

int mm_pte_executable(uint64_t e)
{
	return (e & PTE_X) != 0;
}

/*
 * The common walker also asks this of the address of a table it has just
 * allocated, that on the machines reads as an entry does. A table entry and
 * a leaf are valid here; a page's address, with its low bits 0, is not one.
 */
uintptr_t mm_pte_phys(uint64_t e)
{
	if (!(e & PTE_V))
		return (uintptr_t)e;
	return (uintptr_t)((e & PTE_PPN_MASK) >> PTE_PPN_SHIFT << 12);
}

uint64_t mm_pte_mapping_flags(uint64_t e)
{
	static const struct
	{
		uint64_t pte;
		uint64_t flag;
	} bits[] = {
		{ PTE_V, IR0_MM_MAP_PRESENT },
		{ PTE_W, IR0_MM_MAP_WRITE },
		{ PTE_U, IR0_MM_MAP_USER },
		{ PTE_PROTNONE, IR0_MM_MAP_USER | IR0_MM_MAP_PROTNONE },
		{ PTE_G, IR0_MM_MAP_GLOBAL },
		/* No dirty tracking: never drop what cannot be proved clean. */
		{ PTE_W, IR0_MM_MAP_DIRTY },
		{ PTE_COW, IR0_MM_MAP_COW | IR0_MM_MAP_DIRTY },
		{ PTE_X, IR0_MM_MAP_EXEC },
		{ PTE_A, IR0_MM_MAP_ACCESSED },
		{ PTE_LARGE, IR0_MM_MAP_LARGE },
	};
	uint64_t flags = 0;
	size_t i;

	for (i = 0; i < sizeof(bits) / sizeof(bits[0]); i++)
	{
		if (e & bits[i].pte)
			flags |= bits[i].flag;
	}
	return flags;
}

void mm_pte_mark_cow(uint64_t *e)
{
	if (e)
		*e = (*e & ~PTE_W) | PTE_COW;
}

void mm_pte_wrprotect(uint64_t *e)
{
	if (e)
		*e &= ~PTE_W;
}

/* With A clear the next access faults, and the handler sets it. */
uint64_t mm_pte_mkyoung(uint64_t e)
{
	return e | PTE_A;
}

uint64_t mm_pte_mkold(uint64_t e)
{
	return e & ~PTE_A;
}

uint64_t mm_make_table_pte(uintptr_t phys, int user)
{
	(void)user;
	return ((uint64_t)phys >> 12 << PTE_PPN_SHIFT) | PTE_V;
}

/* A and D from the start: with one clear the emulator stops to have it set. */
uint64_t mm_make_leaf_pte(uintptr_t phys, uint64_t flags12, int exec)
{
	uint64_t e = ((uint64_t)phys >> 12 << PTE_PPN_SHIFT) | PTE_V | PTE_R |
		     PTE_A | PTE_D;

	if (flags12 & IR0_MM_MAP_LARGE)
		e |= PTE_LARGE;
	/* Not the program's to touch, so not PTE_U. */
	if (flags12 & IR0_MM_MAP_PROTNONE)
		return e | PTE_PROTNONE;
	e |= flags12 & IR0_MM_MAP_USER ? PTE_U : PTE_G;
	if (exec)
		e |= PTE_X;
	if (flags12 & IR0_MM_MAP_COW)
		e |= PTE_COW;
	else if (flags12 & IR0_MM_MAP_WRITE)
		e |= PTE_W;
	return e;
}

void mm_pte_set_user(uint64_t *e)
{
	(void)e;
}

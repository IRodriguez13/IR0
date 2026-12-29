/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - x86-64 page table entries
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: pte.c
 * Description: what the bits of an entry mean and which entry maps an
 *              address. Numbers only: nothing here touches the MMU.
 */

#include <ir0/tlb.h>
#include <asm/pgtable.h>

#include <stddef.h>
#include <stdint.h>

/* Match <ir0/paging.h> leaf/table descriptor bits (x86-64 4K). */
#define X86_PTE_PRESENT   0x1ULL
#define X86_PTE_RW        0x2ULL
#define X86_PTE_USER      0x4ULL
#define X86_PTE_PWT       0x8ULL
#define X86_PTE_PCD       0x10ULL
#define X86_PTE_LARGE     0x80ULL
/*
 * A PROT_NONE page: not present for the CPU, the kernel's own copies to and
 * from the program included, with its frame (Linux _PAGE_PROTNONE).
 */
#define X86_PTE_PROTNONE  0x800ULL
#define X86_PTE_NX        (1ULL << 63)
#define X86_PTE_PFN_MASK  0x000FFFFFFFFFF000ULL
#define X86_INDEX_MASK    0x1FFUL

void mm_va_indices(uintptr_t va, size_t idx[4])
{
	idx[0] = ((uint64_t)va >> 39) & X86_INDEX_MASK;
	idx[1] = ((uint64_t)va >> 30) & X86_INDEX_MASK;
	idx[2] = ((uint64_t)va >> 21) & X86_INDEX_MASK;
	idx[3] = ((uint64_t)va >> 12) & X86_INDEX_MASK;
}

size_t mm_table_entries(void)
{
	return 512;
}

uint64_t mm_large_leaf_pages(unsigned int level)
{
	if (level == 1U)
		return 512ULL * 512ULL;
	return 512;
}

uintptr_t mm_va_from_indices(const size_t idx[4])
{
	if (!idx)
		return 0;
	return ((uintptr_t)idx[0] << 39) | ((uintptr_t)idx[1] << 30) |
	       ((uintptr_t)idx[2] << 21) | ((uintptr_t)idx[3] << 12);
}

int mm_pte_present(uint64_t e)
{
	return (e & (X86_PTE_PRESENT | X86_PTE_PROTNONE)) != 0;
}

int mm_pte_is_swap(uint64_t e)
{
	return !mm_pte_present(e) && e != 0;
}

/* A swap entry: the type in bits 1 to 5, the offset from bit 12 on. */
void mm_pte_swap_decode(uint64_t e, unsigned *type, uint64_t *offset)
{
	if (type)
		*type = (unsigned)(e >> 1 & 0x1fULL);
	if (offset)
		*offset = e >> 12;
}

uint64_t mm_make_swap_pte(unsigned type, uint64_t offset)
{
	return (uint64_t)(type & 0x1fU) << 1 | offset << 12;
}

int mm_pte_large(uint64_t e)
{
	return mm_pte_present(e) && ((e & X86_PTE_LARGE) != 0);
}

int mm_pte_executable(uint64_t e)
{
	return (e & X86_PTE_NX) == 0;
}

uintptr_t mm_pte_phys(uint64_t e)
{
	return (uintptr_t)(e & X86_PTE_PFN_MASK);
}

uint64_t mm_pte_mapping_flags(uint64_t e)
{
	uint64_t flags = e & 0x3FFULL;

	if (mm_pte_executable(e))
		flags |= IR0_MM_MAP_EXEC;
	if (e & X86_PTE_PROTNONE)
		flags |= IR0_MM_MAP_PRESENT | IR0_MM_MAP_USER | IR0_MM_MAP_PROTNONE;
	return flags;
}

void mm_pte_mark_cow(uint64_t *e)
{
	if (e)
		*e = (*e & ~(IR0_MM_MAP_WRITE | IR0_MM_MAP_GLOBAL)) |
		     IR0_MM_MAP_COW;
}

void mm_pte_wrprotect(uint64_t *e)
{
	if (e)
		*e &= ~(uint64_t)IR0_MM_MAP_WRITE;
}

uint64_t mm_pte_mkyoung(uint64_t e)
{
	return e | IR0_MM_MAP_ACCESSED;
}

uint64_t mm_pte_mkold(uint64_t e)
{
	return e & ~(uint64_t)IR0_MM_MAP_ACCESSED;
}

uint64_t mm_make_table_pte(uintptr_t phys, int user)
{
	uint64_t e = ((uint64_t)phys & X86_PTE_PFN_MASK) | X86_PTE_PRESENT | X86_PTE_RW;

	if (user)
		e |= X86_PTE_USER;
	return e;
}

/*
 * IR0_MM_MAP_WRITECOMBINE selects PAT slot 1, write-combining in the
 * layout x86_cpu_init_pat() programs (Linux _PAGE_CACHE_MODE_WC is PWT
 * alone); the software bit itself never reaches the PTE.
 */
uint64_t mm_make_leaf_pte(uintptr_t phys, uint64_t flags12, int exec)
{
	uint64_t e = ((uint64_t)phys & X86_PTE_PFN_MASK) |
		     (flags12 & 0xFFFULL & ~IR0_MM_MAP_WRITECOMBINE) |
		     X86_PTE_PRESENT;

	if (flags12 & IR0_MM_MAP_WRITECOMBINE)
		e = (e & ~X86_PTE_PCD) | X86_PTE_PWT;

	if (!exec)
		e |= X86_PTE_NX;
	if (flags12 & IR0_MM_MAP_PROTNONE)
		e = (e & ~(X86_PTE_PRESENT | X86_PTE_USER | X86_PTE_RW)) | X86_PTE_NX;
	return e;
}

void mm_pte_set_user(uint64_t *e)
{
	if (e)
		*e |= X86_PTE_USER;
}

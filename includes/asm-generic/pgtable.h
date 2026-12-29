/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: pgtable.h
 * Description: ISA MM layout + PTE/translation facades (portable paging).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/mm.h>
#include <ir0/platform_resource.h>

/* ISA-neutral mapping policy passed between common MM and the backend. */
#define IR0_MM_MAP_PRESENT       (1ULL << 0)
#define IR0_MM_MAP_WRITE         (1ULL << 1)
#define IR0_MM_MAP_USER          (1ULL << 2)
#define IR0_MM_MAP_WRITETHROUGH  (1ULL << 3)
#define IR0_MM_MAP_NOCACHE       (1ULL << 4)
#define IR0_MM_MAP_ACCESSED      (1ULL << 5)
#define IR0_MM_MAP_DIRTY         (1ULL << 6)
#define IR0_MM_MAP_LARGE         (1ULL << 7)
#define IR0_MM_MAP_GLOBAL        (1ULL << 8)
#define IR0_MM_MAP_COW           (1ULL << 9)
/*
 * Write-combining memory for framebuffers (Linux pgprot_writecombine): the
 * backend picks a non-cacheable, bufferable type (ARM64 Normal-NC). Backends
 * without such a type keep their default encoding.
 */
#define IR0_MM_MAP_WRITECOMBINE  (1ULL << 10)
/*
 * PROT_NONE user page (Linux _PAGE_PROTNONE): the leaf keeps its frame and
 * stays present for the kernel's bookkeeping, but the program cannot read,
 * write or execute it, nor the kernel for it (<asm/uaccess.h>). The backend
 * encodes it so and reports it back as IR0_MM_MAP_USER | IR0_MM_MAP_PROTNONE, so fork, unmap
 * and exit treat it as the process page it is.
 */
#define IR0_MM_MAP_PROTNONE      (1ULL << 11)
#define IR0_MM_MAP_EXEC          (1ULL << 52)

/* Kernel heap region supplied by the active architecture memory layout. */
uintptr_t mm_kernel_heap_start(void);
size_t mm_kernel_heap_size(void);

/* Inclusive userspace virtual-address window for the selected ISA policy. */
uintptr_t mm_user_va_start(void);
uintptr_t mm_user_va_end(void);

/* Whether a level-1 (1 GiB) leaf can map the direct map (Linux gbpages). */
int mm_pud_leaf_supported(void);

/*
 * Boot-identity pointer to the root table whose kernel half holds the
 * direct map (x86-64: the boot PML4, shared into every mm; ARM64: the
 * TTBR1 root). mm_kernel_map_enable() makes the CPU walk it.
 */
uint64_t *mm_kernel_map_root(void);
/*
 * The table every root reaches kernel addresses through, from the kernel
 * half once the direct map is up (x86-64: the pinned kernel PML4, whose
 * kernel slots every root copies; ARM64: TTBR1). NULL: none to extend.
 */
uint64_t *mm_kernel_half_root(void);
/*
 * Where the kernel reaches the page at @phys while the direct map is being
 * built: the boot identity on bare metal.
 */
uint64_t *mm_early_table(uintptr_t phys);
void mm_kernel_map_enable(void);

/*
 * Translation-table indices from the root level to the leaf-table level.
 * The selected ISA backend defines how the virtual address is decomposed.
 */
void mm_va_indices(uintptr_t va, size_t idx[4]);

/* Translation-table geometry used by common walkers. */
size_t mm_table_entries(void);
uint64_t mm_large_leaf_pages(unsigned int level);
uintptr_t mm_va_from_indices(const size_t idx[4]);

int mm_pte_present(uint64_t e);
int mm_pte_large(uint64_t e);
int mm_pte_executable(uint64_t e);
int mm_pte_is_swap(uint64_t e);
void mm_pte_swap_decode(uint64_t e, unsigned *type, uint64_t *offset);
uint64_t mm_make_swap_pte(unsigned type, uint64_t offset);
uintptr_t mm_pte_phys(uint64_t e);
uint64_t mm_pte_mapping_flags(uint64_t e);
void mm_pte_mark_cow(uint64_t *e);
/* No more writes through *@e, every other bit kept (Linux pte_wrprotect()). */
void mm_pte_wrprotect(uint64_t *e);
/* Leaf @e with its accessed bit set, or clear (Linux pte_mkyoung(), pte_mkold()). */
uint64_t mm_pte_mkyoung(uint64_t e);
uint64_t mm_pte_mkold(uint64_t e);

/*
 * One read of *@e that the compiler neither splits nor repeats (Linux
 * ptep_get()): another CPU may change the entry under a read mmap_lock. An
 * aligned 64-bit load is single-copy atomic on every supported ISA.
 */
static inline uint64_t ptep_get(const uint64_t *e)
{
	return *(const volatile uint64_t *)e;
}

/*
 * Portable leaf predicates (Linux pte_present/pte_write/...). Common code must
 * use these instead of testing raw descriptor bits: IR0_MM_MAP_* values only
 * coincide with hardware bits on x86-64.
 */
static inline int pte_present(uint64_t e)
{
	return mm_pte_present(e);
}

static inline int pte_user(uint64_t e)
{
	return mm_pte_present(e) &&
	       (mm_pte_mapping_flags(e) & IR0_MM_MAP_USER) != 0;
}

static inline int pte_write(uint64_t e)
{
	return (mm_pte_mapping_flags(e) & IR0_MM_MAP_WRITE) != 0;
}

static inline int pte_cow(uint64_t e)
{
	return (mm_pte_mapping_flags(e) & IR0_MM_MAP_COW) != 0;
}

/* Accessed since the bit was last cleared. */
static inline int pte_young(uint64_t e)
{
	return (mm_pte_mapping_flags(e) & IR0_MM_MAP_ACCESSED) != 0;
}

static inline int pte_protnone(uint64_t e)
{
	return mm_pte_present(e) &&
	       (mm_pte_mapping_flags(e) & IR0_MM_MAP_PROTNONE) != 0;
}

/*
 * A page of the process: accessible to it, or PROT_NONE. The x86_64 low
 * user window also holds supervisor identity leaves of kernel memory; for
 * a process those are holes, and nobody may act on their frame for it.
 */
static inline int pte_user_page(uint64_t e)
{
	return pte_user(e) || pte_protnone(e);
}

uint64_t mm_make_table_pte(uintptr_t phys, int user);
uint64_t mm_make_leaf_pte(uintptr_t phys, uint64_t flags12, int exec);
void mm_pte_set_user(uint64_t *e);

/*
 * Create an empty process translation root with the supervisor mappings that
 * the selected ISA requires while a task is running on that root.  The common
 * process lifecycle owns the resulting root; descriptor layout and bootstrap
 * mappings remain an ISA backend responsibility.
 *
 * A backend that cannot yet provide isolated process roots must return NULL.
 * Callers treat that as allocation failure rather than reusing a global root.
 */
address_space_root_t mm_create_user_root(void);

/* Retire a root returned by mm_create_user_root() after common unmap work. */
void mm_destroy_user_root(address_space_root_t root);

/* Prepare ISA-private shared mappings before a root becomes current. */
void mm_prepare_root_activation(address_space_root_t root);

/* Install board/ISA-owned supervisor MMIO mappings in a process root. */

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: paging_uaccess.c
 * Description: Kernel copies to and from user memory through the page tables, breaking COW like a write fault.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/copy_user.h>
#include <ir0/mm_alloc.h>
#include <ir0/tlb_sync.h>
#include <ir0/pmm.h>
#include <string.h>
#include <ir0/paging.h>
#include <mm/paging/paging_internal.h>
#include <mm/fault/page_fault_internal.h>
#include "user_va.h"

/*
 * Copy or zero user memory via mapped physical frames. Process address-space root may omit
 * PMM identity (Linux-like holes); switch to the pinned boot address-space root for PA
 * access (same as paging_copy_phys_page / paging_zero_phys_page).
 */

/*
 * Give the COW page at @vaddr a private copy of its shared frame, mapped
 * writable or read-only. Kernel writes via PA identity must not touch a
 * RO+COW shared frame (that bypasses hardware WP and corrupts the sibling
 * mm), and mprotect without PROT_WRITE must stop a later write from copying.
 */
int paging_cow_unshare(address_space_root_t root, uintptr_t vaddr, int writable)
{
	uintptr_t page = vaddr & (uintptr_t)PAGE_FRAME_MASK;
	uint64_t *pte;
	uint64_t entry;
	uintptr_t old_phys;
	uintptr_t new_phys;
	uint64_t map_flags;

	if (!root)
		return -1;
	pte = paging_get_pte(root, page);
	if (!pte || !pte_present(*pte) || !pte_cow(*pte) || !pte_user(*pte))
	{
		return -1;
	}
	entry = *pte;
	old_phys = mm_pte_phys(entry);
	new_phys = mm_alloc_frame(MM_ALLOC_ATOMIC);
	if (!new_phys)
	{
		return -1;
	}
	/*
	 * Always a copy, never the shared frame promoted in place: its other
	 * users may be in an mm this lock says nothing about. The entry keeps
	 * its reference to the old frame until the new one is mapped.
	 */
	paging_copy_phys_page(new_phys, old_phys);
	map_flags = mm_pte_mapping_flags(entry) | PAGE_USER;
	map_flags &= ~(PAGE_COW | PAGE_GLOBAL | PAGE_RW);
	if (writable)
		map_flags |= PAGE_RW;
	if (mm_pte_executable(entry))
		map_flags |= PAGE_EXEC;
	if (map_page_in_directory(root, page, new_phys, map_flags) != 0)
	{
		pmm_free_frame(new_phys);
		return -1;
	}
	if (map_flags & PAGE_EXEC)
		paging_sync_icache_user(root, page, PAGE_SIZE_4KB);
	return 0;
}

/*
 * Lock the mm @root belongs to, so a page stays mapped while it is copied.
 * NULL when it is not the caller's: an image execve builds or a child that
 * has not run, which no other task touches.
 */
static mm_struct_t *uaccess_lock(address_space_root_t root)
{
	process_t *p = process_get_current();

	if (!p || !p->mm || process_pgd(p) != root)
		return NULL;
	mmap_write_lock(p->mm);
	return p->mm;
}

static void uaccess_unlock(mm_struct_t *mm)
{
	if (mm)
		mmap_write_unlock(mm);
}

static int paging_resolve_user_page(address_space_root_t root, uintptr_t page,
				     int write, uintptr_t *phys_out)
{
	process_t *cur;
	uint64_t *pte;

	if (!root || !phys_out)
		return -1;
	pte = paging_get_pte(root, page);
	/*
	 * A page of current's that nothing touched yet is faulted in as the
	 * user access would (Linux uaccess fixup): a lazy anonymous VMA page
	 * or a heap or stack hole.
	 */
	cur = process_get_current();
	if ((!pte || !pte_user_page(*pte)) && cur &&
	    root == process_pgd(cur) &&
	    pf_fault_in_user(cur, page, write) == 0)
		pte = paging_get_pte(root, page);
	/*
	 * Only user-accessible leaves count: the low user VA window also holds
	 * supervisor identity pages (x86_64 keyboard ring), and a syscall must
	 * not read or write them on behalf of userspace.
	 */
	if (!pte || !pte_user(*pte) || pte_protnone(*pte))
		return -1;
	/*
	 * A write needs a page the process could write itself: writable, or
	 * COW (broken here like a write fault). Read-only pages, including
	 * image pages a fork shares without COW, fail like Linux uaccess.
	 */
	if (write && !pte_write(*pte))
	{
		if (paging_cow_unshare(root, page, 1) != 0)
			return -1;
		pte = paging_get_pte(root, page);
		if (!pte || !mm_pte_present(*pte) || !pte_write(*pte))
			return -1;
	}
	*phys_out = paging_entry_pfn(*pte);
	return 0;
}

int copy_to_user_mm(address_space_root_t root, uintptr_t dst, const void *src,
		    size_t n)
{
    const uint8_t *s = src;

    if (n == 0)
        return 0;
    if (!root || !src || !mm_user_va_ok(dst, n))
        return -EFAULT;

    while (n > 0)
    {
        uintptr_t page = dst & (uintptr_t)PAGE_FRAME_MASK;
        uintptr_t phys;
        size_t off;
        size_t chunk;
        mm_struct_t *mm;

        mm = uaccess_lock(root);
        if (paging_resolve_user_page(root, page, 1, &phys) != 0)
        {
            uaccess_unlock(mm);
            return -EFAULT;
        }
        off = dst & (uintptr_t)PAGE_OFFSET_MASK;
        chunk = (size_t)(PAGE_SIZE_4KB - off);
        if (chunk > n)
            chunk = n;

        memcpy((char *)phys_to_virt(phys) + off, s, chunk);
        uaccess_unlock(mm);
        dst += chunk;
        s += chunk;
        n -= chunk;
    }

    return 0;
}

int copy_from_user_mm(address_space_root_t root, uintptr_t src, void *dst,
		      size_t n)
{
    uint8_t *d = dst;

    if (n == 0)
        return 0;
    if (!root || !dst || !mm_user_va_ok(src, n))
        return -EFAULT;

    while (n > 0)
    {
        uintptr_t page = src & (uintptr_t)PAGE_FRAME_MASK;
        uintptr_t phys;
        size_t off;
        size_t chunk;
        mm_struct_t *mm;

        mm = uaccess_lock(root);
        if (paging_resolve_user_page(root, page, 0, &phys) != 0)
        {
            uaccess_unlock(mm);
            return -EFAULT;
        }
        off = src & (uintptr_t)PAGE_OFFSET_MASK;
        chunk = (size_t)(PAGE_SIZE_4KB - off);
        if (chunk > n)
            chunk = n;

        memcpy(d, (const char *)phys_to_virt(phys) + off, chunk);
        uaccess_unlock(mm);
        src += chunk;
        d += chunk;
        n -= chunk;
    }

    return 0;
}

int clear_user_mm(address_space_root_t root, uintptr_t dst, size_t n)
{
    if (n == 0)
        return 0;
    if (!root || !mm_user_va_ok(dst, n))
        return -EFAULT;

    while (n > 0)
    {
        uintptr_t page = dst & (uintptr_t)PAGE_FRAME_MASK;
        uintptr_t phys;
        size_t off;
        size_t chunk;
        mm_struct_t *mm;

        mm = uaccess_lock(root);
        if (paging_resolve_user_page(root, page, 1, &phys) != 0)
        {
            uaccess_unlock(mm);
            return -EFAULT;
        }
        off = dst & (uintptr_t)PAGE_OFFSET_MASK;
        chunk = (size_t)(PAGE_SIZE_4KB - off);
        if (chunk > n)
            chunk = n;

        memset((char *)phys_to_virt(phys) + off, 0, chunk);
        uaccess_unlock(mm);
        dst += chunk;
        n -= chunk;
    }

    return 0;
}


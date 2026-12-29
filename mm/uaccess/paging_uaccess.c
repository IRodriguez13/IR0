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

#include <ir0/atomic.h>
#include <ir0/copy_user.h>
#include <ir0/mm_alloc.h>
#include <ir0/tlb_sync.h>
#include <ir0/pmm.h>
#include <ir0/mman.h>
#include <ir0/mm_struct.h>
#include <ir0/oom.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/vma.h>
#include <string.h>
#include <ir0/paging.h>
#include <mm/paging/paging_internal.h>
#include <mm/fault/page_fault_internal.h>
#include "user_va.h"

/*
 * How often a copy tries again after it ran out of memory; each try waits
 * at least a tick. The caller may hold a lock the task being killed for its
 * memory needs to end, so the copy gives up in the end.
 */
#define UACCESS_OOM_TRIES 2000U

/* Copy or zero user memory through the direct map of the mapped frames. */

/*
 * Give the page at @vaddr a private copy of its frame, mapped writable or
 * read-only; unless @any, only a COW page. Kernel writes via PA identity
 * must not touch a RO+COW shared frame (that bypasses hardware WP and
 * corrupts the sibling mm), and mprotect without PROT_WRITE must stop a
 * later write from copying.
 */
static int paging_unshare(address_space_root_t root, uintptr_t vaddr,
			  int writable, int any)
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
	if (!pte || !pte_present(*pte) || (!any && !pte_cow(*pte)) ||
	    !pte_user(*pte))
	{
		return -1;
	}
	entry = *pte;
	old_phys = mm_pte_phys(entry);
	new_phys = mm_alloc_frame(GFP_NOWAIT);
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

int paging_cow_unshare(address_space_root_t root, uintptr_t vaddr, int writable)
{
	return paging_unshare(root, vaddr, writable, 0);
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
	mmap_read_lock(p->mm);
	return p->mm;
}

static void uaccess_unlock(mm_struct_t *mm)
{
	if (mm)
		mmap_read_unlock(mm);
}

/*
 * Whether @pte maps a page the process itself could access this way. Only
 * user-accessible leaves count: a syscall touches nothing else on its behalf.
 */
static int uaccess_pte_ok(const uint64_t *pte, int write)
{
	return pte && pte_user(*pte) && !pte_protnone(*pte) &&
	       (!write || pte_write(*pte));
}

/*
 * The frame of @page in @phys_out for a copy. A page the caller may access but
 * that is not there yet, or is shared copy-on-write, is faulted in as its own
 * access would (Linux fixup_user_fault()); that may wait for I/O. -ENOMEM
 * when there was no frame for it, -EFAULT when the access is not allowed.
 */
static int paging_resolve_user_page(address_space_root_t root, uintptr_t page,
				     int write, uintptr_t *phys_out)
{
	process_t *cur = process_get_current();
	uint64_t *pte;

	if (!root || !phys_out)
		return -EFAULT;
	/*
	 * As the access of the program itself, it runs again until the page is
	 * there: reclaim may take it before it is looked at.
	 */
	for (;;)
	{
		int result;

		/* The OOM killer took its pages: what is there now is not its data. */
		if (cur && cur->mm && root == process_pgd(cur) && cur->mm->oom_reaped)
			return -EFAULT;
		pte = paging_get_pte(root, page);
		if (uaccess_pte_ok(pte, write))
			break;
		if (!cur || root != process_pgd(cur))
		{
			if (!write || paging_cow_unshare(root, page, 1) != 0 ||
			    !uaccess_pte_ok(paging_get_pte(root, page), write))
				return -EFAULT;
			continue;
		}
		result = handle_mm_fault(cur, page, write ? PF_ACCESS_WRITE : 0);
		if (result != PF_DONE)
			return result == PF_OOM ? -ENOMEM : -EFAULT;
		if (fatal_signal_pending(cur))
			return -EFAULT;
	}
	/* As the program's own access would. */
	ptep_set_young(pte);
	*phys_out = paging_entry_pfn(*pte);
	return 0;
}

/*
 * paging_resolve_user_page(), and @mm's page_table_lock held on success when
 * @mm is given: mmap_lock is only read, so another thread's fault could
 * replace the frame (copy-on-write) while it is copied. The entry is looked
 * at again under the lock; changed meanwhile, the page is resolved again.
 */
static int uaccess_page_lock(mm_struct_t *mm, address_space_root_t root, uintptr_t page,
			     int write, uintptr_t *phys_out)
{
	for (;;)
	{
		const uint64_t *pte;
		int rc = paging_resolve_user_page(root, page, write, phys_out);

		if (rc != 0 || !mm)
			return rc;
		mutex_lock(&mm->page_table_lock);
		pte = paging_get_pte(root, page);
		if (uaccess_pte_ok(pte, write) && paging_entry_pfn(*pte) == *phys_out)
			return 0;
		mutex_unlock(&mm->page_table_lock);
	}
}

/*
 * The frame of @page in @phys_out, to stay until uaccess_put_page(*@mm_out).
 * With no memory for it, reclaim as the program's own access would, with
 * mmap_lock released: the pages to free may be this task's.
 */
static int uaccess_get_page(address_space_root_t root, uintptr_t page, int write,
			    uintptr_t *phys_out, mm_struct_t **mm_out)
{
	process_t *cur = process_get_current();
	unsigned int tries;

	for (tries = 0; tries < UACCESS_OOM_TRIES; tries++)
	{
		int rc;

		*mm_out = uaccess_lock(root);
		rc = uaccess_page_lock(*mm_out, root, page, write, phys_out);
		if (rc == 0)
			return 0;
		uaccess_unlock(*mm_out);
		if (rc != -ENOMEM || fatal_signal_pending(cur) ||
		    oom_handle_alloc_failure(cur, "user copy") != 0)
			break;
	}
	return -EFAULT;
}

static void uaccess_put_page(mm_struct_t *mm)
{
	if (mm)
		mutex_unlock(&mm->page_table_lock);
	uaccess_unlock(mm);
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

        if (uaccess_get_page(root, page, 1, &phys, &mm) != 0)
            return -EFAULT;
        off = dst & (uintptr_t)PAGE_OFFSET_MASK;
        chunk = (size_t)(PAGE_SIZE_4KB - off);
        if (chunk > n)
            chunk = n;

        memcpy((char *)phys_to_virt(phys) + off, s, chunk);
        uaccess_put_page(mm);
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

        if (uaccess_get_page(root, page, 0, &phys, &mm) != 0)
            return -EFAULT;
        off = src & (uintptr_t)PAGE_OFFSET_MASK;
        chunk = (size_t)(PAGE_SIZE_4KB - off);
        if (chunk > n)
            chunk = n;

        memcpy(d, (const char *)phys_to_virt(phys) + off, chunk);
        uaccess_put_page(mm);
        src += chunk;
        d += chunk;
        n -= chunk;
    }

    return 0;
}

int cmpxchg_user_mm(address_space_root_t root, uintptr_t uaddr, uint32_t *old,
		    uint32_t new_value)
{
	uintptr_t phys;
	uint32_t *word;
	mm_struct_t *mm;

	if (!root || (uaddr & (sizeof(*word) - 1)) ||
	    !mm_user_va_ok(uaddr, sizeof(*word)))
		return -EFAULT;
	if (uaccess_get_page(root, uaddr & (uintptr_t)PAGE_FRAME_MASK, 1, &phys,
			     &mm) != 0)
		return -EFAULT;
	word = (uint32_t *)((char *)phys_to_virt(phys) +
			    (uaddr & (uintptr_t)PAGE_OFFSET_MASK));
	*old = cmpxchg(word, *old, new_value);
	uaccess_put_page(mm);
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

        if (uaccess_get_page(root, page, 1, &phys, &mm) != 0)
            return -EFAULT;
        off = dst & (uintptr_t)PAGE_OFFSET_MASK;
        chunk = (size_t)(PAGE_SIZE_4KB - off);
        if (chunk > n)
            chunk = n;

        memset((char *)phys_to_virt(phys) + off, 0, chunk);
        uaccess_put_page(mm);
        dst += chunk;
        n -= chunk;
    }

    return 0;
}


/*
 * Whether @vma allows the access (Linux check_vma_flags()). FOLL_FORCE
 * writes a private mapping without PROT_WRITE and reads one without
 * PROT_READ, as a debugger does.
 */
static int access_vma_ok(const struct mmap_region *vma, unsigned int gup_flags)
{
	if (gup_flags & FOLL_WRITE)
		return (vma->prot & PROT_WRITE) ||
		       ((gup_flags & FOLL_FORCE) && !(vma->flags & MAP_SHARED));
	return vma->prot != PROT_NONE || (gup_flags & FOLL_FORCE);
}

/*
 * The frame of @page in @t for the access (Linux __get_user_pages()):
 * faulted in as @t's own access would be, and a forced write gets a private
 * copy that stays read-only. 1 when reclaim took it meanwhile and it is to be
 * asked for again; -1. mmap_lock of @t held.
 */
static int access_resolve_page(process_t *t, const struct mmap_region *vma,
			       uintptr_t page, int write, uintptr_t *phys)
{
	address_space_root_t root = process_pgd(t);
	int writable = (vma->prot & PROT_WRITE) != 0;
	uint64_t *pte = paging_get_pte(root, page);

	if (!pte || !pte_user_page(*pte) || pte_protnone(*pte))
	{
		if (handle_mm_fault(t, page, write && writable ?
					     PF_ACCESS_WRITE : 0) != PF_DONE)
			return -1;
		pte = paging_get_pte(root, page);
	}
	if (write && pte && !pte_write(*pte))
	{
		int ret;

		if (writable)
			ret = handle_mm_fault(t, page, PF_ACCESS_WRITE) != PF_DONE;
		else
		{
			mutex_lock(&t->mm->page_table_lock);
			ret = paging_unshare(root, page, 0, 1);
			mutex_unlock(&t->mm->page_table_lock);
		}
		if (ret != 0)
			return -1;
		pte = paging_get_pte(root, page);
	}
	if (!pte || !pte_user_page(*pte))
		return 1;
	*phys = paging_entry_pfn(*pte);
	return 0;
}

int access_process_vm(process_t *t, uintptr_t addr, void *buf, size_t len,
		      unsigned int gup_flags)
{
	int write = (gup_flags & FOLL_WRITE) != 0;
	uint8_t *b = buf;
	size_t done = 0;

	if (!t || !t->mm || !buf || len == 0 || len > INT32_MAX ||
	    !mm_user_va_ok(addr, len))
		return 0;
	mmap_read_lock(t->mm);
	while (done < len)
	{
		uintptr_t va = addr + done;
		uintptr_t page = va & (uintptr_t)PAGE_FRAME_MASK;
		size_t off = va & (uintptr_t)PAGE_OFFSET_MASK;
		size_t chunk = PAGE_SIZE_4KB - off;
		struct mmap_region *vma = find_vma(t, va);
		const uint64_t *pte;
		uintptr_t phys;
		char *kva;
		int rc;

		if (chunk > len - done)
			chunk = len - done;
		if (!vma || !access_vma_ok(vma, gup_flags))
			break;
		rc = access_resolve_page(t, vma, page, write, &phys);
		if (rc > 0)
			continue;
		if (rc < 0)
			break;
		/* As uaccess_page_lock(): the frame stays while it is copied. */
		mutex_lock(&t->mm->page_table_lock);
		pte = paging_get_pte(process_pgd(t), page);
		if (!pte || !pte_user_page(*pte) || paging_entry_pfn(*pte) != phys)
		{
			mutex_unlock(&t->mm->page_table_lock);
			continue;
		}
		kva = (char *)phys_to_virt(phys) + off;
		if (write)
		{
			memcpy(kva, b + done, chunk);
			/* A breakpoint in code: the CPU must fetch it. */
			if (vma->prot & PROT_EXEC)
				paging_sync_icache_user(process_pgd(t), va, chunk);
		}
		else
			memcpy(b + done, kva, chunk);
		mutex_unlock(&t->mm->page_table_lock);
		done += chunk;
	}
	mmap_read_unlock(t->mm);
	return (int)done;
}

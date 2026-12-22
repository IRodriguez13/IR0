/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: mincore.c
 * Description: mincore(2) (Linux mm/mincore.c): which pages of a range are
 *              in memory. A page counts when this process maps it; a page
 *              of a file it has not mapped yet reads as absent even if
 *              the file's cache holds it.
 */

#include "mm_syscalls.h"
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/mm_struct.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/vma.h>

#define MINCORE_PAGE_MASK ((uintptr_t)PAGE_SIZE_4KB - 1)
/* Pages looked at per mmap_lock hold; the vector is copied out after. */
#define MINCORE_BATCH 64

/*
 * Fill @out with the state of @n pages from @start of @p, under its
 * mmap_lock. -ENOMEM when one of them is not mapped.
 */
static int mincore_batch(process_t *p, uintptr_t start, size_t n,
			 unsigned char *out)
{
	size_t i;
	int ret = 0;

	mmap_write_lock(p->mm);
	for (i = 0; i < n; i++)
	{
		uintptr_t va = start + i * PAGE_SIZE_4KB;
		const uint64_t *pte;

		if (!find_vma(p, va))
		{
			ret = -ENOMEM;
			break;
		}
		pte = paging_get_pte(process_pgd(p), va);
		out[i] = pte && pte_user_page(*pte) ? 1 : 0;
	}
	mmap_write_unlock(p->mm);
	return ret;
}

int sys_mincore(void *addr, size_t len, unsigned char *vec)
{
	process_t *p = process_get_current();
	uintptr_t start = (uintptr_t)addr;
	unsigned char buf[MINCORE_BATCH];
	size_t pages;
	size_t done;

	if (start & MINCORE_PAGE_MASK)
		return -EINVAL;
	if (!access_ok(addr, len))
		return -ENOMEM;
	pages = len / PAGE_SIZE_4KB + ((len & MINCORE_PAGE_MASK) != 0);
	if (pages == 0)
		return 0;
	if (!p->mm)
		return -ENOMEM;
	for (done = 0; done < pages;)
	{
		size_t n = pages - done < MINCORE_BATCH ? pages - done :
							   MINCORE_BATCH;
		int ret = mincore_batch(p, start + done * PAGE_SIZE_4KB, n, buf);

		if (ret)
			return ret;
		if (copy_to_user(vec + done, buf, n))
			return -EFAULT;
		done += n;
	}
	return 0;
}

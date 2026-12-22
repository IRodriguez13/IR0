/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: mlock.c
 * Description: mlock(2), mlock2(2), munlock(2), mlockall(2) and
 *              munlockall(2) (Linux mm/mlock.c). A locked mapping is
 *              faulted in whole and swap leaves its pages alone; what one
 *              process locks is bounded by RLIMIT_MEMLOCK unless it has
 *              CAP_IPC_LOCK.
 */

#include "mm_syscalls.h"
#include <mm/mmap.h>
#include <ir0/capability.h>
#include <ir0/errno.h>
#include <ir0/mm_struct.h>
#include <ir0/mman.h>
#include <ir0/process.h>
#include <ir0/vma.h>
#include <linux/resource.h>

#define MLOCK_PAGE_MASK ((uintptr_t)PAGE_SIZE_4KB - 1)
#define MLOCK_BITS (VMA_LOCKED | VMA_LOCKONFAULT)
#define MLOCKALL_VALID (MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT)

/* Linux can_do_mlock(). */
static int mlock_allowed(const process_t *p)
{
	return p->rlimits[RLIMIT_MEMLOCK].rlim_cur != 0 ||
	       capable(CAP_IPC_LOCK);
}

/* Would @pages more locked pages pass RLIMIT_MEMLOCK? */
static int mlock_within_limit(const process_t *p, uint64_t pages)
{
	return pages <= p->rlimits[RLIMIT_MEMLOCK].rlim_cur / PAGE_SIZE_4KB ||
	       capable(CAP_IPC_LOCK);
}

/* Pages of @p's mappings: locked ones outside [start, end), or all. */
static uint64_t mlock_count_pages(process_t *p, uintptr_t start, uintptr_t end,
				  int locked_only)
{
	const struct mmap_region *vma;
	uint64_t bytes = 0;

	for (vma = process_mmap_list(p); vma; vma = vma->next)
	{
		uintptr_t a = (uintptr_t)vma->addr;
		uintptr_t b = vma_end(vma);

		if (locked_only && !(vma->vm_flags & VMA_LOCKED))
			continue;
		bytes += b - a;
		if (a < start)
			a = start;
		if (b > end)
			b = end;
		if (locked_only && a < b)
			bytes -= b - a;
	}
	return bytes / PAGE_SIZE_4KB;
}

/* Is all of [start, end) mapped? */
static int mlock_range_mapped(process_t *p, uintptr_t start, uintptr_t end)
{
	uintptr_t va;

	for (va = start; va < end;)
	{
		struct mmap_region *vma = find_vma(p, va);

		if (!vma)
			return 0;
		va = vma_end(vma);
	}
	return 1;
}

/*
 * Fault in the locked pages of [start, end) (Linux __mm_populate()): what
 * can be accessed, written ahead for a private writable mapping so no copy
 * comes later. Failures leave pages to be faulted when used.
 */
static void mlock_populate(process_t *p, uintptr_t start, uintptr_t end)
{
	uintptr_t va;

	for (va = start; va < end;)
	{
		struct mmap_region *vma = find_vma(p, va);
		uintptr_t stop;

		if (!vma)
			break;
		stop = vma_end(vma) < end ? vma_end(vma) : end;
		if ((vma->vm_flags & VMA_LOCKED) &&
		    !(vma->vm_flags & (VMA_LOCKONFAULT | VMA_PFNMAP)) &&
		    vma->prot != PROT_NONE)
			(void)mm_populate(p, va, stop,
					  (vma->prot & PROT_WRITE) &&
						  !(vma->flags & MAP_SHARED));
		va = stop;
	}
}

/* Linux do_mlock() and do_munlock(): @lock is the VMA_* bits to leave. */
static int mlock_range(uintptr_t addr, size_t len, unsigned int lock)
{
	process_t *p = process_get_current();
	uintptr_t start = addr & ~MLOCK_PAGE_MASK;
	uint64_t span = (uint64_t)len + (addr & MLOCK_PAGE_MASK);
	uintptr_t end;
	int ret = 0;

	if (lock && !mlock_allowed(p))
		return -EPERM;
	span = (span + MLOCK_PAGE_MASK) & ~(uint64_t)MLOCK_PAGE_MASK;
	end = start + span;
	if (span < len || end < start)
		return -EINVAL;
	if (end == start)
		return 0;
	if (!p->mm)
		return -ENOMEM;
	mmap_write_lock(p->mm);
	if (lock && !mlock_within_limit(p, mlock_count_pages(p, start, end, 1) +
						   span / PAGE_SIZE_4KB))
		ret = -ENOMEM;
	else if (!mlock_range_mapped(p, start, end))
		ret = -ENOMEM;
	else
		ret = mm_vma_set_flags(p, start, end, lock, MLOCK_BITS & ~lock);
	if (ret == 0 && lock)
		mlock_populate(p, start, end);
	mmap_write_unlock(p->mm);
	return ret;
}

int sys_mlock(const void *addr, size_t len)
{
	return mlock_range((uintptr_t)addr, len, VMA_LOCKED);
}

int sys_mlock2(const void *addr, size_t len, int flags)
{
	if (flags & ~MLOCK_ONFAULT)
		return -EINVAL;
	return mlock_range((uintptr_t)addr, len,
			   VMA_LOCKED |
				   ((flags & MLOCK_ONFAULT) ? VMA_LOCKONFAULT : 0));
}

int sys_munlock(const void *addr, size_t len)
{
	return mlock_range((uintptr_t)addr, len, 0);
}

/* Lock every mapping now with @lock, and (@future) every one to come. */
static int mlock_all(unsigned int lock, int current, int future)
{
	process_t *p = process_get_current();
	int ret = 0;

	if (!p->mm)
		return 0;
	mmap_write_lock(p->mm);
	if (current && lock &&
	    !mlock_within_limit(p, mlock_count_pages(p, 0, 0, 0)))
		ret = -ENOMEM;
	else
	{
		p->mm->def_flags = (p->mm->def_flags & ~MLOCK_BITS) |
				   (future ? lock : 0);
		if (current)
			ret = mm_vma_set_flags(p, 0, UINTPTR_MAX, lock,
					       MLOCK_BITS & ~lock);
		if (ret == 0 && current && lock)
			mlock_populate(p, 0, UINTPTR_MAX);
	}
	mmap_write_unlock(p->mm);
	return ret;
}

int sys_mlockall(int flags)
{
	unsigned int lock = VMA_LOCKED |
			    ((flags & MCL_ONFAULT) ? VMA_LOCKONFAULT : 0);

	if (!flags || (flags & ~MLOCKALL_VALID) || flags == MCL_ONFAULT)
		return -EINVAL;
	if (!mlock_allowed(process_get_current()))
		return -EPERM;
	return mlock_all(lock, (flags & MCL_CURRENT) != 0,
			 (flags & MCL_FUTURE) != 0);
}

int sys_munlockall(void)
{
	return mlock_all(0, 1, 0);
}

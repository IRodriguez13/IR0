/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: map_sys.c
 * Description: mmap(2), munmap(2) and mprotect(2) for anonymous, framebuffer, memfd and private file mappings.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <mm/map_sys.h>
#include <mm/va_search.h>
#include <mm/fault/page_fault_internal.h>
#include <mm/mm_syscalls_internal.h>
#include <config.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/ktm/checkpoint.h>
#include <ir0/mman.h>
#include <ir0/mm_struct.h>
#include <ir0/open_flags.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/shmem.h>
#include <ir0/tlb_sync.h>
#include <ir0/vma.h>
#include <string.h>

/*
 * Whether [@start, @start + @len) holds a region, the heap, the stack or a
 * page mapped outside all of them (the exec image, the vDSO).
 */
static int mm_range_in_use(uintptr_t start, size_t len)
{
	process_t *p = process_get_current();
	uintptr_t va;

	if (process_user_va_range_overlaps(p, start, len))
		return 1;
	for (va = start; va < start + len; va += PAGE_SIZE_4KB)
	{
		if (is_page_mapped_in_directory(process_pgd(p), va, NULL) == 1)
			return 1;
	}
	return 0;
}

/*
 * Pick the address of a new mapping of @len bytes: MAP_FIXED takes @addr
 * (replacing what is there), a usable hint is honoured, else the top-down
 * search decides. 0 and the address in @out, or -errno.
 */
static int mm_mmap_place(void *addr, size_t len, int flags, uintptr_t *out)
{
	uintptr_t hint = (uintptr_t)addr;

	if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE))
	{
		if (!addr || (hint & (PAGE_SIZE_4KB - 1)) != 0)
			return -EINVAL;
		if (!mm_user_range_mappable(hint, len))
			return -ENOMEM;
		if ((flags & MAP_FIXED_NOREPLACE) && mm_range_in_use(hint, len))
			return -EEXIST;
		if (mm_unmap_range(hint, hint + len) != 0)
			return -ENOMEM;
		*out = hint;
		return 0;
	}
	hint = (hint + PAGE_SIZE_4KB - 1) & ~(uintptr_t)(PAGE_SIZE_4KB - 1);
	if (addr && hint >= USER_MMAP_START &&
	    hint + len >= hint && hint + len <= USER_MMAP_END &&
	    mm_user_range_mappable(hint, len) && !mm_range_in_use(hint, len))
	{
		*out = hint;
		return 0;
	}
	*out = mm_pick_free_va_topdown(process_get_current(),
				       process_pgd(process_get_current()), len);
	return *out ? 0 : -ENOMEM;
}

/*
 * What the access mode of @file allows (Linux do_mmap()): read access always,
 * write access for a shared PROT_WRITE mapping, which a shared mapping of a
 * read-only file cannot become later either. 0 with the flags in @vm_flags,
 * or -errno.
 */
static int mm_mmap_access(const struct file *file, int prot, int flags,
			  unsigned int *vm_flags)
{
	int acc = file->flags & IR0_O_ACCMODE;

	if ((flags & MAP_TYPE) != MAP_PRIVATE && acc != IR0_O_RDWR)
	{
		if ((prot & PROT_WRITE) && acc != IR0_O_WRONLY)
			return -EACCES;
		*vm_flags |= VMA_NOMAYWRITE;
	}
	if (acc == IR0_O_WRONLY)
		return -EACCES;
	return file->op->mmap ? 0 : -ENODEV;
}

/* Fault in what MAP_POPULATE and MAP_LOCKED ask for, as far as it goes. */
static void mm_populate(uintptr_t start, size_t len, int prot, int flags)
{
	int write = (prot & PROT_WRITE) && (flags & MAP_TYPE) == MAP_PRIVATE;
	uintptr_t va;

	for (va = start; va < start + len; va += PAGE_SIZE_4KB)
	{
		if (handle_mm_fault(process_get_current(), va,
				    write ? PF_ACCESS_WRITE : 0) != PF_DONE)
			return;
	}
}

long mm_mmap_region(struct file *file, uintptr_t addr, size_t len, int prot,
		    int flags, uint64_t pgoff)
{
	process_t *p = process_get_current();
	struct mmap_region *vma;
	unsigned int vm_flags = 0;
	uintptr_t va = 0;
	int ret;

	if (file)
	{
		ret = mm_mmap_access(file, prot, flags, &vm_flags);
		if (ret != 0)
			return ret;
	}
	/* Linux accountable_mapping(), shmem_acct_size(). */
	if (((flags & MAP_TYPE) == MAP_PRIVATE ? (prot & PROT_WRITE) : !file) &&
	    !(flags & MAP_NORESERVE) && !mm_enough_memory(len / PAGE_SIZE_4KB))
		return -ENOMEM;
	vma = kcalloc(1, sizeof(*vma));
	if (!vma)
		return -ENOMEM;
	ret = mm_mmap_place((void *)addr, len, flags, &va);
	if (ret != 0)
	{
		kfree(vma);
		return ret;
	}
	vma->addr = (void *)va;
	vma->hint_addr = (void *)addr;
	vma->length = len;
	vma->prot = prot;
	vma->flags = flags;
	vma->vm_flags = vm_flags;
	vma->pgoff = pgoff;
	if (file)
	{
		vma->file = get_file(file);
		ret = file->op->mmap(file, vma);
	}
	else if ((flags & MAP_TYPE) != MAP_PRIVATE)
	{
		ret = shmem_zero_setup(vma);
	}
	if (ret != 0)
	{
		if (vma->file)
			fput(vma->file);
		kfree(vma);
		return ret;
	}
	vma->next = process_mmap_list(p);
	process_mm_set_mmap_list(p, vma);
	KTM_CHECKPOINT(KTM_CP_MM_MAP);
	if ((flags & (MAP_POPULATE | MAP_LOCKED)) && prot != PROT_NONE)
		mm_populate(va, len, prot, flags);
	return (long)va;
}

void *mm_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
	struct file *file __free(fput) = NULL;
	int type = flags & MAP_TYPE;
	size_t len;

	if (!process_get_current())
		return SYSCALL_PTR_ERR(ESRCH);
	/*
	 * Linux sys_mmap() checks the offset alignment, then ksys_mmap_pgoff()
	 * looks the fd up: both come before do_mmap() checks length and flags.
	 */
	if (offset % PAGE_SIZE_4KB != 0)
		return SYSCALL_PTR_ERR(EINVAL);
	if (!(flags & MAP_ANONYMOUS))
	{
		/* An O_PATH descriptor maps nothing (Linux: EBADF). */
		file = fget(fd);
		if (!file || (file->flags & IR0_O_PATH))
			return SYSCALL_PTR_ERR(EBADF);
	}
	if (length == 0)
		return SYSCALL_PTR_ERR(EINVAL);
	/* A length the address space cannot hold is ENOMEM. */
	if (length > USER_MMAP_END - USER_MMAP_START)
		return SYSCALL_PTR_ERR(ENOMEM);
	len = (length + PAGE_SIZE_4KB - 1) & ~(size_t)(PAGE_SIZE_4KB - 1);
	if (type != MAP_PRIVATE && type != MAP_SHARED &&
	    (type != MAP_SHARED_VALIDATE || !file))
		return SYSCALL_PTR_ERR(EINVAL);
	if ((uint64_t)offset / PAGE_SIZE_4KB + len / PAGE_SIZE_4KB >
	    UINT64_MAX / PAGE_SIZE_4KB)
		return SYSCALL_PTR_ERR(EOVERFLOW);
	prot &= PROT_READ | PROT_WRITE | PROT_EXEC;
	return (void *)mm_mmap_region(file, (uintptr_t)addr, len, prot, flags,
				      file ? (uint64_t)offset / PAGE_SIZE_4KB : 0);
}

/*
 * msync(2) (Linux mm/msync.c): write back the shared file mappings in
 * [addr, addr + len) for MS_SYNC. The pages are the file for every reader, so
 * MS_ASYNC has nothing to do. A range with unmapped pages is ENOMEM.
 */
int mm_msync(void *addr, size_t len, int flags)
{
	uintptr_t start = (uintptr_t)addr;
	uintptr_t end;
	uintptr_t va;
	int unmapped = 0;
	int ret = 0;

	if (!process_get_current())
		return -ESRCH;
	if (flags & ~(MS_ASYNC | MS_INVALIDATE | MS_SYNC))
		return -EINVAL;
	if (start & (PAGE_SIZE_4KB - 1))
		return -EINVAL;
	if ((flags & MS_ASYNC) && (flags & MS_SYNC))
		return -EINVAL;
	if (len > SIZE_MAX - (PAGE_SIZE_4KB - 1))
		return -ENOMEM;
	len = (len + PAGE_SIZE_4KB - 1) & ~(size_t)(PAGE_SIZE_4KB - 1);
	end = start + len;
	if (end < start)
		return -ENOMEM;
	if (end == start)
		return 0;
	if (!mm_user_range_mappable(start, len))
		return -ENOMEM;

	for (va = start; va < end;)
	{
		struct mmap_region *mr = find_vma(process_get_current(), va);

		if (!mr)
		{
			if (!process_user_va_range_overlaps(process_get_current(), va,
							    PAGE_SIZE_4KB) &&
			    is_page_mapped_in_directory(process_pgd(process_get_current()),
							va, NULL) != 1)
				unmapped = 1;
			va += PAGE_SIZE_4KB;
			continue;
		}
		if ((flags & MS_SYNC) && (mr->flags & MAP_SHARED) && mr->file &&
		    mr->file->op->fsync)
			ret = mr->file->op->fsync(mr->file);
		if (ret != 0)
			return ret;
		va = (uintptr_t)mr->addr + mr->length;
	}
	return unmapped ? -ENOMEM : 0;
}

int mm_munmap(void *addr, size_t length)
{
  uintptr_t start_page;
  uintptr_t end_page;
  size_t aligned_length;

  if (!process_get_current())
    return -ESRCH;
  /* Linux __vm_munmap(): the address must be page-aligned. */
  if (!addr || length == 0 || ((uintptr_t)addr & (PAGE_SIZE_4KB - 1)) != 0)
    return -EINVAL;

  if (length > SIZE_MAX - (PAGE_SIZE_4KB - 1))
    return -EINVAL;

  /* Round the length up to whole pages. */
  start_page = (uintptr_t)addr & (uintptr_t)PAGE_FRAME_MASK;
  aligned_length = (length + PAGE_SIZE_4KB - 1) & (size_t)PAGE_FRAME_MASK;
  if (start_page > UINTPTR_MAX - aligned_length)
    return -EINVAL;
  end_page = start_page + aligned_length;

  /* Linux: munmap outside the user address space is EINVAL. */
  if (!mm_user_range_mappable(start_page, aligned_length))
    return -EINVAL;

  paging_ir0_mm_checkpoint("munmap-before", (int32_t)process_get_pid());

  /*
   * Linux munmap(2): any page of the user range goes, VMA or not (ELF
   * image pages are not in the mmap list), and a range with no mapping
   * at all is not an error. A region that sticks out is split.
   */
  if (mm_unmap_range(start_page, end_page) != 0)
    return -ENOMEM;

  KTM_CHECKPOINT(KTM_CP_MM_UNMAP);
  paging_ir0_mm_checkpoint("munmap-after",
			   (int32_t)process_get_current()->task.pid);
  return 0;
}

/*
 * End of the mapping of @p that holds @va: a VMA (returned in @vma), an
 * exec image segment, the heap, the stack, or a page mapped outside all of
 * them (the vDSO). 0 when @va lies in a hole.
 */
uintptr_t mm_mapping_end(process_t *p, uintptr_t va, struct mmap_region **vma)
{
	struct mmap_region *mr = find_vma(p, va);
	uintptr_t lo;
	uintptr_t hi;
	unsigned int i;

	*vma = mr;
	if (mr)
		return (uintptr_t)mr->addr +
		       ((mr->length + PAGE_SIZE_4KB - 1) & PAGE_FRAME_MASK);
	if (p->mm)
	{
		for (i = 0; i < p->mm->image.nr_segs; i++)
		{
			lo = (uintptr_t)p->mm->image.segs[i].start & PAGE_FRAME_MASK;
			hi = ((uintptr_t)p->mm->image.segs[i].end + PAGE_SIZE_4KB - 1) &
			     PAGE_FRAME_MASK;
			if (va >= lo && va < hi)
				return hi;
		}
	}
	lo = (uintptr_t)process_heap_start(p) & PAGE_FRAME_MASK;
	hi = ((uintptr_t)process_heap_end(p) + PAGE_SIZE_4KB - 1) & PAGE_FRAME_MASK;
	if (va >= lo && va < hi)
		return hi;
	lo = (uintptr_t)process_stack_start(p);
	hi = lo + (uintptr_t)process_stack_size(p);
	if (va >= lo && va < hi)
		return hi;
	if (is_page_mapped_in_directory(process_pgd(p), va, NULL) == 1)
		return va + PAGE_SIZE_4KB;
	return 0;
}

/*
 * mprotect(2), Linux do_mprotect_pkey(): the range may span several
 * mappings, which are split and merged again as their protections change.
 * The mappings are walked in address order; the first hole is ENOMEM and
 * PROT_WRITE on a shared mapping of a read-only file is EACCES (no
 * VM_MAYWRITE). Pages not faulted in yet take the new protection from the
 * VMA.
 */
int mm_mprotect(void *addr, size_t len, int prot)
{
  process_t *p = process_get_current();
  uintptr_t range_start = (uintptr_t)addr;
  uintptr_t range_end;
  uintptr_t va;
  address_space_root_t root;
  uint64_t map_flags;

  if (!p)
    return -ESRCH;
  if ((range_start & (PAGE_SIZE_4KB - 1)) != 0)
    return -EINVAL;
  if (len == 0)
    return 0;
  if (len > SIZE_MAX - (PAGE_SIZE_4KB - 1))
    return -ENOMEM;
  len = (len + PAGE_SIZE_4KB - 1) & (size_t)PAGE_FRAME_MASK;
  range_end = range_start + len;
  if (range_end <= range_start)
    return -ENOMEM;
  if ((prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC | PROT_SEM)) != 0)
    return -EINVAL;
  prot &= ~PROT_SEM;

  /* Linux: mprotect outside the user address space is ENOMEM. */
  if (!mm_user_range_mappable(range_start, len))
    return -ENOMEM;

  for (va = range_start; va < range_end;)
  {
    struct mmap_region *vma;
    uintptr_t next = mm_mapping_end(p, va, &vma);

    if (next == 0)
      return -ENOMEM;
    if (vma && (vma->vm_flags & VMA_NOMAYWRITE) && (prot & PROT_WRITE))
      return -EACCES;
    va = next;
  }

  if (mm_apply_vma_prot(range_start, range_end, prot) != 0)
    return -ENOMEM;

  root = process_pgd(p);
  map_flags = PAGE_USER;
  if (prot & PROT_WRITE)
    map_flags |= PAGE_RW;
  if (prot & PROT_EXEC)
    map_flags |= PAGE_EXEC;
  /* Keep the frame, deny every user access (Linux PAGE_NONE). */
  if (prot == PROT_NONE)
    map_flags |= PAGE_PROTNONE;

  for (uintptr_t page = range_start; page < range_end; page += PAGE_SIZE_4KB)
  {
    uint64_t *pte;
    uint64_t phys;
    uint64_t page_flags = map_flags;
    struct mmap_region *vma;

    pte = paging_get_pte(root, page);
    /* A page not faulted in yet takes the VMA protection at its fault. */
    if (!pte || !pte_user_page(*pte))
      continue;

    phys = mm_pte_phys(*pte);
    /*
     * Keep the software COW bit and the hardware access bits. A shared
     * frame must stay read-only even when mprotect asks for PROT_WRITE;
     * clearing PAGE_COW here would make the next store write through the
     * parent's frame instead of copying it. Without PROT_WRITE the bit goes:
     * a store must fault and uaccess must fail, not copy the page.
     */
    page_flags |= mm_pte_mapping_flags(*pte) & (PAGE_DIRTY | PAGE_ACCESSED);
    if (prot & PROT_WRITE)
      page_flags |= mm_pte_mapping_flags(*pte) & PAGE_COW;
    /*
     * A frame fork() shares read-only (image text, RELRO, .rodata) still
     * belongs to the other process too: PROT_WRITE makes it copy-on-write,
     * never writable in place (Linux do_wp_page). MAP_SHARED pages are
     * shared on purpose and stay writable.
     */
    vma = find_vma(p, page);
    if (!vma || !(vma->flags & MAP_SHARED))
    {
      if ((page_flags & PAGE_RW) && pmm_frame_refcount(phys) > 1)
        page_flags |= PAGE_COW;
    }
    else if (vma->vm_ops && vma->vm_ops->page_mkwrite && !pte_write(*pte))
    {
      /* The first store tells the file (Linux vma_wants_writenotify()). */
      page_flags &= ~PAGE_RW;
    }
    if ((page_flags & PAGE_COW) && (page_flags & PAGE_RW))
      page_flags &= ~PAGE_RW;
    if (map_page_in_directory(root, page, phys, page_flags) != 0)
      return -ENOMEM;
    mm_tlb_sync_page(root, (uintptr_t)page);
  }

  /* Code made executable: Linux __sync_icache_dcache() on set_pte_at(). */
  if (prot & PROT_EXEC)
    paging_sync_icache_user(root, range_start, len);
  return 0;
}

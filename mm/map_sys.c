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
#include <mm/fault/page_fault_internal.h>
#include <mm/mm_syscalls_internal.h>
#include <config.h>
#include <ir0/capability.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/inode.h>
#include <ir0/kmem.h>
#include <ir0/ktm/checkpoint.h>
#include <ir0/mman.h>
#include <ir0/mm_alloc.h>
#include <ir0/mm_struct.h>
#include <ir0/mutex.h>
#include <ir0/open_flags.h>
#include <ir0/page.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/shmem.h>
#include <ir0/tlb_sync.h>
#include <ir0/vma.h>
#include <string.h>

/* Linux vm.mmap_min_addr: lower addresses are for CAP_SYS_RAWIO only. */
#define MMAP_MIN_ADDR 0x10000UL

/*
 * Linux cap_mmap_addr(): may the caller place a mapping at @addr? Unlike
 * Linux, nobody may at page 0 (mm_user_va_start()).
 */
static int mm_mmap_addr_allowed(uintptr_t addr)
{
	return addr >= MMAP_MIN_ADDR || (addr != 0 && capable(CAP_SYS_RAWIO));
}

/*
 * Pick the address of a new mapping of @len bytes: MAP_FIXED takes @addr
 * (replacing what is there), a usable hint is honoured, else the top-down
 * search decides. 0 and the address in @out, or -errno.
 */
static int mm_mmap_place(process_t *p, uintptr_t addr, size_t len, int flags,
			 uintptr_t *out)
{
	uintptr_t hint = addr & ~(uintptr_t)(PAGE_SIZE_4KB - 1);

	if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE))
	{
		if (hint != addr)
			return -EINVAL;
		if (hint && !mm_user_range_mappable(p, hint, len))
			return -ENOMEM;
		if (!mm_mmap_addr_allowed(hint))
			return -EPERM;
		if ((flags & MAP_FIXED_NOREPLACE) &&
		    process_user_va_range_overlaps(p, hint, len))
			return -EEXIST;
		if (mm_unmap_range(p, hint, hint + len) != 0)
			return -ENOMEM;
		*out = hint;
		return 0;
	}
	/* Linux round_hint_to_min(). */
	if (hint && hint < MMAP_MIN_ADDR)
		hint = MMAP_MIN_ADDR;
	if (hint && hint + len >= hint && hint + len <= USER_MMAP_END &&
	    mm_user_range_mappable(p, hint, len) &&
	    !process_user_va_range_overlaps(p, hint, len))
	{
		*out = hint;
		return 0;
	}
	*out = mm_pick_free_va_topdown(p, len);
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
	const struct vfs_file *vf = file_vfs(file);
	int acc = file->flags & IR0_O_ACCMODE;

	if ((flags & MAP_TYPE) != MAP_PRIVATE && acc != IR0_O_RDWR)
	{
		if ((prot & PROT_WRITE) && acc != IR0_O_WRONLY)
			return -EACCES;
		*vm_flags |= VMA_NOMAYWRITE;
	}
	if (acc == IR0_O_WRONLY)
		return -EACCES;
	if ((flags & MAP_TYPE) != MAP_PRIVATE && (prot & PROT_WRITE) && vf &&
	    vf->inode && (vf->inode->i_state & I_SWAPFILE))
		return -ETXTBSY;
	return file->op->mmap ? 0 : -ENODEV;
}

int mm_populate(process_t *p, uintptr_t start, uintptr_t end, int write)
{
	uintptr_t va;

	for (va = start; va < end; va += PAGE_SIZE_4KB)
	{
		const uint64_t *pte = paging_get_pte(process_pgd(p), va);

		/* One mapped around an earlier one, say. */
		if (pte && pte_user_page(*pte) && (!write || pte_write(*pte)))
			continue;
		if (handle_mm_fault(p, va, write ? PF_ACCESS_WRITE : 0) != PF_DONE)
			return -EFAULT;
	}
	return 0;
}

long mm_mmap_region(process_t *p, struct file *file, uintptr_t addr, size_t len,
		    int prot, int flags, uint64_t pgoff)
{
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
	/* Linux do_mmap(): mlockall(MCL_FUTURE) and MAP_LOCKED lock it. */
	if (p->mm)
		vm_flags |= p->mm->def_flags;
	if (flags & MAP_LOCKED)
		vm_flags |= VMA_LOCKED;
	/* Linux accountable_mapping(), shmem_acct_size(). */
	if (((flags & MAP_TYPE) == MAP_PRIVATE ? (prot & PROT_WRITE) : !file) &&
	    !(flags & MAP_NORESERVE) && !mm_enough_memory(len / PAGE_SIZE_4KB))
		return -ENOMEM;
	vma = kcalloc(1, sizeof(*vma));
	if (!vma)
		return -ENOMEM;
	ret = mm_mmap_place(p, addr, len, flags, &va);
	if (ret != 0)
	{
		kfree(vma);
		return ret;
	}
	vma->addr = (void *)va;
	vma->length = len;
	vma->prot = prot;
	vma->flags = flags & (MAP_TYPE | MAP_ANONYMOUS);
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
	vma_link(p->mm, vma);
	vma_merge(p->mm, va, va + len);
	KTM_CHECKPOINT(KTM_CP_MM_MAP);
	if (((flags & MAP_POPULATE) || ((vm_flags & VMA_LOCKED) &&
					  !(vm_flags & VMA_LOCKONFAULT))) &&
	    prot != PROT_NONE)
		(void)mm_populate(p, va, va + len, (prot & PROT_WRITE) &&
				  (flags & MAP_TYPE) == MAP_PRIVATE);
	return (long)va;
}

static DEFINE_MUTEX(special_mapping_lock);

static int special_mapping_fault(struct mmap_region *vma, uint64_t pgoff,
				 unsigned int flags, uintptr_t *phys)
{
	const struct vm_special_mapping *sm = vma->vm_private_data;

	(void)flags;
	if (pgoff >= sm->npages)
		return -EFAULT;
	*phys = sm->pages[pgoff];
	pmm_frame_get(*phys);
	return 0;
}

static const char *special_mapping_name(const struct mmap_region *vma)
{
	return ((const struct vm_special_mapping *)vma->vm_private_data)->name;
}

static const struct vm_operations special_mapping_vmops = {
	.fault = special_mapping_fault,
	.name = special_mapping_name,
};

/* The frames of @sm, made from its data the first time. */
static int special_mapping_pages(struct vm_special_mapping *sm)
{
	size_t npages = (sm->len + PAGE_SIZE_4KB - 1) / PAGE_SIZE_4KB;
	uintptr_t *pages;
	size_t i;
	int ret = 0;

	mutex_lock(&special_mapping_lock);
	if (sm->pages)
		goto out;
	pages = kcalloc(npages, sizeof(*pages));
	if (!pages)
	{
		ret = -ENOMEM;
		goto out;
	}
	for (i = 0; i < npages; i++)
	{
		size_t off = i * PAGE_SIZE_4KB;
		size_t n = sm->len - off < PAGE_SIZE_4KB ? sm->len - off : PAGE_SIZE_4KB;
		uint8_t *va;

		pages[i] = mm_alloc_frame(GFP_KERNEL);
		if (!pages[i])
			break;
		va = phys_to_virt(pages[i]);
		memcpy(va, (const uint8_t *)sm->data + off, n);
		memset(va + n, 0, PAGE_SIZE_4KB - n);
	}
	if (i < npages)
	{
		while (i--)
			pmm_frame_put(pages[i]);
		kfree(pages);
		ret = -ENOMEM;
		goto out;
	}
	sm->npages = npages;
	sm->pages = pages;
out:
	mutex_unlock(&special_mapping_lock);
	return ret;
}

int install_special_mapping(process_t *p, uintptr_t start, int prot,
			    struct vm_special_mapping *sm)
{
	struct mmap_region *vma;
	uintptr_t va;
	int ret;

	ret = special_mapping_pages(sm);
	if (ret != 0)
		return ret;
	vma = kcalloc(1, sizeof(*vma));
	if (!vma)
		return -ENOMEM;
	mmap_write_lock(p->mm);
	ret = mm_mmap_place(p, start, sm->npages * PAGE_SIZE_4KB, MAP_FIXED, &va);
	if (ret == 0)
	{
		vma->addr = (void *)va;
		vma->length = sm->npages * PAGE_SIZE_4KB;
		vma->prot = prot;
		vma->flags = MAP_PRIVATE;
		vma->vm_ops = &special_mapping_vmops;
		vma->vm_private_data = sm;
		vma->mapping = sm;
		vma_link(p->mm, vma);
	}
	mmap_write_unlock(p->mm);
	if (ret != 0)
		kfree(vma);
	return ret;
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
	return (void *)mm_mmap_region(process_get_current(), file,
				      (uintptr_t)addr, len, prot, flags,
				      file ? (uint64_t)offset / PAGE_SIZE_4KB : 0);
}

/* Is [@start, @start + @len) free mmap space of @p? */
static int mm_va_free(process_t *p, uintptr_t start, size_t len)
{
	return start + len >= start && start + len <= USER_MMAP_END &&
	       mm_user_range_mappable(p, start, len) &&
	       !process_user_va_range_overlaps(p, start, len);
}

/* Grow the region that ends at @end by @delta bytes after it. */
static void mm_vma_grow(process_t *p, uintptr_t end, size_t delta)
{
	struct mmap_region *vma = find_vma(p, end - 1);

	vma_set_length(vma, vma->length + delta);
	vma_merge(p->mm, end, end + delta);
}

long mm_mremap(uintptr_t addr, size_t old_len, size_t new_len, int flags,
	       uintptr_t new_addr)
{
	process_t *p = process_get_current();
	struct mmap_region *vma;
	int ret;

	if (!p)
		return -ESRCH;
	if ((flags & ~(MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP)) ||
	    (addr & (PAGE_SIZE_4KB - 1)))
		return -EINVAL;
	if ((flags & (MREMAP_FIXED | MREMAP_DONTUNMAP)) &&
	    !(flags & MREMAP_MAYMOVE))
		return -EINVAL;
	if ((flags & MREMAP_DONTUNMAP) && old_len != new_len)
		return -EINVAL;
	if (old_len > USER_MMAP_END || new_len > USER_MMAP_END)
		return -EINVAL;
	old_len = (old_len + PAGE_SIZE_4KB - 1) & ~(size_t)(PAGE_SIZE_4KB - 1);
	new_len = (new_len + PAGE_SIZE_4KB - 1) & ~(size_t)(PAGE_SIZE_4KB - 1);
	/* An old_len of 0 copies a shared mapping on Linux: not supported. */
	if (!new_len || !old_len)
		return -EINVAL;
	if (flags & MREMAP_FIXED)
	{
		if ((new_addr & (PAGE_SIZE_4KB - 1)) ||
		    !mm_user_range_mappable(p, new_addr, new_len) ||
		    (new_addr < addr + old_len && addr < new_addr + new_len))
			return -EINVAL;
		if (!mm_mmap_addr_allowed(new_addr))
			return -EPERM;
	}
	vma = mm_user_range_mappable(p, addr, old_len) ? find_vma(p, addr) : NULL;
	if (!vma || addr + old_len > vma_end(vma))
		return -EFAULT;
	if (new_len > old_len)
	{
		if (vma->vm_flags & VMA_PFNMAP)
			return -EFAULT;
		/* Linux vma_to_resize(): the growth is charged like mmap(2). */
		if ((vma->flags & MAP_TYPE) == MAP_PRIVATE &&
		    (vma->prot & PROT_WRITE) &&
		    !mm_enough_memory((new_len - old_len) / PAGE_SIZE_4KB))
			return -ENOMEM;
	}
	if (!(flags & (MREMAP_FIXED | MREMAP_DONTUNMAP)))
	{
		if (new_len <= old_len)
		{
			ret = mm_unmap_range(p, addr + new_len, addr + old_len);
			return ret ? ret : (long)addr;
		}
		if (addr + old_len == vma_end(vma) &&
		    mm_va_free(p, addr + old_len, new_len - old_len))
		{
			mm_vma_grow(p, addr + old_len, new_len - old_len);
			return (long)addr;
		}
		if (!(flags & MREMAP_MAYMOVE))
			return -ENOMEM;
	}
	/* Only MREMAP_FIXED says where; otherwise a free place is found. */
	if (flags & MREMAP_FIXED)
	{
		if (mm_unmap_range(p, new_addr, new_addr + new_len) != 0)
			return -ENOMEM;
	}
	else
	{
		new_addr = mm_pick_free_va_topdown(p, new_len);
		if (!new_addr)
			return -ENOMEM;
	}
	if (new_len < old_len)
	{
		ret = mm_unmap_range(p, addr + new_len, addr + old_len);
		if (ret)
			return ret;
		old_len = new_len;
	}
	ret = mm_move_range(p, addr, old_len, new_addr,
			    (flags & MREMAP_DONTUNMAP) != 0);
	if (ret)
		return ret;
	if (new_len > old_len)
		mm_vma_grow(p, new_addr + old_len, new_len - old_len);
	return (long)new_addr;
}

/*
 * msync(2) (Linux mm/msync.c): write back the shared file mappings in
 * [addr, addr + len) for MS_SYNC. The pages are the file for every reader, so
 * MS_ASYNC has nothing to do. A range with unmapped pages is ENOMEM. Takes
 * mmap_lock, and not around the write: that takes those of who maps the file.
 */
int mm_msync(void *addr, size_t len, int flags)
{
	uintptr_t start = (uintptr_t)addr;
	uintptr_t end;
	uintptr_t va;
	mm_struct_t *mm;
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
	if (!mm_user_range_mappable(process_get_current(), start, len))
		return -ENOMEM;

	mm = process_get_current()->mm;
	mmap_write_lock(mm);
	for (va = start; va < end;)
	{
		struct mmap_region *mr = find_vma(process_get_current(), va);
		struct file *file;

		if (!mr)
		{
			unmapped = 1;
			va += PAGE_SIZE_4KB;
			continue;
		}
		va = (uintptr_t)mr->addr + mr->length;
		if (!(flags & MS_SYNC) || !(mr->flags & MAP_SHARED) || !mr->file ||
		    !mr->file->op->fsync)
			continue;
		file = get_file(mr->file);
		mmap_write_unlock(mm);
		ret = file->op->fsync(file);
		fput(file);
		if (ret != 0)
			return ret;
		mmap_write_lock(mm);
	}
	mmap_write_unlock(mm);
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
  if (!mm_user_range_mappable(process_get_current(), start_page, aligned_length))
    return -EINVAL;

  paging_ir0_mm_checkpoint("munmap-before", (int32_t)process_get_pid());

  /*
   * A range with no mapping at all is not an error (Linux munmap(2)). A
   * region that sticks out is split.
   */
  if (mm_unmap_range(process_get_current(), start_page, end_page) != 0)
    return -ENOMEM;

  KTM_CHECKPOINT(KTM_CP_MM_UNMAP);
  paging_ir0_mm_checkpoint("munmap-after",
			   (int32_t)process_get_current()->task.pid);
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
  uintptr_t changed_start = 0;
  uintptr_t changed_end = 0;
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
  if (!mm_user_range_mappable(p, range_start, len))
    return -ENOMEM;

  for (va = range_start; va < range_end;)
  {
    struct mmap_region *vma = find_vma(p, va);

    if (!vma)
      return -ENOMEM;
    if ((vma->vm_flags & VMA_NOMAYWRITE) && (prot & PROT_WRITE))
      return -EACCES;
    va = vma_end(vma);
  }

  if (mm_apply_vma_prot(p, range_start, range_end, prot) != 0)
    return -ENOMEM;

  root = process_pgd(p);
  /* PROT_NONE keeps the frame and denies every access (Linux PAGE_NONE). */
  map_flags = prot_leaf_flags(prot);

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
    if (!(vma->flags & MAP_SHARED))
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
    {
      mm_tlb_sync_range(root, changed_start, changed_end);
      return -ENOMEM;
    }
    if (changed_start == changed_end)
      changed_start = page;
    changed_end = page + PAGE_SIZE_4KB;
  }
  /* Linux change_protection(): one flush for every entry changed. */
  mm_tlb_sync_range(root, changed_start, changed_end);

  /* Code made executable: Linux __sync_icache_dcache() on set_pte_at(). */
  if (prot & PROT_EXEC)
    paging_sync_icache_user(root, range_start, len);
  return 0;
}

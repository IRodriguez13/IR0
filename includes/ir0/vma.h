/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: vma.h
 * Description: One user mapping and the operations of what it maps.
 */

#pragma once

#include <ir0/mempolicy.h>
#include <ir0/mman.h>
#include <ir0/paging.h>
#include <ir0/rbtree.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

struct file;
struct mm_struct;
struct mmap_region;
struct process;

/* mmap_region.vm_flags (Linux vm_flags). */
#define VMA_NOMAYWRITE	0x01u /* shared map of a read-only fd: no PROT_WRITE */
#define VMA_DONTCOPY	0x02u /* MADV_DONTFORK: fork(2) leaves it out */
#define VMA_WIPEONFORK	0x04u /* MADV_WIPEONFORK: the child gets it empty */
#define VMA_DONTDUMP	0x08u /* MADV_DONTDUMP: no core dump contents */
#define VMA_SEQ_READ	0x10u /* MADV_SEQUENTIAL */
#define VMA_RAND_READ	0x20u /* MADV_RANDOM */
#define VMA_PFNMAP	0x40u /* device memory, mapped whole at mmap(2) */
#define VMA_LOCKED	0x80u /* mlock(2): its pages stay in memory */
#define VMA_LOCKONFAULT	0x100u /* MLOCK_ONFAULT: locked as they come */
#define VMA_WAS_WRITABLE 0x200u /* private file map: may hold pages of its own */

/* vm_operations.fault: only a page that is there already, without sleeping. */
#define VMA_FAULT_CACHED 0x1u

/*
 * What a mapping does (Linux struct vm_operations_struct). All run with
 * mmap_lock held and may sleep, but not take an inode's lock: write(2) takes
 * mmap_lock inside it. @pgoff is the page of the object, not of the mapping.
 */
struct vm_operations
{
	/* One region more maps the object (split, fork), or one fewer. */
	void (*open)(struct mmap_region *vma);
	void (*close)(struct mmap_region *vma);
	/*
	 * The frame of page @pgoff, with a reference for the page table entry:
	 * 0, -ENOMEM, -EAGAIN when VMA_FAULT_CACHED found none, or another
	 * error for SIGBUS (past the end of the object).
	 */
	int (*fault)(struct mmap_region *vma, uint64_t pgoff, unsigned int flags,
		     uintptr_t *phys);
	/*
	 * A shared page is about to be written for the first time through this
	 * entry. Without it shared pages are writable from the start.
	 */
	int (*page_mkwrite)(struct mmap_region *vma, uint64_t pgoff);
	/* madvise(MADV_REMOVE): the pages read as zeros from now on. */
	int (*punch)(struct mmap_region *vma, uint64_t pgoff, size_t npages);
	/*
	 * Reclaim. Whether page @pgoff of the object is the one in frame @phys and
	 * the object can give it again: its entry can go. And then: free those of
	 * the @npages from @pgoff on that nobody has, how many went. can_unmap
	 * does not sleep. An object without them keeps its pages.
	 */
	bool (*can_unmap)(struct mmap_region *vma, uint64_t pgoff, uintptr_t phys);
	unsigned int (*reclaim)(struct mmap_region *vma, uint64_t pgoff,
				unsigned int npages);
	/* That takes room in swap, written pages too: no file has them. */
	bool to_swap;
	/* What /proc/<pid>/maps shows for a mapping without a file. */
	const char *(*name)(const struct mmap_region *vma);
};

/*
 * Pages the kernel maps into every process (Linux struct
 * vm_special_mapping): the same frames for all, copied on a write. @pages
 * holds @npages frames; when it is NULL they are made on first use from the
 * @len bytes at @data.
 */
struct vm_special_mapping
{
	const char *name;
	const void *data;
	size_t len;
	uintptr_t *pages;
	size_t npages;
};

/*
 * One user mapping (Linux struct vm_area_struct), whole pages long: the parts
 * of the program, its heap and stack and what mmap(2) made. The mmap operation of @file
 * sets vm_ops; a mapping without them is private anonymous memory. @pgoff is
 * the page of the object at @addr. @mapping names the object whatever file it
 * was mapped through: shared futexes and truncation go by it.
 */
struct mmap_region
{
	void *addr;
	size_t length;
	int prot;
	int flags;
	unsigned int vm_flags;
	uint64_t pgoff;
	struct file *file;
	const struct vm_operations *vm_ops;
	const void *mapping;
	void *vm_private_data;
	struct mempolicy_spec policy;	/* mbind(2); zero: the task's */
	struct mmap_region *next;	/* the next by address */
	/*
	 * The same regions by address in mm->mm_rb. Each node keeps, for its
	 * subtree, the lowest start, the highest end and the largest hole
	 * between two of its regions: a free range is found in O(log n).
	 */
	struct rb_node vm_rb;
	uintptr_t rb_subtree_start;
	uintptr_t rb_subtree_end;
	uintptr_t rb_subtree_gap;
};

/* Flags of a present leaf for PROT_* @prot: no access at all without any. */
static inline uint64_t prot_leaf_flags(int prot)
{
	return PAGE_USER | ((prot & PROT_WRITE) ? PAGE_RW : 0) |
	       ((prot & PROT_EXEC) ? PAGE_EXEC : 0) |
	       (prot == PROT_NONE ? PAGE_PROTNONE : 0);
}

static inline int vma_is_anonymous(const struct mmap_region *vma)
{
	return !vma->vm_ops;
}

/* First address after @vma. */
static inline uintptr_t vma_end(const struct mmap_region *vma)
{
	return (uintptr_t)vma->addr + vma->length;
}

/* Page of the object at @va of @vma. */
static inline uint64_t vma_pgoff(const struct mmap_region *vma, uintptr_t va)
{
	return vma->pgoff + (va - (uintptr_t)vma->addr) / PAGE_SIZE_4KB;
}

/* A copy of @src on no list, with its own hold of the object, or NULL. */
struct mmap_region *vma_dup(const struct mmap_region *src);
/* Drop a mapping whose pages are unmapped, and its hold of the object. */
void vma_free(struct mmap_region *vma);
void vma_free_list(struct mmap_region *list);

/* Put @vma in the list and the tree of @mm, which are in address order. */
void vma_link(struct mm_struct *mm, struct mmap_region *vma);
/* @vma of @mm now ends elsewhere; its start and place stay (Linux vma_expand()). */
void vma_set_length(struct mmap_region *vma, size_t length);
/* Join the regions of and next to [start, end) that can be one. */
void vma_merge(struct mm_struct *mm, uintptr_t start, uintptr_t end);

/*
 * From the mmap operation of a device: map [@phys, @phys + length of @vma)
 * with the PAGE_* bits @prot more (Linux remap_pfn_range()). 0 or -ENOMEM.
 */
int remap_pfn_range(struct mmap_region *vma, uintptr_t phys, uint64_t prot);

/*
 * Every process unmaps the pages of @mapping from page @first on, so the next
 * access looks at the object again (Linux unmap_mapping_range()). The caller
 * holds no mmap_lock and no lock that is taken inside one.
 */
void unmap_mapping_range(const void *mapping, uint64_t first);

/*
 * Make the pages [@first, @first + @count) of @mapping read-only in every
 * shared mapping of it, so the next write faults into page_mkwrite again
 * (Linux mapping_wrprotect_range(), for deferred I/O). Takes each mmap_lock.
 */
void mapping_wrprotect_range(const void *mapping, uint64_t first, uint64_t count);

/*
 * The rest works on the address space of @p, the caller or one that has not
 * run yet, with its mmap_lock held.
 */

/*
 * Map @len bytes, whole pages, of @file from page @pgoff on, or anonymous
 * memory without one (Linux do_mmap()). The address, or -errno.
 */
long mm_mmap_region(struct process *p, struct file *file, uintptr_t addr,
		    size_t len, int prot, int flags, uint64_t pgoff);
/*
 * Fault [start, end) in, for writing if @write (Linux populate_vma_page_range()).
 * 0, or -EFAULT at the first page that does not come.
 */
int mm_populate(struct process *p, uintptr_t start, uintptr_t end, int write);
/* Unmap [start, end): regions, pages, and the regions' hold of their files. */
int mm_unmap_range(struct process *p, uintptr_t start, uintptr_t end);
/*
 * Move the pages and the region of [@from, @from + @len), inside one
 * region, to the unmapped @to (Linux move_vma()). With @keep_old the old
 * range stays mapped, empty (MREMAP_DONTUNMAP). 0 or -ENOMEM.
 */
int mm_move_range(struct process *p, uintptr_t from, size_t len, uintptr_t to,
		  int keep_old);
/*
 * Map the pages of @sm at @start with PROT_* @prot (Linux
 * _install_special_mapping()). Takes mmap_lock itself. 0 or -errno.
 */
int install_special_mapping(struct process *p, uintptr_t start, int prot,
			    struct vm_special_mapping *sm);
/*
 * Linux __vm_enough_memory(), OVERCOMMIT_GUESS: 0 for a request larger than
 * all RAM and swap together. Memory is given out at first access, so a
 * smaller request succeeds whatever is free now.
 */
int mm_enough_memory(uint64_t pages);

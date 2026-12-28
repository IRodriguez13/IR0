/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: filemap.c
 * Description: Page cache of MAP_SHARED file mappings (Linux mm/filemap.c).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/filemap.h>
#include <ir0/inode.h>
#include <ir0/libfs.h>
#include <ir0/kmem.h>
#include <ir0/mm_alloc.h>
#include <ir0/mm_port.h>
#include <ir0/page.h>
#include <ir0/page_tree.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/spinlock.h>
#include <ir0/vfs.h>
#include <ir0/vfs_file.h>
#include <ir0/vma.h>
#include <ir0/vmstat.h>
#include <string.h>

#define FM_PAGE ((size_t)IR0_MM_PAGE_SIZE)
/* Low bit of a cached frame: a mapping stored to it since it was read. */
#define FM_DIRTY ((uintptr_t)1)
/* Pages read at a miss, the window around it (Linux fault_around_bytes). */
#define FM_READ_AROUND 16U

/*
 * One mapped file's cache (Linux struct address_space). A page enters at its
 * first fault and stays while some mapping of the file exists; the cache holds
 * one reference on its frame, each page table entry that maps it another.
 */
struct filemap
{
	struct inode *inode; /* the file; the cache holds one reference */
	size_t size;	     /* file size as the cache sees it */
	unsigned int users;  /* mappings */
	struct page_tree pages;
	struct filemap *next;
};

/*
 * The caches. filemap_lock guards the list, every field above and the
 * inodes' i_mapping; it is the only lock a fault on a resident page takes
 * here. Everything that changes a cache also holds the fs-op lock
 * (vfs_pagecache_lock), so code holding that lock may use a cache across
 * backend I/O, which runs without filemap_lock.
 */
static struct filemap *filemap_list;
static ir0_spinlock_t filemap_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

static uint64_t fm_pages(size_t bytes)
{
	return bytes / FM_PAGE + (bytes % FM_PAGE != 0);
}

static uint8_t *fm_page_va(uintptr_t entry)
{
	return (uint8_t *)phys_to_virt(entry & ~FM_DIRTY);
}

/* The cache of @inode, or NULL. filemap_lock or the fs-op lock held. */
static struct filemap *fm_of(const struct inode *inode)
{
	return inode ? inode->i_mapping : NULL;
}

static struct inode *fm_vma_inode(const struct mmap_region *vma)
{
	return file_vfs(vma->file)->inode;
}

/*
 * Zero what the page with byte @from holds after it, when @from is inside a
 * page: the file ends there. filemap_lock held.
 */
static void fm_zero_tail(struct filemap *fm, size_t from)
{
	uintptr_t page = page_tree_load(&fm->pages, from / FM_PAGE);

	if (page && from % FM_PAGE)
		memset(fm_page_va(page) + from % FM_PAGE, 0,
		       FM_PAGE - from % FM_PAGE);
}

/*
 * Take the frame of page @index for a page table entry: -EFAULT past the end
 * of the file, -EAGAIN when it has not been read yet.
 */
static int fm_get_page(struct inode *inode, uint64_t index, uintptr_t *phys)
{
	struct filemap *fm;
	unsigned long flags;
	uintptr_t page;
	int ret = -EFAULT;

	flags = ir0_spin_lock_irqsave(&filemap_lock);
	fm = fm_of(inode);
	if (fm && index < fm_pages(fm->size))
	{
		page = page_tree_load(&fm->pages, index);
		ret = page ? 0 : -EAGAIN;
		if (page)
		{
			*phys = page & ~FM_DIRTY;
			pmm_frame_get(*phys);
		}
	}
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	return ret;
}

/*
 * Read page @index, inside the file, unless it is resident. Nothing cached it,
 * so the backend has its contents. fs-op lock held.
 */
static int fm_read_page(struct filemap *fm, uint64_t index,
			gfp_t gfp)
{
	size_t off = (size_t)index * FM_PAGE;
	size_t want = fm->size - off;
	size_t done = 0;
	unsigned long flags;
	uintptr_t phys;
	int ret;

	if (page_tree_load(&fm->pages, index))
		return 0;
	phys = mm_alloc_frame(gfp);
	if (!phys)
		return -ENOMEM;
	paging_zero_phys_page(phys);
	if (want > FM_PAGE)
		want = FM_PAGE;
	if (vfs_pagecache_read(fm->inode, fm_page_va(phys), want, (off_t)off,
			       &done) != 0)
	{
		pmm_free_frame(phys);
		return -EIO;
	}
	flags = ir0_spin_lock_irqsave(&filemap_lock);
	ret = page_tree_store(&fm->pages, index, phys);
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	if (ret != 0)
		pmm_free_frame(phys);
	else
		mod_node_page_state(NR_FILE_PAGES, 1);
	return ret;
}

/* Read page @index and, as memory allows, the window it is in. */
static int fm_read_around(struct filemap *fm, uint64_t index, int alone)
{
	uint64_t i = index - index % FM_READ_AROUND;
	uint64_t end = i + FM_READ_AROUND;
	int ret = fm_read_page(fm, index, GFP_NOFS);

	if (end > fm_pages(fm->size))
		end = fm_pages(fm->size);
	for (; ret == 0 && !alone && i < end; i++)
	{
		if (fm_read_page(fm, i, GFP_NOWAIT) != 0)
			break;
	}
	return ret;
}

/* Linux filemap_fault(). */
static int filemap_fault(struct mmap_region *vma, uint64_t pgoff,
			 unsigned int flags, uintptr_t *phys)
{
	struct inode *inode = fm_vma_inode(vma);
	int ret = fm_get_page(inode, pgoff, phys);

	if (ret != -EAGAIN || (flags & VMA_FAULT_CACHED))
		return ret;
	vfs_pagecache_lock();
	/* The mapping keeps the cache; the file may have shrunk. */
	ret = -EFAULT;
	if (pgoff < fm_pages(fm_of(inode)->size))
		ret = fm_read_around(fm_of(inode), pgoff,
				     (vma->vm_flags & VMA_RAND_READ) != 0);
	if (ret == 0)
		ret = fm_get_page(inode, pgoff, phys);
	vfs_pagecache_unlock();
	return ret;
}

/*
 * The page stays dirty until the last mapping goes: a write back does not
 * take the write permission from the entries that have it.
 */
static int filemap_page_mkwrite(struct mmap_region *vma, uint64_t pgoff)
{
	struct filemap *fm;
	unsigned long flags;
	uintptr_t page;

	flags = ir0_spin_lock_irqsave(&filemap_lock);
	fm = fm_of(fm_vma_inode(vma));
	page = page_tree_load(&fm->pages, pgoff);
	if (page)
		(void)page_tree_store(&fm->pages, pgoff, page | FM_DIRTY);
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	return page ? 0 : -EFAULT;
}

/* Write the pages that mappings stored to back to the file. fs-op lock held. */
static void fm_write_back(struct filemap *fm)
{
	uint64_t i = 0;
	uintptr_t page;
	size_t size;

	/* Never past the end the backend has: the cache does not extend it. */
	if (vfs_pagecache_size(fm->inode, &size) != 0)
		return;
	if (size > fm->size)
		size = fm->size;
	for (; (page = page_tree_next(&fm->pages, &i)) != 0 &&
	       i < fm_pages(size); i++)
	{
		size_t off = (size_t)i * FM_PAGE;
		size_t n = size - off < FM_PAGE ? size - off : FM_PAGE;
		size_t done = 0;

		if (page & FM_DIRTY)
			(void)vfs_pagecache_write(fm->inode, fm_page_va(page), n,
						  (off_t)off, &done);
	}
}

/* Drop the pages from @index on. filemap_lock held. */
static void fm_drop_pages(struct filemap *fm, uint64_t index)
{
	uintptr_t page;

	for (; (page = page_tree_next(&fm->pages, &index)) != 0; index++)
	{
		(void)page_tree_store(&fm->pages, index, 0);
		pmm_free_frame(page & ~FM_DIRTY);
		mod_node_page_state(NR_FILE_PAGES, -1);
	}
}

static void filemap_vma_open(struct mmap_region *vma)
{
	vfs_pagecache_lock();
	fm_of(fm_vma_inode(vma))->users++;
	vfs_pagecache_unlock();
}

/* The last mapping writes the pages back and drops them. */
static void filemap_vma_close(struct mmap_region *vma)
{
	struct inode *inode = fm_vma_inode(vma);
	struct filemap **link;
	struct filemap *fm;
	unsigned long flags;

	vfs_pagecache_lock();
	fm = fm_of(inode);
	if (--fm->users == 0)
	{
		fm_write_back(fm);
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		for (link = &filemap_list; *link != fm; link = &(*link)->next)
			;
		*link = fm->next;
		inode->i_mapping = NULL;
		fm_drop_pages(fm, 0);
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
		page_tree_destroy(&fm->pages);
		kfree(fm);
		iput(inode);
	}
	vfs_pagecache_unlock();
}

static int filemap_punch(struct mmap_region *vma, uint64_t pgoff, size_t npages)
{
	struct filemap *fm;
	int ret = 0;

	vfs_pagecache_lock();
	fm = fm_of(fm_vma_inode(vma));
	for (; npages && pgoff < fm_pages(fm->size) && ret == 0; npages--, pgoff++)
	{
		ret = fm_read_page(fm, pgoff, GFP_NOFS);
		if (ret == 0)
		{
			memset(fm_page_va(page_tree_load(&fm->pages, pgoff)), 0,
			       FM_PAGE);
			/* The zeros reach the file at the next write back. */
			ret = filemap_page_mkwrite(vma, pgoff);
		}
	}
	vfs_pagecache_unlock();
	return ret;
}

static const struct vm_operations filemap_vm_ops = {
	.open = filemap_vma_open,
	.close = filemap_vma_close,
	.fault = filemap_fault,
	.page_mkwrite = filemap_page_mkwrite,
	.punch = filemap_punch,
};

int generic_file_mmap(struct file *f, struct mmap_region *vma)
{
	struct vfs_file *vf = file_vfs(f);
	struct inode *inode = vf ? vf->inode : NULL;
	struct filemap *fm;
	unsigned long flags;
	size_t size = 0;
	int ret = 0;

	if (!inode || inode_is_generated(inode))
		return -ENODEV;
	vfs_pagecache_lock();
	fm = fm_of(inode);
	if (!fm)
	{
		fm = kcalloc(1, sizeof(*fm));
		ret = fm ? vfs_pagecache_size(inode, &size) : -ENOMEM;
		if (ret != 0)
		{
			kfree(fm);
			goto out;
		}
		ihold(inode);
		fm->inode = inode;
		fm->size = size;
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		fm->next = filemap_list;
		filemap_list = fm;
		inode->i_mapping = fm;
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	}
	fm->users++;
	vma->vm_ops = &filemap_vm_ops;
	vma->mapping = inode;
out:
	vfs_pagecache_unlock();
	return ret;
}

void filemap_writeback(struct inode *inode)
{
	vfs_pagecache_lock();
	if (fm_of(inode))
		fm_write_back(fm_of(inode));
	vfs_pagecache_unlock();
}

void filemap_writeback_all(void)
{
	struct filemap *fm;

	vfs_pagecache_lock();
	for (fm = filemap_list; fm; fm = fm->next)
		fm_write_back(fm);
	vfs_pagecache_unlock();
}

/*
 * Copy @done bytes at @pos of the file between @buf and the resident pages of
 * @fm: into them when @store. filemap_lock held.
 */
static void fm_copy(struct filemap *fm, uint8_t *buf, size_t done, size_t pos,
		    int store)
{
	size_t copied = 0;

	while (copied < done)
	{
		size_t in_page = (pos + copied) % FM_PAGE;
		size_t chunk = FM_PAGE - in_page;
		uintptr_t page = page_tree_load(&fm->pages,
						(pos + copied) / FM_PAGE);

		if (chunk > done - copied)
			chunk = done - copied;
		if (page && store)
			memcpy(fm_page_va(page) + in_page, buf + copied, chunk);
		else if (page)
			memcpy(buf + copied, fm_page_va(page) + in_page, chunk);
		copied += chunk;
	}
}

void filemap_sync_read(struct inode *inode, void *buf, size_t done,
		       off_t offset)
{
	unsigned long flags;

	if (!filemap_list || !buf || done == 0 || offset < 0)
		return;
	flags = ir0_spin_lock_irqsave(&filemap_lock);
	if (fm_of(inode))
		fm_copy(fm_of(inode), buf, done, (size_t)offset, 0);
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
}

void filemap_sync_write(struct inode *inode, const void *buf, size_t done,
			off_t offset)
{
	struct filemap *fm;
	unsigned long flags;

	if (!filemap_list || !buf || done == 0 || offset < 0)
		return;
	flags = ir0_spin_lock_irqsave(&filemap_lock);
	fm = fm_of(inode);
	if (fm)
	{
		if ((size_t)offset + done > fm->size)
		{
			/* Stores past the old end never reach the file. */
			fm_zero_tail(fm, fm->size);
			fm->size = (size_t)offset + done;
		}
		fm_copy(fm, (void *)(uintptr_t)buf, done, (size_t)offset, 1);
	}
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
}

void filemap_sync_truncate(struct inode *inode, size_t length)
{
	struct filemap *fm;
	unsigned long flags;

	if (!filemap_list)
		return;
	flags = ir0_spin_lock_irqsave(&filemap_lock);
	fm = fm_of(inode);
	if (fm)
	{
		/* Shrinking drops the tail; growing shows zeros past the old end. */
		fm_zero_tail(fm, length < fm->size ? length : fm->size);
		fm->size = length;
		fm_drop_pages(fm, fm_pages(length));
	}
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
}

void filemap_unmap_truncated(struct inode *inode, size_t length)
{
	if (filemap_list && inode && inode->i_mapping)
		unmap_mapping_range(inode, fm_pages(length));
}

int filemap_active(void)
{
	return filemap_list != NULL;
}

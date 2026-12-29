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
	unsigned int users;  /* mappings (i_map_mutex) */
	unsigned int synced; /* the last sync that wrote it back */
	struct page_tree pages;
	struct filemap *next;
};

/*
 * The caches. filemap_lock guards the list, the size and pages of each and the
 * inodes' i_mapping; it is the only lock a fault on a resident page takes
 * here. A cache is made, used by one more mapping and dropped under the inode's
 * i_map_mutex, so it stays for who holds that, and for a fault, whose mapping
 * uses it: both may do I/O, without filemap_lock. What the cache says of the
 * file, its size and pages, agrees with the backend for who holds the inode's
 * i_data_sem: write(2) and truncate change both under it.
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

/* The cache of @inode, or NULL. filemap_lock or i_map_mutex held, or it is mapped. */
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
 * Read page @index unless it is resident or past the end of the file. Nothing
 * cached it, so the backend has its contents; i_data_sem keeps a write from
 * coming between those and the cache. Another fault may read the same page: the
 * first one stays. vfs_pagecache_lock() held.
 */
static int fm_read_page(struct filemap *fm, uint64_t index,
			gfp_t gfp)
{
	size_t off = (size_t)index * FM_PAGE;
	size_t done = 0;
	unsigned long flags;
	uintptr_t phys;
	bool there;
	int ret = 0;

	phys = mm_alloc_frame(gfp);
	if (!phys)
		return -ENOMEM;
	paging_zero_phys_page(phys);
	down_read(&fm->inode->i_data_sem);
	if (index >= fm_pages(fm->size) || page_tree_load(&fm->pages, index))
		goto unused;
	if (vfs_pagecache_read(fm->inode, fm_page_va(phys),
			       fm->size - off < FM_PAGE ? fm->size - off : FM_PAGE,
			       (off_t)off, &done) != 0)
	{
		ret = -EIO;
		goto unused;
	}
	flags = ir0_spin_lock_irqsave(&filemap_lock);
	there = page_tree_load(&fm->pages, index) != 0;
	if (!there)
		ret = page_tree_store(&fm->pages, index, phys);
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	if (there || ret != 0)
		goto unused;
	up_read(&fm->inode->i_data_sem);
	mod_node_page_state(NR_FILE_PAGES, 1);
	return 0;
unused:
	up_read(&fm->inode->i_data_sem);
	pmm_free_frame(phys);
	return ret;
}

/* Whether page @index is resident. */
static int fm_has_page(struct filemap *fm, uint64_t index)
{
	unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);
	int has = page_tree_load(&fm->pages, index) != 0;

	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	return has;
}

/* Read page @index and, as memory allows, the window it is in. */
static int fm_read_around(struct filemap *fm, uint64_t index, int alone)
{
	uint64_t i = index - index % FM_READ_AROUND;
	uint64_t end = i + FM_READ_AROUND;
	int ret = fm_read_page(fm, index, GFP_NOFS);

	for (; ret == 0 && !alone && i < end && i < fm_pages(fm->size); i++)
	{
		if (!fm_has_page(fm, i) && fm_read_page(fm, i, GFP_NOWAIT) != 0)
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
	vfs_pagecache_lock(inode);
	/*
	 * The mapping keeps the cache. The file may have shrunk, and shrink and
	 * grow again between the read and the look.
	 */
	do
	{
		ret = fm_read_around(fm_of(inode), pgoff,
				     (vma->vm_flags & VMA_RAND_READ) != 0);
		if (ret == 0)
			ret = fm_get_page(inode, pgoff, phys);
	} while (ret == -EAGAIN);
	vfs_pagecache_unlock(inode);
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

/* Write page @index back to the file if it is dirty and still in it. */
static void fm_write_page(struct filemap *fm, uint64_t index)
{
	size_t off = (size_t)index * FM_PAGE;
	size_t done = 0;
	uintptr_t page;
	size_t size;

	down_write(&fm->inode->i_data_sem);
	page = page_tree_load(&fm->pages, index);
	/* Never past the end the backend has: the cache does not extend it. */
	if ((page & FM_DIRTY) && vfs_pagecache_size(fm->inode, &size) == 0)
	{
		if (size > fm->size)
			size = fm->size;
		if (size > off)
			(void)vfs_pagecache_write(fm->inode, fm_page_va(page),
						  size - off < FM_PAGE ?
							  size - off : FM_PAGE,
						  (off_t)off, &done);
	}
	up_write(&fm->inode->i_data_sem);
}

/* Write the pages that mappings stored to back to the file. i_map_mutex held. */
static void fm_write_back(struct filemap *fm)
{
	uint64_t i = 0;
	uintptr_t page;

	vfs_pagecache_lock(fm->inode);
	for (;; i++)
	{
		unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);

		page = page_tree_next(&fm->pages, &i);
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
		if (!page)
			break;
		if (page & FM_DIRTY)
			fm_write_page(fm, i);
	}
	vfs_pagecache_unlock(fm->inode);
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
	struct inode *inode = fm_vma_inode(vma);

	mutex_lock(&inode->i_map_mutex);
	fm_of(inode)->users++;
	mutex_unlock(&inode->i_map_mutex);
}

/* The last mapping writes the pages back and drops them. */
static void filemap_vma_close(struct mmap_region *vma)
{
	struct inode *inode = fm_vma_inode(vma);
	struct filemap **link;
	struct filemap *fm;
	unsigned long flags;
	bool last;

	mutex_lock(&inode->i_map_mutex);
	fm = fm_of(inode);
	last = --fm->users == 0;
	if (last)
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
	}
	mutex_unlock(&inode->i_map_mutex);
	if (last)
		iput(inode);
}

static int filemap_punch(struct mmap_region *vma, uint64_t pgoff, size_t npages)
{
	struct filemap *fm;
	int ret = 0;

	vfs_pagecache_lock(fm_vma_inode(vma));
	fm = fm_of(fm_vma_inode(vma));
	for (; npages && pgoff < fm_pages(fm->size) && ret == 0; npages--, pgoff++)
	{
		unsigned long flags;
		uintptr_t page;

		ret = fm_read_page(fm, pgoff, GFP_NOFS);
		if (ret != 0)
			break;
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		/* None: a truncate took it, and what it held. */
		page = page_tree_load(&fm->pages, pgoff);
		if (page)
		{
			memset(fm_page_va(page), 0, FM_PAGE);
			/* The zeros reach the file at the next write back. */
			(void)page_tree_store(&fm->pages, pgoff, page | FM_DIRTY);
		}
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	}
	vfs_pagecache_unlock(fm_vma_inode(vma));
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

	if (!inode || S_ISDIR(inode->i_mode) || inode_is_generated(inode))
		return -ENODEV;
	mutex_lock(&inode->i_map_mutex);
	fm = fm_of(inode);
	if (!fm)
	{
		fm = kcalloc(1, sizeof(*fm));
		/* A write that ends after the look at the size sees the cache. */
		vfs_pagecache_lock(inode);
		down_read(&inode->i_data_sem);
		ret = fm ? vfs_pagecache_size(inode, &size) : -ENOMEM;
		if (ret != 0)
		{
			up_read(&inode->i_data_sem);
			vfs_pagecache_unlock(inode);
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
		up_read(&inode->i_data_sem);
		vfs_pagecache_unlock(inode);
	}
	fm->users++;
	vma->vm_ops = &filemap_vm_ops;
	vma->mapping = inode;
out:
	mutex_unlock(&inode->i_map_mutex);
	return ret;
}

void filemap_writeback(struct inode *inode)
{
	if (!inode)
		return;
	mutex_lock(&inode->i_map_mutex);
	if (fm_of(inode))
		fm_write_back(fm_of(inode));
	mutex_unlock(&inode->i_map_mutex);
}

/* The file of a cache that sync @sync did not write yet, referenced, or NULL. */
static struct inode *fm_next_to_sync(unsigned int sync)
{
	unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);
	struct inode *inode = NULL;
	struct filemap *fm;

	for (fm = filemap_list; fm && fm->synced == sync; fm = fm->next)
		;
	if (fm)
	{
		fm->synced = sync;
		inode = fm->inode;
		ihold(inode);
	}
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	return inode;
}

void filemap_writeback_all(void)
{
	static DEFINE_MUTEX(sync_mutex);
	static unsigned int last_sync;
	struct inode *inode;

	mutex_lock(&sync_mutex);
	last_sync++;
	while ((inode = fm_next_to_sync(last_sync)) != NULL)
	{
		filemap_writeback(inode);
		iput(inode);
	}
	mutex_unlock(&sync_mutex);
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

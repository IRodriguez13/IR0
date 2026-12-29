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
#include <ir0/reclaim.h>
#include <ir0/spinlock.h>
#include <ir0/uio.h>
#include <ir0/vfs.h>
#include <ir0/vfs_file.h>
#include <ir0/vma.h>
#include <ir0/vmstat.h>
#include <string.h>

#define FM_PAGE ((size_t)IR0_MM_PAGE_SIZE)
/* Low bit of a cached frame: a mapping stored to it since it was read. */
#define FM_DIRTY ((uintptr_t)1)
/* A write back took it: read-only in every mapping, or about to be. */
#define FM_WRITEBACK ((uintptr_t)2)
#define FM_FLAGS (FM_DIRTY | FM_WRITEBACK)
/* Pages read at a miss, the window around it (Linux fault_around_bytes). */
#define FM_READ_AROUND 16U
/* Pages given back in one hold of filemap_lock, with interrupts off. */
#define FM_DROP_BATCH 32U
/* A read(2) whose page goes as often before its copy reads the file itself. */
#define FM_FILL_TRIES 4

/*
 * The pages of a file (Linux struct address_space). A page enters when it is
 * mapped or read first; the cache holds one reference on its frame, each
 * page table entry that maps it another. A page is dirty only while the file
 * is mapped.
 */
struct filemap
{
	struct inode *inode; /* the file; a mapped one is referenced */
	size_t size;	     /* file size as the cache sees it */
	unsigned int users;  /* mappings (i_map_mutex) */
	unsigned int synced; /* the last sync that wrote it back */
	uint64_t nr_pages;
	uint64_t nr_dirty;
	uint64_t nr_writeback;
	/* One write back at a time. Before mmap_lock and i_map_mutex. */
	struct mutex wb_mutex;
	struct page_tree pages;
	struct filemap **list; /* the one it is on, or NULL */
	struct filemap *next;
	struct filemap *prev;
};

/*
 * The caches: those of mapped files, and those that only keep clean pages for
 * the next mapping, which go when memory is short, the oldest first.
 * filemap_lock guards both lists, the size and pages of each cache and the
 * inodes' i_mapping; it is the only lock a fault on a resident page, or a read
 * of one, takes here. A cache is made, and used by one more mapping, under the
 * inode's i_map_mutex, and goes with the inode: it stays for who holds a
 * reference on that, who may do I/O without filemap_lock. What the
 * cache says of the file, its size and pages, agrees with the backend for who
 * holds the inode's i_data_sem: write(2) and truncate change both under it.
 */
static struct filemap *filemap_mapped;
static struct filemap *filemap_idle;
/* Pages of the caches in filemap_idle. */
static uint64_t filemap_idle_pages;
/* Pages of all caches that the files do not have yet. */
static uint64_t filemap_dirty_pages;
static ir0_spinlock_t filemap_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

static uint64_t fm_pages(size_t bytes)
{
	return bytes / FM_PAGE + (bytes % FM_PAGE != 0);
}

static uint8_t *fm_page_va(uintptr_t entry)
{
	return (uint8_t *)phys_to_virt(entry & ~FM_FLAGS);
}

/* The cache of @inode, or NULL. filemap_lock or i_map_mutex held, or it is mapped. */
static struct filemap *fm_of(const struct inode *inode)
{
	return inode ? inode->i_mapping : NULL;
}

/*
 * Put @fm last in @list, a ring, or in none, and out of the one it is on.
 * filemap_lock held.
 */
static void fm_move(struct filemap *fm, struct filemap **list)
{
	if (fm->list)
	{
		if (*fm->list == fm)
			*fm->list = fm->next != fm ? fm->next : NULL;
		fm->next->prev = fm->prev;
		fm->prev->next = fm->next;
		if (fm->list == &filemap_idle)
			filemap_idle_pages -= fm->nr_pages;
	}
	fm->list = list;
	if (!list)
		return;
	if (list == &filemap_idle)
		filemap_idle_pages += fm->nr_pages;
	if (!*list)
		*list = fm->next = fm->prev = fm;
	fm->next = *list;
	fm->prev = (*list)->prev;
	fm->prev->next = fm;
	fm->next->prev = fm;
}

/* Page @index, resident, has the marks of @now in place of those of @was. */
static void fm_mark(struct filemap *fm, uint64_t index, uintptr_t was,
		    uintptr_t now)
{
	const long dirty = (long)(now & FM_DIRTY) - (long)(was & FM_DIRTY);
	const long taken = !!(now & FM_WRITEBACK) - !!(was & FM_WRITEBACK);
	const long behind = !!(now & FM_FLAGS) - !!(was & FM_FLAGS);

	if (was == now)
		return;
	(void)page_tree_store(&fm->pages, index, now);
	fm->nr_dirty += (uint64_t)dirty;
	fm->nr_writeback += (uint64_t)taken;
	filemap_dirty_pages += (uint64_t)behind;
}

/* The bytes of page @index changed, but not in the file. filemap_lock held. */
static void fm_set_dirty(struct filemap *fm, uint64_t index, uintptr_t page)
{
	fm_mark(fm, index, page, page | FM_DIRTY);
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
 * Take a reference on the frame of page @index: -EFAULT past the end
 * of the file, whose size goes to *@size, -EAGAIN when it has not been read yet.
 */
static int fm_get_page(struct inode *inode, uint64_t index, uintptr_t *phys,
		       size_t *size)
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
			*phys = page & ~FM_FLAGS;
			pmm_frame_get(*phys);
			*size = fm->size;
			/* The files used last go last. */
			if (fm->list == &filemap_idle && fm->next != filemap_idle)
				fm_move(fm, &filemap_idle);
		}
	}
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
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

/* Put the frame @phys, which has what page @index has in the file, in @fm. */
static int fm_add_page(struct filemap *fm, uint64_t index, uintptr_t phys)
{
	unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);
	bool there = page_tree_load(&fm->pages, index) != 0;
	int ret = there ? 0 : page_tree_store(&fm->pages, index, phys);

	if (!there && ret == 0)
	{
		fm->nr_pages++;
		if (!fm->list)
			fm_move(fm, &filemap_idle);
		else if (fm->list == &filemap_idle)
			filemap_idle_pages++;
	}
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	/* Another one read it at the same time, and is first. */
	if (there || ret != 0)
		pmm_free_frame(phys);
	else
		mod_node_page_state(NR_FILE_PAGES, 1);
	return ret;
}

/*
 * Read the @n pages from @index on to the frames from @phys on, which follow
 * each other, and take these over. The backend has the contents of a page that
 * is not resident; i_data_sem keeps a write from coming between those and the
 * cache. What is past the end of the file is left out. vfs_pagecache_lock()
 * held.
 */
static int fm_read_pages(struct filemap *fm, uint64_t index, unsigned int n,
			 uintptr_t phys)
{
	const size_t off = (size_t)index * FM_PAGE;
	size_t len = (size_t)n * FM_PAGE;
	size_t done = 0;
	unsigned int i;
	int ret = 0;

	for (i = 0; i < n; i++)
		paging_zero_phys_page(phys + i * FM_PAGE);
	down_read(&fm->inode->i_data_sem);
	if (off >= fm->size)
		len = 0;
	else if (len > fm->size - off)
		len = fm->size - off;
	if (len && vfs_pagecache_read(fm->inode, fm_page_va(phys), len,
				      (off_t)off, &done) != 0)
		ret = -EIO;
	/* Short of it, the pages that did not come are not empty ones. */
	if (ret == 0 && done < len)
		ret = -EIO;
	for (i = 0; i < n; i++, phys += FM_PAGE)
	{
		if ((size_t)i * FM_PAGE >= len || ret != 0)
			pmm_free_frame(phys);
		else
			ret = fm_add_page(fm, index + i, phys);
	}
	up_read(&fm->inode->i_data_sem);
	return ret;
}

/*
 * Read page @index and, unless @alone, those of its window from there on, at
 * once when memory has that many frames together.
 */
static int fm_read_around(struct filemap *fm, uint64_t index, int alone)
{
	unsigned int n = 1;
	uintptr_t phys = 0;

	while (!alone && (index + n) % FM_READ_AROUND != 0 &&
	       index + n < fm_pages(fm->size) && !fm_has_page(fm, index + n))
		n++;
	if (n > 1 && mm_cache_may_grow())
		phys = pmm_alloc_frames(n);
	if (phys && fm_read_pages(fm, index, n, phys) == 0)
		return 0;
	/* Or alone: a bad page of the window is not this one's error. */
	phys = mm_alloc_frame(GFP_NOFS);
	return phys ? fm_read_pages(fm, index, 1, phys) : -ENOMEM;
}

/* Linux filemap_fault(). */
static int filemap_fault(struct mmap_region *vma, uint64_t pgoff,
			 unsigned int flags, uintptr_t *phys)
{
	struct inode *inode = fm_vma_inode(vma);
	size_t size;
	int ret = fm_get_page(inode, pgoff, phys, &size);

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
			ret = fm_get_page(inode, pgoff, phys, &size);
	} while (ret == -EAGAIN);
	vfs_pagecache_unlock(inode);
	return ret;
}

/* The first store to a page since it was last clean. */
static int filemap_page_mkwrite(struct mmap_region *vma, uint64_t pgoff)
{
	struct filemap *fm;
	unsigned long flags;
	uintptr_t page;

	flags = ir0_spin_lock_irqsave(&filemap_lock);
	fm = fm_of(fm_vma_inode(vma));
	page = page_tree_load(&fm->pages, pgoff);
	if (page)
		fm_set_dirty(fm, pgoff, page);
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	return page ? 0 : -EFAULT;
}

/*
 * Write page @index back to the file if it has one of @marks and is still in
 * it: 0 or -errno, and then it is dirty again. A store that comes meanwhile
 * marks it anew.
 */
static int fm_write_page(struct filemap *fm, uint64_t index, uintptr_t marks)
{
	size_t off = (size_t)index * FM_PAGE;
	size_t done = 0;
	unsigned long flags;
	uintptr_t page;
	size_t size;
	int ret = 0;

	down_write(&fm->inode->i_data_sem);
	flags = ir0_spin_lock_irqsave(&filemap_lock);
	page = page_tree_load(&fm->pages, index);
	if (page & marks)
		fm_mark(fm, index, page, page & ~marks);
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	if (!(page & marks))
		goto out;
	/* Never past the end the backend has: the cache does not extend it. */
	ret = vfs_pagecache_size(fm->inode, &size);
	if (ret == 0 && size > fm->size)
		size = fm->size;
	if (ret == 0 && size > off)
		ret = vfs_pagecache_write(fm->inode, fm_page_va(page),
					  size - off < FM_PAGE ? size - off : FM_PAGE,
					  (off_t)off, &done);
	if (ret != 0)
	{
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		page = page_tree_load(&fm->pages, index);
		fm_set_dirty(fm, index, page);
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	}
out:
	up_write(&fm->inode->i_data_sem);
	return ret;
}

/*
 * Write the pages that have one of @marks back to the file: 0, or the first
 * -errno, after which it goes on. i_map_mutex held.
 */
static int fm_write_back(struct filemap *fm, uintptr_t marks)
{
	uint64_t i = 0;
	uintptr_t page;
	int ret = 0;

	if (READ_ONCE(fm->nr_dirty) == 0 && READ_ONCE(fm->nr_writeback) == 0)
		return 0;
	vfs_pagecache_lock(fm->inode);
	for (;; i++)
	{
		unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);

		page = page_tree_next(&fm->pages, &i);
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
		if (!page)
			break;
		if (page & marks)
		{
			int err = fm_write_page(fm, i, marks);

			ret = ret ? ret : err;
		}
	}
	vfs_pagecache_unlock(fm->inode);
	errseq_set(&fm->inode->i_wb_err, ret);
	return ret;
}

/*
 * Take the dirty pages for a write back: how many pages from *@first on they
 * are in.
 */
static uint64_t fm_take_dirty(struct filemap *fm, uint64_t *first)
{
	uint64_t end = 0;
	uint64_t i;

	*first = 0;
	for (i = 0; READ_ONCE(fm->nr_dirty) != 0; i++)
	{
		unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);
		uintptr_t page = page_tree_next(&fm->pages, &i);

		if (page & FM_DIRTY)
		{
			fm_mark(fm, i, page, (page & ~FM_DIRTY) | FM_WRITEBACK);
			if (end == 0)
				*first = i;
			end = i + 1;
		}
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
		if (!page)
			break;
	}
	return end - *first;
}

/*
 * Drop up to @most pages from *@index on, which moves on: how many went.
 * filemap_lock held, or nobody else knows of @fm.
 */
static unsigned int fm_drop_some(struct filemap *fm, uint64_t *index,
				 unsigned int most)
{
	unsigned int n = 0;
	uintptr_t page;

	for (; n < most && (page = page_tree_next(&fm->pages, index)) != 0; n++)
	{
		fm_mark(fm, *index, page, page & ~FM_FLAGS);
		(void)page_tree_store(&fm->pages, *index, 0);
		pmm_free_frame(page & ~FM_FLAGS);
		(*index)++;
	}
	fm->nr_pages -= n;
	if (fm->list == &filemap_idle)
		filemap_idle_pages -= n;
	mod_node_page_state(NR_FILE_PAGES, -(long)n);
	return n;
}

/* Drop every page of @fm, which is then on no list. */
static void fm_empty(struct filemap *fm)
{
	unsigned long flags;
	uint64_t index = 0;
	unsigned int n;

	do
	{
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		n = fm_drop_some(fm, &index, FM_DROP_BATCH);
		if (n == 0)
			fm_move(fm, NULL);
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	} while (n != 0);
}

void filemap_evict(struct inode *inode)
{
	struct filemap *fm = inode->i_mapping;

	if (!fm)
		return;
	fm_empty(fm);
	inode->i_mapping = NULL;
	page_tree_destroy(&fm->pages);
	kfree(fm);
}

uint64_t nr_idle_file_pages(void)
{
	return READ_ONCE(filemap_idle_pages);
}

static uint64_t filemap_reclaim_count(void *ctx)
{
	(void)ctx;
	return nr_idle_file_pages();
}

/* The pages of the file that was unmapped first, then those of the next. */
static int filemap_reclaim_scan(void *ctx, uint64_t target, uint64_t *reclaimed)
{
	unsigned int n;

	(void)ctx;
	do
	{
		const uint64_t left = target - *reclaimed;
		unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);
		struct filemap *fm = filemap_idle;
		uint64_t index = 0;

		n = fm ? fm_drop_some(fm, &index,
				      left < FM_DROP_BATCH ? (unsigned int)left :
							     FM_DROP_BATCH) : 0;
		if (fm && fm->nr_pages == 0)
		{
			page_tree_destroy(&fm->pages);
			fm_move(fm, NULL);
		}
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
		*reclaimed += n;
	} while (n && *reclaimed < target);
	return 0;
}

static const struct ir0_reclaimer filemap_reclaimer = {
	.name = "file pages",
	.count = filemap_reclaim_count,
	.scan = filemap_reclaim_scan,
	.drop = RECLAIM_DROP_PAGECACHE,
};

void filemap_init(void)
{
	(void)mm_reclaimer_register(&filemap_reclaimer);
}

static void filemap_vma_open(struct mmap_region *vma)
{
	struct inode *inode = fm_vma_inode(vma);

	mutex_lock(&inode->i_map_mutex);
	fm_of(inode)->users++;
	mutex_unlock(&inode->i_map_mutex);
}

/*
 * The last mapping writes the pages back. They stay for the next one, unless
 * memory is short, the file does not have what they have, or it changes behind
 * the VFS.
 */
static void filemap_vma_close(struct mmap_region *vma)
{
	struct inode *inode = fm_vma_inode(vma);
	struct filemap *fm;
	unsigned long flags;
	bool last;

	mutex_lock(&inode->i_map_mutex);
	fm = fm_of(inode);
	last = --fm->users == 0;
	if (last && fm_write_back(fm, FM_FLAGS) == 0 && fm->nr_pages &&
	    !(inode->i_sb->s_flags & SB_NOCACHE) && mm_cache_may_grow())
	{
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		fm_move(fm, &filemap_idle);
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	}
	else if (last)
	{
		fm_empty(fm);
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

		ret = fm_has_page(fm, pgoff) ? 0 : fm_read_around(fm, pgoff, 1);
		if (ret != 0)
			break;
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		/* None: a truncate took it, and what it held. */
		page = page_tree_load(&fm->pages, pgoff);
		if (page)
		{
			memset(fm_page_va(page), 0, FM_PAGE);
			/* The zeros reach the file at the next write back. */
			fm_set_dirty(fm, pgoff, page);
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

/*
 * The cache of @inode, made at its first use, in *@out. It stays as long as the
 * inode. i_map_mutex held.
 */
static int fm_make(struct inode *inode, struct filemap **out)
{
	struct filemap *fm = fm_of(inode);
	unsigned long flags;
	int ret;

	*out = fm;
	if (fm)
		return 0;
	fm = kcalloc(1, sizeof(*fm));
	if (!fm)
		return -ENOMEM;
	fm->inode = inode;
	mutex_init(&fm->wb_mutex);
	/* A write that ends after the look at the size sees the cache. */
	vfs_pagecache_lock(inode);
	down_read(&inode->i_data_sem);
	ret = vfs_pagecache_size(inode, &fm->size);
	if (ret == 0)
	{
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		inode->i_mapping = fm;
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	}
	up_read(&inode->i_data_sem);
	vfs_pagecache_unlock(inode);
	if (ret != 0)
		kfree(fm);
	else
		*out = fm;
	return ret;
}

int generic_file_mmap(struct file *f, struct mmap_region *vma)
{
	struct vfs_file *vf = file_vfs(f);
	struct inode *inode = vf ? vf->inode : NULL;
	struct filemap *fm;
	unsigned long flags;
	int ret;

	if (!inode || S_ISDIR(inode->i_mode) || inode_is_generated(inode))
		return -ENODEV;
	mutex_lock(&inode->i_map_mutex);
	ret = fm_make(inode, &fm);
	if (ret != 0)
		goto out;
	if (fm->users++ == 0)
	{
		ihold(inode);
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		fm_move(fm, &filemap_mapped);
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	}
	vma->vm_ops = &filemap_vm_ops;
	vma->mapping = inode;
out:
	mutex_unlock(&inode->i_map_mutex);
	return ret;
}

/*
 * Linux folio_clear_dirty_for_io(): a page is taken first and loses its write
 * permission after. A store before that is in what is written; one after it
 * faults, and marks the page dirty again. The other way round, a store in
 * between would be in a page that passes for clean.
 */
int filemap_writeback(struct inode *inode)
{
	struct filemap *fm = inode ? READ_ONCE(inode->i_mapping) : NULL;
	uint64_t first;
	uint64_t count;
	int ret = 0;

	if (!fm)
		return 0;
	mutex_lock(&fm->wb_mutex);
	count = fm_take_dirty(fm, &first);
	if (count)
	{
		mapping_wrprotect_range(inode, first, count);
		mutex_lock(&inode->i_map_mutex);
		ret = fm_write_back(fm, FM_WRITEBACK);
		mutex_unlock(&inode->i_map_mutex);
	}
	mutex_unlock(&fm->wb_mutex);
	return ret;
}

uint64_t nr_dirty_file_pages(void)
{
	return READ_ONCE(filemap_dirty_pages);
}

/* A mapped file that sync @sync did not write yet, referenced, or NULL. */
static struct inode *fm_next_to_sync(unsigned int sync)
{
	unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);
	struct inode *inode = NULL;
	struct filemap *fm = filemap_mapped;

	/* One it did goes last, as those that are mapped meanwhile. */
	if (fm && fm->synced != sync)
	{
		fm_move(fm, &filemap_mapped);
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
		(void)filemap_writeback(inode);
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

	struct filemap *fm;

	if (!READ_ONCE(inode->i_mapping) || !buf || done == 0 || offset < 0)
		return;
	flags = ir0_spin_lock_irqsave(&filemap_lock);
	fm = fm_of(inode);
	/* Clean pages have what the file has. */
	if (fm && (fm->nr_dirty || fm->nr_writeback))
		fm_copy(fm, buf, done, (size_t)offset, 0);
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
}

void filemap_sync_write(struct inode *inode, const void *buf, size_t done,
			off_t offset)
{
	struct filemap *fm;
	unsigned long flags;

	if (!READ_ONCE(inode->i_mapping) || !buf || done == 0 || offset < 0)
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
	uint64_t index = fm_pages(length);
	struct filemap *fm;
	unsigned long flags;
	unsigned int n;

	if (!READ_ONCE(inode->i_mapping))
		return;
	flags = ir0_spin_lock_irqsave(&filemap_lock);
	fm = fm_of(inode);
	if (fm)
	{
		/* Shrinking drops the tail; growing shows zeros past the old end. */
		fm_zero_tail(fm, length < fm->size ? length : fm->size);
		fm->size = length;
	}
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	/* i_data_sem keeps pages from coming back; the cache may go meanwhile. */
	do
	{
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		fm = fm_of(inode);
		n = fm ? fm_drop_some(fm, &index, FM_DROP_BATCH) : 0;
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	} while (n != 0);
}

void filemap_unmap_truncated(struct inode *inode, size_t length)
{
	if (inode && READ_ONCE(inode->i_mapping))
		unmap_mapping_range(inode, fm_pages(length));
}

/*
 * Read into the cache of @inode what page @index and its window have in the
 * file: 0, or -errno when a page cannot stay, or be read.
 */
static int fm_fill(struct inode *inode, uint64_t index)
{
	struct filemap *fm;
	int ret;

	/* Memory for a page that nobody asked to keep: an old one of these. */
	if (!mm_cache_may_grow())
	{
		uint64_t gone = 0;

		(void)filemap_reclaim_scan(NULL, FM_READ_AROUND, &gone);
		if (gone == 0)
			return -EAGAIN;
	}
	mutex_lock(&inode->i_map_mutex);
	ret = fm_make(inode, &fm);
	mutex_unlock(&inode->i_map_mutex);
	if (ret != 0)
		return ret;
	vfs_pagecache_lock(inode);
	ret = fm_read_around(fm, index, 0);
	vfs_pagecache_unlock(inode);
	return ret;
}

int filemap_read(struct inode *inode, struct iov_iter *to, off_t offset,
		 size_t *done)
{
	uint64_t pos = (uint64_t)offset;
	int filled = 0;

	*done = 0;
	if (!inode->i_sb->io_op->page_cache || !S_ISREG(inode->i_mode) ||
	    (inode->i_sb->s_flags & SB_NOCACHE))
		return -EAGAIN;
	while (iov_iter_count(to) != 0)
	{
		const size_t off = (size_t)(pos % FM_PAGE);
		size_t len = FM_PAGE - off;
		uintptr_t phys;
		size_t size;
		size_t n;
		int ret = inode->i_mapping ?
				  fm_get_page(inode, pos / FM_PAGE, &phys, &size) :
				  -EAGAIN;

		if (ret == -EFAULT)
			return 0;
		if (ret == -EAGAIN)
		{
			/* It went before it was used: memory is short. */
			if (filled++ > FM_FILL_TRIES || fm_fill(inode, pos / FM_PAGE) != 0)
				return -EAGAIN;
			continue;
		}
		filled = 0;
		/* The size is of when the page was there: past it is no data. */
		if (pos >= size)
			len = 0;
		else if (len > size - pos)
			len = (size_t)(size - pos);
		if (len > iov_iter_count(to))
			len = iov_iter_count(to);
		/* No lock is held: the copy may fault, on this very file too. */
		n = len ? copy_to_iter((const char *)fm_page_va(phys) + off, len, to) : 0;
		pmm_frame_put(phys);
		*done += n;
		pos += n;
		if (n < len)
			return -EFAULT;
		if (len == 0)
			return 0;
	}
	return 0;
}

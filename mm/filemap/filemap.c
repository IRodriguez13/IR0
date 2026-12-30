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

#include <ir0/clock.h>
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
#include <ir0/process.h>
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
/* Pages, or files, looked at in one. */
#define FM_SCAN_BATCH 256U
/* Pages of mapped files that a pass of reclaim looks at. */
#define FM_SCAN_MAPPED 8192U
/* A read(2) whose page goes as often before its copy reads the file itself. */
#define FM_FILL_TRIES 4
/* Pages that a write changes at once. */
#define FM_WRITE_BATCH 16U
/* Of all memory, what files may lack before a write waits for the disk. */
#define FM_DIRTY_SHARE 10U
#define FM_FLUSH_MS 5000U

/*
 * The pages of a file (Linux struct address_space). A page enters when it is
 * mapped or read first; the cache holds one reference on its frame, each
 * page table entry that maps it another. A page is dirty when a mapping or
 * write(2) changed it and the file does not have that yet.
 */
struct filemap
{
	struct inode *inode; /* referenced on the lists that say so */
	size_t size;	     /* file size as the cache sees it */
	unsigned int users;  /* mappings (i_map_mutex) */
	unsigned int synced; /* the last sync that wrote it back */
	bool stored;	     /* by a mapping, and the file's times do not say it */
	uint64_t nr_pages;
	uint64_t nr_dirty;
	uint64_t nr_writeback;
	uint64_t nr_behind; /* with either mark: the file does not have them */
	uint64_t scan;	    /* where reclaim goes on in a file with such pages */
	/* One write back at a time. Before mmap_lock and i_map_mutex. */
	struct mutex wb_mutex;
	struct page_tree pages;
	struct filemap **list; /* the one it is on, or NULL */
	struct filemap *next;
	struct filemap *prev;
};

/*
 * The caches: those of mapped files; those that nobody maps and a write(2) made
 * dirty; and those that only keep clean pages for the next use, which go when
 * memory is short, the oldest first. One of the first two lists has a
 * reference on the inode. filemap_lock guards the lists, the size and pages of each cache and the
 * inodes' i_mapping; it is the only lock a fault on a resident page, or a read
 * of one, takes here. A cache is made, and used by one more mapping, under the
 * inode's i_map_mutex, and goes with the inode: it stays for who holds a
 * reference on that, who may do I/O without filemap_lock. What the
 * cache says of the file, its size and pages, agrees with the backend for who
 * holds the inode's i_data_sem: write(2) and truncate change both under it.
 */
static struct filemap *filemap_mapped;
/* The one of these that reclaim looks at next, NULL for the first. */
static struct filemap *filemap_scan_at;
static struct filemap *filemap_dirty;
static struct filemap *filemap_idle;
/* Pages that can go at once: clean, and of files that nobody maps. */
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

/* How many of filemap_idle_pages are of @fm. filemap_lock held. */
static uint64_t fm_idle_pages(const struct filemap *fm)
{
	return fm->list == &filemap_idle || fm->list == &filemap_dirty ?
		       fm->nr_pages - fm->nr_behind : 0;
}

/* @fm has @added more pages, negative for fewer. filemap_lock held. */
static void fm_count_pages(struct filemap *fm, long added)
{
	const uint64_t was = fm_idle_pages(fm);

	fm->nr_pages += (uint64_t)added;
	filemap_idle_pages += fm_idle_pages(fm) - was;
}

/*
 * Put @fm last in @list, a ring, or in none, and out of the one it is on.
 * filemap_lock held.
 */
static void fm_move(struct filemap *fm, struct filemap **list)
{
	filemap_idle_pages -= fm_idle_pages(fm);
	if (fm->list)
	{
		if (filemap_scan_at == fm)
			filemap_scan_at = fm->next != fm ? fm->next : NULL;
		if (*fm->list == fm)
			*fm->list = fm->next != fm ? fm->next : NULL;
		fm->next->prev = fm->prev;
		fm->prev->next = fm->next;
	}
	fm->list = list;
	if (!list)
		return;
	filemap_idle_pages += fm_idle_pages(fm);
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
	const uint64_t idle = fm_idle_pages(fm);

	if (was == now)
		return;
	(void)page_tree_store(&fm->pages, index, now);
	fm->nr_dirty += (uint64_t)dirty;
	fm->nr_writeback += (uint64_t)taken;
	fm->nr_behind += (uint64_t)behind;
	filemap_idle_pages += fm_idle_pages(fm) - idle;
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
		fm_count_pages(fm, 1);
		if (!fm->list)
			fm_move(fm, &filemap_idle);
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

/*
 * The first store to a page since it was last clean. None goes to a swap area:
 * swapon(2) marks the file, and only then writes back what is dirty.
 */
static int filemap_page_mkwrite(struct mmap_region *vma, uint64_t pgoff)
{
	const struct inode *inode = fm_vma_inode(vma);
	struct filemap *fm;
	unsigned long flags;
	uintptr_t page = 0;

	flags = ir0_spin_lock_irqsave(&filemap_lock);
	fm = fm_of(inode);
	if (!(READ_ONCE(inode->i_state) & I_SWAPFILE))
		page = page_tree_load(&fm->pages, pgoff);
	if (page)
	{
		fm_set_dirty(fm, pgoff, page);
		fm->stored = true;
	}
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	return page ? 0 : -EFAULT;
}

/* Whether write(2) of the files of @inode's kind stays in the cache first. */
static bool fm_writes_late(const struct inode *inode)
{
	return inode->i_sb->io_op->reserve != NULL;
}

/* Frames that follow each other for the write back of a batch, or fewer. */
struct fm_batch
{
	uintptr_t phys;
	unsigned int pages; /* 0: no memory, the pages go one by one from where they are */
};

/*
 * Page @index and those that follow it, as far as each has one of @marks and
 * they fit in @batch, go back to the file: 0 or -errno, and how many in *@n,
 * none when a truncate took the page. After an error they are dirty again,
 * but for a file system that write(2) reaches this way: those would never leave
 * memory if the disk is bad (Linux drops them too, and fsync(2) says so). A
 * store that comes meanwhile marks its page anew.
 */
static int fm_write_run(struct filemap *fm, uint64_t index, uintptr_t marks,
			const struct fm_batch *batch, unsigned int *n)
{
	const size_t off = (size_t)index * FM_PAGE;
	const void *from = NULL;
	unsigned long flags;
	uintptr_t page;
	size_t size;
	unsigned int i;
	int ret;

	*n = 0;
	down_write(&fm->inode->i_data_sem);
	do
	{
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		page = page_tree_load(&fm->pages, index + *n);
		if (page & marks)
		{
			/* Clean, it can go before it is written. */
			pmm_frame_get(page & ~FM_FLAGS);
			fm_mark(fm, index + *n, page, page & ~marks);
		}
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
		if (!(page & marks))
			break;
		from = fm_page_va(page);
		if (batch->pages)
		{
			memcpy(fm_page_va(batch->phys) + *n * FM_PAGE, from, FM_PAGE);
			pmm_frame_put(page & ~FM_FLAGS);
		}
	} while (++*n < batch->pages);
	if (*n == 0)
	{
		up_write(&fm->inode->i_data_sem);
		return 0;
	}
	if (batch->pages)
		from = fm_page_va(batch->phys);
	/* Never past the end the backend has: the cache does not extend it. */
	ret = vfs_pagecache_size(fm->inode, &size);
	if (ret == 0 && size > fm->size)
		size = fm->size;
	if (ret == 0 && size > off)
		ret = vfs_pagecache_writepage(fm->inode, from,
					      size - off < *n * FM_PAGE ?
						      size - off : *n * FM_PAGE,
					      (off_t)off);
	for (i = 0; i < *n && ret != 0 && !fm_writes_late(fm->inode); i++)
	{
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		fm_set_dirty(fm, index + i, page_tree_load(&fm->pages, index + i));
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	}
	up_write(&fm->inode->i_data_sem);
	if (!batch->pages)
		pmm_frame_put(page & ~FM_FLAGS);
	return ret;
}

/*
 * What mappings stored counts as a change of the file from here on. The write
 * back of a page does not touch the times, which a program may have set.
 * vfs_pagecache_lock() held.
 */
static void fm_tell_times(struct filemap *fm)
{
	unsigned long flags;
	size_t none;
	bool stored;

	if (!fm_writes_late(fm->inode))
		return;
	flags = ir0_spin_lock_irqsave(&filemap_lock);
	stored = fm->stored;
	fm->stored = false;
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	if (!stored)
		return;
	down_write(&fm->inode->i_data_sem);
	(void)vfs_pagecache_reserve(fm->inode, 0, 0, &none);
	up_write(&fm->inode->i_data_sem);
}

/*
 * Write the pages that have one of @marks back to the file: 0, or the first
 * -errno, after which it goes on. i_map_mutex held.
 */
static int fm_write_back(struct filemap *fm, uintptr_t marks)
{
	struct fm_batch batch = { 0, 0 };
	uint64_t i = 0;
	uintptr_t page;
	unsigned int n;
	int ret = 0;

	if (READ_ONCE(fm->nr_dirty) == 0 && READ_ONCE(fm->nr_writeback) == 0)
		return 0;
	if (fm_writes_late(fm->inode) && fm->nr_dirty + fm->nr_writeback > 1)
		batch.phys = pmm_alloc_frames(FM_WRITE_BATCH);
	if (batch.phys)
		batch.pages = FM_WRITE_BATCH;
	vfs_pagecache_lock(fm->inode);
	fm_tell_times(fm);
	for (;; i += n ? n : 1)
	{
		unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);

		page = page_tree_next(&fm->pages, &i);
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
		n = 0;
		if (!page)
			break;
		if (page & marks)
		{
			int err = fm_write_run(fm, i, marks, &batch, &n);

			ret = ret ? ret : err;
		}
	}
	vfs_pagecache_unlock(fm->inode);
	for (n = 0; n < batch.pages; n++)
		pmm_free_frame(batch.phys + n * FM_PAGE);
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
	fm_count_pages(fm, -(long)n);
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

bool filemap_put_orphan(struct inode *inode)
{
	unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);
	struct filemap *fm = fm_of(inode);
	/* The caller's reference, and that of the list. */
	const bool ours = fm && fm->list == &filemap_dirty &&
			  inode_users(inode) == 2;
	bool put = false;

	if (ours)
		fm_move(fm, NULL);
	else
		put = refcount_dec_not_one(&inode->i_count);
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	if (ours)
	{
		fm_empty(fm);
		/* The list's; the caller still has its own. */
		(void)refcount_dec_not_one(&inode->i_count);
	}
	return put;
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

/* Clean pages of files that are mapped. */
static uint64_t fm_mapped_pages(void)
{
	const uint64_t all = global_node_page_state(NR_FILE_PAGES);
	const uint64_t other = nr_idle_file_pages() + nr_dirty_file_pages();

	return all > other ? all - other : 0;
}

static uint64_t filemap_reclaim_count(void *ctx)
{
	(void)ctx;
	return nr_idle_file_pages() + fm_mapped_pages();
}

/* Drop page @index, @page, if it is clean and only the cache has it. filemap_lock held. */
static bool fm_drop_unused(struct filemap *fm, uint64_t index, uintptr_t page)
{
	if (!page || (page & FM_FLAGS) || pmm_frame_refcount(page) != 1)
		return false;
	(void)page_tree_store(&fm->pages, index, 0);
	fm_count_pages(fm, -1);
	pmm_free_frame(page);
	return true;
}

/*
 * Of the next FM_SCAN_BATCH pages of @fm, where the last look ended, drop those
 * that nobody uses, @most at the most: how many went. Whether that was the
 * end of the file goes to *@end. filemap_lock held.
 */
static unsigned int fm_scan_some(struct filemap *fm, unsigned int most, bool *end)
{
	unsigned int n = 0;
	unsigned int i;

	*end = false;
	for (i = 0; i < FM_SCAN_BATCH && n < most; i++, fm->scan++)
	{
		const uintptr_t page = page_tree_next(&fm->pages, &fm->scan);

		if (!page)
		{
			fm->scan = 0;
			*end = true;
			break;
		}
		n += fm_drop_unused(fm, fm->scan, page);
	}
	return n;
}

/*
 * Drop clean pages, @most at the most, of a file that waits to be written: how
 * many went.
 */
static unsigned int fm_drop_clean(unsigned int most)
{
	unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);
	struct filemap *fm = filemap_dirty;
	unsigned int n = 0;
	unsigned int i;
	bool end;

	for (i = 0; fm && fm_idle_pages(fm) == 0; i++, fm = fm->next)
	{
		if (i == FM_SCAN_BATCH || fm->next == filemap_dirty)
			fm = NULL;
		if (!fm)
			break;
	}
	if (fm)
		n = fm_scan_some(fm, most, &end);
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	mod_node_page_state(NR_FILE_PAGES, -(long)n);
	return n;
}

uint64_t filemap_reclaim_mapped(uint64_t target, uint64_t look)
{
	uint64_t done = 0;
	uint64_t seen;

	for (seen = 0; seen < look && done < target; seen += FM_SCAN_BATCH)
	{
		const uint64_t left = target - done;
		unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);
		struct filemap *fm = filemap_scan_at ? filemap_scan_at :
						       filemap_mapped;
		unsigned int n = 0;
		bool end = false;

		if (fm)
			n = fm_scan_some(fm, left < FM_DROP_BATCH ?
						     (unsigned int)left : FM_DROP_BATCH,
					 &end);
		if (end)
			filemap_scan_at = fm->next;
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
		mod_node_page_state(NR_FILE_PAGES, -(long)n);
		done += n;
		if (!fm)
			break;
	}
	return done;
}

/*
 * The pages of the file that was used first, then those of the next, then what
 * files with changes can spare, and what mapped ones have that is not mapped.
 */
static int filemap_reclaim_scan(void *ctx, uint64_t target, uint64_t *reclaimed)
{
	unsigned int tries;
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
	for (tries = 0; tries < FM_SCAN_BATCH && *reclaimed < target &&
			nr_idle_file_pages() != 0; tries++)
	{
		const uint64_t left = target - *reclaimed;

		*reclaimed += fm_drop_clean(left < FM_DROP_BATCH ?
						    (unsigned int)left : FM_DROP_BATCH);
	}
	if (*reclaimed < target)
		*reclaimed += filemap_reclaim_mapped(target - *reclaimed,
						     FM_SCAN_MAPPED);
	return 0;
}

static const struct ir0_reclaimer filemap_reclaimer = {
	.name = "file pages",
	.count = filemap_reclaim_count,
	.scan = filemap_reclaim_scan,
	.drop = RECLAIM_DROP_PAGECACHE,
};

static void filemap_flusher(void)
{
	for (;;)
	{
		(void)clock_sleep(FM_FLUSH_MS);
		filemap_writeback_all();
	}
}

void filemap_init(void)
{
	(void)mm_reclaimer_register(&filemap_reclaimer);
	(void)spawn_kernel(filemap_flusher, "file-flusher");
}

static void filemap_vma_open(struct mmap_region *vma)
{
	struct inode *inode = fm_vma_inode(vma);

	mutex_lock(&inode->i_map_mutex);
	fm_of(inode)->users++;
	mutex_unlock(&inode->i_map_mutex);
}

/*
 * @fm, on a list with a reference, was written back and nobody maps it. Its
 * pages stay for the next use if they are @good, unless memory is short or the
 * file changes behind the VFS. Whether the reference is now the caller's to
 * put: not when a write(2) came meanwhile. i_map_mutex held.
 */
static bool fm_let_go(struct filemap *fm, bool good)
{
	struct inode *inode = fm->inode;
	bool keep = good && !(inode->i_sb->s_flags & SB_NOCACHE) &&
		    mm_cache_may_grow();
	unsigned long flags;
	bool dirty;

	/* A write(2) under way counts on its pages. */
	down_read(&inode->i_data_sem);
	flags = ir0_spin_lock_irqsave(&filemap_lock);
	dirty = fm_writes_late(inode) && (fm->nr_dirty || fm->nr_writeback);
	if (dirty)
		fm_move(fm, &filemap_dirty);
	else if (keep && fm->nr_pages)
		fm_move(fm, &filemap_idle);
	else
		keep = false;
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	if (!dirty && !keep)
		fm_empty(fm);
	up_read(&inode->i_data_sem);
	return !dirty;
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
	bool last;

	mutex_lock(&inode->i_map_mutex);
	fm = fm_of(inode);
	last = --fm->users == 0;
	if (last)
		last = fm_let_go(fm, fm_write_back(fm, FM_FLAGS) == 0);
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
	while (npages && pgoff < fm_pages(READ_ONCE(fm->size)))
	{
		unsigned long flags;
		uintptr_t page;

		ret = fm_has_page(fm, pgoff) ? 0 : fm_read_around(fm, pgoff, 1);
		if (ret != 0)
			break;
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		page = page_tree_load(&fm->pages, pgoff);
		if (page)
		{
			memset(fm_page_va(page), 0, FM_PAGE);
			/* The zeros reach the file at the next write back. */
			fm_set_dirty(fm, pgoff, page);
			fm->stored = true;
		}
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
		/* None: a truncate took it, and the size says so, or reclaim. */
		if (!page)
			continue;
		npages--;
		pgoff++;
	}
	vfs_pagecache_unlock(fm_vma_inode(vma));
	return ret;
}

static bool filemap_can_unmap(struct mmap_region *vma, uint64_t pgoff,
			      uintptr_t phys)
{
	unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);
	/* A page with a mark waits for its write back. */
	const bool ours = page_tree_load(&fm_of(fm_vma_inode(vma))->pages,
					 pgoff) == phys;

	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	return ours;
}

static unsigned int filemap_vma_reclaim(struct mmap_region *vma, uint64_t pgoff,
					unsigned int npages)
{
	unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);
	struct filemap *fm = fm_of(fm_vma_inode(vma));
	unsigned int n = 0;

	for (; npages; npages--, pgoff++)
		n += fm_drop_unused(fm, pgoff, page_tree_load(&fm->pages, pgoff));
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	mod_node_page_state(NR_FILE_PAGES, -(long)n);
	return n;
}

static const struct vm_operations filemap_vm_ops = {
	.open = filemap_vma_open,
	.close = filemap_vma_close,
	.fault = filemap_fault,
	.page_mkwrite = filemap_page_mkwrite,
	.punch = filemap_punch,
	.can_unmap = filemap_can_unmap,
	.reclaim = filemap_vma_reclaim,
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
	if (inode->i_sb->io_op->mmap)
		return inode->i_sb->io_op->mmap(inode, vma);
	mutex_lock(&inode->i_map_mutex);
	ret = fm_make(inode, &fm);
	if (ret != 0)
		goto out;
	if (fm->users++ == 0)
	{
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		if (fm->list != &filemap_dirty)
			ihold(inode);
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
	bool put = false;
	int ret = 0;

	if (!fm)
		return 0;
	mutex_lock(&fm->wb_mutex);
	count = fm_take_dirty(fm, &first);
	if (count || READ_ONCE(fm->list) == &filemap_dirty)
	{
		/* A mapping that comes now faults at its first store. */
		if (count && READ_ONCE(fm->users))
			mapping_wrprotect_range(inode, first, count);
		mutex_lock(&inode->i_map_mutex);
		ret = fm_write_back(fm, FM_WRITEBACK);
		if (READ_ONCE(fm->list) == &filemap_dirty)
			put = fm_let_go(fm, true);
		mutex_unlock(&inode->i_map_mutex);
	}
	mutex_unlock(&fm->wb_mutex);
	/* The caller has one too: it is not the last. */
	if (put)
		iput(inode);
	return ret;
}

uint64_t nr_dirty_file_pages(void)
{
	return READ_ONCE(filemap_dirty_pages);
}

/* A file of @list that sync @sync did not write yet, referenced, or NULL. */
static struct inode *fm_next_to_sync(struct filemap **list, unsigned int sync)
{
	unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);
	struct inode *inode = NULL;
	struct filemap *fm = *list;

	/* One it did goes last, as those that are mapped meanwhile. */
	if (fm && fm->synced != sync)
	{
		fm_move(fm, list);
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
	while ((inode = fm_next_to_sync(&filemap_mapped, last_sync)) != NULL ||
	       (inode = fm_next_to_sync(&filemap_dirty, last_sync)) != NULL)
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
	if (inode && (READ_ONCE(inode->i_mapping) || atomic_read(&inode->i_mmapped)))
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

/* Files lack so much that who adds to it waits for the disk. */
static bool fm_too_dirty(void)
{
	return nr_dirty_file_pages() > pmm_total_frames() / FM_DIRTY_SHARE;
}

void filemap_balance_dirty(void)
{
	if (fm_too_dirty())
		filemap_writeback_all();
}

bool filemap_write_begin(struct inode *inode)
{
	struct filemap *fm;
	int ret;

	if (!fm_writes_late(inode) || !S_ISREG(inode->i_mode) ||
	    (inode->i_sb->s_flags & SB_NOCACHE))
		return false;
	/* Who dirties them waits for the disk: its file first. */
	if (fm_too_dirty())
		(void)filemap_writeback(inode);
	filemap_balance_dirty();
	if (!mm_cache_may_grow())
		return false;
	mutex_lock(&inode->i_map_mutex);
	ret = fm_make(inode, &fm);
	mutex_unlock(&inode->i_map_mutex);
	return ret == 0;
}

/* The bytes of page @index that a write of @end - @pos bytes at @pos covers. */
static size_t fm_span(uint64_t index, uint64_t pos, uint64_t end, size_t *in_page)
{
	const uint64_t start = index * FM_PAGE;
	const uint64_t from = pos > start ? pos : start;
	const uint64_t to = end < start + FM_PAGE ? end : start + FM_PAGE;

	*in_page = (size_t)(from - start);
	return (size_t)(to - from);
}

/*
 * The frame of page @index, referenced: the resident one, or a new one with
 * what the file has there, zeros past its end, or zeros alone if @whole: all
 * of it is about to be written. 0 or -errno.
 */
static int fm_write_frame(struct filemap *fm, uint64_t index, bool whole,
			  uintptr_t *phys)
{
	const size_t off = (size_t)index * FM_PAGE;
	size_t done = 0;
	size_t len;
	int ret;

	if (off < fm->size && fm_get_page(fm->inode, index, phys, &len) == 0)
		return 0;
	*phys = mm_alloc_frame(GFP_NOFS);
	if (!*phys)
		return -ENOMEM;
	paging_zero_phys_page(*phys);
	if (whole || off >= fm->size)
		return 0;
	len = fm->size - off < FM_PAGE ? fm->size - off : FM_PAGE;
	ret = vfs_pagecache_read(fm->inode, fm_page_va(*phys), len, (off_t)off,
				 &done);
	if (ret == 0 && done < len)
		ret = -EIO;
	if (ret != 0)
	{
		pmm_frame_put(*phys);
		*phys = 0;
	}
	return ret;
}

/*
 * The frame @phys, changed, is page @index, whose reference it takes over. It
 * may have been that one and gone meanwhile: it was clean. 0 or -ENOMEM.
 */
static int fm_put_changed(struct filemap *fm, uint64_t index, uintptr_t phys)
{
	unsigned long flags = ir0_spin_lock_irqsave(&filemap_lock);
	const uintptr_t page = page_tree_load(&fm->pages, index);
	int ret = page ? 0 : page_tree_store(&fm->pages, index, phys);

	if (!page && ret == 0)
		fm_count_pages(fm, 1);
	if (ret == 0)
		fm_set_dirty(fm, index, page ? page : phys);
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	if (page || ret != 0)
		pmm_frame_put(phys);
	else
		mod_node_page_state(NR_FILE_PAGES, 1);
	return ret;
}

/*
 * The write of filemap_write() in at most FM_WRITE_BATCH pages. The old
 * contents come first: once the file has blocks for a page, what the disk holds
 * there is not the file's.
 */
static int fm_write_some(struct filemap *fm, const uint8_t *buf, size_t count,
			 size_t *done, uint64_t pos)
{
	const uint64_t first = pos / FM_PAGE;
	const uint64_t end = pos + count;
	const unsigned int n = (unsigned int)(fm_pages((size_t)end) - first);
	uintptr_t frames[FM_WRITE_BATCH];
	unsigned long flags;
	unsigned int i;
	size_t in_page;
	size_t len;
	int ret = 0;

	*done = 0;
	for (i = 0; i < n; i++)
		frames[i] = 0;
	if (end > fm->size)
	{
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		/* Stores past the old end never reach the file. */
		fm_zero_tail(fm, fm->size);
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	}
	for (i = 0; i < n && ret == 0; i++)
	{
		len = fm_span(first + i, pos, end, &in_page);
		ret = fm_write_frame(fm, first + i, len == FM_PAGE, &frames[i]);
	}
	if (ret == 0)
		ret = vfs_pagecache_reserve(fm->inode, count, (off_t)pos, done);
	for (i = 0; i < n; i++)
	{
		const uint64_t start = (first + i) * FM_PAGE;
		const uint8_t *from;
		int err = 0;

		if (ret != 0 || pos + *done <= start)
		{
			if (frames[i])
				pmm_frame_put(frames[i]);
			continue;
		}
		len = fm_span(first + i, pos, pos + *done, &in_page);
		from = buf + (start + in_page - pos);
		memcpy(fm_page_va(frames[i]) + in_page, from, len);
		/* No memory for the tree: the file has the blocks for it. */
		if (fm_put_changed(fm, first + i, frames[i]) != 0)
			err = vfs_pagecache_writepage(fm->inode, from, len,
						      (off_t)(start + in_page));
		if (err != 0)
		{
			*done = start > pos ? (size_t)(start - pos) : 0;
			ret = *done ? 0 : err;
		}
	}
	if (ret == 0 && pos + *done > fm->size)
	{
		flags = ir0_spin_lock_irqsave(&filemap_lock);
		fm->size = (size_t)(pos + *done);
		ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	}
	return ret;
}

int filemap_write(struct inode *inode, const void *buf, size_t count,
		  size_t *done, off_t offset)
{
	struct filemap *fm = inode->i_mapping;
	uint64_t pos = (uint64_t)offset;
	unsigned long flags;
	int ret = 0;

	*done = 0;
	/* From here on its pages are not for reclaim. */
	flags = ir0_spin_lock_irqsave(&filemap_lock);
	if (fm->list != &filemap_mapped && fm->list != &filemap_dirty)
	{
		ihold(inode);
		fm_move(fm, &filemap_dirty);
	}
	ir0_spin_unlock_irqrestore(&filemap_lock, flags);
	while (count && ret == 0)
	{
		size_t len = FM_WRITE_BATCH * FM_PAGE - (size_t)(pos % FM_PAGE);
		size_t some;

		if (len > count)
			len = count;
		ret = fm_write_some(fm, (const uint8_t *)buf + *done, len, &some, pos);
		if (ret != 0)
			break;
		*done += some;
		pos += some;
		count -= some;
		if (some < len)
			break;
	}
	return ret;
}

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: shmem.c
 * Description: Memory that files name and mappings share (Linux mm/shmem.c).
 */

#include <ir0/atomic.h>
#include <ir0/err.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/mman.h>
#include <ir0/mm_alloc.h>
#include <ir0/mutex.h>
#include <ir0/page.h>
#include <ir0/page_tree.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/refcount.h>
#include <ir0/shmem.h>
#include <ir0/stat.h>
#include <ir0/uio.h>
#include <ir0/vma.h>
#include <ir0/vmstat.h>
#include <string.h>

#define PAGE_SZ PAGE_SIZE_4KB
/* Linux F_SEAL_*: what a memfd's seals stop. */
#define SEAL_SEAL		0x01u
#define SEAL_SHRINK		0x02u
#define SEAL_GROW		0x04u
#define SEAL_WRITE		0x08u
#define SEAL_FUTURE_WRITE	0x10u
#define SEAL_EXEC		0x20u
#define SEAL_ALL		0x3fu
#define SEAL_ANY_WRITE		(SEAL_WRITE | SEAL_FUTURE_WRITE)
/* Linux FALLOC_FL_KEEP_SIZE and FALLOC_FL_PUNCH_HOLE. */
#define FALLOC_KEEP_SIZE	0x1
#define FALLOC_PUNCH_HOLE	0x2

/*
 * One object per open file: memfd_create(2), a SysV segment or a shared
 * anonymous mapping. Its pages are made at the first access that needs them.
 */
struct shmem
{
	/* One write or truncate at a time, whole; taken before mmap_lock. */
	struct mutex write;
	/*
	 * size and pages. Inside mmap_lock, so never held over a copy to or
	 * from user memory: that takes a reference on the page instead.
	 */
	struct mutex lock;
	uint64_t size;
	struct page_tree pages;
	atomic_t mapped; /* regions that map it */
	/* Shared regions that may write it (Linux i_mmap_writable). */
	atomic_t writable;
	/* F_SEAL_*, under both locks; F_SEAL_SEAL but on a sealable memfd. */
	unsigned int seals;
	unsigned int mode; /* permission bits fstat(2) shows */
	/* Open files of it: a memfd reopened through /proc/<pid>/fd is two. */
	refcount_t files;
};

/* What a page nobody wrote reads as. */
static const char zero_page[PAGE_SZ];

static uint64_t shmem_pages(uint64_t bytes)
{
	return bytes / PAGE_SZ + (bytes % PAGE_SZ != 0);
}

/* Drop the pages from @index on. m->lock held, or @m has no user left. */
static void shmem_drop_pages(struct shmem *m, uint64_t index)
{
	uintptr_t phys;

	for (; (phys = page_tree_next(&m->pages, &index)) != 0; index++)
	{
		(void)page_tree_store(&m->pages, index, 0);
		pmm_free_frame(phys);
		shmem_account_page(-1);
	}
}

/* Page @index of @m, made when @make; 0 without it. m->lock held. */
static uintptr_t shmem_page(struct shmem *m, uint64_t index, int make)
{
	uintptr_t phys = page_tree_load(&m->pages, index);

	if (phys || !make)
		return phys;
	phys = mm_alloc_frame(GFP_KERNEL);
	if (!phys)
		return 0;
	paging_zero_phys_page(phys);
	if (page_tree_store(&m->pages, index, phys) != 0)
	{
		pmm_free_frame(phys);
		return 0;
	}
	shmem_account_page(1);
	return phys;
}

uint64_t shmem_size(const struct file *f)
{
	const struct shmem *m = f->private_data;

	return m->size;
}

uint64_t shmem_resident_pages(struct file *f)
{
	struct shmem *m = f->private_data;
	uint64_t count = 0;
	uint64_t i = 0;

	mutex_lock(&m->lock);
	for (; page_tree_next(&m->pages, &i); i++)
		count++;
	mutex_unlock(&m->lock);
	return count;
}

int shmem_truncate(struct file *f, uint64_t length)
{
	struct shmem *m = f->private_data;
	uintptr_t tail;
	int shrinks;

	if (length > SHMEM_MAX_SIZE)
		return -EFBIG;
	mutex_lock(&m->write);
	mutex_lock(&m->lock);
	/* Linux shmem_setattr(): the seals keep the size. */
	if ((length < m->size && (m->seals & SEAL_SHRINK)) ||
	    (length > m->size && (m->seals & SEAL_GROW)))
	{
		mutex_unlock(&m->lock);
		mutex_unlock(&m->write);
		return -EPERM;
	}
	shrinks = length < m->size;
	m->size = length;
	if (shrinks)
	{
		shmem_drop_pages(m, shmem_pages(length));
		tail = page_tree_load(&m->pages, length / PAGE_SZ);
		if (tail && length % PAGE_SZ)
			memset((char *)phys_to_virt(tail) + length % PAGE_SZ, 0,
			       PAGE_SZ - length % PAGE_SZ);
	}
	mutex_unlock(&m->lock);
	/* m->write keeps the size until the old pages are out of every mapping. */
	if (shrinks && atomic_read(&m->mapped))
		unmap_mapping_range(m, shmem_pages(length));
	mutex_unlock(&m->write);
	return 0;
}

/* The bytes from @pos to the end of its page, the object or @left; 0: none. */
static size_t shmem_chunk(const struct shmem *m, uint64_t pos, size_t left)
{
	size_t n = PAGE_SZ - (size_t)(pos % PAGE_SZ);

	if (pos >= m->size)
		return 0;
	if (n > m->size - pos)
		n = (size_t)(m->size - pos);
	return left < n ? left : n;
}

static int64_t shmem_read_at(struct shmem *m, struct iov_iter *to, uint64_t pos)
{
	size_t total = 0;

	while (iov_iter_count(to))
	{
		uintptr_t phys;
		size_t copied;
		size_t n;

		mutex_lock(&m->lock);
		n = shmem_chunk(m, pos, iov_iter_count(to));
		phys = n ? shmem_page(m, pos / PAGE_SZ, 0) : 0;
		if (phys)
			pmm_frame_get(phys);
		mutex_unlock(&m->lock);
		if (n == 0)
			break;
		copied = copy_to_iter((phys ? (const char *)phys_to_virt(phys) :
					      zero_page) + pos % PAGE_SZ, n, to);
		if (phys)
			pmm_frame_put(phys);
		total += copied;
		pos += copied;
		if (copied != n)
			return total ? (int64_t)total : -EFAULT;
	}
	return (int64_t)total;
}

static int64_t shmem_pread(struct file *f, void *buf, size_t count, uint64_t pos)
{
	struct iov_iter to;
	struct iovec iov;

	iov_iter_init_one(&to, &iov, buf, count);
	return shmem_read_at(f->private_data, &to, pos);
}

static int64_t shmem_read(struct file *f, struct iov_iter *to)
{
	int64_t ret;

	mutex_lock(&f->f_pos_lock);
	ret = shmem_read_at(f->private_data, to, f->offset);
	if (ret > 0)
		f->offset += (uint64_t)ret;
	mutex_unlock(&f->f_pos_lock);
	return ret;
}

/* Write @from at @pos, past the end too. m->write held. */
static int64_t shmem_write_at(struct shmem *m, struct iov_iter *from,
			      uint64_t pos)
{
	size_t total = 0;

	if (iov_iter_count(from) && pos >= SHMEM_MAX_SIZE)
		return -EFBIG;
	/* Linux shmem_write_begin(): sealed against writes. */
	if (iov_iter_count(from) && (m->seals & SEAL_ANY_WRITE))
		return -EPERM;
	while (iov_iter_count(from) && pos < SHMEM_MAX_SIZE)
	{
		size_t n = PAGE_SZ - (size_t)(pos % PAGE_SZ);
		uintptr_t phys;
		size_t copied;

		if (n > iov_iter_count(from))
			n = iov_iter_count(from);
		mutex_lock(&m->lock);
		/* ... or against growing, for the part past the end. */
		if ((m->seals & SEAL_GROW) && pos + n > m->size)
		{
			mutex_unlock(&m->lock);
			return total ? (int64_t)total : -EPERM;
		}
		phys = shmem_page(m, pos / PAGE_SZ, 1);
		if (phys)
			pmm_frame_get(phys);
		mutex_unlock(&m->lock);
		if (!phys)
			return total ? (int64_t)total : -ENOMEM;
		copied = copy_from_iter((char *)phys_to_virt(phys) + pos % PAGE_SZ,
					n, from);
		pmm_frame_put(phys);
		total += copied;
		pos += copied;
		mutex_lock(&m->lock);
		if (pos > m->size && copied)
			m->size = pos;
		mutex_unlock(&m->lock);
		if (copied != n)
			return total ? (int64_t)total : -EFAULT;
	}
	return (int64_t)total;
}

static int64_t shmem_pwrite(struct file *f, const void *buf, size_t count,
			    uint64_t pos)
{
	struct shmem *m = f->private_data;
	struct iov_iter from;
	struct iovec iov;
	int64_t ret;

	iov_iter_init_one(&from, &iov, (void *)buf, count);
	mutex_lock(&m->write);
	ret = shmem_write_at(m, &from, pos);
	mutex_unlock(&m->write);
	return ret;
}

static int64_t shmem_write(struct file *f, struct iov_iter *from)
{
	struct shmem *m = f->private_data;
	int64_t ret;

	mutex_lock(&f->f_pos_lock);
	mutex_lock(&m->write);
	if (f->flags & O_APPEND)
		f->offset = m->size;
	ret = shmem_write_at(m, from, f->offset);
	if (ret > 0)
		f->offset += (uint64_t)ret;
	mutex_unlock(&m->write);
	mutex_unlock(&f->f_pos_lock);
	return ret;
}

static int64_t shmem_llseek(struct file *f, off_t offset, int whence)
{
	int64_t ret;

	mutex_lock(&f->f_pos_lock);
	ret = file_seek(f, (off_t)shmem_size(f), offset, whence);
	mutex_unlock(&f->f_pos_lock);
	return ret;
}

/* Memory: there is nothing to write back (Linux noop_fsync()). */
static int shmem_fsync(struct file *f)
{
	(void)f;
	return 0;
}

/* Whether @vma may write its object's pages (VM_SHARED and VM_MAYWRITE). */
static int shmem_vma_writable(const struct mmap_region *vma)
{
	return (vma->flags & MAP_TYPE) != MAP_PRIVATE &&
	       !(vma->vm_flags & VMA_NOMAYWRITE);
}

static void shmem_vma_open(struct mmap_region *vma)
{
	struct shmem *m = vma->file->private_data;

	atomic_add(1, &m->mapped);
	if (shmem_vma_writable(vma))
		atomic_add(1, &m->writable);
}

static void shmem_vma_close(struct mmap_region *vma)
{
	struct shmem *m = vma->file->private_data;

	atomic_sub(1, &m->mapped);
	if (shmem_vma_writable(vma))
		atomic_sub(1, &m->writable);
}

uintptr_t shmem_read_mapping_page(struct file *f, uint64_t pgoff)
{
	struct shmem *m = f->private_data;
	uintptr_t phys = 0;

	mutex_lock(&m->lock);
	if (pgoff < shmem_pages(m->size))
		phys = shmem_page(m, pgoff, 1);
	if (phys)
		pmm_frame_get(phys);
	mutex_unlock(&m->lock);
	return phys;
}

static int shmem_fault(struct mmap_region *vma, uint64_t pgoff,
		       unsigned int flags, uintptr_t *phys)
{
	struct shmem *m = vma->file->private_data;
	int ret = -EFAULT;

	mutex_lock(&m->lock);
	if (pgoff < shmem_pages(m->size))
	{
		*phys = shmem_page(m, pgoff, !(flags & VMA_FAULT_CACHED));
		if (*phys)
			pmm_frame_get(*phys);
		ret = *phys ? 0 : (flags & VMA_FAULT_CACHED) ? -EAGAIN : -ENOMEM;
	}
	mutex_unlock(&m->lock);
	return ret;
}

static int shmem_punch(struct mmap_region *vma, uint64_t pgoff, size_t npages)
{
	struct shmem *m = vma->file->private_data;
	uint64_t i = pgoff;
	uintptr_t phys;

	mutex_lock(&m->lock);
	for (; (phys = page_tree_next(&m->pages, &i)) != 0 && i - pgoff < npages;
	     i++)
		memset(phys_to_virt(phys), 0, PAGE_SZ);
	mutex_unlock(&m->lock);
	return 0;
}

const struct vm_operations shmem_vm_ops = {
	.open = shmem_vma_open,
	.close = shmem_vma_close,
	.fault = shmem_fault,
	.punch = shmem_punch,
};

/*
 * Linux seal_check_write(): a write seal refuses a shared writable mapping,
 * and a shared read-only one can never be made writable.
 */
static int shmem_mmap(struct file *f, struct mmap_region *vma)
{
	struct shmem *m = f->private_data;
	int shared = (vma->flags & MAP_TYPE) != MAP_PRIVATE;

	mutex_lock(&m->lock);
	if (shared && (m->seals & SEAL_ANY_WRITE))
	{
		if (vma->prot & PROT_WRITE)
		{
			mutex_unlock(&m->lock);
			return -EPERM;
		}
		vma->vm_flags |= VMA_NOMAYWRITE;
	}
	vma->vm_ops = &shmem_vm_ops;
	vma->mapping = m;
	shmem_vma_open(vma);
	mutex_unlock(&m->lock);
	return 0;
}

static void shmem_release(struct file *f)
{
	struct shmem *m = f->private_data;

	if (!refcount_dec_and_test(&m->files))
		return;
	shmem_drop_pages(m, 0);
	page_tree_destroy(&m->pages);
	kfree(m);
}

static int shmem_getattr(struct file *f, stat_t *st)
{
	memset(st, 0, sizeof(*st));
	st->st_mode = S_IFREG | ((const struct shmem *)f->private_data)->mode;
	st->st_size = (off_t)shmem_size(f);
	st->st_blksize = PAGE_SIZE_4KB;
	st->st_blocks = (blkcnt_t)(shmem_resident_pages(f) *
				   (PAGE_SIZE_4KB / 512));
	return 0;
}

static const struct file_operations shmem_fops = {
	.type = FILE_SHMEM,
	.name = "memfd",
	.read_iter = shmem_read,
	.write_iter = shmem_write,
	.pread = shmem_pread,
	.pwrite = shmem_pwrite,
	.fsync = shmem_fsync,
	.llseek = shmem_llseek,
	.mmap = shmem_mmap,
	.release = shmem_release,
	.getattr = shmem_getattr,
};

struct file *shmem_file_setup(const char *name, uint64_t size, int flags)
{
	struct shmem *m = kcalloc(1, sizeof(*m));
	struct file *f;

	if (!m)
		return ERR_PTR(-ENOMEM);
	mutex_init(&m->write);
	mutex_init(&m->lock);
	m->size = size;
	m->seals = SEAL_SEAL;
	m->mode = 0777;
	refcount_set(&m->files, 1);
	f = file_alloc(&shmem_fops, m, O_RDWR | flags, name);
	if (IS_ERR(f))
		kfree(m);
	return f;
}

int shmem_zero_setup(struct mmap_region *vma)
{
	struct file *f = shmem_file_setup("/dev/zero (deleted)", vma->length, 0);

	if (IS_ERR(f))
		return (int)PTR_ERR(f);
	if (vma->file)
		fput(vma->file);
	vma->file = f;
	vma->pgoff = 0;
	return shmem_mmap(f, vma);
}

/* @f's object, when it is one of these files; NULL for any other. */
static struct shmem *shmem_of(struct file *f)
{
	return f->op == &shmem_fops ? f->private_data : NULL;
}

int shmem_init_seals(struct file *f, unsigned int seals)
{
	struct shmem *m = shmem_of(f);

	if (!m || (seals & ~SEAL_ALL))
		return -EINVAL;
	m->seals = seals;
	/* Linux memfd_create(MFD_NOEXEC_SEAL): no one may execute it. */
	if (seals & SEAL_EXEC)
		m->mode &= ~0111u;
	return 0;
}

int shmem_get_seals(struct file *f)
{
	struct shmem *m = shmem_of(f);

	return m ? (int)m->seals : -EINVAL;
}

int shmem_add_seals(struct file *f, unsigned int seals)
{
	struct shmem *m = shmem_of(f);
	int ret = 0;

	if (!m || (seals & ~SEAL_ALL))
		return -EINVAL;
	if ((f->flags & O_ACCMODE) == O_RDONLY)
		return -EPERM;
	/* Linux memfd_add_seals(): F_SEAL_EXEC implies W^X from the start. */
	if ((seals & SEAL_EXEC) && (m->mode & 0111u))
		seals |= SEAL_SHRINK | SEAL_GROW | SEAL_ANY_WRITE;
	mutex_lock(&m->write);
	mutex_lock(&m->lock);
	if (m->seals & SEAL_SEAL)
		ret = -EPERM;
	/* No shared mapping may write what F_SEAL_WRITE seals. */
	else if ((seals & SEAL_WRITE) && !(m->seals & SEAL_WRITE) &&
		 atomic_read(&m->writable))
		ret = -EBUSY;
	else
		m->seals |= seals;
	mutex_unlock(&m->lock);
	mutex_unlock(&m->write);
	return ret;
}

struct file *shmem_file_reopen(struct file *f, int flags)
{
	struct shmem *m = shmem_of(f);
	struct file *nf;

	if (!m)
		return ERR_PTR(-ENXIO);
	refcount_inc(&m->files);
	nf = file_alloc(&shmem_fops, m, flags & ~O_TRUNC, file_path(f));
	if (IS_ERR(nf))
		(void)refcount_dec_and_test(&m->files);
	return nf;
}

int shmem_fallocate(struct file *f, int mode, uint64_t offset, uint64_t len)
{
	struct shmem *m = shmem_of(f);
	uint64_t end = offset + len;
	uint64_t index;
	int ret = 0;

	if (!m)
		return -EOPNOTSUPP;
	if (mode & ~(FALLOC_KEEP_SIZE | FALLOC_PUNCH_HOLE))
		return -EOPNOTSUPP;
	if (end > SHMEM_MAX_SIZE)
		return -EFBIG;
	mutex_lock(&m->write);
	mutex_lock(&m->lock);
	if (mode & FALLOC_PUNCH_HOLE)
	{
		/*
		 * The hole reads as zeros; its pages stay, so that every mapping
		 * of them sees it (as madvise(MADV_REMOVE) here).
		 */
		if (m->seals & SEAL_ANY_WRITE)
			ret = -EPERM;
		for (index = offset / PAGE_SZ; !ret && index * PAGE_SZ < end; index++)
		{
			uintptr_t phys = page_tree_load(&m->pages, index);
			uint64_t from = index * PAGE_SZ > offset ? index * PAGE_SZ : offset;
			uint64_t to = (index + 1) * PAGE_SZ < end ? (index + 1) * PAGE_SZ : end;

			if (phys)
				memset((char *)phys_to_virt(phys) + from % PAGE_SZ, 0,
				       (size_t)(to - from));
		}
	}
	else if ((m->seals & SEAL_GROW) && end > m->size)
	{
		ret = -EPERM;
	}
	else
	{
		for (index = offset / PAGE_SZ; index * PAGE_SZ < end; index++)
		{
			if (!shmem_page(m, index, 1))
			{
				ret = -ENOSPC;
				break;
			}
		}
		if (!ret && !(mode & FALLOC_KEEP_SIZE) && end > m->size)
			m->size = end;
	}
	mutex_unlock(&m->lock);
	mutex_unlock(&m->write);
	return ret;
}

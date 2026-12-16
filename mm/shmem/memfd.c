/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: memfd.c
 * Description: Anonymous in-memory file for MAP_SHARED + SCM_RIGHTS.
 * And dont forget this is MDF!!
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/memfd.h>
#include <ir0/kmem.h>
#include <ir0/file.h>
#include <ir0/process.h>
#include <ir0/paging.h>
#include <ir0/mm_alloc.h>
#include <ir0/pmm.h>
#include <ir0/fcntl.h>
#include <ir0/cpu.h>
#include <ir0/mutex.h>
#include <ir0/overflow.h>
#include <ir0/uio.h>
#include <string.h>

#define MEMFD_MAX_PAGES 1024
#define PAGE_SZ 4096u

/*
 * One object per memfd_create() call, freed with its open file (Linux
 * shmem inode): bounded by RLIMIT_NOFILE and memory, not by a table.
 */
struct ir0_memfd
{
	/* One write or truncate at a time, whole; taken before mmap_lock. */
	struct mutex write;
	/*
	 * size, npages and frames. Inside mmap_lock, so never held over a copy
	 * to or from user memory: that takes a reference on the page instead.
	 */
	struct mutex lock;
	size_t size;
	size_t npages;
	uintptr_t *frames;
	char name[64];
};

static void memfd_free_frames(struct ir0_memfd *m)
{
	size_t i;

	for (i = 0; i < m->npages; i++)
	{
		if (m->frames[i])
			pmm_free_frame(m->frames[i]);
	}
	kfree(m->frames);
	m->frames = NULL;
	m->npages = 0;
	m->size = 0;
}

size_t ir0_memfd_size(const struct ir0_memfd *m)
{
	return m->size;
}

/* Give @m the length @length. m->lock held. */
static int memfd_resize(struct ir0_memfd *m, size_t length)
{
	size_t need;
	size_t i;
	uintptr_t *nf;

	if (length > (size_t)MEMFD_MAX_PAGES * PAGE_SZ)
		return -EINVAL;
	need = (length + PAGE_SZ - 1) / PAGE_SZ;
	if (need == m->npages)
	{
		m->size = length;
		return 0;
	}
	if (need < m->npages)
	{
		for (i = need; i < m->npages; i++)
		{
			if (m->frames[i])
				pmm_free_frame(m->frames[i]);
			m->frames[i] = 0;
		}
		m->npages = need;
		m->size = length;
		return 0;
	}
	nf = kcalloc(need, sizeof(uintptr_t));
	if (!nf)
		return -ENOMEM;
	memset(nf, 0, need * sizeof(uintptr_t));
	if (m->frames && m->npages)
		memcpy(nf, m->frames, m->npages * sizeof(uintptr_t));
	for (i = m->npages; i < need; i++)
	{
		uintptr_t phys = mm_alloc_frame(MM_ALLOC_DIRECT_RECLAIM);

		if (!phys)
		{
			while (i > m->npages)
			{
				i--;
				pmm_free_frame(nf[i]);
			}
			kfree(nf);
			return -ENOMEM;
		}
		nf[i] = phys;
		paging_zero_phys_page(phys);
	}
	if (m->frames)
		kfree(m->frames);
	m->frames = nf;
	m->npages = need;
	m->size = length;
	return 0;
}

int ir0_memfd_ftruncate(struct ir0_memfd *m, size_t length)
{
	int ret;

	mutex_lock(&m->write);
	mutex_lock(&m->lock);
	ret = memfd_resize(m, length);
	mutex_unlock(&m->lock);
	mutex_unlock(&m->write);
	return ret;
}

/*
 * The page of @m at @pos with a reference of its own, and how many of @left
 * bytes it serves; 0 past the end.
 */
static size_t memfd_get_page(struct ir0_memfd *m, uint64_t pos, size_t left,
			     uintptr_t *phys)
{
	size_t n = PAGE_SZ - (size_t)(pos % PAGE_SZ);

	mutex_lock(&m->lock);
	if (pos >= m->size)
		n = 0;
	else if (n > m->size - pos)
		n = m->size - (size_t)pos;
	if (n != 0)
	{
		*phys = m->frames[pos / PAGE_SZ];
		pmm_frame_get(*phys);
	}
	mutex_unlock(&m->lock);
	return left < n ? left : n;
}

static int memfd_map(struct ir0_memfd *m, address_space_root_t root,
		     uintptr_t va, size_t length, off_t offset,
		     uint64_t page_flags)
{
	size_t off_u;
	size_t map_len;
	size_t p;
	size_t start_page;
	size_t page_count;
	size_t map_end;

	if (offset < 0 || (size_t)offset >= m->size)
		return -EINVAL;
	off_u = (size_t)offset;
	if (off_u % PAGE_SZ)
		return -EINVAL;
	map_len = length;
	if (ir0_add_overflow(off_u, map_len, &map_end) || map_end > m->size)
		map_len = m->size - off_u;
	if (map_len > SIZE_MAX - (PAGE_SZ - 1))
		return -EINVAL;
	map_len = (map_len + PAGE_SZ - 1) & ~(size_t)(PAGE_SZ - 1);
	if (map_len == 0)
		return -EINVAL;
	start_page = off_u / PAGE_SZ;
	page_count = map_len / PAGE_SZ;
	if (start_page > m->npages || page_count > m->npages - start_page)
		return -EINVAL;
	if (va > UINTPTR_MAX - map_len)
		return -EINVAL;
	for (p = 0; p < page_count; p++)
	{
		size_t idx = start_page + p;

		if (!m->frames[idx])
			return -EINVAL;
		pmm_frame_get(m->frames[idx]);
		if (map_page_in_directory(root, va + p * PAGE_SZ, m->frames[idx],
					  page_flags) != 0)
		{
			pmm_frame_put(m->frames[idx]);
			while (p > 0)
			{
				p--;
				unmap_page_in_directory(root, va + p * PAGE_SZ);
			}
			return -ENOMEM;
		}
	}
	return (int)map_len;
}

int ir0_memfd_mmap(struct ir0_memfd *m, address_space_root_t root, uintptr_t va,
		   size_t length, off_t offset, uint64_t page_flags)
{
	int ret;

	mutex_lock(&m->lock);
	ret = memfd_map(m, root, va, length, offset, page_flags);
	mutex_unlock(&m->lock);
	return ret;
}

static int64_t memfd_read_at(struct ir0_memfd *m, struct iov_iter *to,
			     uint64_t pos)
{
	size_t count = iov_iter_count(to);
	size_t total = 0;
	uintptr_t phys;
	size_t n;
	int bad;

	while (total < count &&
	       (n = memfd_get_page(m, pos, count - total, &phys)) != 0)
	{
		bad = copy_to_iter((const char *)phys_to_virt(phys) +
					   pos % PAGE_SZ, n, to) != n;
		pmm_frame_put(phys);
		if (bad)
			return total ? (int64_t)total : -EFAULT;
		total += n;
		pos += n;
	}
	return (int64_t)total;
}

static int64_t memfd_pread(struct file *f, void *buf, size_t count,
			   uint64_t pos)
{
	struct iov_iter to;
	struct iovec iov;

	iov_iter_init_one(&to, &iov, buf, count);
	return memfd_read_at(f->private_data, &to, pos);
}

static int64_t memfd_read(struct file *f, struct iov_iter *to)
{
	int64_t ret;

	mutex_lock(&f->f_pos_lock);
	ret = memfd_read_at(f->private_data, to, f->offset);
	if (ret > 0)
		f->offset += (uint64_t)ret;
	mutex_unlock(&f->f_pos_lock);
	return ret;
}

/* Write @from at @pos. m->write held. */
static int64_t memfd_write_at(struct ir0_memfd *m, struct iov_iter *from,
			      uint64_t pos)
{
	const uint64_t limit = (uint64_t)MEMFD_MAX_PAGES * PAGE_SZ;
	size_t count = iov_iter_count(from);
	size_t total = 0;
	uintptr_t phys;
	size_t n;
	int ret = 0;
	int bad;

	if (count == 0)
		return 0;
	if (pos >= limit)
		return -EFBIG;
	if (count > limit - pos)
		count = (size_t)(limit - pos);
	mutex_lock(&m->lock);
	if (pos + count > m->size)
		ret = memfd_resize(m, (size_t)pos + count);
	mutex_unlock(&m->lock);
	if (ret != 0)
		return ret;
	while (total < count &&
	       (n = memfd_get_page(m, pos, count - total, &phys)) != 0)
	{
		bad = copy_from_iter((char *)phys_to_virt(phys) + pos % PAGE_SZ,
				     n, from) != n;
		pmm_frame_put(phys);
		if (bad)
			return total ? (int64_t)total : -EFAULT;
		total += n;
		pos += n;
	}
	return (int64_t)total;
}

static int64_t memfd_pwrite(struct file *f, const void *buf, size_t count,
			    uint64_t pos)
{
	struct ir0_memfd *m = f->private_data;
	struct iov_iter from;
	struct iovec iov;
	int64_t ret;

	iov_iter_init_one(&from, &iov, (void *)buf, count);
	mutex_lock(&m->write);
	ret = memfd_write_at(m, &from, pos);
	mutex_unlock(&m->write);
	return ret;
}

static int64_t memfd_write(struct file *f, struct iov_iter *from)
{
	struct ir0_memfd *m = f->private_data;
	int64_t ret;

	mutex_lock(&f->f_pos_lock);
	mutex_lock(&m->write);
	if (f->flags & O_APPEND)
		f->offset = m->size;
	ret = memfd_write_at(m, from, f->offset);
	if (ret > 0)
		f->offset += (uint64_t)ret;
	mutex_unlock(&m->write);
	mutex_unlock(&f->f_pos_lock);
	return ret;
}

static int64_t memfd_llseek(struct file *f, off_t offset, int whence)
{
	int64_t ret;

	mutex_lock(&f->f_pos_lock);
	ret = file_seek(f, (off_t)ir0_memfd_size(f->private_data), offset,
			whence);
	mutex_unlock(&f->f_pos_lock);
	return ret;
}

/* Memory: there is nothing to write back (Linux noop_fsync()). */
static int memfd_fsync(struct file *f)
{
	(void)f;
	return 0;
}

static void memfd_release(struct file *f)
{
	memfd_free_frames(f->private_data);
	kfree(f->private_data);
}

static const struct file_operations memfd_fops = {
	.type = FILE_MEMFD,
	.name = "memfd",
	.read_iter = memfd_read,
	.write_iter = memfd_write,
	.pread = memfd_pread,
	.pwrite = memfd_pwrite,
	.fsync = memfd_fsync,
	.llseek = memfd_llseek,
	.release = memfd_release,
};

int64_t sys_memfd_create(const char *uname, unsigned int flags)
{
	char name[64];
	struct ir0_memfd *m;
	int fd;

	if (flags & ~IR0_MFD_CLOEXEC)
		return -EINVAL;
	memset(name, 0, sizeof(name));
	if (uname && copy_from_user(name, uname, sizeof(name) - 1) != 0)
		return -EFAULT;
	m = kmalloc(sizeof(*m));
	if (!m)
		return -ENOMEM;
	memset(m, 0, sizeof(*m));
	mutex_init(&m->write);
	mutex_init(&m->lock);
	memcpy(m->name, name, sizeof(m->name));
	fd = anon_file_getfd(&memfd_fops, m,
			     O_RDWR | ((flags & IR0_MFD_CLOEXEC) ? O_CLOEXEC : 0));
	if (fd < 0)
		kfree(m);
	return fd;
}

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
#include <ir0/process.h>
#include <ir0/paging.h>
#include <ir0/mm_alloc.h>
#include <ir0/pmm.h>
#include <ir0/fcntl.h>
#include <ir0/cpu.h>
#include <ir0/overflow.h>
#include <string.h>

#define MEMFD_MAX_PAGES 1024
#define PAGE_SZ 4096u
#define MEMFD_MAGIC 0x4D464421u /* MFD! */

/*
 * One object per memfd_create() call, freed with its last reference (Linux
 * shmem inode): bounded by RLIMIT_NOFILE and memory, not by a table.
 */
struct ir0_memfd
{
	uint32_t magic;
	int refs;
	size_t size;
	size_t npages;
	uintptr_t *frames;
	char name[64];
};

static int ir0_memfd_is(const struct ir0_memfd *m)
{
	return m && m->magic == MEMFD_MAGIC;
}

void ir0_memfd_acquire(struct ir0_memfd *m)
{
	unsigned long irq_flags;

	if (!m || !ir0_memfd_is(m))
		return;

	irq_flags = irq_save();
	m->refs++;
	irq_restore(irq_flags);
}

static void memfd_free_frames(struct ir0_memfd *m)
{
	size_t i;

	if (!m || !m->frames)
		return;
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

void ir0_memfd_release(struct ir0_memfd *m)
{
	unsigned long irq_flags;
	int last;

	if (!m || !ir0_memfd_is(m))
		return;

	irq_flags = irq_save();
	if (m->refs > 0)
		m->refs--;
	last = (m->refs == 0);
	irq_restore(irq_flags);

	if (!last)
		return;
	memfd_free_frames(m);
	m->magic = 0;
	kfree(m);
}

size_t ir0_memfd_size(const struct ir0_memfd *m)
{
	return (m && ir0_memfd_is(m)) ? m->size : 0;
}

int ir0_memfd_ftruncate(struct ir0_memfd *m, size_t length)
{
	size_t need;
	size_t i;
	uintptr_t *nf;

	if (!m || !ir0_memfd_is(m))
		return -EINVAL;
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

int ir0_memfd_mmap(struct ir0_memfd *m, address_space_root_t root, uintptr_t va,
		   size_t length, off_t offset, uint64_t page_flags)
{
	size_t off_u;
	size_t map_len;
	size_t p;
	size_t start_page;
	size_t page_count;
	size_t map_end;

	if (!m || !ir0_memfd_is(m) || !root)
		return -EINVAL;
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

struct ir0_memfd *ir0_memfd_alloc(void)
{
	struct ir0_memfd *m = kmalloc(sizeof(*m));

	if (!m)
		return NULL;
	memset(m, 0, sizeof(*m));
	m->magic = MEMFD_MAGIC;
	m->refs = 1;
	return m;
}

int ir0_memfd_install_fd(struct ir0_memfd *m, int open_flags, int cloexec)
{
	fd_entry_t *tab;
	int fd;

	if (!m || !ir0_memfd_is(m) || !process_get_current())
		return -EINVAL;
	fd = fd_alloc_lowest(3);
	if (fd < 0)
		return fd;
	tab = get_process_fd_table();
	if (!tab)
		return -ESRCH;
	memset(&tab[fd], 0, sizeof(tab[fd]));
	tab[fd].in_use = true;
	tab[fd].is_memfd = true;
	tab[fd].vfs_file = m;
	tab[fd].flags = open_flags;
	if (cloexec)
		tab[fd].fd_flags = FD_CLOEXEC;
	fd_slot_note_created(&tab[fd]);
	return fd;
}

int64_t sys_memfd_create(const char *uname, unsigned int flags)
{
	char name[64];
	struct ir0_memfd *m;
	int fd;

	if (!process_get_current())
		return -ESRCH;
	if (flags & ~IR0_MFD_CLOEXEC)
		return -EINVAL;
	memset(name, 0, sizeof(name));
	if (uname)
	{
		if (copy_from_user(name, uname, sizeof(name) - 1) != 0)
			return -EFAULT;
	}
	m = ir0_memfd_alloc();
	if (!m)
		return -ENOMEM;
	memcpy(m->name, name, sizeof(m->name) - 1);
	fd = ir0_memfd_install_fd(m, O_RDWR, (flags & IR0_MFD_CLOEXEC) ? 1 : 0);
	if (fd < 0)
	{
		ir0_memfd_release(m);
		return fd;
	}
	return fd;
}

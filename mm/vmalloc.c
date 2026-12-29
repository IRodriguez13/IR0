/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: vmalloc.c
 * Description: vmap() and vmalloc() (Linux mm/vmalloc.c): frames from
 * anywhere in RAM seen at contiguous kernel addresses, in a window each
 * ISA places in its kernel half (IR0_VMALLOC_START, IR0_VMALLOC_SIZE).
 * Areas are kept in address order with a guard page after each; their
 * page tables, like Linux's, stay once made, so every root and CPU keeps
 * reaching them.
 */

#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mm_alloc.h>
#include <ir0/mutex.h>
#include <ir0/page.h>
#include <ir0/page_table_pool.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/tlb_sync.h>
#include <ir0/vmalloc.h>
#include <asm/pgtable.h>
#include <config.h>
#include <string.h>

#define VM_PAGE		4096UL
#define VM_ALLOC	0x00000002UL	/* Linux VM_ALLOC: vmalloc() made the frames */
/* Up to here kvzalloc() asks for frames that follow each other. */
#define KVMALLOC_DIRECT	(8 * VM_PAGE)

struct vm_struct
{
	struct vm_struct *next;
	uintptr_t addr;
	size_t size;		/* mapped bytes, guard page excluded */
	unsigned long flags;
};

static DEFINE_MUTEX(vmap_lock);
static struct vm_struct *vmlist;	/* in address order */
static uint64_t *vm_root;

int vmalloc_init(void)
{
	size_t idx[4];
	uintptr_t table;

	if (!IR0_VMALLOC_SIZE)
		return 0;
	vm_root = mm_kernel_half_root();
	if (!vm_root)
		return -ENODEV;
	/* The root slot's table now, so the roots made later copy it. */
	mm_va_indices((uintptr_t)IR0_VMALLOC_START, idx);
	if (mm_pte_present(vm_root[idx[0]]))
		return 0;
	table = page_table_frame_alloc(GFP_KERNEL);
	if (!table)
		return -ENOMEM;
	memset(phys_to_virt(table), 0, VM_PAGE);
	vm_root[idx[0]] = mm_make_table_pte(table, 0);
	return 0;
}

/* A free range of @size bytes plus a guard page; vmap_lock held. */
static struct vm_struct *vm_area_alloc(size_t size, unsigned long flags)
{
	struct vm_struct **link = &vmlist;
	struct vm_struct *area;
	uintptr_t addr = (uintptr_t)IR0_VMALLOC_START;
	uintptr_t end = (uintptr_t)(IR0_VMALLOC_START + IR0_VMALLOC_SIZE);

	for (; *link; link = &(*link)->next)
	{
		if ((*link)->addr - addr >= size + VM_PAGE)
			break;
		addr = (*link)->addr + (*link)->size + VM_PAGE;
	}
	if (addr > end || end - addr < size + VM_PAGE)
		return NULL;
	area = kmalloc(sizeof(*area));
	if (!area)
		return NULL;
	memset(area, 0, sizeof(*area));
	area->addr = addr;
	area->size = size;
	area->flags = flags;
	area->next = *link;
	*link = area;
	return area;
}

/* Take the area at @addr out of the list; vmap_lock held. */
static struct vm_struct *vm_area_find_remove(uintptr_t addr)
{
	struct vm_struct **link;

	for (link = &vmlist; *link; link = &(*link)->next)
	{
		struct vm_struct *area = *link;

		if (area->addr == addr)
		{
			*link = area->next;
			return area;
		}
	}
	return NULL;
}

/* Drop the mappings of @area's first @mapped pages, then flush every CPU. */
static void vm_area_unmap(const struct vm_struct *area, size_t mapped)
{
	size_t i;

	for (i = 0; i < mapped; i++)
		(void)unmap_page_in_directory(vm_root, area->addr + i * VM_PAGE);
	/* Kernel addresses are in every root: Linux flush_tlb_kernel_range(). */
	mm_tlb_sync_kernel();
}

void *vmap(const uintptr_t *pages, unsigned int count, unsigned long flags, uint64_t prot)
{
	struct vm_struct *area;
	unsigned int i;

	if (!pages || !count || !vm_root || count > IR0_VMALLOC_SIZE / VM_PAGE)
		return NULL;
	mutex_lock(&vmap_lock);
	area = vm_area_alloc((size_t)count * VM_PAGE, flags);
	if (!area)
	{
		mutex_unlock(&vmap_lock);
		return NULL;
	}
	for (i = 0; i < count; i++)
	{
		/* unmap_page_in_directory() drops a RAM frame's reference. */
		if (pages[i] >= pmm_get_start() && pages[i] < pmm_get_end())
			pmm_frame_get(pages[i]);
		if (map_page_in_directory(vm_root, area->addr + (uint64_t)i * VM_PAGE, pages[i],
					  prot) != 0)
		{
			if (pages[i] >= pmm_get_start() && pages[i] < pmm_get_end())
				pmm_frame_put(pages[i]);
			vm_area_unmap(area, i);
			(void)vm_area_find_remove(area->addr);
			mutex_unlock(&vmap_lock);
			kfree(area);
			return NULL;
		}
	}
	mutex_unlock(&vmap_lock);
	return (void *)area->addr;
}

static struct vm_struct *vm_remove(const void *addr)
{
	struct vm_struct *area;

	if (!addr)
		return NULL;
	mutex_lock(&vmap_lock);
	area = vm_area_find_remove((uintptr_t)addr);
	if (area)
		vm_area_unmap(area, area->size / VM_PAGE);
	mutex_unlock(&vmap_lock);
	return area;
}

void vunmap(const void *addr)
{
	struct vm_struct *area = vm_remove(addr);

	kfree(area);
}

static void *vmalloc_frames(size_t size, int zero)
{
	unsigned int count = (unsigned int)((size + VM_PAGE - 1) / VM_PAGE);
	uintptr_t *pages;
	void *addr = NULL;
	unsigned int i;

	if (!size || size > IR0_VMALLOC_SIZE)
		return NULL;
	pages = kmalloc(count * sizeof(*pages));
	if (!pages)
		return NULL;
	for (i = 0; i < count; i++)
	{
		pages[i] = mm_alloc_frame(GFP_KERNEL);
		if (!pages[i])
			break;
		if (zero)
			paging_zero_phys_page(pages[i]);
	}
	if (i == count)
		addr = vmap(pages, count, VM_ALLOC, PAGE_KERNEL);
	/*
	 * The mapping holds its own reference: ours goes either way, and
	 * vfree() frees the frames when it unmaps them.
	 */
	while (i-- > 0)
		pmm_free_frame(pages[i]);
	kfree(pages);
	return addr;
}

void *vmalloc(size_t size)
{
	return vmalloc_frames(size, 0);
}

void *vzalloc(size_t size)
{
	return vmalloc_frames(size, 1);
}

void vfree(const void *addr)
{
	vunmap(addr);
}

int is_vmalloc_addr(const void *addr)
{
	uintptr_t at = (uintptr_t)addr;

	return at - IR0_VMALLOC_START < IR0_VMALLOC_SIZE;
}

void *kvzalloc(size_t size)
{
	void *p = size > KVMALLOC_DIRECT ? vzalloc(size) : NULL;

	/* A platform without the window has only this. */
	return p ? p : kmalloc(size);
}

void kvfree(const void *addr)
{
	if (is_vmalloc_addr(addr))
		vfree(addr);
	else
		kfree((void *)addr);
}

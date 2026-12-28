/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: kmem.c
 * Description: Kernel heap API (kmalloc/kfree): small blocks from the size
 *              classes (slab.c), larger ones as whole frames (Linux
 *              kmalloc_large()), the fixed heap for kmalloc_aligned() and
 *              as the fallback
 */

#include <ir0/kmem.h>
#include <ir0/pmm.h>
#include <string.h>
#include <mm/alloc/allocator.h>
#include <mm/alloc/slab.h>
#include <ir0/oops.h>
#include <ir0/mm_diag.h>
#include <ir0/overflow.h>

#define KMALLOC_LARGE_MAGIC	0x4b4c415247453031ULL /* "KLARGE01" */

/* Ahead of a large block: its frames, for kfree(). 16 bytes, as heap blocks. */
struct kmalloc_large
{
	uint64_t magic;
	uint64_t frames;
};

static int kmem_ptr_in_heap(const void *ptr)
{
	return (uintptr_t)ptr >= SIMPLE_HEAP_START &&
	       (uintptr_t)ptr < SIMPLE_HEAP_END;
}

/*
 * A block of one frame exactly, what a buffer of a page asks for: a header
 * would make it two. The frame's owner class says it is a block.
 */
static void *kmalloc_frame(void)
{
	uintptr_t phys = pmm_alloc_frame();

	if (!phys)
		return NULL;
	pmm_frame_set_owner_class(phys, PMM_OWNER_KMALLOC, -1);
	/* Zeroed, as every kmalloc() block. */
	return memset(phys_to_virt(phys), 0, PMM_FRAME_SIZE);
}

static int kfree_frame(void *ptr)
{
	uintptr_t phys = virt_to_phys(ptr);

	if (phys < pmm_get_start() || phys >= pmm_get_end() ||
	    pmm_frame_owner_class(phys) != PMM_OWNER_KMALLOC)
		return HEAP_BLOCK_BAD;
	pmm_free_frame(phys);
	return HEAP_BLOCK_OK;
}

/* Physically contiguous frames through the direct map; NULL if none. */
static void *kmalloc_large(size_t size)
{
	size_t bytes = size + sizeof(struct kmalloc_large);
	size_t frames = (bytes + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
	struct kmalloc_large *head;
	uintptr_t phys;
	size_t k;

	if (bytes < size)
		return NULL;
	phys = pmm_alloc_frames(frames);
	if (!phys)
		return NULL;
	/* Kernel data, whoever's syscall asked for it. */
	for (k = 0; k < frames; k++)
		pmm_frame_set_owner_class(phys + k * PMM_FRAME_SIZE,
					  PMM_OWNER_KERNEL, -1);
	head = phys_to_virt(phys);
	/* Zeroed, as every kmalloc() block (kcalloc() relies on it). */
	memset(head, 0, frames * PMM_FRAME_SIZE);
	head->magic = KMALLOC_LARGE_MAGIC;
	head->frames = frames;
	return head + 1;
}

/* The header of a kmalloc_large() block at @ptr, or NULL if it is not one. */
static struct kmalloc_large *kmalloc_large_head(const void *ptr)
{
	struct kmalloc_large *head;
	uintptr_t phys;

	if (((uintptr_t)ptr & (PMM_FRAME_SIZE - 1)) != sizeof(*head))
		return NULL;
	head = (struct kmalloc_large *)ptr - 1;
	phys = virt_to_phys(head);
	if (phys < pmm_get_start() || phys >= pmm_get_end() ||
	    pmm_frame_owner_class(phys) != PMM_OWNER_KERNEL ||
	    head->magic != KMALLOC_LARGE_MAGIC)
		return NULL;
	return head;
}

static void kfree_large(struct kmalloc_large *head)
{
	uintptr_t phys = virt_to_phys(head);
	size_t frames = head->frames;
	size_t k;

	head->magic = 0;
	for (k = 0; k < frames; k++)
		pmm_free_frame(phys + k * PMM_FRAME_SIZE);
}

void *kmalloc(size_t size)
{
	void *ptr;

	if (unlikely(size == 0))
		return NULL;
	if (mm_diag_fault_hit("kmem.alloc"))
		return NULL;
	/*
	 * Small blocks from the size classes, the rest whole frames; both grow
	 * with RAM. The fixed heap is the fallback when the PMM has no frame.
	 */
	if (size <= SLAB_MAX_SIZE)
		ptr = slab_alloc(size);
	else
		ptr = size == PMM_FRAME_SIZE ? kmalloc_frame() : kmalloc_large(size);
	if (ptr)
		return ptr;
	if (unlikely(size > SIMPLE_HEAP_SIZE))
		return NULL;
	return heap_alloc(size);
}

void *kcalloc(size_t n, size_t size)
{
	size_t bytes;

	if (ir0_mul_overflow(n, size, &bytes))
		return NULL;
	return kmalloc(bytes);
}

/*
 * The block is over-allocated by alignment - 1 plus one pointer; the raw
 * heap pointer is stored in the word just below the aligned address so
 * kfree_aligned() can hand it back to the backend.
 */
void *kmalloc_aligned(size_t size, size_t alignment)
{
	size_t total_size;
	size_t padding;
	uintptr_t aligned_addr;
	void *raw_ptr;

	if (unlikely(size == 0 || alignment == 0))
		return NULL;
	if (unlikely((alignment & (alignment - 1)) != 0))
		return NULL;
	if (unlikely(size > SIMPLE_HEAP_SIZE))
		return NULL;
	if (ir0_add_overflow(alignment - 1, sizeof(void *), &padding) ||
	    ir0_add_overflow(size, padding, &total_size))
		return NULL;

	raw_ptr = heap_alloc(total_size);
	if (!raw_ptr)
		return NULL;

	aligned_addr = ((uintptr_t)raw_ptr + sizeof(void *) + alignment - 1) &
		       ~(alignment - 1);
	((void **)aligned_addr)[-1] = raw_ptr;
	return (void *)aligned_addr;
}

/* A bad block is reported at the kfree call site, not inside the heap. */
static void kmem_free_or_panic(void *raw, const char *file, int line,
			       const char *caller)
{
	int ret = heap_free(raw);

	if (likely(ret == HEAP_BLOCK_OK))
		return;
	panicex(ret == HEAP_BLOCK_FREE ? "kfree: double free" :
					 "kfree: not a heap block",
		PANIC_MEM, file, line, caller);
}

void __kfree_checked(void *ptr, const char *file, int line, const char *caller)
{
	struct kmalloc_large *head;
	int ret;

	if (unlikely(!ptr))
		return;
	if (kmem_ptr_in_heap(ptr))
	{
		kmem_free_or_panic(ptr, file, line, caller);
		return;
	}
	/* A large block starts 16 bytes into its frame, a slab object never. */
	if (((uintptr_t)ptr & (PMM_FRAME_SIZE - 1)) != sizeof(*head))
	{
		ret = (uintptr_t)ptr & (PMM_FRAME_SIZE - 1) ? slab_free(ptr) :
							      kfree_frame(ptr);
		if (likely(ret == HEAP_BLOCK_OK))
			return;
		panicex(ret == HEAP_BLOCK_FREE ? "kfree: double free" :
						 "kfree: not a heap block",
			PANIC_MEM, file, line, caller);
	}
	head = kmalloc_large_head(ptr);
	if (unlikely(!head))
		panicex("kfree: pointer out of heap range", PANIC_MEM, file,
			line, caller);
	kfree_large(head);
}

void __kfree_aligned_checked(void *ptr, const char *file, int line, const char *caller)
{
	if (unlikely(!ptr))
		return;
	if (unlikely(!kmem_ptr_in_heap(ptr)))
		panicex("kfree_aligned: pointer out of heap range", PANIC_MEM, file, line, caller);
	kmem_free_or_panic(((void **)ptr)[-1], file, line, caller);
}

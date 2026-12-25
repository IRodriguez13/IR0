/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: slab.c
 * Description: small kmalloc() blocks in size classes (Linux kmalloc-N
 *              caches). A slab is one PMM frame: a header, then objects of
 *              one size. Slabs come from the PMM as needed, so the kernel's
 *              small objects grow with RAM; each class has its own lock.
 */

#include <ir0/page.h>
#include <ir0/pmm.h>
#include <ir0/spinlock.h>
#include <stdint.h>
#include <string.h>
#include <mm/alloc/allocator.h>
#include <mm/alloc/slab.h>

#define SLAB_MAGIC	0x534c4142U	/* "SLAB" */
#define SLAB_MAP_WORDS	4U		/* a bit per object: 256 of 16 bytes */
/* Wholly free slabs a class keeps for the next burst; more go back. */
#define SLAB_KEEP_EMPTY	1U

/* At the start of each slab's frame. */
struct slab
{
	uint32_t magic;
	uint16_t size;
	uint16_t nr;		/* objects in the frame */
	uint16_t inuse;
	uint16_t class;		/* index in slab_classes[] */
	uint32_t reserved;
	struct slab *next;	/* on the class's partial list */
	struct slab *prev;
	uint64_t map[SLAB_MAP_WORDS];	/* set: the object is handed out */
};

_Static_assert(sizeof(struct slab) <= SLAB_HDR_SIZE, "slab header overflows");
_Static_assert(SLAB_HDR_SIZE % 16U == 0, "objects stay 16-byte aligned");
_Static_assert((PMM_FRAME_SIZE - SLAB_HDR_SIZE) / 16U <= SLAB_MAP_WORDS * 64U,
	       "the map covers the smallest class");

struct slab_class
{
	ir0_spinlock_t lock;
	struct slab *partial;	/* slabs with a free object */
	size_t empty;		/* partial slabs with no object handed out */
	size_t slabs;
	size_t objects;
};

/* Multiples of 16, as heap blocks; a frame wastes at most one object. */
static const uint16_t slab_sizes[] = {
	16, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, SLAB_MAX_SIZE,
};

#define SLAB_CLASSES (sizeof(slab_sizes) / sizeof(slab_sizes[0]))

static struct slab_class slab_classes[SLAB_CLASSES] = {
	[0 ... SLAB_CLASSES - 1] = { .lock = IR0_SPINLOCK_INIT(IR0_LOCK_HEAP) },
};

static unsigned int slab_class_of(size_t size)
{
	unsigned int i;

	for (i = 0; i < SLAB_CLASSES; i++)
	{
		if (size <= slab_sizes[i])
			return i;
	}
	return SLAB_CLASSES;
}

static void slab_link(struct slab_class *c, struct slab *s)
{
	s->prev = NULL;
	s->next = c->partial;
	if (c->partial)
		c->partial->prev = s;
	c->partial = s;
}

static void slab_unlink(struct slab_class *c, struct slab *s)
{
	if (s->prev)
		s->prev->next = s->next;
	else
		c->partial = s->next;
	if (s->next)
		s->next->prev = s->prev;
	s->next = NULL;
	s->prev = NULL;
}

/* A new slab of class @class from the PMM, not on any list; NULL if none. */
static struct slab *slab_new(unsigned int class)
{
	uintptr_t phys = pmm_alloc_frames(1);
	struct slab *s;

	if (!phys)
		return NULL;
	pmm_frame_set_owner_class(phys, PMM_OWNER_KERNEL, -1);
	s = phys_to_virt(phys);
	memset(s, 0, sizeof(*s));
	s->magic = SLAB_MAGIC;
	s->size = slab_sizes[class];
	s->nr = (uint16_t)((PMM_FRAME_SIZE - SLAB_HDR_SIZE) / s->size);
	s->class = (uint16_t)class;
	return s;
}

/* Hand out the first free object of @s, which has one. Class lock held. */
static void *slab_take(struct slab_class *c, struct slab *s)
{
	unsigned int w;
	unsigned int bit;
	unsigned int idx = 0;

	for (w = 0; w < SLAB_MAP_WORDS; w++)
	{
		if (s->map[w] != UINT64_MAX)
		{
			bit = (unsigned int)__builtin_ctzll(~s->map[w]);
			idx = w * 64U + bit;
			break;
		}
	}
	s->map[idx / 64U] |= 1ULL << (idx % 64U);
	if (s->inuse++ == 0)
		c->empty--;
	if (s->inuse == s->nr)
		slab_unlink(c, s);
	c->objects++;
	return (uint8_t *)s + SLAB_HDR_SIZE + (size_t)idx * s->size;
}

void *slab_alloc(size_t size)
{
	unsigned int class = slab_class_of(size);
	struct slab_class *c;
	struct slab *s;
	unsigned long flags;
	void *obj;

	if (size == 0 || class == SLAB_CLASSES)
		return NULL;
	c = &slab_classes[class];
	flags = ir0_spin_lock_irqsave(&c->lock);
	if (!c->partial)
	{
		/* The PMM is not called under the class lock. */
		ir0_spin_unlock_irqrestore(&c->lock, flags);
		s = slab_new(class);
		if (!s)
			return NULL;
		flags = ir0_spin_lock_irqsave(&c->lock);
		slab_link(c, s);
		c->slabs++;
		c->empty++;
	}
#ifdef IR0_KERNEL_TESTS
	heap_locked_test_hook();
#endif
	obj = slab_take(c, c->partial);
	ir0_spin_unlock_irqrestore(&c->lock, flags);
	/* Zeroed, as every kmalloc() block (kcalloc() relies on it). */
	memset(obj, 0, slab_sizes[class]);
	return obj;
}

int slab_free(void *ptr)
{
	uintptr_t base = (uintptr_t)ptr & ~((uintptr_t)PMM_FRAME_SIZE - 1);
	struct slab *s = (struct slab *)base;
	struct slab *gone = NULL;
	struct slab_class *c;
	unsigned long flags;
	size_t off = (uintptr_t)ptr - base;
	size_t idx;
	uint64_t bit;

	if (s->magic != SLAB_MAGIC || s->class >= SLAB_CLASSES ||
	    off < SLAB_HDR_SIZE || (off - SLAB_HDR_SIZE) % s->size != 0)
		return HEAP_BLOCK_BAD;
	idx = (off - SLAB_HDR_SIZE) / s->size;
	if (idx >= s->nr)
		return HEAP_BLOCK_BAD;
	bit = 1ULL << (idx % 64U);
	c = &slab_classes[s->class];
	flags = ir0_spin_lock_irqsave(&c->lock);
	if (!(s->map[idx / 64U] & bit))
	{
		ir0_spin_unlock_irqrestore(&c->lock, flags);
		return HEAP_BLOCK_FREE;
	}
	s->map[idx / 64U] &= ~bit;
	if (s->inuse-- == s->nr)
		slab_link(c, s);
	c->objects--;
	if (s->inuse == 0)
	{
		if (c->empty >= SLAB_KEEP_EMPTY)
		{
			slab_unlink(c, s);
			c->slabs--;
			gone = s;
		}
		else
		{
			c->empty++;
		}
	}
	ir0_spin_unlock_irqrestore(&c->lock, flags);
	if (gone)
	{
		gone->magic = 0;
		pmm_free_frame(virt_to_phys(gone));
	}
	return HEAP_BLOCK_OK;
}

void slab_stats(size_t *total, size_t *used, size_t *allocs)
{
	size_t t = 0;
	size_t u = 0;
	size_t a = 0;
	unsigned long flags;
	unsigned int i;

	for (i = 0; i < SLAB_CLASSES; i++)
	{
		flags = ir0_spin_lock_irqsave(&slab_classes[i].lock);
		t += slab_classes[i].slabs * PMM_FRAME_SIZE;
		u += slab_classes[i].objects * slab_sizes[i];
		a += slab_classes[i].objects;
		ir0_spin_unlock_irqrestore(&slab_classes[i].lock, flags);
	}
	if (total)
		*total = t;
	if (used)
		*used = u;
	if (allocs)
		*allocs = a;
}

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: swap.c
 * Description: Swap-area table, slot refcounts, and /proc/swaps formatting.
 */

#include "swap_internal.h"
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/reclaim.h>
#include <ir0/swap.h>
#include <ir0/spinlock.h>
#include <string.h>

#define SWAP_CLUSTER_MAX 32U

static struct ir0_swap_area g_areas[IR0_SWAP_MAX_AREAS];
/* Guards g_areas (bitmaps, reference counts, in-use counts). */
static ir0_spinlock_t swap_area_lock = IR0_SPINLOCK_INIT(IR0_LOCK_RECLAIM);
static int g_inited;
/*
 * Linux least_priority: an area turned on without SWAP_FLAG_PREFER takes
 * the next priority below the last one given that way, -2 first.
 */
static int least_priority = -1;


static int bitmap_test(const uint8_t *map, uint32_t bit)
{
	return (map[bit / 8U] & (uint8_t)(1U << (bit % 8U))) != 0;
}

static void bitmap_set(uint8_t *map, uint32_t bit)
{
	map[bit / 8U] |= (uint8_t)(1U << (bit % 8U));
}

static void bitmap_clear(uint8_t *map, uint32_t bit)
{
	map[bit / 8U] &= (uint8_t)~(1U << (bit % 8U));
}

struct ir0_swap_area *ir0_swap_area_at(unsigned type)
{
	if (type >= IR0_SWAP_MAX_AREAS || !g_areas[type].used)
		return NULL;
	return &g_areas[type];
}

unsigned ir0_swap_area_count(void)
{
	unsigned n = 0;
	unsigned i;

	for (i = 0; i < IR0_SWAP_MAX_AREAS; i++)
	{
		if (g_areas[i].used)
			n++;
	}
	return n;
}

int ir0_swap_map_lba(const struct ir0_swap_area *area, uint64_t page,
		     uint64_t *lba_out)
{
	const struct ir0_swap_extent *e;
	size_t low = 0;
	size_t high;

	if (!area || !lba_out || page == 0 || page > area->last_page)
		return -EINVAL;
	high = area->nextent;
	/* The last extent that starts at @page or before. */
	while (high - low > 1)
	{
		size_t middle = low + (high - low) / 2;

		if (area->extents[middle].file_page <= page)
			low = middle;
		else
			high = middle;
	}
	e = &area->extents[low];
	if (page >= e->file_page && page - e->file_page < e->nr_pages)
	{
		uint64_t delta = page - e->file_page;

		if (e->phys_lba > UINT64_MAX - delta * 8ULL)
			return -EFBIG;
		*lba_out = e->phys_lba + delta * 8ULL;
		return 0;
	}
	return -ENOENT;
}

static void area_free_meta(struct ir0_swap_area *a)
{
	if (a->bitmap)
		kfree(a->bitmap);
	if (a->refs)
		kfree(a->refs);
	if (a->state)
		kfree(a->state);
	if (a->extents)
		kfree(a->extents);
	memset(a, 0, sizeof(*a));
}

int ir0_swap_area_install(const char *path, int kind, int flags, dev_t dev,
			  const struct ir0_swap_extent *extents, size_t nextent,
			  uint32_t last_page)
{
	unsigned long irq_flags;
	struct ir0_swap_area *slot = NULL;
	size_t bitmap_bytes;
	unsigned i;

	if (!path || path[0] == '\0' || !extents || nextent == 0)
		return -EINVAL;
	if (kind != IR0_SWAP_KIND_BLOCK && kind != IR0_SWAP_KIND_FILE)
		return -EINVAL;
	if (last_page == 0 || last_page >= IR0_SWAP_MAX_PAGES)
		return -EINVAL;
	if (dev == 0)
		return -ENODEV;

	irq_flags = ir0_spin_lock_irqsave(&swap_area_lock);
	for (i = 0; i < IR0_SWAP_MAX_AREAS; i++)
	{
		if (g_areas[i].used && strcmp(g_areas[i].path, path) == 0)
		{
			ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
			return -EBUSY;
		}
	}
	for (i = 0; i < IR0_SWAP_MAX_AREAS; i++)
	{
		if (!g_areas[i].used)
		{
			slot = &g_areas[i];
			break;
		}
	}
	if (!slot)
	{
		ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
		return -EPERM;
	}

	memset(slot, 0, sizeof(*slot));
	bitmap_bytes = ((size_t)last_page + 1U + 7U) / 8U;
	slot->bitmap = kmalloc(bitmap_bytes);
	slot->refs = kcalloc((size_t)last_page + 1U, sizeof(uint16_t));
	slot->state = kmalloc((size_t)last_page + 1U);
	slot->extents = kmalloc(nextent * sizeof(*extents));
	if (!slot->bitmap || !slot->refs || !slot->state || !slot->extents)
	{
		area_free_meta(slot);
		ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
		return -ENOMEM;
	}
	memset(slot->bitmap, 0, bitmap_bytes);
	memset(slot->refs, 0, ((size_t)last_page + 1U) * sizeof(uint16_t));
	memset(slot->state, 0, (size_t)last_page + 1U);
	bitmap_set(slot->bitmap, 0);
	slot->refs[0] = 1;
	slot->kind = kind;
	slot->prio = (flags & SWAP_FLAG_PREFER) ? (flags & SWAP_FLAG_PRIO_MASK) :
						 --least_priority;
	slot->dev = dev;
	slot->last_page = last_page;
	slot->nextent = nextent;
	memcpy(slot->extents, extents, nextent * sizeof(*extents));
	strncpy(slot->path, path, sizeof(slot->path) - 1U);
	slot->used = 1;
	ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
	return 0;
}

int ir0_swap_area_remove(const char *path)
{
	unsigned long irq_flags;
	unsigned i;
	int rc;

	if (!path)
		return -EINVAL;
	irq_flags = ir0_spin_lock_irqsave(&swap_area_lock);
	for (i = 0; i < IR0_SWAP_MAX_AREAS; i++)
	{
		if (!g_areas[i].used || strcmp(g_areas[i].path, path) != 0)
			continue;
		if (g_areas[i].draining)
		{
			ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
			return -EBUSY;
		}
		if (g_areas[i].inuse != 0)
		{
			g_areas[i].draining = 1;
			ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
			rc = ir0_swap_drain_area(i);
			irq_flags = ir0_spin_lock_irqsave(&swap_area_lock);
			if (g_areas[i].inuse != 0)
			{
				g_areas[i].draining = 0;
				ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
				return rc < 0 ? rc : -EBUSY;
			}
		}
		/* Linux swapoff: the areas given lower ones move up one. */
		if (g_areas[i].prio < 0)
		{
			unsigned j;

			for (j = 0; j < IR0_SWAP_MAX_AREAS; j++)
			{
				if (g_areas[j].used && g_areas[j].prio < g_areas[i].prio)
					g_areas[j].prio++;
			}
			least_priority++;
		}
		area_free_meta(&g_areas[i]);
		ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
		return 0;
	}
	ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
	return -EINVAL;
}

int ir0_swap_path_busy(const char *path)
{
	unsigned long irq_flags;
	unsigned i;
	int busy = 0;

	if (!path)
		return 0;
	irq_flags = ir0_spin_lock_irqsave(&swap_area_lock);
	for (i = 0; i < IR0_SWAP_MAX_AREAS; i++)
	{
		if (g_areas[i].used && strcmp(g_areas[i].path, path) == 0)
		{
			busy = 1;
			break;
		}
	}
	ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
	return busy;
}

/*
 * The first slot of @count free ones in a row from the cursor on, round
 * once; else the first free slot. The area has one; swap_area_lock held.
 */
static uint32_t swap_find_run(const struct ir0_swap_area *area, unsigned count)
{
	uint32_t start = area->cluster_next >= 1 && area->cluster_next <= area->last_page ?
				 area->cluster_next : 1;
	uint32_t first_free = 0;
	uint32_t run = 0;
	uint32_t page = start;
	uint32_t seen;

	for (seen = 0; seen < area->last_page; seen++)
	{
		if (page == 1)
			run = 0;
		if (bitmap_test(area->bitmap, page))
			run = 0;
		else
		{
			if (!first_free)
				first_free = page;
			if (++run == count)
				return page + 1 - count;
		}
		page = page < area->last_page ? page + 1 : 1;
	}
	return first_free;
}

int ir0_swap_slot_alloc(unsigned *type, uint64_t *offset, unsigned count)
{
	struct ir0_swap_area *area;
	unsigned long irq_flags;
	int best_prio = -1;
	unsigned best = IR0_SWAP_MAX_AREAS;
	unsigned i;
	uint32_t page;
	uint32_t n;

	if (!type || !offset || count == 0)
		return -EINVAL;
	irq_flags = ir0_spin_lock_irqsave(&swap_area_lock);
	for (i = 0; i < IR0_SWAP_MAX_AREAS; i++)
	{
		if (!g_areas[i].used || g_areas[i].draining)
			continue;
		if (best == IR0_SWAP_MAX_AREAS || g_areas[i].prio > best_prio)
		{
			best = i;
			best_prio = g_areas[i].prio;
		}
	}
	if (best == IR0_SWAP_MAX_AREAS || g_areas[best].inuse >= g_areas[best].last_page)
	{
		ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
		return -ENOSPC;
	}
	area = &g_areas[best];
	/*
	 * Next fit from the cursor, round once, for @count free slots in a
	 * row (Linux's swap clusters): pages written together come back
	 * together. Without such a run, the first free slot.
	 */
	page = swap_find_run(area, count);
	for (n = 0; n < count && page + n <= area->last_page &&
		    !bitmap_test(area->bitmap, page + n); n++)
	{
		bitmap_set(area->bitmap, page + n);
		area->refs[page + n] = 1;
	}
	area->inuse += n;
	area->cluster_next = page + n;
	*type = best;
	*offset = page;
	ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
	return (int)n;
}

int ir0_swap_slot_get(unsigned type, uint64_t offset)
{
	unsigned long irq_flags;
	if (type >= IR0_SWAP_MAX_AREAS || !g_areas[type].used)
		return -EINVAL;
	if (offset == 0 || offset > g_areas[type].last_page)
		return -EINVAL;
	irq_flags = ir0_spin_lock_irqsave(&swap_area_lock);
	if (!bitmap_test(g_areas[type].bitmap, (uint32_t)offset))
	{
		ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
		return -ENOENT;
	}
	if (g_areas[type].refs[offset] == 0xffff)
	{
		ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
		return -ENOMEM;
	}
	g_areas[type].refs[offset]++;
	ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
	return 0;
}

int ir0_swap_slot_put(unsigned type, uint64_t offset)
{
	unsigned long irq_flags;
	if (type >= IR0_SWAP_MAX_AREAS || !g_areas[type].used)
		return -EINVAL;
	if (offset == 0 || offset > g_areas[type].last_page)
		return -EINVAL;
	irq_flags = ir0_spin_lock_irqsave(&swap_area_lock);
	if (g_areas[type].refs[offset] == 0)
	{
		ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
		return -EINVAL;
	}
	g_areas[type].refs[offset]--;
	if (g_areas[type].refs[offset] == 0)
	{
		bitmap_clear(g_areas[type].bitmap, (uint32_t)offset);
		if (g_areas[type].inuse > 0)
			g_areas[type].inuse--;
	}
	ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
	return 0;
}

int ir0_swap_slot_busy(unsigned type)
{
	if (type >= IR0_SWAP_MAX_AREAS || !g_areas[type].used)
		return 0;
	return g_areas[type].inuse != 0;
}

static uint64_t swap_pswpin;
static uint64_t swap_pswpout;

void ir0_swap_count_page(int in)
{
	unsigned long irq_flags = ir0_spin_lock_irqsave(&swap_area_lock);

	if (in)
		swap_pswpin++;
	else
		swap_pswpout++;
	ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
}

void ir0_swap_get_stats(struct ir0_swap_stats *out)
{
	unsigned long irq_flags;
	unsigned i;

	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	irq_flags = ir0_spin_lock_irqsave(&swap_area_lock);
	for (i = 0; i < IR0_SWAP_MAX_AREAS; i++)
	{
		if (!g_areas[i].used)
			continue;
		out->areas++;
		out->totalswap_pages += g_areas[i].last_page;
		out->freeswap_pages += g_areas[i].last_page - g_areas[i].inuse;
	}
	out->pswpin = swap_pswpin;
	out->pswpout = swap_pswpout;
	ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
}

static size_t swap_append(char *buf, size_t cap, size_t off, const char *s)
{
	while (s && *s && off + 1U < cap)
		buf[off++] = *s++;
	return off;
}

static size_t swap_append_int(char *buf, size_t cap, size_t off, int value)
{
	char tmp[16];
	unsigned n = 0;
	unsigned mag;
	int neg = 0;

	if (value < 0)
	{
		neg = 1;
		mag = (unsigned)(-value);
	}
	else
		mag = (unsigned)value;
	if (mag == 0)
		tmp[n++] = '0';
	while (mag && n < sizeof(tmp))
	{
		tmp[n++] = (char)('0' + (mag % 10U));
		mag /= 10U;
	}
	if (neg && off + 1U < cap)
		buf[off++] = '-';
	while (n && off + 1U < cap)
		buf[off++] = tmp[--n];
	return off;
}

int ir0_swap_format_proc(char *buf, size_t count)
{
	unsigned long irq_flags;
	static const char hdr[] =
		"Filename\t\tType\t\tSize\t\tUsed\t\tPriority\n";
	size_t off;
	unsigned i;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);
	if (count <= sizeof(hdr))
	{
		memcpy(buf, hdr, count - 1U);
		buf[count - 1U] = '\0';
		return (int)(count - 1U);
	}
	memcpy(buf, hdr, sizeof(hdr) - 1U);
	off = sizeof(hdr) - 1U;
	irq_flags = ir0_spin_lock_irqsave(&swap_area_lock);
	for (i = 0; i < IR0_SWAP_MAX_AREAS && off + 80U < count; i++)
	{
		const char *type;

		if (!g_areas[i].used)
			continue;
		type = g_areas[i].kind == IR0_SWAP_KIND_FILE ? "file" : "partition";
		off = swap_append(buf, count, off, g_areas[i].path);
		off = swap_append(buf, count, off, "\t");
		off = swap_append(buf, count, off, type);
		off = swap_append(buf, count, off, "\t");
		off = swap_append_int(buf, count, off,
				      (int)(g_areas[i].last_page * 4U));
		off = swap_append(buf, count, off, "\t");
		off = swap_append_int(buf, count, off,
				      (int)(g_areas[i].inuse * 4U));
		off = swap_append(buf, count, off, "\t");
		off = swap_append_int(buf, count, off, g_areas[i].prio);
		off = swap_append(buf, count, off, "\n");
	}
	ir0_spin_unlock_irqrestore(&swap_area_lock, irq_flags);
	if (off >= count)
		off = count - 1U;
	buf[off] = '\0';
	return (int)off;
}

static uint64_t swap_reclaim_count(void *ctx)
{
	struct ir0_swap_stats st;

	(void)ctx;
	ir0_swap_get_stats(&st);
	return st.freeswap_pages;
}

static int swap_reclaim_scan(void *ctx, uint64_t target, uint64_t *reclaimed)
{
	(void)ctx;
	if (!reclaimed)
		return -EINVAL;
	*reclaimed = 0;
	if (target == 0)
		return -EINVAL;
	/* Linux SWAP_CLUSTER_MAX: one pass writes a batch, not a page per fault. */
	return ir0_swap_try_reclaim(target < SWAP_CLUSTER_MAX ? SWAP_CLUSTER_MAX : target,
				    reclaimed);
}

static const struct ir0_reclaimer g_swap_reclaimer = {
	.name = "anon-swap",
	.count = swap_reclaim_count,
	.scan = swap_reclaim_scan,
	.ctx = NULL,
	.gfp = __GFP_IO,	/* it writes pages to the swap device */
};

void ir0_swap_init(void)
{
	if (g_inited)
		return;
	memset(g_areas, 0, sizeof(g_areas));
	(void)mm_reclaimer_register(&g_swap_reclaimer);
	g_inited = 1;
}

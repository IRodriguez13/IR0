/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: buffer.c
 * Description: Pages of block devices kept in memory, written back later.
 */

#include <ir0/buffer.h>
#include <ir0/blockdev.h>
#include <ir0/clock.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mm_alloc.h>
#include <ir0/mutex.h>
#include <ir0/page.h>
#include <ir0/page_tree.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/reclaim.h>
#include <ir0/sched.h>
#include <ir0/spinlock.h>
#include <string.h>

#define BUFFER_DEVS	8
#define BUFFER_SIZE	PAGE_SIZE_4KB

/* Pages of one disk request: read ahead, or written together. */
#define BUFFER_CLUSTER	16U

/* Reclaim leaves these, so that a disk can still be read without memory. */
#define BUFFER_RESERVE	32U

/* Shares of RAM: what the cache may take, must leave free, and keep dirty. */
#define BUFFER_MAX_SHARE	4U
#define BUFFER_FREE_SHARE	8U
#define BUFFER_DIRTY_SHARE	32U

/* Old pages looked at to find one that is clean and idle. */
#define BUFFER_SCAN	128U

#define BUFFER_FLUSH_MS	5000U

/*
 * One page of a disk, with a bit per sector for what it holds and what the
 * disk does not have yet. @lock covers those and the bytes.
 */
struct buffer
{
	struct mutex lock;
	uint8_t *data;
	uint8_t valid;
	uint8_t dirty;
	/* The rest, under buffer_lock. */
	int users;
	struct buffer_dev *owner;
	uint64_t index;
	struct buffer *newer;
	struct buffer *older;
};

struct buffer_dev
{
	dev_t dev;
	struct page_tree pages;
	struct page_tree dirty;
	int error; /* of a write back nobody has been told of */
};

/*
 * The trees, the list by last use and the counters. Taken alone: no buffer
 * is locked, filled or allocated under it.
 */
static ir0_spinlock_t buffer_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_INNER);
static struct buffer_dev buffer_devs[BUFFER_DEVS];
static struct buffer *newest;
static struct buffer *oldest;
static uint64_t nr_buffers;
static uint64_t nr_dirty;

/*
 * One writer back at a time, with its gathering place. Outside the locks of
 * the buffers: who waits for it knows that nothing is half way to the disk.
 */
static DEFINE_MUTEX(writeback_lock);
static uint8_t writeback_data[BUFFER_CLUSTER * BUFFER_SIZE]
	__attribute__((aligned(BUFFER_SIZE)));

static uint8_t sector_mask(uint32_t first, uint32_t count)
{
	return (uint8_t)(((1U << count) - 1) << first);
}

static uint32_t sectors_per_buffer(const struct ir0_block_info *info)
{
	return BUFFER_SIZE / info->sector_size;
}

static struct buffer_dev *buffer_dev_get(dev_t dev)
{
	struct buffer_dev *found = NULL;
	unsigned long flags;
	unsigned int i;

	flags = ir0_spin_lock_irqsave(&buffer_lock);
	for (i = 0; i < BUFFER_DEVS && !found; i++)
	{
		if (buffer_devs[i].dev == dev || !buffer_devs[i].dev)
			found = &buffer_devs[i];
	}
	if (found)
		found->dev = dev;
	ir0_spin_unlock_irqrestore(&buffer_lock, flags);
	return found;
}

/* The list by last use. buffer_lock held for these and the next two. */
static void lru_add(struct buffer *b)
{
	b->newer = NULL;
	b->older = newest;
	if (newest)
		newest->newer = b;
	else
		oldest = b;
	newest = b;
}

static void lru_del(struct buffer *b)
{
	if (b->newer)
		b->newer->older = b->older;
	else
		newest = b->older;
	if (b->older)
		b->older->newer = b->newer;
	else
		oldest = b->newer;
}

static struct buffer *buffer_lookup(struct buffer_dev *bd, uint64_t index)
{
	struct buffer *b = (struct buffer *)page_tree_load(&bd->pages, index);

	if (b)
	{
		b->users++;
		lru_del(b);
		lru_add(b);
	}
	return b;
}

/* Take the oldest clean and idle buffer out of the cache, or NULL. */
static struct buffer *buffer_steal(void)
{
	unsigned long flags = ir0_spin_lock_irqsave(&buffer_lock);
	struct buffer *b = oldest;
	unsigned int i;

	for (i = 0; b && (b->users || b->dirty); i++)
		b = i < BUFFER_SCAN ? b->newer : NULL;
	if (b)
	{
		(void)page_tree_store(&b->owner->pages, b->index, 0);
		lru_del(b);
		nr_buffers--;
	}
	ir0_spin_unlock_irqrestore(&buffer_lock, flags);
	return b;
}

static void buffer_free(struct buffer *b)
{
	pmm_free_frame(virt_to_phys(b->data));
	kfree(b);
}

static int buffer_may_grow(void)
{
	size_t total;
	size_t free;

	pmm_stats(&total, NULL, &free);
	return nr_buffers < total / BUFFER_MAX_SHARE &&
	       free > total / BUFFER_FREE_SHARE;
}

/* A buffer on no list, new or the oldest one of the cache. */
static struct buffer *buffer_alloc(void)
{
	struct buffer *b = buffer_may_grow() ? NULL : buffer_steal();
	uintptr_t phys;

	if (b)
		return b;
	b = kmalloc(sizeof(*b));
	phys = b ? mm_alloc_frame(GFP_NOFS) : 0;
	if (phys)
	{
		b->data = phys_to_virt(phys);
		return b;
	}
	kfree(b);
	return buffer_steal();
}

/* The buffer of page @index of @bd, to give back with buffer_put(), or NULL. */
static struct buffer *buffer_get(struct buffer_dev *bd, uint64_t index)
{
	unsigned long flags = ir0_spin_lock_irqsave(&buffer_lock);
	struct buffer *b = buffer_lookup(bd, index);
	struct buffer *made;

	ir0_spin_unlock_irqrestore(&buffer_lock, flags);
	if (b)
		return b;
	made = buffer_alloc();
	if (!made)
		return NULL;
	mutex_init(&made->lock);
	made->valid = 0;
	made->dirty = 0;
	made->users = 1;
	made->owner = bd;
	made->index = index;
	flags = ir0_spin_lock_irqsave(&buffer_lock);
	b = buffer_lookup(bd, index);
	if (!b && page_tree_store(&bd->pages, index, (uintptr_t)made) == 0)
	{
		b = made;
		lru_add(b);
		nr_buffers++;
	}
	ir0_spin_unlock_irqrestore(&buffer_lock, flags);
	if (b != made)
		buffer_free(made);
	return b;
}

static void buffer_put(struct buffer *b)
{
	unsigned long flags = ir0_spin_lock_irqsave(&buffer_lock);

	b->users--;
	ir0_spin_unlock_irqrestore(&buffer_lock, flags);
}

/* @b->lock held for these from here on. */

/* Note in the tree that @b has something the disk lacks, or not any more. */
static int buffer_set_dirty(struct buffer *b, uint8_t dirty)
{
	unsigned long flags = ir0_spin_lock_irqsave(&buffer_lock);
	int ret = 0;

	if (!b->dirty != !dirty)
	{
		ret = page_tree_store(&b->owner->dirty, b->index,
				      dirty ? (uintptr_t)b : 0);
		if (ret == 0)
			nr_dirty += dirty ? 1 : -1;
	}
	if (ret == 0)
		b->dirty = dirty;
	ir0_spin_unlock_irqrestore(&buffer_lock, flags);
	return ret;
}

/* Read the runs of sectors of @b that @want names and it does not hold. */
static int buffer_read_sectors(struct buffer *b,
			       const struct ir0_block_info *info, uint8_t want)
{
	uint32_t per = sectors_per_buffer(info);
	uint32_t i = 0;

	want &= (uint8_t)~b->valid;
	while (i < per)
	{
		uint32_t n = 0;
		int ret;

		while (i + n < per && (want & sector_mask(i + n, 1)))
			n++;
		if (n == 0)
		{
			i++;
			continue;
		}
		ret = ir0_block_read(b->owner->dev, b->index * per + i, n,
				     b->data + i * info->sector_size);
		if (ret != 0)
			return ret;
		b->valid |= sector_mask(i, n);
		i += n;
	}
	return 0;
}

/* The sectors of buffer @index that the disk has. */
static uint8_t buffer_present(const struct ir0_block_info *info, uint64_t index)
{
	uint32_t per = sectors_per_buffer(info);
	uint64_t left = info->sector_count - index * per;

	return sector_mask(0, left < per ? (uint32_t)left : per);
}

/* Have the sectors @want of @b, and the rest of the page while at it. */
static int buffer_fill(struct buffer *b, const struct ir0_block_info *info,
		       uint8_t want)
{
	if ((b->valid & want) == want)
		return 0;
	if (buffer_read_sectors(b, info, buffer_present(info, b->index)) == 0)
		return 0;
	/* A bad sector nobody asked for is not an error. */
	return buffer_read_sectors(b, info, want);
}

/*
 * Read the pages from @index on in one request, up to one that is cached or
 * in use. Nothing but time is lost when this fails.
 */
static void buffer_read_ahead(struct buffer_dev *bd,
			      const struct ir0_block_info *info, uint64_t index)
{
	uint32_t per = sectors_per_buffer(info);
	uint64_t end = info->sector_count / per;
	struct buffer *run[BUFFER_CLUSTER];
	uint8_t *data = kmalloc(BUFFER_CLUSTER * BUFFER_SIZE);
	unsigned int n = 0;
	unsigned int i;
	int ret;

	while (data && n < BUFFER_CLUSTER && index + n < end)
	{
		struct buffer *b = buffer_get(bd, index + n);

		if (!b)
			break;
		if (!mutex_trylock(&b->lock))
		{
			buffer_put(b);
			break;
		}
		if (b->valid)
		{
			mutex_unlock(&b->lock);
			buffer_put(b);
			break;
		}
		run[n++] = b;
	}
	ret = n ? ir0_block_read(bd->dev, index * per, n * per, data) : 0;
	for (i = 0; i < n; i++)
	{
		if (ret == 0)
		{
			memcpy(run[i]->data, data + i * BUFFER_SIZE, BUFFER_SIZE);
			run[i]->valid = sector_mask(0, per);
		}
		mutex_unlock(&run[i]->lock);
		buffer_put(run[i]);
	}
	kfree(data);
}

static int buffer_cached(struct buffer_dev *bd, uint64_t index)
{
	unsigned long flags = ir0_spin_lock_irqsave(&buffer_lock);
	int cached = page_tree_load(&bd->pages, index) != 0;

	ir0_spin_unlock_irqrestore(&buffer_lock, flags);
	return cached;
}

/*
 * Move what is left of a request, up to the end of its first page, between
 * @data and the cache. The sectors moved, or -errno.
 */
static int buffer_move(struct buffer_dev *bd, const struct ir0_block_info *info,
		       uint64_t lba, uint32_t count, uint8_t *data, int write)
{
	uint32_t per = sectors_per_buffer(info);
	uint64_t index = lba / per;
	uint32_t first = (uint32_t)(lba % per);
	uint32_t n = count < per - first ? count : per - first;
	uint8_t mask = sector_mask(first, n);
	uint8_t *at;
	struct buffer *b;
	int ret = 0;

	if (!write && !buffer_cached(bd, index) &&
	    (count > per || (index && buffer_cached(bd, index - 1))))
		buffer_read_ahead(bd, info, index);
	b = buffer_get(bd, index);
	if (!b)
		return -ENOMEM;
	at = b->data + first * info->sector_size;
	mutex_lock(&b->lock);
	if (write)
	{
		memcpy(at, data, n * info->sector_size);
		b->valid |= mask;
		/* Without memory to remember it, to the disk now. */
		if (buffer_set_dirty(b, b->dirty | mask) != 0)
			ret = ir0_block_write(bd->dev, lba, n, at);
	}
	else
	{
		ret = buffer_fill(b, info, mask);
		if (ret == 0)
			memcpy(data, at, n * info->sector_size);
	}
	mutex_unlock(&b->lock);
	buffer_put(b);
	return ret ? ret : (int)n;
}

/* The next dirty buffer of @bd from *@index on, held, or NULL. */
static struct buffer *buffer_next_dirty(struct buffer_dev *bd, uint64_t *index)
{
	unsigned long flags = ir0_spin_lock_irqsave(&buffer_lock);
	struct buffer *b = (struct buffer *)page_tree_next(&bd->dirty, index);

	if (b)
		b->users++;
	ir0_spin_unlock_irqrestore(&buffer_lock, flags);
	return b;
}

static int buffer_write_sectors(struct buffer *b, uint32_t per,
				uint32_t sector_size)
{
	uint32_t i = 0;
	int ret = 0;

	while (i < per)
	{
		uint32_t n = 0;
		int rc;

		while (i + n < per && (b->dirty & sector_mask(i + n, 1)))
			n++;
		if (n == 0)
		{
			i++;
			continue;
		}
		rc = ir0_block_write(b->owner->dev, b->index * per + i, n,
				     b->data + i * sector_size);
		if (rc != 0)
			ret = rc;
		i += n;
	}
	return ret;
}

/*
 * Write the dirty buffers from *@index on that follow each other, in one
 * request when they are whole. 0 when there was none. writeback_lock held.
 */
static int writeback_run(struct buffer_dev *bd, const struct ir0_block_info *info,
			 uint64_t *index)
{
	uint32_t per = sectors_per_buffer(info);
	struct buffer *run[BUFFER_CLUSTER];
	uint64_t next = *index;
	uint64_t start = 0;
	unsigned int n = 0;
	unsigned int i;
	int ret = 0;

	while (n < BUFFER_CLUSTER)
	{
		struct buffer *b = buffer_next_dirty(bd, &next);
		int whole;

		if (!b)
			break;
		if (n && next != start + n)
		{
			buffer_put(b);
			break;
		}
		mutex_lock(&b->lock);
		whole = b->valid == sector_mask(0, per);
		if (whole)
			memcpy(writeback_data + n * BUFFER_SIZE, b->data,
			       BUFFER_SIZE);
		else if (n == 0)
			ret = buffer_write_sectors(b, per, info->sector_size);
		if (whole || n == 0)
			(void)buffer_set_dirty(b, 0);
		mutex_unlock(&b->lock);
		if (!whole)
		{
			buffer_put(b);
			if (n == 0)
			{
				*index = next + 1;
				goto out;
			}
			break;
		}
		if (n == 0)
			start = next;
		run[n++] = b;
		next++;
	}
	if (n == 0)
		return 0;
	/* Held until it is on the disk: an evicted one would be read again. */
	ret = ir0_block_write(bd->dev, start * per, n * per, writeback_data);
	for (i = 0; i < n; i++)
		buffer_put(run[i]);
	*index = start + n;
out:
	if (ret != 0)
		bd->error = ret;
	return 1;
}

static void buffer_writeback(struct buffer_dev *bd)
{
	struct ir0_block_info info;
	uint64_t index = 0;

	if (ir0_block_get_info(bd->dev, &info) != 0)
		return;
	mutex_lock(&writeback_lock);
	while (writeback_run(bd, &info, &index))
		cond_resched();
	mutex_unlock(&writeback_lock);
}

static int bdev_io(dev_t dev, uint64_t lba, uint32_t count, uint8_t *data,
		   int write)
{
	struct ir0_block_info info;
	struct buffer_dev *bd;
	dev_t disk;

	if (!data || !count || ir0_block_get_info(dev, &info) != 0)
		return -EINVAL;
	if (write && (info.flags & IR0_BLOCK_FLAG_READONLY))
		return -EROFS;
	if (lba >= info.sector_count || count > info.sector_count - lba)
		return -EIO;
	/* The pages are the disk's, whoever asks: a partition sees them too. */
	disk = blk_partition_remap(dev, &lba);
	if (disk != dev && ir0_block_get_info(disk, &info) != 0)
		return -EINVAL;
	dev = disk;
	bd = info.sector_size <= BUFFER_SIZE ? buffer_dev_get(dev) : NULL;
	if (!bd)
		return write ? ir0_block_write(dev, lba, count, data) :
			       ir0_block_read(dev, lba, count, data);
	while (count)
	{
		int n = buffer_move(bd, &info, lba, count, data, write);

		if (n < 0)
			return n;
		lba += (uint32_t)n;
		count -= (uint32_t)n;
		data += (size_t)n * info.sector_size;
	}
	/* Who writes faster than the disk waits for it. */
	if (write && nr_dirty > pmm_total_frames() / BUFFER_DIRTY_SHARE)
		buffer_writeback(bd);
	return 0;
}

int bdev_read(dev_t dev, uint64_t lba, uint32_t count, void *buf)
{
	return bdev_io(dev, lba, count, buf, 0);
}

int bdev_write(dev_t dev, uint64_t lba, uint32_t count, const void *buf)
{
	return bdev_io(dev, lba, count, (void *)(uintptr_t)buf, 1);
}

int sync_blockdev(dev_t dev)
{
	uint64_t start = 0;
	dev_t disk = blk_partition_remap(dev, &start);
	struct buffer_dev *bd = buffer_dev_get(disk);
	int error = 0;
	int ret;

	if (bd)
	{
		buffer_writeback(bd);
		mutex_lock(&writeback_lock);
		error = bd->error;
		bd->error = 0;
		mutex_unlock(&writeback_lock);
	}
	ret = ir0_block_flush(disk);
	return error ? error : ret;
}

void sync_bdevs(void)
{
	int i;

	for (i = 0; i < ir0_block_count(); i++)
	{
		dev_t dev = ir0_block_dev_at(i);

		if (dev)
			(void)sync_blockdev(dev);
	}
}

int invalidate_bdev(dev_t dev)
{
	uint64_t start = 0;
	dev_t disk = blk_partition_remap(dev, &start);
	int ret = sync_blockdev(disk);
	struct buffer_dev *bd = buffer_dev_get(disk);
	struct buffer *b;
	uint64_t index = 0;

	while (bd)
	{
		unsigned long flags = ir0_spin_lock_irqsave(&buffer_lock);

		b = (struct buffer *)page_tree_next(&bd->pages, &index);
		if (b && !b->users && !b->dirty)
		{
			(void)page_tree_store(&bd->pages, index, 0);
			lru_del(b);
			nr_buffers--;
			ir0_spin_unlock_irqrestore(&buffer_lock, flags);
			buffer_free(b);
		}
		else
		{
			ir0_spin_unlock_irqrestore(&buffer_lock, flags);
		}
		if (!b)
			break;
		index++;
	}
	return ret;
}

uint64_t nr_buffer_pages(void)
{
	return nr_buffers;
}

uint64_t nr_dirty_buffer_pages(void)
{
	return nr_dirty;
}

uint64_t nr_clean_buffer_pages(void)
{
	unsigned long flags = ir0_spin_lock_irqsave(&buffer_lock);
	uint64_t clean = nr_buffers - nr_dirty;

	ir0_spin_unlock_irqrestore(&buffer_lock, flags);
	return clean > BUFFER_RESERVE ? clean - BUFFER_RESERVE : 0;
}

static uint64_t buffer_reclaim_count(void *ctx)
{
	(void)ctx;
	return nr_clean_buffer_pages();
}

static int buffer_reclaim_scan(void *ctx, uint64_t target, uint64_t *reclaimed)
{
	uint64_t most = nr_clean_buffer_pages();
	struct buffer *b;

	(void)ctx;
	if (target > most)
		target = most;
	while (*reclaimed < target && (b = buffer_steal()) != NULL)
	{
		buffer_free(b);
		(*reclaimed)++;
	}
	return 0;
}

static const struct ir0_reclaimer buffer_reclaimer = {
	.name = "buffers",
	.count = buffer_reclaim_count,
	.scan = buffer_reclaim_scan,
	.drop = RECLAIM_DROP_PAGECACHE,
};

static void buffer_flusher(void)
{
	for (;;)
	{
		unsigned int i;

		(void)clock_sleep(BUFFER_FLUSH_MS);
		for (i = 0; i < BUFFER_DEVS && buffer_devs[i].dev; i++)
			buffer_writeback(&buffer_devs[i]);
	}
}

void buffer_init(void)
{
	(void)mm_reclaimer_register(&buffer_reclaimer);
	(void)spawn_kernel(buffer_flusher, "flusher");
}

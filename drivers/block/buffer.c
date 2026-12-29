/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: buffer.c
 * Description: Pages of block devices kept in memory, written back later.
 */

#include <ir0/buffer.h>
#include <ir0/atomic.h>
#include <ir0/blockdev.h>
#include <ir0/clock.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mm_alloc.h>
#include <ir0/mutex.h>
#include <ir0/page.h>
#include <ir0/page_tree.h>
#include <ir0/paging.h>
#include <ir0/partition.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/reclaim.h>
#include <ir0/rwsem.h>
#include <ir0/sched.h>
#include <ir0/spinlock.h>
#include <string.h>

#define BUFFER_DEVS	MAX_DISKS
#define BUFFER_SIZE	PAGE_SIZE_4KB

/* Parts of the cache with a lock each: neighbouring pages are in different ones. */
#define BUFFER_SHARDS	16U

/* Pages of one disk request: read ahead, or written together. */
#define BUFFER_CLUSTER	16U

/* Reclaim leaves these, so that a disk can still be read without memory. */
#define BUFFER_RESERVE	32U

/* One page of RAM in this many may wait to be written. */
#define BUFFER_DIRTY_SHARE	32U

/* Old pages looked at to find one that is clean and idle. */
#define BUFFER_SCAN	128U

#define BUFFER_FLUSH_MS	5000U

/*
 * One page of a disk, with a bit per sector for what it holds and what the
 * disk does not have yet. @sem covers those and the bytes: held shared to
 * copy what is valid, exclusive to change any of it.
 */
struct buffer
{
	struct rw_semaphore sem;
	uint8_t *data;
	uint8_t valid;
	uint8_t dirty;
	struct buffer_dev *owner;
	uint64_t index;
	/* The rest, under the lock of its shard. */
	int users;
	struct buffer *newer;
	struct buffer *older;
};

/* The pages of a shard, by last use. */
struct buffer_shard
{
	/* Taken alone or under dirty_lock: no buffer is filled or freed in it. */
	ir0_spinlock_t lock;
	struct buffer *newest;
	struct buffer *oldest;
	uint64_t count;
} __attribute__((aligned(64)));

struct buffer_dev
{
	dev_t dev;
	struct page_tree pages[BUFFER_SHARDS]; /* each under its shard's lock */
	struct page_tree dirty; /* dirty_lock */
	errseq_t wb_err;  /* writes back that failed */
	errseq_t wb_told; /* those that sync_blockdev() told */
};

static struct buffer_shard shards[BUFFER_SHARDS] = {
	[0 ... BUFFER_SHARDS - 1] = {
		.lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_LEAF),
	},
};
/* The dirty trees, nr_dirty and which disk each buffer_dev is. */
static ir0_spinlock_t dirty_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_INNER);
static struct buffer_dev buffer_devs[BUFFER_DEVS];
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

static struct buffer_shard *shard_of(uint64_t index)
{
	return &shards[index % BUFFER_SHARDS];
}

static struct page_tree *pages_of(struct buffer_dev *bd, uint64_t index)
{
	return &bd->pages[index % BUFFER_SHARDS];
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

	flags = ir0_spin_lock_irqsave(&dirty_lock);
	for (i = 0; i < BUFFER_DEVS && !found; i++)
	{
		if (buffer_devs[i].dev == dev || !buffer_devs[i].dev)
			found = &buffer_devs[i];
	}
	if (found)
		found->dev = dev;
	ir0_spin_unlock_irqrestore(&dirty_lock, flags);
	return found;
}

/* The list by last use. The shard's lock held for these and the next one. */
static void lru_add(struct buffer_shard *sh, struct buffer *b)
{
	b->newer = NULL;
	b->older = sh->newest;
	if (sh->newest)
		sh->newest->newer = b;
	else
		sh->oldest = b;
	sh->newest = b;
	sh->count++;
}

static void lru_del(struct buffer_shard *sh, struct buffer *b)
{
	if (b->newer)
		b->newer->older = b->older;
	else
		sh->newest = b->older;
	if (b->older)
		b->older->newer = b->newer;
	else
		sh->oldest = b->newer;
	sh->count--;
}

static struct buffer *buffer_lookup(struct buffer_dev *bd, uint64_t index)
{
	struct buffer_shard *sh = shard_of(index);
	struct buffer *b = (struct buffer *)page_tree_load(pages_of(bd, index), index);

	if (b)
	{
		b->users++;
		lru_del(sh, b);
		lru_add(sh, b);
	}
	return b;
}

/* Take the oldest clean and idle buffer out of a shard, or NULL. */
static struct buffer *shard_steal(struct buffer_shard *sh)
{
	unsigned long flags = ir0_spin_lock_irqsave(&sh->lock);
	struct buffer *b = sh->oldest;
	unsigned int i;

	/* It gets dirty and clean only in use: idle, it stays what it is. */
	for (i = 0; b && (b->users || b->dirty); i++)
		b = i < BUFFER_SCAN ? b->newer : NULL;
	if (b)
	{
		(void)page_tree_store(pages_of(b->owner, b->index), b->index, 0);
		lru_del(sh, b);
	}
	ir0_spin_unlock_irqrestore(&sh->lock, flags);
	return b;
}

/* One from the cache, each time from the next shard, or NULL. */
static struct buffer *buffer_steal(void)
{
	static atomic_t turn = ATOMIC_INIT(0);
	unsigned int from = (unsigned int)atomic_add_return(1, &turn);
	struct buffer *b = NULL;
	unsigned int i;

	for (i = 0; !b && i < BUFFER_SHARDS; i++)
		b = shard_steal(&shards[(from + i) % BUFFER_SHARDS]);
	return b;
}

static void buffer_free(struct buffer *b)
{
	pmm_free_frame(virt_to_phys(b->data));
	kfree(b);
}

/* A buffer on no list, new or the oldest one of the cache. */
static struct buffer *buffer_alloc(void)
{
	struct buffer *b = mm_cache_may_grow() ? NULL : buffer_steal();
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

/* The buffer of page @index of @bd if it is cached, to give back with buffer_put(). */
static struct buffer *buffer_find(struct buffer_dev *bd, uint64_t index)
{
	struct buffer_shard *sh = shard_of(index);
	unsigned long flags = ir0_spin_lock_irqsave(&sh->lock);
	struct buffer *b = buffer_lookup(bd, index);

	ir0_spin_unlock_irqrestore(&sh->lock, flags);
	return b;
}

/* The same, made when it is not cached; NULL without memory. */
static struct buffer *buffer_get(struct buffer_dev *bd, uint64_t index)
{
	struct buffer_shard *sh = shard_of(index);
	struct buffer *b = buffer_find(bd, index);
	struct buffer *made;
	unsigned long flags;

	if (b)
		return b;
	made = buffer_alloc();
	if (!made)
		return NULL;
	init_rwsem(&made->sem);
	made->valid = 0;
	made->dirty = 0;
	made->users = 1;
	made->owner = bd;
	made->index = index;
	flags = ir0_spin_lock_irqsave(&sh->lock);
	b = buffer_lookup(bd, index);
	if (!b && page_tree_store(pages_of(bd, index), index, (uintptr_t)made) == 0)
	{
		b = made;
		lru_add(sh, b);
	}
	ir0_spin_unlock_irqrestore(&sh->lock, flags);
	if (b != made)
		buffer_free(made);
	return b;
}

static void buffer_put(struct buffer *b)
{
	struct buffer_shard *sh = shard_of(b->index);
	unsigned long flags = ir0_spin_lock_irqsave(&sh->lock);

	b->users--;
	ir0_spin_unlock_irqrestore(&sh->lock, flags);
}

/* @b->sem held exclusive for these from here on. */

/* Note in the tree that @b has something the disk lacks, or not any more. */
static int buffer_set_dirty(struct buffer *b, uint8_t dirty)
{
	unsigned long flags = ir0_spin_lock_irqsave(&dirty_lock);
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
	ir0_spin_unlock_irqrestore(&dirty_lock, flags);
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
		if (!down_write_trylock(&b->sem))
		{
			buffer_put(b);
			break;
		}
		if (b->valid)
		{
			up_write(&b->sem);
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
		up_write(&run[i]->sem);
		buffer_put(run[i]);
	}
	kfree(data);
}

static int buffer_cached(struct buffer_dev *bd, uint64_t index)
{
	struct buffer *b = buffer_find(bd, index);

	if (b)
		buffer_put(b);
	return b != NULL;
}

/* The sectors that bytes [@from, @from + @len) of a page are in. */
static uint8_t sectors_of(const struct ir0_block_info *info, uint32_t from,
			  uint32_t len)
{
	uint32_t first = from / info->sector_size;

	return sector_mask(first, (from + len - 1) / info->sector_size - first + 1);
}

/* Bytes [@from, @from + @len) of page @index of @bd to @data. */
static int buffer_read(struct buffer_dev *bd, const struct ir0_block_info *info,
		       uint64_t index, uint32_t from, uint32_t len, uint8_t *data,
		       int more)
{
	uint8_t want = sectors_of(info, from, len);
	struct buffer *b = buffer_find(bd, index);
	int ret = 0;

	if (!b)
	{
		if (more || (index && buffer_cached(bd, index - 1)))
			buffer_read_ahead(bd, info, index);
		b = buffer_get(bd, index);
		if (!b)
			return -ENOMEM;
	}
	down_read(&b->sem);
	if ((b->valid & want) == want)
	{
		memcpy(data, b->data + from, len);
		up_read(&b->sem);
	}
	else
	{
		up_read(&b->sem);
		down_write(&b->sem);
		ret = buffer_fill(b, info, want);
		if (ret == 0)
			memcpy(data, b->data + from, len);
		up_write(&b->sem);
	}
	buffer_put(b);
	return ret;
}

/*
 * The other way. A sector that gets only some of its bytes is read first, and
 * nobody else changes it meanwhile.
 */
static int buffer_write(struct buffer_dev *bd, const struct ir0_block_info *info,
			uint64_t index, uint32_t from, uint32_t len,
			const uint8_t *data)
{
	uint8_t mask = sectors_of(info, from, len);
	uint8_t part = 0;
	struct buffer *b = buffer_get(bd, index);
	int ret = 0;

	if (!b)
		return -ENOMEM;
	if (from % info->sector_size)
		part |= sectors_of(info, from, 1);
	if ((from + len) % info->sector_size)
		part |= sectors_of(info, from + len - 1, 1);
	down_write(&b->sem);
	if (part)
		ret = buffer_fill(b, info, part);
	if (ret == 0)
	{
		memcpy(b->data + from, data, len);
		b->valid |= mask;
		/* Without memory to remember it, to the disk now. */
		if (buffer_set_dirty(b, b->dirty | mask) != 0)
		{
			uint32_t first = from / info->sector_size;

			ret = ir0_block_write(bd->dev,
					      index * sectors_per_buffer(info) + first,
					      (from + len - 1) / info->sector_size - first + 1,
					      b->data + first * info->sector_size);
		}
	}
	up_write(&b->sem);
	buffer_put(b);
	return ret;
}

/* The next dirty buffer of @bd from *@index on, held, or NULL. */
static struct buffer *buffer_next_dirty(struct buffer_dev *bd, uint64_t *index)
{
	unsigned long flags = ir0_spin_lock_irqsave(&dirty_lock);
	struct buffer *b = (struct buffer *)page_tree_next(&bd->dirty, index);

	if (b)
	{
		struct buffer_shard *sh = shard_of(b->index);
		unsigned long inner = ir0_spin_lock_irqsave(&sh->lock);

		b->users++;
		ir0_spin_unlock_irqrestore(&sh->lock, inner);
	}
	ir0_spin_unlock_irqrestore(&dirty_lock, flags);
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
		down_write(&b->sem);
		whole = b->valid == sector_mask(0, per);
		if (whole)
			memcpy(writeback_data + n * BUFFER_SIZE, b->data,
			       BUFFER_SIZE);
		else if (n == 0)
			ret = buffer_write_sectors(b, per, info->sector_size);
		if (whole || n == 0)
			(void)buffer_set_dirty(b, 0);
		up_write(&b->sem);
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
		errseq_set(&bd->wb_err, ret);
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

/* The bytes of @info's sectors, or as many as a position can say. */
static uint64_t bytes_of(const struct ir0_block_info *info)
{
	return info->sector_count > UINT64_MAX / info->sector_size ?
		       UINT64_MAX : info->sector_count * info->sector_size;
}

/* The cached disk that bytes [*@pos, *@pos + @len) of @dev are in, and where. */
static int bdev_find(dev_t dev, uint64_t *pos, size_t len,
		     struct ir0_block_info *info, struct buffer_dev **bd)
{
	uint64_t start = 0;
	uint64_t size;
	dev_t disk;

	if (!len || ir0_block_get_info(dev, info) != 0 || !info->sector_size)
		return -EINVAL;
	size = bytes_of(info);
	if (*pos >= size || len > size - *pos)
		return -EIO;
	/* The pages are the disk's, whoever asks: a partition sees them too. */
	disk = blk_partition_remap(dev, &start);
	if (disk != dev && ir0_block_get_info(disk, info) != 0)
		return -EINVAL;
	/* A partition starts where its table says, which may be nowhere. */
	size = bytes_of(info);
	if (start > size / info->sector_size ||
	    *pos + len > size - start * info->sector_size)
		return -EIO;
	*pos += start * info->sector_size;
	*bd = info->sector_size <= BUFFER_SIZE ? buffer_dev_get(disk) : NULL;
	return *bd ? 0 : -EINVAL;
}

int bdev_read(dev_t dev, uint64_t pos, void *buf, size_t len)
{
	struct ir0_block_info info;
	struct buffer_dev *bd;
	uint8_t *data = buf;
	int ret = data ? bdev_find(dev, &pos, len, &info, &bd) : -EINVAL;

	while (ret == 0 && len)
	{
		uint32_t from = (uint32_t)(pos % BUFFER_SIZE);
		uint32_t n = BUFFER_SIZE - from;

		if (n > len)
			n = (uint32_t)len;
		ret = buffer_read(bd, &info, pos / BUFFER_SIZE, from, n, data,
				  len > BUFFER_SIZE);
		pos += n;
		data += n;
		len -= n;
	}
	return ret;
}

/* How many whole pages from @index on, @most at the most, are not cached. */
static uint32_t buffer_absent(struct buffer_dev *bd, uint64_t index, size_t most)
{
	uint32_t n = 0;

	while (n < most && n < BUFFER_CLUSTER && !buffer_cached(bd, index + n))
		n++;
	return n;
}

int bdev_read_direct(dev_t dev, uint64_t pos, void *buf, size_t len)
{
	struct ir0_block_info info;
	struct buffer_dev *bd;
	uint8_t *data = buf;
	int ret = data ? bdev_find(dev, &pos, len, &info, &bd) : -EINVAL;

	while (ret == 0 && len)
	{
		const uint32_t from = (uint32_t)(pos % BUFFER_SIZE);
		const uint64_t index = pos / BUFFER_SIZE;
		const uint32_t per = sectors_per_buffer(&info);
		uint32_t run = from ? 0 : buffer_absent(bd, index, len / BUFFER_SIZE);
		size_t n = (size_t)run * BUFFER_SIZE;

		/* A bad sector fails its own page only. */
		if (!run || ir0_block_read(bd->dev, index * per, run * per, data) != 0)
		{
			n = BUFFER_SIZE - from;
			if (n > len)
				n = len;
			ret = buffer_read(bd, &info, index, from, (uint32_t)n, data, 0);
		}
		pos += n;
		data += n;
		len -= n;
	}
	return ret;
}

int bdev_write(dev_t dev, uint64_t pos, const void *buf, size_t len)
{
	struct ir0_block_info info;
	struct buffer_dev *bd;
	const uint8_t *data = buf;
	int ret = data ? bdev_find(dev, &pos, len, &info, &bd) : -EINVAL;

	if (ret == 0 && (info.flags & IR0_BLOCK_FLAG_READONLY))
		return -EROFS;
	while (ret == 0 && len)
	{
		uint32_t from = (uint32_t)(pos % BUFFER_SIZE);
		uint32_t n = BUFFER_SIZE - from;

		if (n > len)
			n = (uint32_t)len;
		ret = buffer_write(bd, &info, pos / BUFFER_SIZE, from, n, data);
		pos += n;
		data += n;
		len -= n;
	}
	/* Who writes faster than the disk waits for it. */
	if (ret == 0 && nr_dirty > pmm_total_frames() / BUFFER_DIRTY_SHARE)
		buffer_writeback(bd);
	return ret;
}

/*
 * A read of what is near may have brought one of these @n pages here while they
 * went to the disk, with the old contents: it gets the new ones.
 */
static int buffer_catch_up(struct buffer_dev *bd, const struct ir0_block_info *info,
			   uint64_t index, uint32_t n, const uint8_t *data)
{
	uint32_t i;
	int ret = 0;

	for (i = 0; i < n && ret == 0; i++)
	{
		if (buffer_cached(bd, index + i))
			ret = buffer_write(bd, info, index + i, 0, BUFFER_SIZE,
					   data + (size_t)i * BUFFER_SIZE);
	}
	return ret;
}

int bdev_write_direct(dev_t dev, uint64_t pos, const void *buf, size_t len)
{
	struct ir0_block_info info;
	struct buffer_dev *bd;
	const uint8_t *data = buf;
	int ret = data ? bdev_find(dev, &pos, len, &info, &bd) : -EINVAL;

	if (ret == 0 && (info.flags & IR0_BLOCK_FLAG_READONLY))
		return -EROFS;
	while (ret == 0 && len)
	{
		const uint32_t from = (uint32_t)(pos % BUFFER_SIZE);
		const uint64_t index = pos / BUFFER_SIZE;
		const uint32_t per = sectors_per_buffer(&info);
		uint32_t run = from ? 0 : buffer_absent(bd, index, len / BUFFER_SIZE);
		size_t n = (size_t)run * BUFFER_SIZE;

		if (run)
		{
			ret = ir0_block_write(bd->dev, index * per, run * per, data);
			if (ret == 0)
				ret = buffer_catch_up(bd, &info, index, run, data);
		}
		else
		{
			n = BUFFER_SIZE - from;
			if (n > len)
				n = len;
			ret = buffer_write(bd, &info, index, from, (uint32_t)n, data);
		}
		pos += n;
		data += n;
		len -= n;
	}
	return ret;
}

static struct buffer_dev *buffer_dev_of(dev_t dev, dev_t *disk)
{
	uint64_t start = 0;

	*disk = blk_partition_remap(dev, &start);
	return buffer_dev_get(*disk);
}

errseq_t bdev_wb_err_sample(dev_t dev)
{
	const struct buffer_dev *bd;
	dev_t disk;

	if (!dev)
		return 0;
	bd = buffer_dev_of(dev, &disk);
	return bd ? errseq_sample(&bd->wb_err) : 0;
}

/* @since NULL: the one of sync_blockdev(). */
int sync_blockdev_since(dev_t dev, errseq_t *since)
{
	dev_t disk;
	struct buffer_dev *bd = buffer_dev_of(dev, &disk);
	int error = 0;
	int ret;

	if (bd)
		buffer_writeback(bd);
	ret = ir0_block_flush(disk);
	if (bd)
	{
		mutex_lock(&writeback_lock);
		error = errseq_check_and_advance(&bd->wb_err,
						 since ? since : &bd->wb_told);
		mutex_unlock(&writeback_lock);
	}
	return error ? error : ret;
}

int sync_blockdev(dev_t dev)
{
	return sync_blockdev_since(dev, NULL);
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

/* Drop the idle and clean pages of @bd that are in shard @n. */
static void invalidate_shard(struct buffer_dev *bd, unsigned int n)
{
	struct buffer_shard *sh = &shards[n];
	uint64_t index = 0;
	struct buffer *b;

	do
	{
		unsigned long flags = ir0_spin_lock_irqsave(&sh->lock);
		int gone;

		b = (struct buffer *)page_tree_next(&bd->pages[n], &index);
		gone = b && !b->users && !b->dirty;
		if (gone)
		{
			(void)page_tree_store(&bd->pages[n], index, 0);
			lru_del(sh, b);
		}
		ir0_spin_unlock_irqrestore(&sh->lock, flags);
		if (gone)
			buffer_free(b);
		index++;
	} while (b);
}

int invalidate_bdev(dev_t dev)
{
	uint64_t start = 0;
	dev_t disk = blk_partition_remap(dev, &start);
	int ret = sync_blockdev(disk);
	struct buffer_dev *bd = buffer_dev_get(disk);
	unsigned int n;

	for (n = 0; bd && n < BUFFER_SHARDS; n++)
		invalidate_shard(bd, n);
	return ret;
}

/* Added up without the locks, as every count of memory that others change. */
uint64_t nr_buffer_pages(void)
{
	uint64_t sum = 0;
	unsigned int n;

	for (n = 0; n < BUFFER_SHARDS; n++)
		sum += shards[n].count;
	return sum;
}

uint64_t nr_dirty_buffer_pages(void)
{
	return nr_dirty;
}

uint64_t nr_clean_buffer_pages(void)
{
	uint64_t all = nr_buffer_pages();
	uint64_t kept = nr_dirty + BUFFER_RESERVE;

	return all > kept ? all - kept : 0;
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

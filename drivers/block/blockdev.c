// SPDX-License-Identifier: GPL-3.0-only
/**
 * IR0 Kernel — Block device registry and I/O facade.
 */

#include "blk.h"

#include <ir0/clock.h>
#include <ir0/errno.h>
#include <ir0/gfp.h>
#include <string.h>

#define IR0_BLOCKDEV_ID_BASE 0x00000100u

static struct ir0_block_slot ir0_block_slots[IR0_BLOCKDEV_MAX];
static int ir0_block_slot_count;
static dev_t ir0_block_next_id = IR0_BLOCKDEV_ID_BASE;

/*
 * The slot of the disk @id, or of the disk that partition @id is on; *@part
 * (may be NULL) is the partition then, else NULL.
 */
static struct ir0_block_slot *blk_find(dev_t id, struct blk_part **part)
{
	struct blk_part *p = NULL;
	int i;

	for (i = 0; id && i < IR0_BLOCKDEV_MAX; i++)
	{
		struct ir0_block_slot *slot = &ir0_block_slots[i];

		if (!slot->used)
			continue;
		if (slot->dev.id != id)
		{
			for (p = slot->parts; p && p->id != id; p = p->next)
				;
			if (!p)
				continue;
		}
		if (part)
			*part = p;
		return slot;
	}
	return NULL;
}

static struct ir0_block_slot *ir0_block_slot(dev_t id)
{
	return blk_find(id, NULL);
}

dev_t blk_new_id(void)
{
	return ir0_block_next_id++;
}

struct ir0_block_slot *blk_slot_at(int index)
{
	if (index < 0 || index >= IR0_BLOCKDEV_MAX || !ir0_block_slots[index].used)
		return NULL;
	return &ir0_block_slots[index];
}

int ir0_block_register(struct ir0_block_device *dev)
{
	int i;
	int free_slot = -1;
	struct ir0_block_slot *slot;

	if (!dev || !dev->ops || !dev->ops->read)
		return -EINVAL;

	/*
	 * Scan every slot: a duplicate name must be rejected even when an
	 * earlier slot is free.  Stopping at the first hole let a duplicate
	 * register into the hole whenever the registry had a gap.
	 */
	for (i = 0; i < IR0_BLOCKDEV_MAX; i++)
	{
		if (!ir0_block_slots[i].used)
		{
			if (free_slot < 0)
				free_slot = i;
			continue;
		}
		if (dev->info.name[0] &&
		    strncmp(ir0_block_slots[i].dev.info.name, dev->info.name,
			    IR0_BLOCKDEV_NAME_MAX) == 0)
			return -EEXIST;
	}
	if (free_slot < 0)
		return -ENOMEM;

	slot = &ir0_block_slots[free_slot];
	slot->dev = *dev;
	if (!dev->ops->write)
		slot->dev.info.flags |= IR0_BLOCK_FLAG_READONLY;
	mutex_init(&slot->io);
	if (slot->dev.id == 0)
		slot->dev.id = blk_new_id();
	if (slot->dev.info.sector_size == 0)
		slot->dev.info.sector_size = 512;
	if (slot->dev.info.max_sectors_per_io == 0)
		slot->dev.info.max_sectors_per_io = 1;
	slot->used = 1;
	if (free_slot >= ir0_block_slot_count)
		ir0_block_slot_count = free_slot + 1;
	/* Linux add_disk(): numbers, partitions, /sys. */
	blk_add_disk(slot, ir0_block_disk_id(slot->dev.info.name));
	return 0;
}

dev_t ir0_block_lookup_by_name(const char *name)
{
	const struct blk_part *p;
	int i;

	if (!name)
		return 0;
	for (i = 0; i < IR0_BLOCKDEV_MAX; i++)
	{
		if (!ir0_block_slots[i].used)
			continue;
		if (strncmp(ir0_block_slots[i].dev.info.name, name,
			    IR0_BLOCKDEV_NAME_MAX) == 0)
			return ir0_block_slots[i].dev.id;
		for (p = ir0_block_slots[i].parts; p; p = p->next)
		{
			if (strcmp(p->name, name) == 0)
				return p->id;
		}
	}
	return 0;
}

dev_t early_lookup_bdev(const char *name)
{
	static const char partuuid[] = "PARTUUID=";
	const struct blk_part *p;
	int i;

	if (!name || strncmp(name, partuuid, sizeof(partuuid) - 1) != 0)
		return ir0_block_lookup_by_name(name);
	name += sizeof(partuuid) - 1;
	for (i = 0; i < IR0_BLOCKDEV_MAX; i++)
	{
		if (!ir0_block_slots[i].used)
			continue;
		for (p = ir0_block_slots[i].parts; p; p = p->next)
		{
			if (strcasecmp(p->uuid, name) == 0)
				return p->id;
		}
	}
	return 0;
}

dev_t blk_partition_remap(dev_t dev, uint64_t *lba)
{
	struct blk_part *part;
	struct ir0_block_slot *slot = blk_find(dev, &part);

	if (!slot || !part)
		return dev;
	*lba += part->start;
	return slot->dev.id;
}

dev_t ir0_block_devt(dev_t dev)
{
	struct blk_part *part;
	struct ir0_block_slot *slot = blk_find(dev, &part);

	if (!slot)
		return 0;
	return part ? part->dev.devt : slot->gd.devt;
}

bool ir0_block_is_present(dev_t dev)
{
	return ir0_block_slot(dev) != NULL;
}

static int ir0_block_io(dev_t dev, uint64_t lba, uint32_t count, void *buf,
			int write_path)
{
	struct blk_part *part;
	struct ir0_block_slot *slot = blk_find(dev, &part);
	struct ir0_block_device *bd;
	uint32_t max_io;
	uint32_t done = 0;
	unsigned int noio;
	int ret = 0;

	if (!slot || !buf || count == 0)
		return -EINVAL;
	bd = &slot->dev;
	if (part)
	{
		if (lba >= part->nr_sects || count > part->nr_sects - lba)
			return -EIO;
		lba += part->start;
	}
	if (write_path && !bd->ops->write)
		return -EROFS;
	if (write_path && (bd->info.flags & IR0_BLOCK_FLAG_READONLY))
		return -EROFS;

	max_io = bd->info.max_sectors_per_io;
	if (max_io == 0)
		max_io = 1;

	mutex_lock(&slot->io);
	if (slot->stopped)
	{
		mutex_unlock(&slot->io);
		return -ENODEV;
	}
	/*
	 * The device is busy with this request: an allocation of its driver
	 * must not reclaim by writing to swap, which could be this device and
	 * wait for slot->io (Linux memalloc_noio_save() in the block layer).
	 */
	noio = memalloc_noio_save();
	while (done < count)
	{
		uint32_t chunk = count - done;
		uint64_t chunk_lba = lba + done;
		size_t byte_off = (size_t)done * bd->info.sector_size;

		uint64_t t0 = clock_get_uptime_milliseconds();

		if (chunk > max_io)
			chunk = max_io;

		slot->stats.in_flight++;
		if (write_path)
		{
			ret = bd->ops->write(bd->ctx, chunk_lba, chunk,
					     (const uint8_t *)buf + byte_off);
		}
		else
		{
			ret = bd->ops->read(bd->ctx, chunk_lba, chunk,
					    (uint8_t *)buf + byte_off);
		}
		slot->stats.in_flight--;
		if (ret != 0)
			break;
		blk_account_io(slot, write_path, chunk_lba, chunk,
			       clock_get_uptime_milliseconds() - t0);
		done += chunk;
	}
	memalloc_noio_restore(noio);
	mutex_unlock(&slot->io);
	return ret;
}

int ir0_block_read(dev_t dev, uint64_t lba, uint32_t count, void *buf)
{
	return ir0_block_io(dev, lba, count, buf, 0);
}

int ir0_block_write(dev_t dev, uint64_t lba, uint32_t count, const void *buf)
{
	if (!buf)
		return -EINVAL;
	return ir0_block_io(dev, lba, count, (void *)buf, 1);
}

int ir0_block_flush(dev_t dev)
{
	struct ir0_block_slot *slot = ir0_block_slot(dev);
	int ret;

	if (!slot)
		return -ENODEV;
	if (!slot->dev.ops->flush)
		return 0;
	uint64_t t0;
	unsigned int noio;

	mutex_lock(&slot->io);
	if (slot->stopped)
	{
		mutex_unlock(&slot->io);
		return -ENODEV;
	}
	noio = memalloc_noio_save();
	t0 = clock_get_uptime_milliseconds();
	ret = slot->dev.ops->flush(slot->dev.ctx);
	if (ret == 0)
		blk_account_io(slot, 2, 0, 0, clock_get_uptime_milliseconds() - t0);
	memalloc_noio_restore(noio);
	mutex_unlock(&slot->io);
	return ret;
}

/* Linux sd_shutdown(): the drive's cache on the medium, then its driver. */
void ir0_block_shutdown_all(void)
{
	int i;

	for (i = 0; i < IR0_BLOCKDEV_MAX; i++)
	{
		struct ir0_block_slot *slot = blk_slot_at(i);

		if (!slot)
			continue;
		(void)ir0_block_flush(slot->dev.id);
		mutex_lock(&slot->io);
		slot->stopped = 1;
		if (slot->dev.ops->shutdown)
			slot->dev.ops->shutdown(slot->dev.ctx);
		mutex_unlock(&slot->io);
	}
}

int ir0_block_get_info(dev_t dev, struct ir0_block_info *out)
{
	struct blk_part *part;
	struct ir0_block_slot *slot = blk_find(dev, &part);

	if (!slot || !out)
		return -EINVAL;
	*out = slot->dev.info;
	if (part)
	{
		out->sector_count = part->nr_sects;
		strncpy(out->name, part->name, sizeof(out->name) - 1);
	}
	return 0;
}

uint64_t ir0_block_sector_count(dev_t dev)
{
	struct ir0_block_info info;

	if (ir0_block_get_info(dev, &info) != 0)
		return 0;
	return info.sector_count;
}

int ir0_block_count(void)
{
	return ir0_block_slot_count;
}

const char *ir0_block_name_at(int index)
{
	if (index < 0 || index >= IR0_BLOCKDEV_MAX || !ir0_block_slots[index].used)
		return NULL;
	return ir0_block_slots[index].dev.info.name;
}

dev_t ir0_block_dev_at(int index)
{
	if (index < 0 || index >= IR0_BLOCKDEV_MAX || !ir0_block_slots[index].used)
		return 0;
	return ir0_block_slots[index].dev.id;
}

const char *ir0_block_legacy_name(uint8_t disk_id)
{
	static const char *const legacy[] = { "hda", "hdb", "hdc", "hdd" };

	if (disk_id >= (sizeof(legacy) / sizeof(legacy[0])))
		return NULL;
	return legacy[disk_id];
}

static int ir0_block_hd_index(const char *name)
{
	if (!name || name[0] != 'h' || name[1] != 'd' ||
	    name[2] < 'a' || name[2] > 'd' || name[3] != '\0')
		return -1;
	return name[2] - 'a';
}

int ir0_block_disk_id(const char *name)
{
	int hd = ir0_block_hd_index(name);
	int i;
	int extra = 0;
	dev_t dev;

	if (!name)
		return -1;
	dev = ir0_block_lookup_by_name(name);
	if (!ir0_block_is_present(dev))
		return -1;
	if (hd >= 0)
		return hd;
	for (i = 0; i < IR0_BLOCKDEV_MAX; i++)
	{
		const char *other = ir0_block_name_at(i);

		if (!other || ir0_block_hd_index(other) >= 0)
			continue;
		if (strcmp(other, name) == 0)
			return 4 + extra;
		extra++;
	}
	return -1;
}

const char *ir0_block_disk_name(uint8_t disk_id)
{
	int i;
	int extra = 0;

	if (disk_id < 4)
	{
		const char *legacy = ir0_block_legacy_name(disk_id);
		dev_t id = legacy ? ir0_block_lookup_by_name(legacy) : 0;

		if (legacy && ir0_block_is_present(id))
			return legacy;
		return NULL;
	}
	for (i = 0; i < IR0_BLOCKDEV_MAX; i++)
	{
		const char *other = ir0_block_name_at(i);

		if (!other || ir0_block_hd_index(other) >= 0)
			continue;
		if (4 + extra == disk_id)
			return other;
		extra++;
	}
	return NULL;
}

dev_t ir0_block_disk_rdev(uint8_t disk_id, unsigned int partition)
{
	const char *name = ir0_block_disk_name(disk_id);
	struct ir0_block_slot *slot = name ? ir0_block_slot(ir0_block_lookup_by_name(name)) : NULL;

	return slot ? blk_devt(slot, partition) : 0;
}

int ir0_block_partition_name(char *buf, size_t len, const char *disk,
			     unsigned int partition)
{
	size_t n;

	if (!buf || len == 0 || !disk || partition == 0)
		return -1;
	n = strlen(disk);
	if (n == 0)
		return -1;
	if (disk[n - 1] >= '0' && disk[n - 1] <= '9')
		return snprintf(buf, len, "%sp%u", disk, partition);
	return snprintf(buf, len, "%s%u", disk, partition);
}

#ifdef TEST_HOST
void ir0_block_reset_for_test(void)
{
	memset(ir0_block_slots, 0, sizeof(ir0_block_slots));
	ir0_block_slot_count = 0;
	ir0_block_next_id = IR0_BLOCKDEV_ID_BASE;
}

void ir0_block_unregister_for_test(dev_t dev)
{
	int i;

	for (i = 0; i < IR0_BLOCKDEV_MAX; i++)
	{
		if (!ir0_block_slots[i].used || ir0_block_slots[i].dev.id != dev)
			continue;
		memset(&ir0_block_slots[i], 0, sizeof(ir0_block_slots[i]));
		while (ir0_block_slot_count > 0 &&
		       !ir0_block_slots[ir0_block_slot_count - 1].used)
			ir0_block_slot_count--;
		return;
	}
}
#endif

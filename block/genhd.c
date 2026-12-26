/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: genhd.c
 * Description: Disks as Linux block/genhd.c makes them: block majors
 * (register_blkdev()), each disk's range of minors or numbers from the
 * extended major, its partitions read when it is added, and the disk and
 * its partitions in /sys/block with size, ro, removable, queue/ and the
 * I/O statistics that stat and /proc/diskstats print.
 */

#include "blk.h"

#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/kobject.h>
#include <ir0/partition.h>
#include <string.h>

#define BLKDEV_MAJORS		16
#define BLKDEV_DYN_FIRST	254u	/* dynamic majors, downwards */
#define BLKDEV_DYN_LAST		234u
#define BLOCK_EXT_MAJOR		259u
#define SECTOR_SHIFT		9

struct blkdev_major
{
	unsigned int major;
	char name[16];
};

static struct blkdev_major majors[BLKDEV_MAJORS];
static unsigned int majors_used;
static unsigned int next_ext_minor;
static struct mutex majors_lock = MUTEX_INIT;

static const struct blkdev_major *major_find(unsigned int major, const char *name)
{
	unsigned int i;

	for (i = 0; i < majors_used; i++)
	{
		if ((major && majors[i].major == major) || (name && !strcmp(majors[i].name, name)))
			return &majors[i];
	}
	return NULL;
}

int register_blkdev(unsigned int major, const char *name)
{
	const struct blkdev_major *m;
	int ret;

	if (!name || !name[0] || strlen(name) >= sizeof(majors[0].name))
		return -EINVAL;
	mutex_lock(&majors_lock);
	/* A driver of several disks may ask once per disk: same answer. */
	m = major_find(0, name);
	if (m && (!major || m->major == major))
		ret = (int)m->major;
	else if (major && major_find(major, NULL))
		ret = -EBUSY;
	else if (majors_used == BLKDEV_MAJORS)
		ret = -ENOSPC;
	else
	{
		unsigned int d;

		/* Linux find_dynamic_major(): the highest free one. */
		for (d = BLKDEV_DYN_FIRST; !major && d >= BLKDEV_DYN_LAST; d--)
		{
			if (!major_find(d, NULL))
				major = d;
		}
		if (!major)
			ret = -EBUSY;
		else
		{
			majors[majors_used].major = major;
			strcpy(majors[majors_used].name, name);
			majors_used++;
			ret = (int)major;
		}
	}
	mutex_unlock(&majors_lock);
	return ret;
}

/* The first range of @minors in @major no other disk holds. */
static unsigned int first_free_minor(const struct ir0_block_slot *self)
{
	unsigned int want = self->dev.minors;
	unsigned int first = 0;
	int i;

	for (i = 0; i < IR0_BLOCKDEV_MAX; i++)
	{
		const struct ir0_block_slot *o = blk_slot_at(i);

		if (!o || o == self || o->dev.major != self->dev.major || !o->dev.minors)
			continue;
		if (first < o->dev.first_minor + o->dev.minors && o->dev.first_minor < first + want)
		{
			first = o->dev.first_minor + o->dev.minors;
			i = -1;		/* look again from the start */
		}
	}
	return first;
}

static dev_t ext_devt(void)
{
	dev_t devt;

	unsigned int minor;

	mutex_lock(&majors_lock);
	minor = next_ext_minor++;
	mutex_unlock(&majors_lock);
	devt = IR0_MKDEV(BLOCK_EXT_MAJOR, minor);
	return devt;
}

dev_t blk_devt(const struct ir0_block_slot *slot, unsigned int partition)
{
	const struct blk_part *p;

	if (partition == 0)
		return slot->gd.devt;
	if (slot->dev.minors && partition < slot->dev.minors)
		return IR0_MKDEV(slot->dev.major, slot->dev.first_minor + partition);
	for (p = slot->parts; p; p = p->next)
	{
		if (p->partno == partition)
			return p->dev.devt;
	}
	return 0;
}

static struct ir0_block_slot *dev_to_slot(struct device *dev)
{
	return (struct ir0_block_slot *)((char *)dev - offsetof(struct ir0_block_slot, gd));
}

static struct blk_part *dev_to_part(struct device *dev)
{
	return (struct blk_part *)((char *)dev - offsetof(struct blk_part, dev));
}

static bool dev_is_part(const struct device *dev)
{
	return dev->parent && dev->parent->class == dev->class;
}

/* 512-byte sectors per logical block. */
static uint32_t sector_ratio(const struct ir0_block_slot *slot)
{
	return slot->dev.info.sector_size >> SECTOR_SHIFT;
}

static ssize_t stat_print(char *buf, const struct disk_stats *s)
{
	return snprintf(buf, SYSFS_ATTR_SIZE,
			"%8llu %8u %8llu %8llu %8llu %8u %8llu %8llu %8u %8llu %8llu "
			"%8u %8u %8u %8u %8llu %8llu\n",
			(unsigned long long)s->ios[0], 0u, (unsigned long long)s->sectors[0],
			(unsigned long long)s->ticks[0], (unsigned long long)s->ios[1], 0u,
			(unsigned long long)s->sectors[1], (unsigned long long)s->ticks[1],
			s->in_flight, (unsigned long long)s->io_ticks,
			(unsigned long long)(s->ticks[0] + s->ticks[1] + s->flush_ticks), 0u, 0u, 0u,
			0u, (unsigned long long)s->flush_ios, (unsigned long long)s->flush_ticks);
}

static ssize_t disk_attr_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	struct device *dev = kobj_to_dev(kobj);
	const char *n = attr->name;
	struct ir0_block_slot *slot;
	struct blk_part *part = NULL;

	if (dev_is_part(dev))
	{
		part = dev_to_part(dev);
		slot = dev_to_slot(dev->parent);
	}
	else
		slot = dev_to_slot(dev);
	if (!strcmp(n, "size"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%llu\n",
				(unsigned long long)((part ? part->nr_sects : slot->dev.info.sector_count) *
						     sector_ratio(slot)));
	if (!strcmp(n, "ro"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n",
				slot->dev.info.flags & IR0_BLOCK_FLAG_READONLY ? 1u : 0u);
	if (!strcmp(n, "stat"))
		return stat_print(buf, part ? &part->stats : &slot->stats);
	if (!strcmp(n, "inflight"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%8u %8u\n",
				part ? part->stats.in_flight : slot->stats.in_flight, 0u);
	if (!strcmp(n, "partition"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n", part->partno);
	if (!strcmp(n, "start"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%llu\n",
				(unsigned long long)(part->start * sector_ratio(slot)));
	if (!strcmp(n, "removable"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n",
				slot->dev.info.flags & IR0_BLOCK_FLAG_REMOVABLE ? 1u : 0u);
	if (!strcmp(n, "range"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n", slot->dev.minors);
	if (!strcmp(n, "ext_range"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n", slot->dev.minors ? slot->dev.minors : 256u);
	/* hidden, alignment_offset, discard_alignment */
	return snprintf(buf, SYSFS_ATTR_SIZE, "0\n");
}

static ssize_t queue_attr_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	const struct ir0_block_slot *slot = dev_to_slot(kobj_to_dev(kobj));
	const struct ir0_block_info *info = &slot->dev.info;
	const char *n = attr->name;
	uint64_t max_kb = ((uint64_t)info->max_sectors_per_io * info->sector_size) >> 10;

	if (!strcmp(n, "rotational"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n",
				info->flags & IR0_BLOCK_FLAG_NONROT ? 0u : 1u);
	if (!strcmp(n, "max_sectors_kb") || !strcmp(n, "max_hw_sectors_kb"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%llu\n", (unsigned long long)max_kb);
	if (!strcmp(n, "optimal_io_size"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "0\n");
	if (!strcmp(n, "scheduler"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "[none]\n");
	/* logical_block_size, physical_block_size, hw_sector_size, minimum_io_size */
	return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n", info->sector_size);
}

#define DISK_ATTR(_name) \
	static const struct attribute disk_attr_##_name = { .name = #_name, .mode = 0444, .show = disk_attr_show }
#define QUEUE_ATTR(_name) \
	static const struct attribute queue_attr_##_name = { .name = #_name, .mode = 0444, .show = queue_attr_show }

DISK_ATTR(size);
DISK_ATTR(ro);
DISK_ATTR(stat);
DISK_ATTR(inflight);
DISK_ATTR(removable);
DISK_ATTR(range);
DISK_ATTR(ext_range);
DISK_ATTR(hidden);
DISK_ATTR(alignment_offset);
DISK_ATTR(discard_alignment);
DISK_ATTR(partition);
DISK_ATTR(start);
QUEUE_ATTR(rotational);
QUEUE_ATTR(logical_block_size);
QUEUE_ATTR(physical_block_size);
QUEUE_ATTR(hw_sector_size);
QUEUE_ATTR(minimum_io_size);
QUEUE_ATTR(optimal_io_size);
QUEUE_ATTR(max_sectors_kb);
QUEUE_ATTR(max_hw_sectors_kb);
QUEUE_ATTR(scheduler);

static const struct attribute *const disk_attrs[] = {
	&disk_attr_size, &disk_attr_ro, &disk_attr_stat, &disk_attr_inflight,
	&disk_attr_removable, &disk_attr_range, &disk_attr_ext_range, &disk_attr_hidden,
	&disk_attr_alignment_offset, &disk_attr_discard_alignment, NULL,
};
static const struct attribute *const queue_attrs[] = {
	&queue_attr_rotational, &queue_attr_logical_block_size, &queue_attr_physical_block_size,
	&queue_attr_hw_sector_size, &queue_attr_minimum_io_size, &queue_attr_optimal_io_size,
	&queue_attr_max_sectors_kb, &queue_attr_max_hw_sectors_kb, &queue_attr_scheduler, NULL,
};
static const struct attribute *const part_attrs[] = {
	&disk_attr_partition, &disk_attr_start, &disk_attr_size, &disk_attr_ro,
	&disk_attr_stat, &disk_attr_inflight, &disk_attr_alignment_offset,
	&disk_attr_discard_alignment, NULL,
};

static const struct attribute_group disk_group = { .attrs = disk_attrs };
static const struct attribute_group queue_group = { .name = "queue", .attrs = queue_attrs };
static const struct attribute_group part_group = { .attrs = part_attrs };
static const struct attribute_group *const disk_groups[] = { &disk_group, &queue_group, NULL };
static const struct attribute_group *const part_groups[] = { &part_group, NULL };

static ssize_t block_uevent(struct device *dev, char *buf, size_t size)
{
	if (dev_is_part(dev))
		return snprintf(buf, size, "DEVTYPE=partition\nPARTN=%u\n", dev_to_part(dev)->partno);
	return snprintf(buf, size, "DEVTYPE=disk\n");
}

static struct class block_class = { .name = "block", .dev_uevent = block_uevent };

/* As Linux names them: msdos_partition() and, for a GUID, "%pUl". */
static void partition_uuid(char *buf, size_t len, const partition_info_t *info)
{
	const uint8_t *u = info->unique_guid;

	if (!info->is_gpt)
		snprintf(buf, len, "%02x%02x%02x%02x-%02x", u[3], u[2], u[1], u[0],
			 info->partition_number + 1u);
	else
		snprintf(buf, len,
			 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
			 u[3], u[2], u[1], u[0], u[5], u[4], u[7], u[6], u[8], u[9],
			 u[10], u[11], u[12], u[13], u[14], u[15]);
}

static void blk_add_partitions(struct ir0_block_slot *slot, int disk_id)
{
	struct blk_part **tail = &slot->parts;
	partition_info_t info;
	unsigned int n;

	for (n = 0; partition_nth_on_disk((uint8_t)disk_id, n, &info) == 0; n++)
	{
		struct blk_part *p = kmalloc(sizeof(*p));

		if (!p)
			return;
		memset(p, 0, sizeof(*p));
		/* partition_number counts from 0; Linux numbers from 1. */
		p->partno = info.partition_number + 1u;
		p->id = blk_new_id();
		partition_uuid(p->uuid, sizeof(p->uuid), &info);
		p->start = info.start_lba;
		p->nr_sects = info.total_sectors;
		ir0_block_partition_name(p->name, sizeof(p->name), slot->dev.info.name, p->partno);
		p->dev.init_name = p->name;
		p->dev.parent = &slot->gd;
		p->dev.class = &block_class;
		p->dev.block = true;
		p->dev.groups = part_groups;
		p->dev.devt = slot->dev.minors && p->partno < slot->dev.minors ?
				      IR0_MKDEV(slot->dev.major, slot->dev.first_minor + p->partno) :
				      ext_devt();
		*tail = p;
		tail = &p->next;
		(void)device_register(&p->dev);
	}
}

void blk_add_disk(struct ir0_block_slot *slot, int disk_id)
{
	struct ir0_block_device *bd = &slot->dev;

	if (bd->major && bd->minors)
	{
		if (!bd->first_minor)
			bd->first_minor = first_free_minor(slot);
		slot->gd.devt = IR0_MKDEV(bd->major, bd->first_minor);
	}
	else
	{
		/* No range of its own: every number from the extended major. */
		bd->major = 0;
		bd->minors = 0;
		slot->gd.devt = ext_devt();
	}
	slot->gd.init_name = bd->info.name;
	slot->gd.parent = bd->parent;
	slot->gd.class = &block_class;
	slot->gd.block = true;
	slot->gd.groups = disk_groups;
	if (disk_id >= 0)
		(void)read_partition_table((uint8_t)disk_id);
	if (device_register(&slot->gd) != 0)
		return;
	(void)sysfs_create_link(block_kobj, &slot->gd.kobj, bd->info.name);
	if (disk_id >= 0)
		blk_add_partitions(slot, disk_id);
}

static void account(struct disk_stats *s, int op, uint64_t sectors, uint64_t ms)
{
	if (op == 2)
	{
		s->flush_ios++;
		s->flush_ticks += ms;
	}
	else
	{
		s->ios[op]++;
		s->sectors[op] += sectors;
		s->ticks[op] += ms;
	}
	s->io_ticks += ms;
}

void blk_account_io(struct ir0_block_slot *slot, int op, uint64_t lba, uint32_t sectors,
		    uint64_t ms)
{
	uint64_t s512 = (uint64_t)sectors * sector_ratio(slot);
	struct blk_part *p;

	account(&slot->stats, op, s512, ms);
	for (p = slot->parts; op != 2 && p; p = p->next)
	{
		if (lba >= p->start && lba < p->start + p->nr_sects)
		{
			account(&p->stats, op, s512, ms);
			break;
		}
	}
}

static size_t diskstats_line(char *buf, size_t count, dev_t devt, const char *name,
			     const struct disk_stats *s)
{
	return (size_t)snprintf(buf, count,
				"%4u %7u %s %llu %u %llu %llu %llu %u %llu %llu %u %llu %llu "
				"%u %u %u %u %llu %llu\n",
				(unsigned)IR0_MAJOR(devt), (unsigned)IR0_MINOR(devt), name,
				(unsigned long long)s->ios[0], 0u, (unsigned long long)s->sectors[0],
				(unsigned long long)s->ticks[0], (unsigned long long)s->ios[1], 0u,
				(unsigned long long)s->sectors[1], (unsigned long long)s->ticks[1],
				s->in_flight, (unsigned long long)s->io_ticks,
				(unsigned long long)(s->ticks[0] + s->ticks[1] + s->flush_ticks),
				0u, 0u, 0u, 0u, (unsigned long long)s->flush_ios,
				(unsigned long long)s->flush_ticks);
}

int blk_diskstats_read(char *buf, size_t count)
{
	size_t off = 0;
	int i;

	for (i = 0; i < IR0_BLOCKDEV_MAX && off < count; i++)
	{
		const struct ir0_block_slot *slot = blk_slot_at(i);
		const struct blk_part *p;

		if (!slot || !slot->gd.kobj.kn)
			continue;
		off += diskstats_line(buf + off, count - off, slot->gd.devt, slot->dev.info.name,
				      &slot->stats);
		for (p = slot->parts; p && off < count; p = p->next)
			off += diskstats_line(buf + off, count - off, p->dev.devt, p->name, &p->stats);
	}
	return (int)(off < count ? off : count);
}

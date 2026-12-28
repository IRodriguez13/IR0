/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Block device facade (dev_t + backend ops).
 *
 * Filesystems and VFS use this layer only; ATA/SATA/NVMe register backends.
 */

#ifndef _IR0_BLOCKDEV_H
#define _IR0_BLOCKDEV_H

#include <ir0/types.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IR0_BLOCK_FLAG_PIO_ONLY     (1u << 0)
#define IR0_BLOCK_FLAG_DMA_CAPABLE  (1u << 1)
#define IR0_BLOCK_FLAG_REMOVABLE    (1u << 2)
#define IR0_BLOCK_FLAG_READONLY     (1u << 3)
#define IR0_BLOCK_FLAG_NONROT       (1u << 4)	/* no seek cost: queue/rotational 0 */

#define IR0_BLOCKDEV_MAX 8 /* disks in the system */
#define IR0_BLOCKDEV_NAME_MAX 16

struct ir0_block_ops
{
	int (*read)(void *ctx, uint64_t lba, uint32_t count, void *buf);
	int (*write)(void *ctx, uint64_t lba, uint32_t count, const void *buf);
	int (*flush)(void *ctx);
	/* The machine is going off or restarting: no request follows. */
	void (*shutdown)(void *ctx);
};

struct ir0_block_info
{
	uint32_t sector_size;
	uint32_t max_sectors_per_io;
	uint64_t sector_count;
	uint32_t flags;
	char name[IR0_BLOCKDEV_NAME_MAX];
};

struct device;

struct ir0_block_device
{
	dev_t id;
	void *ctx;
	const struct ir0_block_ops *ops;
	struct ir0_block_info info;
	/*
	 * Device numbers, as a Linux gendisk has them: @major from
	 * register_blkdev(), @minors per disk (the disk and its partitions).
	 * The block layer gives each disk the first free range of its major
	 * unless the driver fixes @first_minor (IDE's hdb is 3:64). @minors 0:
	 * every number comes from the extended major 259, one at a time, as
	 * NVMe namespaces take them.
	 */
	unsigned int major;
	unsigned int first_minor;
	unsigned int minors;
	/* The device the disk sits on in /sys (its PCI or virtio device). */
	struct device *parent;
};

/*
 * Reserve block major @major for @name, as /proc/devices lists it; 0 asks
 * for a free one, from 254 down. Returns the major, or a negative errno.
 */
int register_blkdev(unsigned int major, const char *name);
/* /proc/diskstats: a line per disk and partition, as Linux prints it. */
int blk_diskstats_read(char *buf, size_t count);

int ir0_block_register(struct ir0_block_device *dev);
/* The disk or the partition of that name ("hda", "hda1"), or 0. */
dev_t ir0_block_lookup_by_name(const char *name);
/*
 * Linux early_lookup_bdev(): the device of a root= parameter, a name or
 * "PARTUUID=<uuid>" (of an MBR partition "<signature>-<number>"), or 0.
 */
dev_t early_lookup_bdev(const char *name);
/*
 * Linux blk_partition_remap(): the disk @dev is on, or @dev itself when it
 * is one, and in *@lba the sector of the disk that sector *@lba of @dev is.
 */
dev_t blk_partition_remap(dev_t dev, uint64_t *lba);
/* The st_rdev of the node of @dev. */
dev_t ir0_block_devt(dev_t dev);
bool ir0_block_is_present(dev_t dev);
int ir0_block_read(dev_t dev, uint64_t lba, uint32_t count, void *buf);
int ir0_block_write(dev_t dev, uint64_t lba, uint32_t count, const void *buf);
int ir0_block_flush(dev_t dev);
/* Before a power-off or a reboot: every disk stops, and takes no request after. */
void ir0_block_shutdown_all(void);
int ir0_block_get_info(dev_t dev, struct ir0_block_info *out);
uint64_t ir0_block_sector_count(dev_t dev);
int ir0_block_count(void);
const char *ir0_block_name_at(int index);
dev_t ir0_block_dev_at(int index);

/** Map legacy ATA-style disk_id 0..3 → "hda"/"hdb"/"hdc"/"hdd". */
const char *ir0_block_legacy_name(uint8_t disk_id);

/*
 * Disk id of a registered name. IDE keeps the Linux hd position: hda is 0.
 * Any other registered disk, virtio-blk among them, takes the next id from 4.
 * Returns -1 when that name is not a present disk.
 */
int ir0_block_disk_id(const char *name);

/*
 * Name the driver registered for @disk_id, or NULL when that id is absent.
 * The name is the one a process opens; it is not rewritten.
 */
const char *ir0_block_disk_name(uint8_t disk_id);

/* Device number for that disk. IDE keeps majors 3 and 22. virtio-blk uses 253. */
dev_t ir0_block_disk_rdev(uint8_t disk_id, unsigned int partition);

/*
 * Linux partition name: "vda1", or "nvme0n1p1" when the disk name ends in a digit.
 * Returns the length written, or -1.
 */
int ir0_block_partition_name(char *buf, size_t len, const char *disk,
			     unsigned int partition);

/*
 * A disk of /dev, or a partition of it: driver_data of its node. bdev_fops
 * are the operations of its open files (drivers/block/bdev_file.c).
 */
struct bdev_node
{
	uint8_t disk_id;
	uint8_t is_whole;
	uint8_t partition_number;
};

struct file_operations;
extern const struct file_operations bdev_fops;

#ifdef TEST_HOST
/* Host-only: clear registry between unit tests. */
void ir0_block_reset_for_test(void);

/* Host-only: free a slot without compacting, to exercise registry holes. */
void ir0_block_unregister_for_test(dev_t dev);
#endif

#endif /* _IR0_BLOCKDEV_H */

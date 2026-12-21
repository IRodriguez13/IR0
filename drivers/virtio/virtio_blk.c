/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: virtio_blk.c
 * Description: Virtio-blk over virtio-mmio: every disk, vda, vdb, ... by address.
 */

#include <ir0/virtio_blk.h>
#include <ir0/blockdev.h>
#include <ir0/cpu.h>
#include <ir0/delay.h>
#include <ir0/errno.h>
#include <ir0/page.h>
#include <ir0/virtio_mmio.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define VIRTQ_DESC_F_NEXT  1U
#define VIRTQ_DESC_F_WRITE 2U

#define VIRTIO_BLK_T_IN  0U
#define VIRTIO_BLK_T_OUT 1U

/* Bit 32 — mandatory for modern (virtio-mmio version 2). */
#define VIRTIO_F_VERSION_1 32U

#define BLK_QUEUE_SIZE 16U
/*
 * The queue is polled, so the wait for a completion is bounded by time, not
 * by loop iterations: QEMU completes requests on its I/O thread whenever the
 * host lets it run. 30 s matches the Linux block layer request timeout.
 */
#define BLK_POLL_US      10U
#define BLK_TIMEOUT_US   30000000U
#define BLK_SECTOR     512U
#define BLK_MAX_SECTORS 128U

struct virtq_desc
{
	uint64_t addr;
	uint32_t len;
	uint16_t flags;
	uint16_t next;
} __attribute__((packed));

struct virtq_avail
{
	uint16_t flags;
	uint16_t idx;
	uint16_t ring[BLK_QUEUE_SIZE];
	uint16_t used_event;
} __attribute__((packed));

struct virtq_used_elem
{
	uint32_t id;
	uint32_t len;
} __attribute__((packed));

struct virtq_used
{
	uint16_t flags;
	uint16_t idx;
	struct virtq_used_elem ring[BLK_QUEUE_SIZE];
	uint16_t avail_event;
} __attribute__((packed));

struct virtio_blk_req
{
	uint32_t type;
	uint32_t reserved;
	uint64_t sector;
} __attribute__((packed));

/*
 * A disk and what its device reads and writes by physical address. Requests
 * go one at a time: the block layer holds the lock of the disk.
 */
struct virtio_blk_disk
{
	struct virtq_desc desc[BLK_QUEUE_SIZE] __attribute__((aligned(16)));
	struct virtq_avail avail __attribute__((aligned(2)));
	struct virtq_used used __attribute__((aligned(4)));
	struct virtio_blk_req req;
	uint8_t status;
	struct virtio_mmio_dev *mmio;
	uint64_t capacity;
};

/* Not from the heap: the disks come up before it does. */
static struct virtio_blk_disk virtio_blk_disks[IR0_BLOCKDEV_MAX];

static void zero_bytes(void *p, size_t n)
{
	uint8_t *b = p;

	while (n--)
		*b++ = 0;
}

static void blk_write_phys(struct virtio_mmio_dev *d, uint32_t reg_low,
			   uint32_t reg_high, const void *p)
{
	uint64_t phys = (uint64_t)virt_to_phys(p);

	virtio_mmio_write(d, reg_low, (uint32_t)phys);
	virtio_mmio_write(d, reg_high, (uint32_t)(phys >> 32));
}

static int blk_setup_queue(struct virtio_blk_disk *disk)
{
	struct virtio_mmio_dev *d = disk->mmio;
	uint32_t qmax;
	uint32_t qnum;
	uint32_t ready;

	if (d->version < 2U)
	{
		/* Prefer modern: smoke uses -global virtio-mmio.force-legacy=false. */
		return -1;
	}

	virtio_mmio_write(d, VIRTIO_MMIO_REG_QUEUE_SEL, 0);
	virtio_mmio_write(d, VIRTIO_MMIO_REG_QUEUE_READY, 0);
	qmax = virtio_mmio_read(d, VIRTIO_MMIO_REG_QUEUE_NUM_MAX);
	if (qmax == 0U)
		return -1;

	qnum = BLK_QUEUE_SIZE;
	if (qnum > qmax)
		qnum = qmax;

	virtio_mmio_write(d, VIRTIO_MMIO_REG_QUEUE_NUM, qnum);

	zero_bytes(disk->desc, sizeof(disk->desc));
	zero_bytes(&disk->avail, sizeof(disk->avail));
	zero_bytes(&disk->used, sizeof(disk->used));

	blk_write_phys(d, VIRTIO_MMIO_REG_QUEUE_DESC_LOW,
		       VIRTIO_MMIO_REG_QUEUE_DESC_HIGH, disk->desc);
	blk_write_phys(d, VIRTIO_MMIO_REG_QUEUE_DRIVER_LOW,
		       VIRTIO_MMIO_REG_QUEUE_DRIVER_HIGH, &disk->avail);
	blk_write_phys(d, VIRTIO_MMIO_REG_QUEUE_DEVICE_LOW,
		       VIRTIO_MMIO_REG_QUEUE_DEVICE_HIGH, &disk->used);

	mb();
	virtio_mmio_write(d, VIRTIO_MMIO_REG_QUEUE_READY, 1);
	ready = virtio_mmio_read(d, VIRTIO_MMIO_REG_QUEUE_READY);
	if ((ready & 1U) == 0U)
		return -1;
	return 0;
}

/* One request. @data is contiguous: the kernel has no other memory. */
static int blk_xfer(struct virtio_blk_disk *disk, uint32_t type, uint64_t lba,
		    uint32_t count, void *data)
{
	uint16_t last_used;
	unsigned waited_us;
	uint16_t aidx;

	if (!disk || !data || count == 0 || count > BLK_MAX_SECTORS)
		return -EINVAL;
	if (lba >= disk->capacity || count > disk->capacity - lba)
		return -EINVAL;

	disk->req.type = type;
	disk->req.reserved = 0;
	disk->req.sector = lba;
	disk->status = 0xff;

	/*
	 * The device reads guest-physical addresses. @data may be a direct-map
	 * pointer (a page cache frame), which is not identity mapped.
	 */
	disk->desc[0].addr = (uint64_t)virt_to_phys(&disk->req);
	disk->desc[0].len = sizeof(disk->req);
	disk->desc[0].flags = VIRTQ_DESC_F_NEXT;
	disk->desc[0].next = 1;

	disk->desc[1].addr = (uint64_t)virt_to_phys(data);
	disk->desc[1].len = count * BLK_SECTOR;
	disk->desc[1].flags = VIRTQ_DESC_F_NEXT |
			   (type == VIRTIO_BLK_T_IN ? VIRTQ_DESC_F_WRITE : 0U);
	disk->desc[1].next = 2;

	disk->desc[2].addr = (uint64_t)virt_to_phys(&disk->status);
	disk->desc[2].len = 1;
	disk->desc[2].flags = VIRTQ_DESC_F_WRITE;
	disk->desc[2].next = 0;

	last_used = disk->used.idx;
	aidx = disk->avail.idx;
	disk->avail.ring[aidx % BLK_QUEUE_SIZE] = 0;
	smp_mb();
	disk->avail.idx = (uint16_t)(aidx + 1U);
	smp_mb();

	virtio_mmio_write(disk->mmio, VIRTIO_MMIO_REG_QUEUE_NOTIFY, 0);

	for (waited_us = 0; waited_us < BLK_TIMEOUT_US; waited_us += BLK_POLL_US)
	{
		smp_mb();
		if (disk->used.idx != last_used)
			break;
		udelay(BLK_POLL_US);
	}
	smp_mb();
	if (disk->used.idx == last_used)
		return -EIO;
	if (disk->status != 0)
		return -EIO;
	return 0;
}

static int virtio_blk_ops_read(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
	return blk_xfer(ctx, VIRTIO_BLK_T_IN, lba, count, buf);
}

static int virtio_blk_ops_write(void *ctx, uint64_t lba, uint32_t count,
				const void *buf)
{
	return blk_xfer(ctx, VIRTIO_BLK_T_OUT, lba, count, (void *)buf);
}

static int virtio_blk_ops_flush(void *ctx)
{
	(void)ctx;
	return 0;
}

static const struct ir0_block_ops g_virtio_blk_ops = {
	.read = virtio_blk_ops_read,
	.write = virtio_blk_ops_write,
	.flush = virtio_blk_ops_flush,
};

static int virtio_blk_bringup(struct virtio_blk_disk *disk)
{
	struct virtio_mmio_dev *d = disk->mmio;
	uint32_t status;
	uint64_t capacity;

	virtio_mmio_set_status(d, 0);
	virtio_mmio_set_status(d, VIRTIO_STATUS_ACKNOWLEDGE);
	virtio_mmio_set_status(d, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);

	virtio_mmio_write(d, VIRTIO_MMIO_REG_DRIVER_FEATURES_SEL, 1);
	virtio_mmio_write(d, VIRTIO_MMIO_REG_DRIVER_FEATURES,
			  (VIRTIO_F_VERSION_1 >= 32U)
				  ? (1U << (VIRTIO_F_VERSION_1 - 32U))
				  : 0U);
	virtio_mmio_write(d, VIRTIO_MMIO_REG_DRIVER_FEATURES_SEL, 0);
	virtio_mmio_write(d, VIRTIO_MMIO_REG_DRIVER_FEATURES, 0);
	if (d->version >= 2U)
	{
		status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER |
			 VIRTIO_STATUS_FEATURES_OK;
		virtio_mmio_set_status(d, status);
		if ((virtio_mmio_get_status(d) & VIRTIO_STATUS_FEATURES_OK) == 0)
			return -1;
	}

	{
		volatile uint32_t *cfg = &d->base[VIRTIO_MMIO_REG_CONFIG / 4U];
		uint32_t lo = cfg[0];
		uint32_t hi = cfg[1];

		capacity = ((uint64_t)hi << 32) | lo;
	}
	if (capacity == 0)
		return -1;

	if (blk_setup_queue(disk) != 0)
		return -1;

	virtio_mmio_set_status(d,
			       VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER |
				       VIRTIO_STATUS_FEATURES_OK |
				       VIRTIO_STATUS_DRIVER_OK);

	disk->capacity = capacity;
	return 0;
}

static int virtio_blk_register(struct virtio_blk_disk *disk, unsigned int index)
{
	struct ir0_block_device bdev;

	zero_bytes(&bdev, sizeof(bdev));
	bdev.ctx = disk;
	bdev.ops = &g_virtio_blk_ops;
	bdev.info.sector_size = BLK_SECTOR;
	bdev.info.max_sectors_per_io = BLK_MAX_SECTORS;
	bdev.info.sector_count = disk->capacity;
	bdev.info.flags = IR0_BLOCK_FLAG_DMA_CAPABLE;
	bdev.info.name[0] = 'v';
	bdev.info.name[1] = 'd';
	bdev.info.name[2] = (char)('a' + index);
	bdev.info.name[3] = '\0';
	return ir0_block_register(&bdev);
}

int virtio_blk_init(void)
{
	struct virtio_mmio_dev *d = NULL;
	unsigned int found = 0;

	while (found < IR0_BLOCKDEV_MAX &&
	       (d = virtio_mmio_find(VIRTIO_ID_BLOCK, d)) != NULL)
	{
		struct virtio_blk_disk *disk = &virtio_blk_disks[found];

		disk->mmio = d;
		if (virtio_blk_bringup(disk) != 0 ||
		    virtio_blk_register(disk, found) != 0)
			continue;
		found++;
	}
	return found ? 0 : -ENODEV;
}

int virtio_blk_facade_probe(void)
{
	dev_t id;
	struct ir0_block_info info;
	uint64_t probe_lba;
	uint8_t wbuf[BLK_SECTOR] __attribute__((aligned(16)));
	uint8_t rbuf[BLK_SECTOR] __attribute__((aligned(16)));
	unsigned i;


	id = ir0_block_lookup_by_name("vda");
	if (id == 0 || !ir0_block_is_present(id))
		return -1;
	if (ir0_block_get_info(id, &info) != 0 || info.sector_count == 0)
		return -1;

	for (i = 0; i < BLK_SECTOR; i++)
		wbuf[i] = (uint8_t)(0xA5 ^ (uint8_t)i);
	zero_bytes(rbuf, BLK_SECTOR);

	/*
	 * Use the last sector so a boot ELF at LBA 0 stays intact
	 * (Linux virtio_blk still addresses 512-byte sectors).
	 */
	probe_lba = info.sector_count - 1ULL;

	/* Architecture proof: I/O only through portable ir0_block_*. */
	if (ir0_block_write(id, probe_lba, 1, wbuf) != 0)
		return -1;
	if (ir0_block_read(id, probe_lba, 1, rbuf) != 0)
		return -1;

	for (i = 0; i < BLK_SECTOR; i++)
	{
		if (rbuf[i] != wbuf[i])
			return -1;
	}

	return 0;
}

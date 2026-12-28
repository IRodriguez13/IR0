/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: nvme.c
 * Description: Minimal NVMe polling driver — admin + one I/O queue + read/write.
 *
 * Reference: https://wiki.osdev.org/NVMe (PCI 01:08, CAP/CC/CSTS, Identify, I/O).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/cpu.h>
#include "nvme.h"

#include <ir0/blockdev.h>
#include <ir0/clock.h>
#include <ir0/device.h>
#include <ir0/errno.h>
#include <ir0/io.h>
#include <ir0/ktm/klog.h>
#include <ir0/page.h>
#include <ir0/paging.h>
#include <ir0/pci.h>
#include <ir0/pmm.h>
#include <string.h>
#include <stdint.h>
#include <asm/io.h>

#define PCI_CLASS_MASS     0x01
#define PCI_SUBCLASS_NVME  0x08

#define NVME_REG_CAP   0x00
/* The bounce buffer of a command: up to 32 pages in one transfer. */
#define NVME_IO_BUF_BYTES (128u * 1024u)
#define NVME_REG_VS    0x08
#define NVME_REG_CC    0x14
#define NVME_REG_CSTS  0x1C
#define NVME_REG_AQA   0x24
#define NVME_REG_ASQ   0x28
#define NVME_REG_ACQ   0x30

#define NVME_CC_EN     (1u << 0)
#define NVME_CC_SHN_MASK   (3u << 14)
#define NVME_CC_SHN_NORMAL (1u << 14)
#define NVME_CC_IOSQES (6u << 16)
#define NVME_CC_IOCQES (4u << 20)
#define NVME_CSTS_RDY  (1u << 0)
#define NVME_CSTS_SHST_MASK (3u << 2)
#define NVME_CSTS_SHST_CMPLT (2u << 2)

#define NVME_ADMIN_CREATE_SQ 0x01
#define NVME_ADMIN_CREATE_CQ 0x05
#define NVME_ADMIN_IDENTIFY  0x06
#define NVME_IO_FLUSH        0x00
#define NVME_IO_WRITE        0x01
#define NVME_IO_READ         0x02

#define NVME_Q_DEPTH     16u
#define NVME_Q_MASK      (NVME_Q_DEPTH - 1u)
#define NVME_SQ_BYTES    (NVME_Q_DEPTH * 64u)
#define NVME_CQ_BYTES    (NVME_Q_DEPTH * 16u)
#define NVME_BAR_PAGES   8u
#define NVME_IDENT_BYTES 4096u

/* Identify Controller, VWC: bit 0, the controller has a volatile write cache. */
#define NVME_ID_CTRL_VWC      525u
#define NVME_CTRL_VWC_PRESENT (1u << 0)

/*
 * How long a command may take (Linux nvme_io_timeout), and a bound on the
 * polls for while the clock does not run yet.
 */
#define NVME_CMD_TIMEOUT_MS    30000u
/* How long it may take to shut down (Linux shutdown_timeout). */
#define NVME_SHUTDOWN_TIMEOUT_MS 5000u
#define NVME_CMD_TIMEOUT_SPINS (64ull * 2000000ull)

struct nvme_cmd
{
	uint32_t cdw0;
	uint32_t nsid;
	uint64_t rsvd;
	uint64_t mptr;
	uint64_t prp1;
	uint64_t prp2;
	uint32_t cdw10;
	uint32_t cdw11;
	uint32_t cdw12;
	uint32_t cdw13;
	uint32_t cdw14;
	uint32_t cdw15;
} __attribute__((packed));

struct nvme_cqe
{
	uint32_t dw0;
	uint32_t dw1;
	uint32_t dw2;
	uint32_t dw3;
} __attribute__((packed));

struct nvme_ctrl
{
	volatile uint8_t *bar;
	uintptr_t bar_phys;
	uint32_t doorbell_stride;
	uint32_t sector_size;
	uint64_t nsectors;
	uint16_t admin_sq_tail;
	uint16_t admin_cq_head;
	uint16_t admin_cq_phase;
	uint16_t io_sq_tail;
	uint16_t io_cq_head;
	uint16_t io_cq_phase;
	uint16_t next_cid;
	int ready;
	int registered;
	int write_cache;		/* volatile: what is written needs a flush */
	struct device *pci;		/* its PCI function in /sys */
	struct device *ctrl;		/* nvme0, the controller */
	uint8_t asq_mem[4096] __attribute__((aligned(4096)));
	uint8_t acq_mem[4096] __attribute__((aligned(4096)));
	uint8_t iosq_mem[4096] __attribute__((aligned(4096)));
	uint8_t iocq_mem[4096] __attribute__((aligned(4096)));
	uint8_t ident[NVME_IDENT_BYTES] __attribute__((aligned(4096)));
	uint32_t max_io_bytes;		/* one command's transfer, MDTS bounded */
	/*
	 * The bounce buffer, physically contiguous frames from the PMM (Linux
	 * dma_alloc_coherent()), and the PRP list of its pages after the
	 * first (NVMe 1.4, 4.3) in the frame after them.
	 */
	uint8_t *io_buf;
	uint64_t *prp_list;
};

static struct nvme_ctrl g_nvme;

static struct nvme_cmd *nvme_asq(struct nvme_ctrl *c)
{
	return (struct nvme_cmd *)c->asq_mem;
}

/* The controller writes completions behind the CPU's back: always reload. */
static volatile struct nvme_cqe *nvme_acq(struct nvme_ctrl *c)
{
	return (volatile struct nvme_cqe *)c->acq_mem;
}

static struct nvme_cmd *nvme_iosq(struct nvme_ctrl *c)
{
	return (struct nvme_cmd *)c->iosq_mem;
}

/* The controller writes completions behind the CPU's back: always reload. */
static volatile struct nvme_cqe *nvme_iocq(struct nvme_ctrl *c)
{
	return (volatile struct nvme_cqe *)c->iocq_mem;
}

#define nvme_pci_read	pci_config_read
#define nvme_pci_write	pci_config_write

static void nvme_delay(void)
{
	volatile int i;
	for (i = 0; i < 200; i++)
		;
}

static uint32_t nvme_rd32(volatile uint8_t *bar, uint32_t off)
{
	return *(volatile uint32_t *)(bar + off);
}

static uint64_t nvme_rd64(volatile uint8_t *bar, uint32_t off)
{
	return *(volatile uint64_t *)(bar + off);
}

static void nvme_wr32(volatile uint8_t *bar, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(bar + off) = v;
}

static void nvme_wr64(volatile uint8_t *bar, uint32_t off, uint64_t v)
{
	*(volatile uint64_t *)(bar + off) = v;
}

static volatile uint32_t *nvme_sq_doorbell(struct nvme_ctrl *c, uint16_t qid)
{
	uint32_t off = 0x1000u + (uint32_t)(2u * qid) * c->doorbell_stride;
	return (volatile uint32_t *)(c->bar + off);
}

static volatile uint32_t *nvme_cq_doorbell(struct nvme_ctrl *c, uint16_t qid)
{
	uint32_t off = 0x1000u + (uint32_t)(2u * qid + 1u) * c->doorbell_stride;
	return (volatile uint32_t *)(c->bar + off);
}

static int nvme_wait_csts(struct nvme_ctrl *c, int want_rdy)
{
	uint32_t spin;

	for (spin = 0; spin < 2000000u; spin++)
	{
		uint32_t csts = nvme_rd32(c->bar, NVME_REG_CSTS);
		if (want_rdy)
		{
			if (csts & NVME_CSTS_RDY)
				return 0;
		}
		else if (!(csts & NVME_CSTS_RDY))
			return 0;
		nvme_delay();
	}
	return -EIO;
}

/*
 * Put @cmd in queue @qid and wait for its own completion. A command is never
 * given up while the controller may still run it: it would move data through
 * buffers the next command reuses. Past NVME_CMD_TIMEOUT_MS the controller is
 * given up instead (Linux resets it, then removes it if that fails).
 */
static int nvme_submit(struct nvme_ctrl *c, uint16_t qid, struct nvme_cmd *sq,
		       volatile struct nvme_cqe *cq, uint16_t *sq_tail,
		       uint16_t *cq_head, uint16_t *cq_phase,
		       struct nvme_cmd *cmd)
{
	uint16_t cid = c->next_cid++;
	uint64_t start = clock_get_uptime_milliseconds();
	uint64_t spin = 0;

	cmd->cdw0 = (cmd->cdw0 & 0xFFFFu) | ((uint32_t)cid << 16);
	sq[*sq_tail] = *cmd;
	*sq_tail = (uint16_t)((*sq_tail + 1u) & NVME_Q_MASK);
	mb(); /* the command is in memory before the doorbell rings */
	*nvme_sq_doorbell(c, qid) = *sq_tail;

	for (;;)
	{
		volatile struct nvme_cqe *cqe = &cq[*cq_head];
		uint32_t dw3 = cqe->dw3;

		if (((dw3 >> 16) & 1u) != *cq_phase)
		{
			if (clock_get_uptime_milliseconds() - start >
				    NVME_CMD_TIMEOUT_MS ||
			    ++spin > NVME_CMD_TIMEOUT_SPINS)
			{
				c->ready = 0;
				klog_error("NVME", "a command did not complete: controller given up");
				return -EIO;
			}
			nvme_delay();
			continue;
		}
		*cq_head = (uint16_t)((*cq_head + 1u) & NVME_Q_MASK);
		if (*cq_head == 0)
			*cq_phase ^= 1u;
		*nvme_cq_doorbell(c, qid) = *cq_head;
		if ((uint16_t)(dw3 & 0xFFFFu) == cid)
			return ((dw3 >> 17) & 0x7FFu) ? -EIO : 0;
	}
}

static int nvme_submit_admin(struct nvme_ctrl *c, struct nvme_cmd *cmd)
{
	return nvme_submit(c, 0, nvme_asq(c), nvme_acq(c), &c->admin_sq_tail,
			   &c->admin_cq_head, &c->admin_cq_phase, cmd);
}

static int nvme_submit_io(struct nvme_ctrl *c, struct nvme_cmd *cmd)
{
	return nvme_submit(c, 1, nvme_iosq(c), nvme_iocq(c), &c->io_sq_tail,
			   &c->io_cq_head, &c->io_cq_phase, cmd);
}

static int nvme_identify(struct nvme_ctrl *c, uint32_t nsid, uint32_t cns)
{
	struct nvme_cmd cmd;

	memset(&cmd, 0, sizeof(cmd));
	memset(c->ident, 0, sizeof(c->ident));
	cmd.cdw0 = NVME_ADMIN_IDENTIFY;
	cmd.nsid = nsid;
	cmd.prp1 = (uint64_t)virt_to_phys(c->ident);
	cmd.cdw10 = cns;
	return nvme_submit_admin(c, &cmd);
}

static int nvme_create_io_queues(struct nvme_ctrl *c)
{
	struct nvme_cmd cmd;
	int ret;

	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = NVME_ADMIN_CREATE_CQ;
	cmd.prp1 = (uint64_t)virt_to_phys(nvme_iocq(c));
	cmd.cdw10 = ((NVME_Q_DEPTH - 1u) << 16) | 1u; /* qid=1 */
	cmd.cdw11 = 1u; /* physically contiguous */
	ret = nvme_submit_admin(c, &cmd);
	if (ret < 0)
		return ret;

	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = NVME_ADMIN_CREATE_SQ;
	cmd.prp1 = (uint64_t)virt_to_phys(nvme_iosq(c));
	cmd.cdw10 = ((NVME_Q_DEPTH - 1u) << 16) | 1u;
	cmd.cdw11 = (1u << 16) | 1u; /* cqid=1, PC */
	return nvme_submit_admin(c, &cmd);
}

/* @nlb blocks at @lba to or from @buf in one command, through io_buf. */
static int nvme_rw(struct nvme_ctrl *c, uint64_t lba, uint32_t nlb, void *buf,
		   int write)
{
	struct nvme_cmd cmd;
	uint64_t phys;
	uint32_t bytes;
	uint32_t pages;
	uint32_t i;
	int ret;

	if (!c->ready || !buf || nlb == 0)
		return -EINVAL;
	bytes = nlb * c->sector_size;
	if (bytes > c->max_io_bytes)
		return -EINVAL;

	if (write && buf != c->io_buf)
		memcpy(c->io_buf, buf, bytes);

	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = write ? NVME_IO_WRITE : NVME_IO_READ;
	cmd.nsid = 1;
	phys = (uint64_t)virt_to_phys(c->io_buf);
	cmd.prp1 = phys;
	/* A second page goes in PRP2; more, in the list PRP2 points to. */
	pages = (bytes + 4095u) / 4096u;
	if (pages == 2)
		cmd.prp2 = phys + 4096u;
	else if (pages > 2)
	{
		for (i = 1; i < pages; i++)
			c->prp_list[i - 1] = phys + (uint64_t)i * 4096u;
		cmd.prp2 = (uint64_t)virt_to_phys(c->prp_list);
	}
	cmd.cdw10 = (uint32_t)(lba & 0xFFFFFFFFu);
	cmd.cdw11 = (uint32_t)(lba >> 32);
	cmd.cdw12 = nlb - 1u;
	ret = nvme_submit_io(c, &cmd);
	if (ret < 0)
		return ret;
	if (!write && buf != c->io_buf)
		memcpy(buf, c->io_buf, bytes);
	return 0;
}

/* The block layer keeps @count within max_sectors_per_io: one command. */
static int nvme_backend_read(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
	struct nvme_ctrl *c = ctx;

	if (!c || !c->ready || !buf || count == 0)
		return -EINVAL;
	return nvme_rw(c, lba, count, buf, 0);
}

static int nvme_backend_write(void *ctx, uint64_t lba, uint32_t count,
			      const void *buf)
{
	struct nvme_ctrl *c = ctx;

	if (!c || !c->ready || !buf || count == 0)
		return -EINVAL;
	return nvme_rw(c, lba, count, (void *)(uintptr_t)buf, 1);
}

/*
 * Every write completed before this command is on the medium when it
 * completes (NVMe 1.4, 6.8; Linux nvme_setup_flush()). It takes the namespace
 * the writes went to and no data.
 */
static int nvme_backend_flush(void *ctx)
{
	struct nvme_ctrl *c = ctx;
	struct nvme_cmd cmd;

	if (!c || !c->ready)
		return -EIO;
	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = NVME_IO_FLUSH;
	cmd.nsid = 1;
	return nvme_submit_io(c, &cmd);
}

/*
 * Linux nvme_disable_ctrl(shutdown): the controller stores what it keeps in
 * memory. Without it the drive counts an unsafe shutdown and has to recover
 * at the next start.
 */
static void nvme_backend_shutdown(void *ctx)
{
	struct nvme_ctrl *c = ctx;
	uint64_t start = clock_get_uptime_milliseconds();
	uint32_t cc;

	if (!c || !c->ready)
		return;
	c->ready = 0;
	cc = nvme_rd32(c->bar, NVME_REG_CC) & ~NVME_CC_SHN_MASK;
	nvme_wr32(c->bar, NVME_REG_CC, cc | NVME_CC_SHN_NORMAL);
	while ((nvme_rd32(c->bar, NVME_REG_CSTS) & NVME_CSTS_SHST_MASK) !=
	       NVME_CSTS_SHST_CMPLT)
	{
		if (clock_get_uptime_milliseconds() - start >
		    NVME_SHUTDOWN_TIMEOUT_MS)
		{
			klog_error("NVME", "the controller did not shut down");
			return;
		}
		nvme_delay();
	}
}

static const struct ir0_block_ops nvme_block_ops = {
	.read = nvme_backend_read,
	.write = nvme_backend_write,
	.flush = nvme_backend_flush,
	.shutdown = nvme_backend_shutdown,
};

/* Without a volatile write cache a completed write is on the medium. */
static const struct ir0_block_ops nvme_write_through_ops = {
	.read = nvme_backend_read,
	.write = nvme_backend_write,
	.shutdown = nvme_backend_shutdown,
};

/* Linux's nvme class: one device per controller, its namespaces below. */
static struct class nvme_class = { .name = "nvme" };

static void nvme_register_block(struct nvme_ctrl *c)
{
	struct ir0_block_device dev;

	if (!c || c->registered || !c->ready)
		return;
	memset(&dev, 0, sizeof(dev));
	dev.ctx = c;
	dev.ops = c->write_cache ? &nvme_block_ops : &nvme_write_through_ops;
	dev.info.sector_size = c->sector_size;
	dev.info.max_sectors_per_io = c->max_io_bytes / c->sector_size;
	dev.info.sector_count = c->nsectors;
	dev.info.flags = IR0_BLOCK_FLAG_DMA_CAPABLE | IR0_BLOCK_FLAG_NONROT;
	/* Namespace 1 of controller 0, numbered from the extended major. */
	memcpy(dev.info.name, "nvme0n1", 8);
	if (!c->ctrl)
	{
		c->ctrl = device_create(&nvme_class, c->pci, 0, NULL, "nvme0");
		if (c->pci)
			(void)device_bind_driver(c->pci, "nvme");
	}
	dev.parent = c->ctrl;
	if (ir0_block_register(&dev) == 0)
		c->registered = 1;
}

static int nvme_controller_init(struct nvme_ctrl *c)
{
	uint64_t cap;
	uint32_t aqa;
	uint32_t cc;
	uint32_t lba_ds;
	uint64_t nsze;
	int ret;

	cap = nvme_rd64(c->bar, NVME_REG_CAP);
	c->doorbell_stride = (uint32_t)(4u << ((cap >> 32) & 0xFu));

	/* Disable controller. */
	cc = nvme_rd32(c->bar, NVME_REG_CC);
	cc &= ~NVME_CC_EN;
	nvme_wr32(c->bar, NVME_REG_CC, cc);
	if (nvme_wait_csts(c, 0) < 0)
	{
		klog_smoke("NVME_DISABLE_FAIL");
		return -EIO;
	}

	memset(c->asq_mem, 0, sizeof(c->asq_mem));
	memset(c->acq_mem, 0, sizeof(c->acq_mem));
	memset(c->iosq_mem, 0, sizeof(c->iosq_mem));
	memset(c->iocq_mem, 0, sizeof(c->iocq_mem));
	c->admin_sq_tail = 0;
	c->admin_cq_head = 0;
	c->admin_cq_phase = 1;
	c->io_sq_tail = 0;
	c->io_cq_head = 0;
	c->io_cq_phase = 1;
	c->next_cid = 1;

	aqa = ((NVME_Q_DEPTH - 1u) << 16) | (NVME_Q_DEPTH - 1u);
	nvme_wr32(c->bar, NVME_REG_AQA, aqa);
	nvme_wr64(c->bar, NVME_REG_ASQ, (uint64_t)virt_to_phys(c->asq_mem));
	nvme_wr64(c->bar, NVME_REG_ACQ, (uint64_t)virt_to_phys(c->acq_mem));

	cc = NVME_CC_IOSQES | NVME_CC_IOCQES | NVME_CC_EN;
	nvme_wr32(c->bar, NVME_REG_CC, cc);
	if (nvme_wait_csts(c, 1) < 0)
	{
		klog_smoke("NVME_ENABLE_FAIL");
		return -EIO;
	}

	ret = nvme_identify(c, 0, 1); /* controller */
	if (ret < 0)
	{
		klog_smoke("NVME_IDENT_CTRL_FAIL");
		return ret;
	}

	if (!c->io_buf)
	{
		uintptr_t buf = pmm_alloc_frames(NVME_IO_BUF_BYTES / 4096u + 1u);

		if (!buf)
			return -ENOMEM;
		c->io_buf = phys_to_virt(buf);
		c->prp_list = phys_to_virt(buf + NVME_IO_BUF_BYTES);
	}
	/*
	 * MDTS (Identify Controller byte 77): the largest transfer, in units
	 * of the minimum page size (CAP.MPSMIN); 0 is no limit.
	 */
	c->max_io_bytes = NVME_IO_BUF_BYTES;
	if (c->ident[77] != 0)
	{
		uint64_t mdts = (uint64_t)(4096u << ((cap >> 48) & 0xFu)) << c->ident[77];

		if (mdts < c->max_io_bytes)
			c->max_io_bytes = (uint32_t)mdts;
	}

	/* Read now: the namespace's data takes the place of the controller's. */
	c->write_cache = (c->ident[NVME_ID_CTRL_VWC] & NVME_CTRL_VWC_PRESENT) != 0;

	ret = nvme_identify(c, 1, 0); /* namespace 1 */
	if (ret < 0)
	{
		klog_smoke("NVME_IDENT_NS_FAIL");
		return ret;
	}

	nsze = *(uint64_t *)(c->ident + 0);
	lba_ds = (uint32_t)(c->ident[26] & 0x0Fu); /* FLBAS low nibble index */
	/* LBAF0 at offset 128: bits 16:23 = DS (power-of-two byte size). */
	{
		uint32_t lbaf0 = *(uint32_t *)(c->ident + 128);
		uint32_t ds = (lbaf0 >> 16) & 0xFFu;

		(void)lba_ds;
		c->sector_size = 1u << ds;
		if (c->sector_size < 512u || c->sector_size > 4096u)
			c->sector_size = 512u;
	}
	c->nsectors = nsze ? nsze : 1;
	klog_smoke("NVME_IDENT_OK");

	ret = nvme_create_io_queues(c);
	if (ret < 0)
	{
		klog_smoke("NVME_IOQ_FAIL");
		return ret;
	}

	c->ready = 1;
	return 0;
}

void nvme_probe(void)
{
	uint8_t bus, slot, func;
	uint32_t bar0, cmd;

	memset(&g_nvme, 0, sizeof(g_nvme));

	for (bus = 0; bus < 8; bus++)
	{
		for (slot = 0; slot < 32; slot++)
		{
			for (func = 0; func < 8; func++)
			{
				uint32_t id = nvme_pci_read(bus, slot, func, 0);
				uint32_t class_rev;
				uint8_t pci_class, pci_subclass;

				if ((id & 0xFFFF) == 0xFFFF)
					continue;
				class_rev = nvme_pci_read(bus, slot, func, 0x08);
				pci_class = (uint8_t)((class_rev >> 24) & 0xFFU);
				pci_subclass =
					(uint8_t)((class_rev >> 16) & 0xFFU);
				if (pci_class != PCI_CLASS_MASS ||
				    pci_subclass != PCI_SUBCLASS_NVME)
					continue;

				klog_smoke("NVME_DETECT_OK");
				g_nvme.pci = pci_get_device(bus, slot, func);

				cmd = nvme_pci_read(bus, slot, func, 0x04);
				cmd |= 0x6; /* bus master + memory */
				nvme_pci_write(bus, slot, func, 0x04, cmd);
				/* Completions are polled: nobody acknowledges the line. */
				pci_intx(bus, slot, func, 0);

				bar0 = nvme_pci_read(bus, slot, func, 0x10);
				if ((bar0 & 0x6u) == 0x4u)
				{
					uint32_t bar1 = nvme_pci_read(bus, slot, func, 0x14);

					g_nvme.bar_phys =
						(uintptr_t)((bar0 & ~0xFull) |
							    ((uint64_t)bar1 << 32));
				}
				else
					g_nvme.bar_phys = (uintptr_t)(bar0 & ~0xFu);
				if (g_nvme.bar_phys == 0)
				{
					klog_smoke("NVME_BAR_NONE");
					return;
				}

				g_nvme.bar = ioremap(g_nvme.bar_phys,
						     NVME_BAR_PAGES *
							     PAGE_SIZE_4KB);
				if (!g_nvme.bar)
				{
					klog_smoke("NVME_MAP_FAIL");
					return;
				}
				if (nvme_controller_init(&g_nvme) != 0)
				{
					klog_smoke("NVME_INIT_FAIL");
					return;
				}

				nvme_register_block(&g_nvme);
				if (nvme_backend_read(&g_nvme, 0, 1, g_nvme.io_buf) ==
				    0)
					klog_smoke("NVME_READ_OK");
				else
					klog_smoke("NVME_READ_FAIL");
				return;
			}
		}
	}
	klog_smoke("NVME_DETECT_NONE");
}

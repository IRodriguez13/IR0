/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: boot_arch.c
 * Description: ARM64 boot_arch hooks for the portable kernel
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/boot_arch.h>
#include <ir0/ktm/klog.h>
#include <ir0/driver_bootstrap.h>
#include <drivers/tty/pl011.h>
#include <ir0/blockdev.h>
#include <ir0/partition.h>
#include <ir0/virtio.h>
#include <arm64_board.h>

#include <stdint.h>

#include "boot_common.h"

void ir0_boot_arch_firmware_early(const struct ir0_boot_params *params)
{
	arm64_platform_setup_for_portable_boot(params);
}

static int boot_init_pl011_irq(void)
{
	return pl011_irq_init();
}

/*
 * Give every virtio-mmio device of the device tree to the virtio bus, then
 * learn the partitions of the disks that came up.
 */
static int boot_init_virtio_mmio(void)
{
	const struct arm64_board_boot_info *info = arm64_board_boot_info();
	uint32_t i;
	int disk;

	if (!info)
		return 0;
	for (i = 0; i < info->virtio_mmio_count; i++)
		(void)virtio_mmio_add(info->virtio_mmio[i].base,
				      info->virtio_mmio[i].size,
				      info->virtio_mmio_irq[i]);
	for (disk = 0; disk < ir0_block_count(); disk++)
	{
		int id = ir0_block_disk_id(ir0_block_name_at(disk));

		if (id >= 0)
			(void)read_partition_table((uint8_t)id);
	}
	return 0;
}

/*
 * The GIC, PL011 output, PL031 and generic timer are brought up by the
 * early platform setup, and the bcmgenet NIC is
 * listed in drivers/net/net_drivers_dt.c. The PL011 receive interrupt
 * joins the input stage, as the 8250's does on x86.
 */
static const struct driver_boot_entry arm64_boot_drivers[] = {
	{ "pl011_irq", boot_init_pl011_irq, DRIVER_BOOT_STAGE_INPUT, 1 },
	{ "virtio_mmio", boot_init_virtio_mmio, DRIVER_BOOT_STAGE_STORAGE, 1 },
};

const struct driver_boot_table ir0_boot_arch_driver_table =
	DRIVER_BOOT_TABLE(arm64_boot_drivers);

void ir0_boot_arch_userspace_handoff_smoke(void)
{
	klog_smoke("ARM64_PRODUCT_BOOT_HANDOFF");
}

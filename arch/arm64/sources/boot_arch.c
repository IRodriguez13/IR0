/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: boot_arch.c
 * Description: ARM64 boot_arch hooks for the portable kernel
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/boot_arch.h>
#include <ir0/boot_log.h>
#include <ir0/driver_bootstrap.h>
#include <drivers/tty/pl011.h>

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
 * The GIC, PL011 output, PL031, generic timer and virtio-mmio block device
 * are brought up by the early platform setup, and the bcmgenet NIC is
 * listed in drivers/net/net_drivers_dt.c. The PL011 receive interrupt
 * joins the input stage, as the 8250's does on x86.
 */
static const struct driver_boot_entry arm64_boot_drivers[] = {
	{ "pl011_irq", boot_init_pl011_irq, DRIVER_BOOT_STAGE_INPUT, 1 },
};

const struct driver_boot_table ir0_boot_arch_driver_table =
	DRIVER_BOOT_TABLE(arm64_boot_drivers);

void ir0_boot_arch_userspace_handoff_smoke(void)
{
#if defined(IR0_ARM64_PRODUCT_KERNEL)
	ir0_boot_smoke("ARM64_PRODUCT_BOOT_HANDOFF");
#endif
}

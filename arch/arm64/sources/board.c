/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: board.c
 * Description: ARM64 board descriptors — qemu-virt, rpi4, rpi5 stub.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <arm64_board.h>
#include <ir0/ktm/klog.h>
#include <config.h>

#include <stddef.h>

#if defined(IR0_ARM64_BOARD_RPI5)
static const struct arm64_board_desc g_board = {
	.name = "rpi5",
	.uart = "firmware-pl011",
	.uart_mmio = 0,
	.arch_line = "isa=arm64 board=rpi5 uart=firmware-pl011",
	.uart_mmio_line = NULL,
	.platform_ops = &arm64_rpi_platform_ops,
	.boot_info_init = arm64_fdt_boot_info_init,
};
#elif defined(IR0_ARM64_BOARD_RPI3)
static const struct arm64_board_desc g_board = {
	.name = "rpi3",
	.uart = "pl011",
	.uart_mmio = 0x3f201000UL,
	.arch_line = "isa=arm64 board=rpi3 uart=pl011",
	.uart_mmio_line = "uart_mmio=0x3f201000",
	.platform_ops = &arm64_rpi_platform_ops,
	.boot_info_init = arm64_fdt_boot_info_init,
};
#elif defined(IR0_ARM64_BOARD_RPI4)
static const struct arm64_board_desc g_board = {
	.name = "rpi4",
	.uart = "pl011",
	.uart_mmio = 0xfe201000UL,
	.arch_line = "isa=arm64 board=rpi4 uart=pl011",
	.uart_mmio_line = "uart_mmio=0xfe201000",
	.platform_ops = &arm64_rpi_platform_ops,
	.boot_info_init = arm64_fdt_boot_info_init,
};
#else
/* Default: QEMU virt PL011 @ 0x09000000 */
static const struct arm64_board_desc g_board = {
	.name = "qemu-virt",
	.uart = "pl011",
	.uart_mmio = 0x09000000UL,
	.arch_line = "isa=arm64 board=qemu-virt uart=pl011",
	.uart_mmio_line = "uart_mmio=0x09000000",
	.platform_ops = &arm64_virt_platform_ops,
	.boot_info_init = arm64_fdt_boot_info_init,
	/* QEMU virt RAM base. Used only when x0 did not carry a DTB. */
	.dtb_fallback_pa = 0x40000000UL,
};
#endif

const struct arm64_board_desc *arm64_board_get(void)
{
	return &g_board;
}

int arm64_board_capture_boot_info(uintptr_t fdt_pa)
{
	const struct arm64_board_desc *b = arm64_board_get();

	if (!b || !b->boot_info_init)
	{
		return -1;
	}
	if (b->boot_info_init != arm64_fdt_boot_info_init)
	{
		return b->boot_info_init(fdt_pa);
	}
	return arm64_fdt_boot_info_init_fallback(fdt_pa, b->dtb_fallback_pa);
}

void arm64_board_apply_platform(void)
{
	const struct arm64_board_desc *b = arm64_board_get();

	if (b && b->platform_ops)
	{
		ir0_platform_ops_set(b->platform_ops);
	}
}

/* One "label=0x..." detail line of what the device tree gave. */
static void board_log_hex(const char *label, uint64_t value)
{
	klog_info_fmt("ARCH", "%s=0x%016llx", label, (unsigned long long)value);
}

void arm64_board_log_arch(void)
{
	const struct arm64_board_desc *b = arm64_board_get();
	const struct arm64_board_boot_info *boot;

	if (!b)
	{
		return;
	}
	boot = arm64_board_boot_info();

	klog_info("ARCH", b->arch_line);
	if (b->uart_mmio_line)
	{
		klog_info("ARCH", b->uart_mmio_line);
	}
	if (b->uart_mmio == 0 &&
	    (!boot->fdt_valid || boot->console_uart != ARM64_UART_PL011))
	{
		klog_warn("ARCH", "firmware console unavailable board=rpi5");
		klog_smoke("ARM64_BOARD_RPI5_STUB");
	}
	if (boot->fdt_valid)
	{
		klog_info("ARCH", "dtb=firmware-x0");
		klog_smoke("ARM64_DTB_OK");
		if (boot->usable_range_count > 0U)
			klog_smoke("ARM64_DTB_USABLE_MEMORY_OK");
		else
			klog_smoke("ARM64_DTB_USABLE_MEMORY_FAIL");
#if DEBUG_BOOT
		if (boot->memory_range_count > 0)
		{
			board_log_hex("dtb_ram_base",
					    boot->memory[0].base);
			board_log_hex("dtb_ram_size",
					    boot->memory[0].size);
			klog_smoke("ARM64_DTB_MEMORY_OK");
		}
		else
		{
			klog_warn("ARCH", "DTB has no usable memory range");
			klog_smoke("ARM64_DTB_MEMORY_FAIL");
		}
		board_log_hex("dtb_cpu_count", boot->cpu_count);
		if (boot->cpu_count > 0U)
			klog_smoke("ARM64_DTB_CPU_OK");
		else
			klog_smoke("ARM64_DTB_CPU_FAIL");
		board_log_hex("dtb_irq_controller",
				    boot->irq_controller);
		if (boot->irq_range_count > 0U)
		{
			board_log_hex("irq_mmio_base",
					    boot->irq_mmio[0].base);
			klog_smoke("ARM64_DTB_IRQ_MMIO_OK");
			if (boot->irq_controller == ARM64_IRQ_CONTROLLER_GIC_V2 &&
			    boot->irq_range_count >= 2U)
			{
				board_log_hex("gic_dist_base",
						    boot->irq_mmio[0].base);
				board_log_hex("gic_cpu_base",
						    boot->irq_mmio[1].base);
				klog_smoke("ARM64_DTB_GIC_MMIO_OK");
			}
		}
		else
			klog_smoke("ARM64_DTB_IRQ_MMIO_FAIL");
		if (boot->console_uart == ARM64_UART_PL011)
		{
			board_log_hex("console_uart_base",
					    boot->console_mmio.base);
			klog_smoke("ARM64_DTB_CONSOLE_OK");
		}
		board_log_hex("dtb_psci_conduit",
				    boot->psci_conduit);
		if (boot->architected_timer)
			klog_smoke("ARM64_DTB_TIMER_OK");
		else
			klog_smoke("ARM64_DTB_TIMER_FAIL");
		board_log_hex("dtb_reserved_count",
				    boot->reserved_range_count);
		board_log_hex("dtb_usable_count",
				    boot->usable_range_count);
		if (boot->usable_range_count > 0U)
		{
			board_log_hex("usable_ram_base",
					    boot->usable[0].base);
			board_log_hex("usable_ram_size",
					    boot->usable[0].size);
			klog_smoke("ARM64_DTB_USABLE_MEMORY_OK");
		}
		else
			klog_smoke("ARM64_DTB_USABLE_MEMORY_FAIL");
#endif
	}
	else
	{
		klog_warn("ARCH", "firmware DTB missing or invalid");
		board_log_hex("dtb_x0", (uint64_t)boot->fdt_pa);
		board_log_hex("dtb_magic", boot->fdt_magic);
		board_log_hex("dtb_size", boot->fdt_size);
		klog_smoke("ARM64_DTB_FAIL");
	}
}

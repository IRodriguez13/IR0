/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: power_manag.c
 * Description: Coordinated system halt/reboot/poweroff via platform_ops.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "power_manag.h"

#include <ir0/blockdev.h>
#include <ir0/cpu.h>
#include <ir0/mutex.h>
#include <ir0/oops.h>
#include <ir0/platform_ops.h>
#include <ir0/smp.h>
#include <ir0/ktm/klog.h>
#include <ir0/vfs.h>

/* Linux system_transition_mutex: the first reboot(2) is the one that counts. */
static DEFINE_MUTEX(system_transition_mutex);

/* Set once at boot by the ISA early init or the board descriptor. */
static const struct ir0_platform_ops *platform_ops;

const struct ir0_platform_ops *ir0_platform_ops_get(void)
{
	return platform_ops;
}

void ir0_platform_ops_set(const struct ir0_platform_ops *ops)
{
	if (ops)
		platform_ops = ops;
}

/*
 * Linux machine_halt(): stop this CPU for good with interrupts masked,
 * for reboot(LINUX_REBOOT_CMD_HALT). The only non-panic path that stops a
 * CPU (arch-guard).
 */
void __attribute__((noreturn)) machine_halt(void)
{
	disable_interrupts();
	for (;;)
		cpu_sleep();
}

void kernel_system_shutdown(enum ir0_system_action action)
{
	const struct ir0_platform_ops *ops;

	mutex_lock(&system_transition_mutex);
	switch (action)
	{
	case IR0_SYSTEM_REBOOT:
		klog_smoke("SYSTEM_SHUTDOWN_REBOOT");
		break;
	case IR0_SYSTEM_POWEROFF:
		klog_smoke("SYSTEM_SHUTDOWN_POWEROFF");
		break;
	case IR0_SYSTEM_HALT:
	default:
		klog_smoke("SYSTEM_SHUTDOWN_HALT");
		action = IR0_SYSTEM_HALT;
		break;
	}

	klog_smoke("SYSTEM_SYNC_BEGIN");
	(void)vfs_sync();
	klog_smoke("SYSTEM_SYNC_OK");

	/*
	 * Linux device_shutdown(), for the devices that keep data: the disks.
	 * They stop while every CPU still runs, as a request may sleep.
	 */
	ir0_block_shutdown_all();
	klog_smoke("SYSTEM_DISKS_OFF");

	smp_send_stop();
	disable_interrupts();

	/* Every platform registers its ops at boot: none is a broken kernel. */
	ops = ir0_platform_ops_get();
	if (!ops)
		panic("power: no platform ops registered");

	/*
	 * Reboot and power-off ask the firmware; returning means it failed.
	 * Halt runs the platform's hook (e.g. QEMU's exit device), then stops.
	 */
	switch (action)
	{
	case IR0_SYSTEM_REBOOT:
		if (ops->reboot)
			ops->reboot();
		panic("power: reboot failed");
	case IR0_SYSTEM_POWEROFF:
		if (ops->poweroff)
			ops->poweroff();
		panic("power: power-off failed");
	case IR0_SYSTEM_HALT:
	default:
		if (ops->halt)
			ops->halt();
		machine_halt();
	}
}

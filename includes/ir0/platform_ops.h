/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: platform_ops.h
 * Description: Board/firmware power hooks (separate from CPU arch helpers).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

/*
 * Platform power requests (Linux machine_restart / machine_power_off).
 * Each one asks the firmware or device and returns if that failed;
 * kernel_system_shutdown() turns a return into panic(). halt is only the
 * platform's step before machine_halt() stops the CPU (e.g. QEMU's exit
 * device); none of them stop the CPU themselves.
 */
struct ir0_platform_ops
{
	void (*halt)(void);
	void (*reboot)(void);
	void (*poweroff)(void);
};

const struct ir0_platform_ops *ir0_platform_ops_get(void);
void ir0_platform_ops_set(const struct ir0_platform_ops *ops);

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: boot_init.h
 * Description: Boot steps that kmain() (kernel/main.c) calls in order.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

/* Typed boot parameters, arch firmware setup, firmware sysfs, log profile. */
void boot_firmware_init(uintptr_t firmware_handle);

/* Early CPU state and the kernel heap. */
void boot_early_init(void);

/* Framebuffer or text console, once the PMM can back ioremap(). */
void boot_console_init(void);

/* PMM from the firmware memory inventory; pin the kernel address space. */
void boot_memory_init(void);

/* Kernel log ring, ahead of the serial port. */
void boot_log_init(void);

/* Serial console once the driver registry exists; core boot report. */
void boot_serial_init(void);

/* Selectable drivers. */
void boot_drivers_init(void);

/* Root block device check, VFS root, bare-metal sentinel, embedded init. */
void boot_rootfs_init(void);

/* Process table, swap, exit policy. */
void boot_process_init(void);

/* Kernel IPC channels. */

/* Clock sources, the tick and the wall clock; before any file is made. */
void boot_clock_init(void);

/* Scheduler policy check. */
void boot_sched_init(void);

/* Syscall entry and the syscall table. */
void boot_syscalls_init(void);

/* IRQ tables and controller, unmask lines, enable interrupts. */
void boot_irq_init(void);

/* Wall clock from the RTC, after the drivers. */
void boot_wallclock_init(void);

/* Drivers and the root filesystem are up: the boot phase becomes READY. */
void boot_core_ready(void);
void boot_sched_start(void);

/* KTM, optional hostshare log, in-kernel ktests. */
void boot_diagnostics(void);

/* Load /sbin/init, spawn idle, first schedule; panics instead of returning. */
void boot_enter_userspace(void) __attribute__((noreturn));

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: sysfs_internal.h
 * Description: /sys file readers and writers that fs/sysfs.c implements
 *              and fs/pseudo_fs_nodes.c binds to their paths. Not a public
 *              ABI; only fs/ (and the host-test stubs) include this header.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <ir0/sysfs.h>


int sys_kernel_hostname_read_reg(char *buf, size_t count);
int sys_kernel_hostname_write_reg(const char *buf, size_t count);
int sys_kernel_version_read_reg(char *buf, size_t count);
int sys_kernel_osrelease_read_reg(char *buf, size_t count);
int sys_kernel_max_processes_read_reg(char *buf, size_t count);
int sys_kernel_max_processes_write_reg(const char *buf, size_t count);
uint32_t sys_kernel_max_processes_limit(void);
/* /sys/kernel/panic — read: help text; write: force a kernel panic (test). */
int sys_kernel_panic_read_reg(char *buf, size_t count);
int sys_kernel_panic_write_reg(const char *buf, size_t count);
int sys_console_mode_read_reg(char *buf, size_t count);
int sys_kernel_build_read_reg(char *buf, size_t count);
int sys_kernel_features_read_reg(char *buf, size_t count);
int sys_kernel_mm_read_reg(char *buf, size_t count);

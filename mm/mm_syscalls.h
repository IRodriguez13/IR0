/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: mm_syscalls.h
 * Description: memory-management syscalls (split from syscalls.c)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/types.h>
#include <stddef.h>
#include <ir0/mm.h>

int64_t sys_brk(void *addr);
void *sys_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
int sys_munmap(void *addr, size_t length);
int sys_mprotect(void *addr, size_t len, int prot);
int sys_msync(void *addr, size_t len, int flags);
long sys_mremap(void *addr, size_t old_len, size_t new_len, int flags,
		void *new_addr);
int sys_madvise(void *addr, size_t len, int advice);
int sys_mlock(const void *addr, size_t len);
int sys_mlock2(const void *addr, size_t len, int flags);
int sys_munlock(const void *addr, size_t len);
int sys_mlockall(int flags);
int sys_munlockall(void);
int sys_mincore(void *addr, size_t len, unsigned char *vec);

/* sysinfo(2): memory, load averages, uptime and process count. */
int64_t sys_sysinfo(void *user_info);
int64_t sys_swapon(const char *user_path, int flags);
int64_t sys_swapoff(const char *user_path);

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sys_syscalls.h
 * Description: IR0 kernel header — system identification syscalls
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/types.h>
#include <ir0/utsname.h>

int64_t sys_uname(struct utsname *buf);
int64_t sys_sethostname(const char *name, int len);
int64_t sys_setdomainname(const char *name, int len);

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: nsproxy_syscalls.h
 * Description: IR0 kernel header — namespace syscalls (unshare, setns)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/types.h>

int64_t sys_unshare(unsigned long flags);
int64_t sys_setns(int fd, int nstype);

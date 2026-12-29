/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: select.h
 * Description: IR0 Kernel - select(2) ABI (Linux x86-64 layout)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>

/* Of the type of the C library. A program may give larger sets. */
#define IR0_FD_SETSIZE 1024

typedef unsigned long ir0_fd_mask;

#define IR0_NFDBITS (8 * (int)sizeof(ir0_fd_mask))

typedef struct
{
	ir0_fd_mask fds_bits[IR0_FD_SETSIZE / IR0_NFDBITS];
} fd_set;

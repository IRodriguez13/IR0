/**
 * IR0 Kernel — Core system software
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fd_types.h
 * Description: One slot of a descriptor table.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdbool.h>
#include <stdint.h>

struct file;

/* Linux nr_open analogue: RLIMIT_NOFILE cannot exceed this. */
#define IR0_NOFILE_CEILING 4096
/* Soft default, Linux INR_OPEN. The table itself starts smaller and grows. */
#define IR0_NOFILE_SOFT_DEFAULT 1024
#define IR0_FD_INITIAL 32

/*
 * All state of the open file lives in struct file, which dup(2) and fork(2)
 * share; only close-on-exec belongs to the descriptor. A slot is reserved
 * from get_unused_fd_flags() to fd_install().
 */
typedef struct fd_entry
{
	struct file *file; /* one reference, NULL when closed */
	bool reserved;
	bool cloexec;
} fd_entry_t;

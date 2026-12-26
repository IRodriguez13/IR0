/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: clone.h
 * Description: Linux clone(2) flags (pthread ABI, clone(2))
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

/* clone_abi_order(): this ISA's clone(2) argument order to the generic one. */
#include <asm/clone.h>
#include <stdint.h>

#define CLONE_VM              0x00000100UL
#define CLONE_FS              0x00000200UL
#define CLONE_FILES           0x00000400UL
#define CLONE_SIGHAND         0x00000800UL
#define CLONE_PIDFD           0x00001000UL
#define CLONE_VFORK           0x00004000UL
#define CLONE_PARENT          0x00008000UL
#define CLONE_INTO_CGROUP     0x200000000ULL
#define CLONE_THREAD          0x00010000UL
#define CLONE_SYSVSEM         0x00040000UL
#define CLONE_SETTLS          0x00080000UL
#define CLONE_PARENT_SETTID   0x00100000UL
#define CLONE_CHILD_CLEARTID  0x00200000UL
#define CLONE_CHILD_SETTID    0x01000000UL
#define CLONE_CLEAR_SIGHAND   0x100000000ULL
/* The namespaces a clone(2) or unshare(2) makes new (Linux uapi/linux/sched.h). */
#define CLONE_NEWNS           0x00020000UL
#define CLONE_NEWCGROUP       0x02000000UL
#define CLONE_NEWUTS          0x04000000UL
#define CLONE_NEWIPC          0x08000000UL
#define CLONE_NEWUSER         0x10000000UL
#define CLONE_NEWPID          0x20000000UL
#define CLONE_NEWNET          0x40000000UL
/* In the CSIGNAL byte: only unshare(2) and clone3(2) take it. */
#define CLONE_NEWTIME         0x00000080UL
/* clone(2): the low byte of the flags is the signal the parent gets at exit. */
#define CSIGNAL               0x000000ffUL

/* clone3(2) sizes of struct clone_args (include/uapi/linux/sched.h). */
#define CLONE_ARGS_SIZE_VER0  64
#define CLONE_ARGS_SIZE_VER2  88

/* clone3(2) argument block, Linux include/uapi/linux/sched.h. */
struct clone_args
{
	uint64_t flags;
	uint64_t pidfd;
	uint64_t child_tid;
	uint64_t parent_tid;
	uint64_t exit_signal;
	uint64_t stack;
	uint64_t stack_size;
	uint64_t tls;
	uint64_t set_tid;
	uint64_t set_tid_size;
	uint64_t cgroup;
};

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: compat.h
 * Description: System calls of a 32-bit ABI on a 64-bit kernel.
 *
 * Such a call runs the native handler of its identity. Two things differ,
 * and each has one place: the arguments, which the ISA's table adapts before
 * the call, and the structures in user memory, which the one function that
 * copies each of them converts when in_compat_syscall() says so (as Linux
 * import_iovec() does). An ISA without a 32-bit ABI takes
 * <asm-generic/compat.h>, where that is 0.
 */

#pragma once

#include <stdint.h>
#include <ir0/syscall_id.h>
#include <ir0/syscall_table.h>
#include <asm/compat.h>

/* A pointer in the memory of a 32-bit program. */
typedef uint32_t compat_uptr_t;

static inline void *compat_ptr(compat_uptr_t uptr)
{
	return (void *)(uintptr_t)uptr;
}

struct compat_iovec
{
	compat_uptr_t iov_base;
	uint32_t iov_len;
};

/*
 * One system call of the 32-bit ABI. Its arguments are the low halves of the
 * registers, zero-extended.
 */
struct compat_syscall
{
	/* Whose native handler it is; UNKNOWN for a call of this ABI only. */
	enum ir0_syscall_id id;
	/* Make the native arguments of @args, or fail with -errno; may be NULL. */
	int (*adapt)(uint64_t args[6]);
	/* What runs instead of the native handler, unless NULL. */
	syscall_handler_t handler;
};

/* By number. A number past the end or an empty entry is ENOSYS. */
struct compat_syscall_table
{
	const struct compat_syscall *calls;
	uint64_t count;
};

/*
 * Run the system call the current task's syscall frame holds, with the
 * numbers of @table: syscall_dispatch() for it.
 */
int64_t compat_syscall_dispatch(const struct compat_syscall_table *table);

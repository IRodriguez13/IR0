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

#include <stddef.h>
#include <stdint.h>
#include <ir0/signals.h>
#include <ir0/syscall_id.h>
#include <ir0/syscall_table.h>
#include <asm/compat.h>

#define COMPAT_SIGINFO_BYTES 128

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

/* struct robust_list_head of set_robust_list(2). */
struct compat_robust_list_head
{
	compat_uptr_t next;
	int32_t futex_offset;
	compat_uptr_t list_op_pending;
};

struct compat_sigaction
{
	compat_uptr_t sa_handler;
	uint32_t sa_flags;
	compat_uptr_t sa_restorer;
	uint32_t sa_mask[2];
};

struct compat_sigset_argpack
{
	compat_uptr_t ss;
	uint32_t ss_len;
};

struct compat_sigaltstack
{
	compat_uptr_t ss_sp;
	int32_t ss_flags;
	uint32_t ss_size;
};

static inline void sigaltstack_from_compat(struct sigaltstack *to,
					   const struct compat_sigaltstack *from)
{
	to->ss_sp = compat_ptr(from->ss_sp);
	to->ss_flags = from->ss_flags;
	to->ss_size = from->ss_size;
}

/*
 * A siginfo_t between the two layouts (kernel/signals/compat_siginfo.rs).
 * Bytes written, or -EINVAL when a buffer is too short.
 */
int siginfo_to_compat(const uint8_t *in, size_t in_len, uint8_t *out,
		      size_t out_len);
int siginfo_from_compat(const uint8_t *in, size_t in_len, uint8_t *out,
			size_t out_len);

/* struct sigevent: 64 bytes in both ABIs, the notification first. */
struct ksigevent
{
	uint64_t value;
	int32_t signo;
	int32_t notify;
	int32_t tid;
	char pad[64 - 20];
};

struct compat_sigevent
{
	uint32_t value;
	int32_t signo;
	int32_t notify;
	int32_t tid;
	char pad[64 - 16];
};

/* The struct sigevent of a program of either ABI. 0 or -EFAULT. */
int get_sigevent(struct ksigevent *ev, const void *uev);

/*
 * A structure of @n longs and nothing else, as struct timeval or struct
 * rusage; those of a 32-bit program have 4 bytes, with a sign. 0 or -EFAULT.
 */
int copy_longs_to_user(void *to, const void *from, unsigned int n);
int copy_longs_from_user(void *to, const void *from, unsigned int n);

/* The bytes of a long of the program. */
static inline size_t long_user_bytes(void)
{
	return in_compat_syscall() ? sizeof(int32_t) : sizeof(long);
}

/*
 * The calls that only a 32-bit ABI has. ipc(2) is all of System V IPC in one;
 * the *rlimit ones have numbers of 32 bits.
 */
int64_t compat_sys_ipc(uint32_t call, int first, int second, uint32_t third,
		       uint32_t uptr, uint32_t fifth);
int64_t compat_sys_old_getrlimit(unsigned int resource, void *rlim);
int64_t compat_sys_getrlimit(unsigned int resource, void *rlim);
int64_t compat_sys_setrlimit(unsigned int resource, const void *rlim);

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
	/* 1: its time structures are those of 32 bits, that end in 2038. */
	uint8_t time32;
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

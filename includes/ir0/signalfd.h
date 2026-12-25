/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: signalfd.h
 * Description: signalfd (Linux fs/signalfd.c): signals read from a file.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* One read record (Linux uapi struct signalfd_siginfo), 128 bytes. */
struct signalfd_siginfo
{
	uint32_t ssi_signo;
	int32_t ssi_errno;
	int32_t ssi_code;
	uint32_t ssi_pid;
	uint32_t ssi_uid;
	int32_t ssi_fd;
	uint32_t ssi_tid;
	uint32_t ssi_band;
	uint32_t ssi_overrun;
	uint32_t ssi_trapno;
	int32_t ssi_status;
	int32_t ssi_int;
	uint64_t ssi_ptr;
	uint64_t ssi_utime;
	uint64_t ssi_stime;
	uint64_t ssi_addr;
	uint16_t ssi_addr_lsb;
	uint16_t pad2;
	int32_t ssi_syscall;
	uint64_t ssi_call_addr;
	uint32_t ssi_arch;
	uint8_t pad[28];
};

_Static_assert(sizeof(struct signalfd_siginfo) == 128, "signalfd_siginfo");

/*
 * signalfd4(2): a descriptor that reads the caller's pending signals of
 * *@mask, or a new mask for the signalfd @ufd. The fd or -errno.
 */
int64_t sys_signalfd4(int ufd, const uint64_t *mask, size_t sizemask, int flags);
/* signalfd(2): signalfd4(2) without flags. */
int64_t sys_signalfd(int ufd, const uint64_t *mask, size_t sizemask);

struct process;

/*
 * A signal was queued for @t (Linux signalfd_notify()): the tasks of its
 * group polling a signalfd look again. From send_signal_locked().
 */
void signalfd_notify(struct process *t);

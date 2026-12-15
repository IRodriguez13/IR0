/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: poll.h
 * Description: IR0 kernel source/header file
 */

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - poll(2) ABI
 * Event flags (Linux include/uapi/asm-generic/poll.h) and struct pollfd.
 */

#ifndef _IR0_POLL_H
#define _IR0_POLL_H

#include <stddef.h>

#define POLLIN     0x0001
#define POLLPRI    0x0002
#define POLLOUT    0x0004
#define POLLERR    0x0008
#define POLLHUP    0x0010
#define POLLNVAL   0x0020
#define POLLRDNORM 0x0040
#define POLLRDBAND 0x0080
#define POLLWRNORM 0x0100
#define POLLWRBAND 0x0200
#define POLLMSG    0x0400
#define POLLRDHUP  0x2000

/* Readable / writable as poll reports them (Linux EPOLLIN | EPOLLRDNORM). */
#define POLL_READABLE (POLLIN | POLLRDNORM)
#define POLL_WRITABLE (POLLOUT | POLLWRNORM)

struct pollfd {
	int fd;
	short events;
	short revents;
};

/* Re-check poll/select waiters after an fd became ready. */
void poll_wake_check(void);

/* Called from timer IRQ: wake poll waiters without scheduling. */
int poll_wake_check_nosched(void);

/* Exit: drop the poll/select entry of a task killed while it slept. */
struct process;
void poll_purge_waiters_for_process(struct process *proc);

#endif

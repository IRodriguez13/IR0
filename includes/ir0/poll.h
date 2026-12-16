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
#include <stdint.h>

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

/*
 * Kernel-only (Linux POLL_BUSY_LOOP): the fd changes without a wake, as a
 * socket fed by a polled NIC, so a waiter must look again on the next tick.
 * Never reported to userspace.
 */
#define POLL_BUSY_LOOP 0x8000

/* Readable / writable as poll reports them (Linux EPOLLIN | EPOLLRDNORM). */
#define POLL_READABLE (POLLIN | POLLRDNORM)
#define POLL_WRITABLE (POLLOUT | POLLWRNORM)

struct pollfd {
	int fd;
	short events;
	short revents;
};

/*
 * An fd changed (data, room, hang-up, error): wake every task waiting in
 * poll, select, epoll or a blocking fd operation to look again. Safe from
 * interrupt context; never schedules.
 */
void poll_wake_check(void);

/*
 * What a task waits for. Returns how many of @arg are ready, and sets
 * *@busy when one changes without a wake (POLL_BUSY_LOOP: its producer is
 * polled, not interrupt driven), to look again on the next tick.
 */
typedef int (*poll_ready_t)(void *arg, int *busy);
/*
 * Sleep until @ready, the uptime @expire in milliseconds (-1: never) or a
 * signal: the ready count, 0, or -EINTR. poll_wake_check() makes it look.
 */
int poll_wait_until(poll_ready_t ready, void *arg, uint64_t expire);

#endif

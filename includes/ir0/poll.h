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

struct file;
struct wait_queue_head;
struct poll_table_struct;

typedef void (*poll_queue_proc)(struct file *f, struct wait_queue_head *wq,
				struct poll_table_struct *pt);

/*
 * Linux poll_table: handed to a file's ->poll() while a task gets ready
 * to sleep. busy: a source changes without a wake (POLL_BUSY_LOOP: its
 * producer is polled, not interrupt driven); look again on the next tick.
 */
typedef struct poll_table_struct
{
	poll_queue_proc _qproc;	/* NULL: do not queue (not the first pass) */
	int busy;
	int exclusive;		/* set by poll_wait_exclusive() for its call */
} poll_table;

/*
 * Linux poll_wait(): ->poll() names a queue its file's changes wake, so
 * the waiter sleeps on it; the queue lives as long as @f.
 */
static inline void poll_wait(struct file *f, struct wait_queue_head *wq, poll_table *pt)
{
	if (pt && pt->_qproc && wq)
		pt->_qproc(f, wq, pt);
}

/*
 * poll_wait() as one waiter among many that one wake is enough for (Linux
 * ep_poll()'s exclusive entry): a wake of @wq stops at the first such
 * waiter it wakes. A table that does not queue tasks ignores it.
 */
static inline void poll_wait_exclusive(struct file *f, struct wait_queue_head *wq,
				       poll_table *pt)
{
	if (pt && pt->_qproc && wq)
	{
		pt->exclusive = 1;
		pt->_qproc(f, wq, pt);
		pt->exclusive = 0;
	}
}

/*
 * What a task waits for: how many of @arg are ready. Sources it looks at
 * go through poll_wait() with @pt (never NULL) to wake it later.
 */
typedef int (*poll_ready_t)(void *arg, poll_table *pt);
/*
 * Sleep until @ready, the monotonic @expire in ns (-1: never) or a
 * signal: the ready count, 0, or -EINTR. A wake of a queue @ready named
 * through poll_wait(), or poll_wake_check(), makes it look.
 */
int poll_wait_until(poll_ready_t ready, void *arg, uint64_t expire);

#endif

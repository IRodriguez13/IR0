/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: mqueue.h
 * Description: POSIX message queues (Linux ipc/mqueue.c): the system
 *              calls, and the /proc/sys/fs/mqueue limits of the caller's
 *              IPC namespace (ipc/mqueue.c).
 */

#ifndef _IR0_MQUEUE_H
#define _IR0_MQUEUE_H

#include <stddef.h>
#include <stdint.h>

struct timespec;

/* The files of /proc/sys/fs/mqueue (Linux ipc/mq_sysctl.c). */
enum mq_sysctl
{
	MQ_QUEUES_MAX,
	MQ_MSG_MAX,
	MQ_MSGSIZE_MAX,
	MQ_MSG_DEFAULT,
	MQ_MSGSIZE_DEFAULT,
	MQ_SYSCTLS,
};

/* The value of @which in the caller's IPC namespace. */
unsigned long mq_sysctl_get(enum mq_sysctl which);
/* Set it: 0, or -EINVAL out of its Linux range. */
int mq_sysctl_set(enum mq_sysctl which, unsigned long value);

int64_t sys_mq_open(const char *name, int oflag, unsigned int mode,
		    const void *attr);
int64_t sys_mq_unlink(const char *name);
int64_t sys_mq_timedsend(int mqdes, const char *msg, size_t len,
			 unsigned int prio, const struct timespec *abs);
int64_t sys_mq_timedreceive(int mqdes, char *msg, size_t len,
			    unsigned int *prio, const struct timespec *abs);
int64_t sys_mq_notify(int mqdes, const void *sevp);
int64_t sys_mq_getsetattr(int mqdes, const void *newattr, void *oldattr);

#endif /* _IR0_MQUEUE_H */

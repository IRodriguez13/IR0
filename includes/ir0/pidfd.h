/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: pidfd.h
 * Description: Process file descriptors (Linux kernel/pid.c, pidfd_fops):
 *              a file that names one process, or one thread, for as long
 *              as it is open (kernel/process/pidfd.c).
 */

#ifndef _IR0_PIDFD_H
#define _IR0_PIDFD_H

#include <ir0/types.h>

/* include/uapi/linux/pidfd.h, in Linux's numbering (O_NONBLOCK, O_EXCL). */
#define PIDFD_NONBLOCK 0x800U
#define PIDFD_THREAD 0x80U
#define PIDFD_SIGNAL_THREAD (1U << 0)
#define PIDFD_SIGNAL_THREAD_GROUP (1U << 1)
#define PIDFD_SIGNAL_PROCESS_GROUP (1U << 2)

struct file;
struct process;

/*
 * Linux pidfd_prepare(): a descriptor of the caller reserved (close-on-exec)
 * and the pidfd file it will hold, *@out, still naming no task. @flags are
 * PIDFD_NONBLOCK and PIDFD_THREAD. The descriptor, or -errno. The caller
 * either binds and installs the file or puts both back (put_unused_fd(),
 * fput()).
 */
int pidfd_prepare(unsigned int flags, struct file **out);
/* The file of pidfd_prepare() names @p from now on, with a reference. */
void pidfd_bind(struct file *f, struct process *p);
/*
 * The task the pidfd @f names, which keeps it for as long as @f is held,
 * or NULL when @f is no pidfd. *@thread (may be NULL) says whether it
 * names a thread (PIDFD_THREAD) rather than its process.
 */
struct process *pidfd_task(struct file *f, int *thread);

#endif /* _IR0_PIDFD_H */

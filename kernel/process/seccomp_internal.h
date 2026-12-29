/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: seccomp_internal.h
 * Description: What the filters of seccomp(2) (seccomp.c) and their listeners
 *              (seccomp_notify.c) share.
 */

#pragma once

#include <ir0/mutex.h>
#include <ir0/refcount.h>
#include <ir0/wait.h>
#include <linux/seccomp.h>
#include <stdbool.h>
#include <stddef.h>

struct file;
struct process;
struct seccomp_notify;
struct seccomp_prog;

/*
 * A program and the filters that were there before it. Tasks share it.
 *
 * @users: the tasks that have it as their last one, and the filters whose
 * @prev it is. At 0 no system call comes to it any more.
 * @refs: those and its listener. At 0 it is freed.
 */
struct seccomp_filter
{
	refcount_t refs;
	refcount_t users;
	bool log;
	bool wait_killable_recv;	/* SECCOMP_FILTER_FLAG_WAIT_KILLABLE_RECV */
	bool restart_before_recv;	/* and _RESTART_BEFORE_RECV */
	size_t len;
	struct seccomp_prog *prog;
	struct seccomp_filter *prev;
	struct mutex notify_lock;	/* @notify and what is in it */
	struct seccomp_notify *notify;	/* while it has a listener */
	wait_queue_head_t wqh;		/* those that poll the listener */
};

/* One of @refs goes; with the last one the filter, and one of @prev. */
void put_seccomp_filter(struct seccomp_filter *filter);

/*
 * A file that hears of the calls for which @filter, that no task has yet,
 * says SECCOMP_RET_USER_NOTIF. NULL without memory.
 */
struct file *seccomp_init_listener(struct seccomp_filter *filter);
/* That file without its filter, which stays the caller's: it was not set. */
void seccomp_drop_listener(struct file *f);

/*
 * Current @p waits for what the listener of @filter says of the call @sd. 0:
 * let it run; 1: it must not, and the frame has its result.
 */
int seccomp_user_notification(struct process *p, struct seccomp_filter *filter,
			      const struct seccomp_data *sd);
/* SECCOMP_GET_NOTIF_SIZES. */
int seccomp_get_notif_sizes(void *usizes);

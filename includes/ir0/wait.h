/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: wait.h
 * Description: Wait queues (Linux wait_queue_head_t) and the poll table
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>
#include <ir0/spinlock.h>

/* An entry that a wake reaches only when no exclusive one before it woke. */
#define WQ_FLAG_EXCLUSIVE 0x01u

struct process;
struct wait_queue_entry;

/*
 * Called by wake_up() for each entry with the events that happened (@key,
 * a poll mask, or 0 for "anything"). Returns non-zero when it woke a task.
 */
typedef int (*wait_queue_func_t)(struct wait_queue_entry *entry,
				 unsigned int key);

struct wait_queue_entry
{
	struct wait_queue_entry *next;
	struct wait_queue_entry **pprev;	/* NULL when not queued */
	struct wait_queue_head *wq;
	struct process *task;
	wait_queue_func_t func;
	void *private_data;
	unsigned int flags;	/* WQ_FLAG_EXCLUSIVE */
	/* The task's queued entries, so exit can unqueue a task killed asleep. */
	struct wait_queue_entry *task_next;
	struct wait_queue_entry **task_pprev;
};

/*
 * The tasks waiting for one object to change: a pipe, a socket, a device.
 * Whoever changes the object calls wake_up() on its queue; a waiter tests
 * its condition after queueing itself and BLOCKED, so no change is lost.
 */
typedef struct wait_queue_head
{
	ir0_spinlock_t lock;
	struct wait_queue_entry *head;
	/* The last entry's next, where exclusive waiters go; NULL: &head. */
	struct wait_queue_entry **tail;
	unsigned int seq;	/* wakes so far: edge-triggered epoll's edges */
} wait_queue_head_t;

#define WAIT_QUEUE_HEAD_INIT WAIT_QUEUE_HEAD_INIT_LEVEL(IR0_LOCK_WAITQUEUE)
/* A queue woken under another queue's lock: its lock is deeper (@lvl). */
#define WAIT_QUEUE_HEAD_INIT_LEVEL(lvl) \
	{ .lock = IR0_SPINLOCK_INIT(lvl), .head = 0, .tail = 0, .seq = 0 }

void init_waitqueue_head(wait_queue_head_t *wq);

/* An entry that wakes @task (Linux init_waitqueue_entry()). */
void init_waitqueue_entry(struct wait_queue_entry *entry, struct process *task);

void add_wait_queue(wait_queue_head_t *wq, struct wait_queue_entry *entry);
/*
 * Linux add_wait_queue_exclusive(): @entry goes last, and a wake that
 * reaches it stops there once its callback says it woke someone.
 */
void add_wait_queue_exclusive(wait_queue_head_t *wq,
			      struct wait_queue_entry *entry);
void remove_wait_queue(wait_queue_head_t *wq, struct wait_queue_entry *entry);

/*
 * Run the callbacks with @key: every entry's, up to the first exclusive one
 * that returns nonzero (Linux wake_up(): one exclusive waiter). Safe from
 * interrupt context.
 */
void __wake_up(wait_queue_head_t *wq, unsigned int key);
/* The same, with the lock of @wq held (interrupts off). */
void __wake_up_locked(wait_queue_head_t *wq, unsigned int key);

/*
 * The object owning @wq is going away (Linux wake_up_pollfree()): wake
 * every waiter and unqueue it, so no entry points into freed memory.
 */
void wake_up_pollfree(wait_queue_head_t *wq);

/* Exit: unqueue every entry of @task, a task destroyed while asleep. */
void wait_queue_purge_task(struct process *task);

#define wake_up(wq)		__wake_up((wq), 0)
#define wake_up_poll(wq, mask)	__wake_up((wq), (mask))

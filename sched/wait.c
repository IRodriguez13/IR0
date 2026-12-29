/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: wait.c
 * Description: Wait queues (Linux kernel/sched/wait.c)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/wait.h>
#include <ir0/process.h>
#include <ir0/sched.h>

void init_waitqueue_head(wait_queue_head_t *wq)
{
	wait_queue_head_t init = WAIT_QUEUE_HEAD_INIT;

	*wq = init;
}

/* Linux default_wake_function(): wake the entry's task. */
static int default_wake_function(struct wait_queue_entry *entry,
				 unsigned int key)
{
	(void)key;
	return wake_up_process(entry->task);
}

void init_waitqueue_entry(struct wait_queue_entry *entry, struct process *task)
{
	entry->next = 0;
	entry->pprev = 0;
	entry->wq = 0;
	entry->task = task;
	entry->func = default_wake_function;
	entry->private_data = 0;
	entry->flags = 0;
	entry->task_next = 0;
	entry->task_pprev = 0;
}

/* Called with @entry->wq->lock held: off the queue and off its task. */
static void wait_entry_unlink(struct wait_queue_entry *entry)
{
	if (entry->pprev)
	{
		*entry->pprev = entry->next;
		if (entry->next)
			entry->next->pprev = entry->pprev;
		else if (entry->wq)
			entry->wq->tail = entry->pprev;
	}
	entry->next = 0;
	entry->pprev = 0;
	entry->wq = 0;
	if (entry->task_pprev)
	{
		*entry->task_pprev = entry->task_next;
		if (entry->task_next)
			entry->task_next->task_pprev = entry->task_pprev;
	}
	entry->task_next = 0;
	entry->task_pprev = 0;
}

/* Called with @wq->lock held: @entry on the task's list of queues. */
static void wait_entry_link_task(wait_queue_head_t *wq,
				 struct wait_queue_entry *entry)
{
	entry->wq = wq;
	if (entry->task)
	{
		entry->task_next = entry->task->wait_entries;
		entry->task_pprev = &entry->task->wait_entries;
		if (entry->task_next)
			entry->task_next->task_pprev = &entry->task_next;
		entry->task->wait_entries = entry;
	}
}

void add_wait_queue(wait_queue_head_t *wq, struct wait_queue_entry *entry)
{
	unsigned long flags = ir0_spin_lock_irqsave(&wq->lock);

	entry->flags &= ~WQ_FLAG_EXCLUSIVE;
	entry->next = wq->head;
	entry->pprev = &wq->head;
	if (wq->head)
		wq->head->pprev = &entry->next;
	else
		wq->tail = &entry->next;
	wq->head = entry;
	wait_entry_link_task(wq, entry);
	ir0_spin_unlock_irqrestore(&wq->lock, flags);
}

void add_wait_queue_exclusive(wait_queue_head_t *wq,
			      struct wait_queue_entry *entry)
{
	unsigned long flags = ir0_spin_lock_irqsave(&wq->lock);
	struct wait_queue_entry **tail = wq->head ? wq->tail : &wq->head;

	entry->flags |= WQ_FLAG_EXCLUSIVE;
	entry->next = 0;
	entry->pprev = tail;
	*tail = entry;
	wq->tail = &entry->next;
	wait_entry_link_task(wq, entry);
	ir0_spin_unlock_irqrestore(&wq->lock, flags);
}

void remove_wait_queue(wait_queue_head_t *wq, struct wait_queue_entry *entry)
{
	unsigned long flags = ir0_spin_lock_irqsave(&wq->lock);

	if (entry->wq == wq)
		wait_entry_unlink(entry);
	ir0_spin_unlock_irqrestore(&wq->lock, flags);
}

/*
 * The callbacks run under the queue lock, which is a leaf below the
 * scheduler locks wake_up_process() takes (D8 level 3 before 4 and 5).
 */
void __wake_up_locked(wait_queue_head_t *wq, unsigned int key)
{
	struct wait_queue_entry *entry;
	struct wait_queue_entry *next;

	wq->seq++;
	for (entry = wq->head; entry; entry = next)
	{
		next = entry->next;
		if (entry->func(entry, key) && (entry->flags & WQ_FLAG_EXCLUSIVE))
			break;
	}
}

void __wake_up(wait_queue_head_t *wq, unsigned int key)
{
	unsigned long flags;

	if (!wq)
		return;
	flags = ir0_spin_lock_irqsave(&wq->lock);
	__wake_up_locked(wq, key);
	ir0_spin_unlock_irqrestore(&wq->lock, flags);
}

void wake_up_pollfree(wait_queue_head_t *wq)
{
	unsigned long flags = ir0_spin_lock_irqsave(&wq->lock);

	while (wq->head)
	{
		struct wait_queue_entry *entry = wq->head;

		(void)entry->func(entry, 0);
		wait_entry_unlink(entry);
	}
	ir0_spin_unlock_irqrestore(&wq->lock, flags);
}

void wait_queue_purge_task(struct process *task)
{
	while (task->wait_entries)
	{
		struct wait_queue_entry *entry = task->wait_entries;
		wait_queue_head_t *wq = entry->wq;
		unsigned long flags = ir0_spin_lock_irqsave(&wq->lock);

		if (task->wait_entries == entry)
			wait_entry_unlink(entry);
		ir0_spin_unlock_irqrestore(&wq->lock, flags);
	}
}

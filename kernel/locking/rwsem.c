/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: rwsem.c
 * Description: Sleeping reader-writer lock
 */

#include <ir0/oops.h>
#include <ir0/percpu.h>
#include <ir0/process.h>
#include <ir0/rwsem.h>
#include <ir0/sched.h>
#include "owner.h"

/* count while a writer holds the lock; readers count up from 0. */
#define RWSEM_WRITER (1LL << 62)

static void rwsem_check_context(void)
{
	if (cpu_local()->irq_depth != 0)
		panic("rwsem: taken in interrupt context");
}

void init_rwsem(struct rw_semaphore *sem)
{
	atomic64_set(&sem->count, 0);
	atomic64_set(&sem->writers_waiting, 0);
	atomic64_set(&sem->owner, 0);
	init_waitqueue_head(&sem->wait);
}

/* One more reader unless a writer holds the lock or waits for it. */
static int rwsem_read_try(struct rw_semaphore *sem)
{
	int64_t count = atomic64_read_acquire(&sem->count);

	while (count != RWSEM_WRITER && atomic64_read(&sem->writers_waiting) == 0)
	{
		int64_t seen = atomic64_cmpxchg(&sem->count, count, count + 1);

		if (seen == count)
			return 1;
		count = seen;
	}
	return 0;
}

static int rwsem_write_try(struct rw_semaphore *sem)
{
	if (atomic64_cmpxchg(&sem->count, 0, RWSEM_WRITER) != 0)
		return 0;
	atomic64_set(&sem->owner, lock_self());
	return 1;
}

/*
 * As mutex_optimistic_spin(), while a writer that is running has the lock: 1
 * with it ours. Readers leave no name, so nobody spins for them.
 */
static int rwsem_optimistic_spin(struct rw_semaphore *sem,
				 int (*try)(struct rw_semaphore *))
{
	while (lock_spin_on_owner(&sem->owner))
	{
		if (try(sem))
			return 1;
		/* A writer is between the lock and its name, or it is not one. */
		if (atomic64_read(&sem->count) != RWSEM_WRITER ||
		    process_get_current()->task.need_resched)
			return 0;
	}
	return 0;
}

/*
 * Queued and BLOCKED before each try, so a release that lands after the try
 * wakes us instead of being lost (as mutex_lock_slow()).
 */
static void rwsem_wait(struct rw_semaphore *sem, int (*try)(struct rw_semaphore *))
{
	struct wait_queue_entry entry;

	if (rwsem_optimistic_spin(sem, try))
		return;
	init_waitqueue_entry(&entry, process_get_current());
	add_wait_queue(&sem->wait, &entry);
	for (;;)
	{
		set_current_state(PROCESS_BLOCKED);
		if (try(sem))
			break;
		schedule();
		if (rwsem_optimistic_spin(sem, try))
			break;
	}
	__set_current_state(PROCESS_RUNNING);
	remove_wait_queue(&sem->wait, &entry);
}

int down_read_trylock(struct rw_semaphore *sem)
{
	rwsem_check_context();
	return rwsem_read_try(sem);
}

void down_read(struct rw_semaphore *sem)
{
	rwsem_check_context();
	if (atomic64_read(&sem->owner) == lock_self())
		panic("rwsem: read lock under its own write lock");
	if (!rwsem_read_try(sem))
		rwsem_wait(sem, rwsem_read_try);
}

void up_read(struct rw_semaphore *sem)
{
	int64_t left = atomic64_add_return(-1, &sem->count);

	/* Below 0, or a writer's count less one: no reader held it. */
	if (left < 0 || left >= RWSEM_WRITER / 2)
		panic("rwsem: read unlock without a reader");
	/* The last reader lets a waiting writer in. */
	if (left == 0)
		wake_up(&sem->wait);
}

int down_write_trylock(struct rw_semaphore *sem)
{
	rwsem_check_context();
	return rwsem_write_try(sem);
}

void down_write(struct rw_semaphore *sem)
{
	rwsem_check_context();
	if (atomic64_read(&sem->owner) == lock_self())
		panic("rwsem: recursive write lock");
	if (rwsem_write_try(sem))
		return;
	atomic64_add(1, &sem->writers_waiting);
	rwsem_wait(sem, rwsem_write_try);
	atomic64_add(-1, &sem->writers_waiting);
}

void up_write(struct rw_semaphore *sem)
{
	if (atomic64_read(&sem->owner) != lock_self())
		panic("rwsem: write unlock by a task that does not hold it");
	atomic64_set(&sem->owner, 0);
	if (atomic64_cmpxchg(&sem->count, RWSEM_WRITER, 0) != RWSEM_WRITER)
		panic("rwsem: write unlock without a writer");
	wake_up(&sem->wait);
}

int rwsem_is_locked(const struct rw_semaphore *sem)
{
	return atomic64_read(&sem->count) != 0;
}

int rwsem_is_write_held(const struct rw_semaphore *sem)
{
	return atomic64_read(&sem->owner) == lock_self();
}

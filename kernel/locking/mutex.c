/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: mutex.c
 * Description: Sleeping mutexes over wait queues.
 */

#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/mutex.h>
#include <ir0/oops.h>
#include <ir0/percpu.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include "owner.h"

void mutex_init(struct mutex *lock)
{
	atomic64_set(&lock->owner, 0);
	init_waitqueue_head(&lock->wait);
}

int mutex_trylock(struct mutex *lock)
{
	if (cpu_local()->irq_depth != 0)
		panic("mutex: taken in interrupt context");
	return atomic64_cmpxchg(&lock->owner, 0, lock_self()) == 0;
}

/*
 * Linux mutex_optimistic_spin(): an owner that is running lets go soon,
 * sooner than this task could sleep and be woken. 1 with the mutex ours.
 */
static int mutex_optimistic_spin(struct mutex *lock)
{
	while (lock_spin_on_owner(&lock->owner))
	{
		if (mutex_trylock(lock))
			return 1;
	}
	return 0;
}

/* 0 with the mutex ours, or -EINTR for a signal when @interruptible. */
static int mutex_lock_slow(struct mutex *lock, int interruptible)
{
	struct wait_queue_entry entry;
	int ret = 0;

	if (atomic64_read(&lock->owner) == lock_self())
		panic("mutex: recursive lock");
	if (mutex_optimistic_spin(lock))
		return 0;

	/*
	 * Queued and BLOCKED before each try, so an unlock that lands after
	 * the try wakes us instead of being lost. Any other wake only tries
	 * again.
	 */
	init_waitqueue_entry(&entry, process_get_current());
	add_wait_queue(&lock->wait, &entry);
	for (;;)
	{
		set_current_state(PROCESS_BLOCKED);
		if (mutex_trylock(lock))
			break;
		if (interruptible && signal_pending(process_get_current()))
		{
			ret = -EINTR;
			break;
		}
		schedule();
		if (mutex_optimistic_spin(lock))
			break;
	}
	__set_current_state(PROCESS_RUNNING);
	remove_wait_queue(&lock->wait, &entry);
	return ret;
}

void mutex_lock(struct mutex *lock)
{
	if (!mutex_trylock(lock))
		(void)mutex_lock_slow(lock, 0);
}

int mutex_lock_interruptible(struct mutex *lock)
{
	return mutex_trylock(lock) ? 0 : mutex_lock_slow(lock, 1);
}

void mutex_unlock(struct mutex *lock)
{
	int64_t self = lock_self();

	if (atomic64_cmpxchg(&lock->owner, self, 0) != self)
		panic("mutex: released by a task that does not hold it");
	wake_up(&lock->wait);
}

int mutex_is_locked(const struct mutex *lock)
{
	return atomic64_read(&lock->owner) != 0;
}

int mutex_is_held(const struct mutex *lock)
{
	return atomic64_read(&lock->owner) == lock_self();
}

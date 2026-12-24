/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: test_mutex.c
 * Description: The real mutex.c and wait.c over a simulated scheduler: a
 *              contended lock sleeps, and the owner's unlock ends the wait.
 */

#include "test_harness_ir0.h"

#include <string.h>
#include <ir0/errno.h>
#include <ir0/mutex.h>
#include <ir0/rwsem.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>

static DEFINE_MUTEX(g_lock);
static process_t g_holder;
static process_t g_waiter;
static unsigned int g_sleeps;
static unsigned int g_spurious;
static unsigned int g_wakes;
static int g_slept_not_blocked;
static int g_held_while_waiting;
static unsigned int g_signal_after;	/* sleeps until a signal; 0 = never */

void set_current_state(unsigned int state)
{
	process_get_current()->state = (process_state_t)state;
}

void __set_current_state(unsigned int state)
{
	process_get_current()->state = (process_state_t)state;
}

int wake_up_process(process_t *p)
{
	(void)p;
	g_wakes++;
	return 1;
}

int signal_pending(process_t *p)
{
	(void)p;
	return g_signal_after && g_sleeps >= g_signal_after;
}

static struct rw_semaphore g_rwsem;
/* When set, schedule() runs the rwsem scenario's step instead. */
static void (*g_rwsem_step)(void);

/* The waiter sleeps: after g_spurious stray wakes, the holder unlocks. */
void schedule(void)
{
	process_t *self = process_get_current();

	if (g_rwsem_step)
	{
		g_sleeps++;
		if (self->state != PROCESS_BLOCKED)
			g_slept_not_blocked = 1;
		g_rwsem_step();
		return;
	}

	g_sleeps++;
	if (self->state != PROCESS_BLOCKED)
		g_slept_not_blocked = 1;
	if (!mutex_is_locked(&g_lock))
		g_held_while_waiting = 0;
	if (g_sleeps > g_spurious)
	{
		process_set_current(&g_holder);
		mutex_unlock(&g_lock);
		process_set_current(self);
	}
}

void test_mutex_contract(void)
{
	process_t *saved = process_get_current();

	TEST_BEGIN("mutex_contract");

	memset(&g_holder, 0, sizeof(g_holder));
	memset(&g_waiter, 0, sizeof(g_waiter));
	g_spurious = 2;
	g_held_while_waiting = 1;

	/* Free: taken at once, refused to anyone else, no sleep. */
	process_set_current(&g_holder);
	mutex_lock(&g_lock);
	ASSERT_EQ(mutex_is_locked(&g_lock), 1);
	ASSERT_EQ(mutex_trylock(&g_lock), 0);
	process_set_current(&g_waiter);
	ASSERT_EQ(mutex_trylock(&g_lock), 0);
	ASSERT_EQ(g_sleeps, 0U);

	/* Held: two stray wakes do not grant it; the unlock does. */
	mutex_lock(&g_lock);
	ASSERT_EQ(g_sleeps, 3U);
	ASSERT_EQ(g_wakes, 1U);
	ASSERT_EQ(g_slept_not_blocked, 0);
	ASSERT_EQ(g_held_while_waiting, 1);
	ASSERT_EQ(g_waiter.state, PROCESS_RUNNING);
	ASSERT_EQ(mutex_is_locked(&g_lock), 1);

	/* Nobody is left queued, so the last unlock wakes no one. */
	ASSERT(g_lock.wait.head == NULL);
	ASSERT(g_waiter.wait_entries == NULL);
	mutex_unlock(&g_lock);
	ASSERT_EQ(g_wakes, 1U);
	ASSERT_EQ(mutex_is_locked(&g_lock), 0);

	/* A signal ends an interruptible wait, and the holder keeps it. */
	process_set_current(&g_holder);
	mutex_lock(&g_lock);
	process_set_current(&g_waiter);
	g_sleeps = 0;
	g_signal_after = 1;
	ASSERT_EQ(mutex_lock_interruptible(&g_lock), -EINTR);
	ASSERT_EQ(g_sleeps, 1U);
	ASSERT_EQ(g_waiter.state, PROCESS_RUNNING);
	ASSERT(g_lock.wait.head == NULL);
	ASSERT_EQ(mutex_is_locked(&g_lock), 1);

	/* Free, a pending signal does not matter. */
	process_set_current(&g_holder);
	mutex_unlock(&g_lock);
	process_set_current(&g_waiter);
	ASSERT_EQ(mutex_lock_interruptible(&g_lock), 0);
	mutex_unlock(&g_lock);

	process_set_current(saved);
	TEST_END();
}

static process_t g_reader2;
static int g_reader_refused;

/* A writer waits on two readers: a new reader is refused, then both leave. */
static void rwsem_step_readers_leave(void)
{
	process_t *self = process_get_current();

	process_set_current(&g_reader2);
	g_reader_refused = !down_read_trylock(&g_rwsem);
	up_read(&g_rwsem);
	process_set_current(&g_holder);
	up_read(&g_rwsem);
	process_set_current(self);
}

/* A reader waits on the writer, which leaves. */
static void rwsem_step_writer_leaves(void)
{
	process_t *self = process_get_current();

	process_set_current(&g_waiter);
	up_write(&g_rwsem);
	process_set_current(self);
}

void test_rwsem_contract(void)
{
	process_t *saved = process_get_current();

	TEST_BEGIN("rwsem_contract");
	memset(&g_holder, 0, sizeof(g_holder));
	memset(&g_waiter, 0, sizeof(g_waiter));
	memset(&g_reader2, 0, sizeof(g_reader2));
	init_rwsem(&g_rwsem);
	g_sleeps = 0;
	g_slept_not_blocked = 0;

	/* Readers share it and keep a writer out without sleeping. */
	process_set_current(&g_holder);
	down_read(&g_rwsem);
	process_set_current(&g_reader2);
	ASSERT_EQ(down_read_trylock(&g_rwsem), 1);
	ASSERT_EQ(down_write_trylock(&g_rwsem), 0);
	ASSERT_EQ(g_sleeps, 0U);

	/* The writer sleeps until both readers leave; meanwhile a new reader waits. */
	process_set_current(&g_waiter);
	g_rwsem_step = rwsem_step_readers_leave;
	down_write(&g_rwsem);
	ASSERT_EQ(g_sleeps, 1U);
	ASSERT_EQ(g_reader_refused, 1);
	ASSERT_EQ(rwsem_is_write_held(&g_rwsem), 1);
	ASSERT(g_waiter.state == PROCESS_RUNNING);

	/* A reader sleeps until the writer leaves. */
	process_set_current(&g_holder);
	ASSERT_EQ(down_read_trylock(&g_rwsem), 0);
	ASSERT_EQ(rwsem_is_write_held(&g_rwsem), 0);
	g_rwsem_step = rwsem_step_writer_leaves;
	down_read(&g_rwsem);
	ASSERT_EQ(g_sleeps, 2U);
	ASSERT_EQ(rwsem_is_locked(&g_rwsem), 1);
	up_read(&g_rwsem);
	ASSERT_EQ(rwsem_is_locked(&g_rwsem), 0);
	ASSERT_EQ(g_slept_not_blocked, 0);

	g_rwsem_step = NULL;
	process_set_current(saved);
	TEST_END();
}

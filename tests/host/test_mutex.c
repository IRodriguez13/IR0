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
#include <ir0/mutex.h>
#include <ir0/process.h>
#include <ir0/sched.h>

static DEFINE_MUTEX(g_lock);
static process_t g_holder;
static process_t g_waiter;
static unsigned int g_sleeps;
static unsigned int g_spurious;
static unsigned int g_wakes;
static int g_slept_not_blocked;
static int g_held_while_waiting;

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

/* The waiter sleeps: after g_spurious stray wakes, the holder unlocks. */
void schedule(void)
{
	process_t *self = process_get_current();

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

	process_set_current(saved);
	TEST_END();
}

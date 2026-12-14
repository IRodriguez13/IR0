/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Ticket spinlock of <ir0/spinlock.h> under real concurrency: host threads
 * stand in for CPUs. Each thread adds to a shared counter with a
 * non-atomic read-modify-write inside the lock; any lost update means two
 * holders at once. Tickets are served in order, so the lock is fair too.
 */
#include "test_harness.h"
#include <ir0/spinlock.h>
#include <pthread.h>

#define TICKET_THREADS 4
#define TICKET_ROUNDS 200000

static ir0_spinlock_t ticket_test_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
static volatile unsigned long ticket_counter;

static void *ticket_worker(void *arg)
{
	int i;

	(void)arg;
	for (i = 0; i < TICKET_ROUNDS; i++)
	{
		unsigned long value;

		ticket_spin_lock(&ticket_test_lock);
		value = ticket_counter;
		ticket_counter = value + 1;
		ticket_spin_unlock(&ticket_test_lock);
	}
	return NULL;
}

void test_spinlock_ticket_mutual_exclusion(void)
{
	pthread_t threads[TICKET_THREADS];
	ir0_spinlock_t wrap = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
	int i;

	TEST_BEGIN("ticket spinlock: mutual exclusion across threads");
	ASSERT(!ticket_spin_is_locked(&ticket_test_lock));
	for (i = 0; i < TICKET_THREADS; i++)
		ASSERT(pthread_create(&threads[i], NULL, ticket_worker, NULL) == 0);
	for (i = 0; i < TICKET_THREADS; i++)
		ASSERT(pthread_join(threads[i], NULL) == 0);
	ASSERT(ticket_counter ==
	       (unsigned long)TICKET_THREADS * TICKET_ROUNDS);
	ASSERT(!ticket_spin_is_locked(&ticket_test_lock));

	/* Both counters wrap past INT_MAX and the lock keeps working. */
	atomic_set(&wrap.next, 0x7fffffff);
	atomic_set(&wrap.owner, 0x7fffffff);
	ticket_spin_lock(&wrap);
	ASSERT(ticket_spin_is_locked(&wrap));
	ticket_spin_unlock(&wrap);
	ASSERT(!ticket_spin_is_locked(&wrap));
	ticket_spin_lock(&wrap);
	ticket_spin_unlock(&wrap);
	ASSERT(!ticket_spin_is_locked(&wrap));
	TEST_END();
}

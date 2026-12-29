/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * RCU (kernel/rcu/update.c): a callback waits for the readers there were
 * when it was queued, on this CPU and on another, and runs after them.
 */

#include <tests/ktest/ktest_harness.h>
#include <ir0/clock.h>
#include <ir0/cpu.h>
#include <ir0/rcupdate.h>
#include <ir0/smp.h>
#include <config.h>

/* Many ticks: a callback that did not wait has run by then. */
#define READER_MS	50U
#define CALLBACK_WAIT_MS 2000U
#define CALLBACKS	1000

static atomic_t calls;
static atomic_t reading;
static atomic_t let_go;
static struct rcu_head heads[CALLBACKS];

static void count_call(struct rcu_head *head)
{
	(void)head;
	atomic_add(1, &calls);
}

static int calls_reach(int want)
{
	uint64_t deadline = clock_get_uptime_milliseconds() + CALLBACK_WAIT_MS;

	while (atomic_read(&calls) != want)
	{
		if (clock_get_uptime_milliseconds() > deadline)
			return 0;
	}
	return 1;
}

static void wait_ms(unsigned int ms)
{
	uint64_t end = clock_get_uptime_milliseconds() + ms;

	while (clock_get_uptime_milliseconds() < end)
		barrier();
}

/* A reader on another CPU, until it is told to end. */
static void read_there(void *info)
{
	(void)info;
	rcu_read_lock();
	atomic_set(&reading, 1);
	(void)atomic_cond_read_acquire(&let_go, VAL);
	rcu_read_unlock();
}

void ktest_rcu(void)
{
	uint64_t others = cpu_online_mask() & ~(1ULL << cpu_id());
	int i;

	KTEST_BEGIN("rcu");

	atomic_set(&calls, 0);
	rcu_read_lock();
	rcu_read_lock();
	call_rcu(&heads[0], count_call);
	rcu_read_unlock();
	wait_ms(READER_MS);
	KASSERT_EQ(atomic_read(&calls), 0);
	rcu_read_unlock();
	KASSERT(!rcu_read_lock_held());
	KASSERT(calls_reach(1));

	atomic_set(&calls, 0);
	for (i = 0; i < CALLBACKS; i++)
		call_rcu(&heads[i], count_call);
	KASSERT(calls_reach(CALLBACKS));

	atomic_set(&calls, 0);
	for (i = 0; i < CALLBACKS; i++)
		call_rcu(&heads[i], count_call);
	rcu_barrier();
	KASSERT_EQ(atomic_read(&calls), CALLBACKS);

	if (others)
	{
		atomic_set(&calls, 0);
		atomic_set(&reading, 0);
		atomic_set(&let_go, 0);
		smp_call_function_many(others & -others, read_there, NULL, 0);
		(void)atomic_cond_read_acquire(&reading, VAL);
		call_rcu(&heads[0], count_call);
		wait_ms(READER_MS);
		KASSERT_EQ(atomic_read(&calls), 0);
		atomic_set(&let_go, 1);
		KASSERT(calls_reach(1));
	}

	KTEST_END();
}

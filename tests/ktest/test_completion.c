/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Completions, the part that does not sleep: each complete() lets one wait
 * through, complete_all() every one until reinit_completion(), and a wait
 * with nothing to take and no time gives up. The harness task cannot sleep;
 * the waits that do are proven by the drivers that use them.
 *
 * And that a signal and its wake are one step: a waiter that takes the signal
 * may free the completion, so nothing may touch it afterwards.
 */

#include <tests/ktest/ktest_harness.h>
#include <ir0/completion.h>
#include <ir0/cpu.h>
#include <ir0/smp.h>
#include <ir0/spinlock.h>

#define SIGNALS 20000U

static void signal_many(void *info)
{
	unsigned int i;

	for (i = 0; i < SIGNALS; i++)
		complete(info);
}

/* How often another CPU sees a signal whose wake is still to come. */
static unsigned int half_signals(unsigned int cpu)
{
	struct completion x;
	unsigned int seen = 0;
	unsigned int done;

	init_completion(&x);
	if (smp_call_function_single(cpu, signal_many, &x, 0) != 0)
		return SIGNALS;
	do
	{
		unsigned long flags = ir0_spin_lock_irqsave(&x.wait.lock);

		done = x.done;
		seen += done != x.wait.seq;
		ir0_spin_unlock_irqrestore(&x.wait.lock, flags);
	} while (done < SIGNALS);
	return seen;
}

void ktest_completion(void)
{
	struct completion x;

	KTEST_BEGIN("completion");

	init_completion(&x);
	KASSERT_EQ(wait_for_completion_timeout(&x, 0), 0);
	complete(&x);
	complete(&x);
	KASSERT(wait_for_completion_timeout(&x, 0) != 0);
	KASSERT(wait_for_completion_timeout(&x, 0) != 0);
	KASSERT_EQ(wait_for_completion_timeout(&x, 0), 0);

	complete_all(&x);
	complete(&x);
	KASSERT(wait_for_completion_timeout(&x, 0) != 0);
	KASSERT(wait_for_completion_timeout(&x, 0) != 0);
	reinit_completion(&x);
	KASSERT_EQ(wait_for_completion_timeout(&x, 0), 0);

	if (cpu_is_online(1))
		KASSERT_EQ(half_signals(1), 0U);

	KTEST_END();
}

/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Completions, the part that does not sleep: each complete() lets one wait
 * through, complete_all() every one until reinit_completion(), and a wait
 * with nothing to take and no time gives up. The harness task cannot sleep;
 * the waits that do are proven by the drivers that use them.
 */

#include <tests/ktest/ktest_harness.h>
#include <ir0/completion.h>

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

	KTEST_END();
}

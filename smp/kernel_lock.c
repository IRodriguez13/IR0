/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Big kernel lock (<ir0/smp_lock.h>): a ticket lock at the outermost level
 * of the lock order (D8 level 0). Like Linux's kernel_flag it is not on the
 * order checker's held-lock stack: schedule() drops it before its own
 * none-held check. It must be taken with no spinlock held, which debug
 * builds check: a CPU spinning for it while holding a lock would deadlock
 * with a holder that needs that lock. On UP builds only the owner is kept.
 *
 * The owner is the CPU number plus one (0: free). Only the holder writes
 * it: after its ticket is served, and before it hands the lock on.
 */

#include <ir0/atomic.h>
#include <ir0/cpu.h>
#include <ir0/problems.h>
#include <ir0/smp.h>
#include <ir0/smp_lock.h>
#include <ir0/spinlock.h>
#include <config.h>

static ir0_spinlock_t kernel_lock = IR0_SPINLOCK_INIT(IR0_LOCK_BIG);
static atomic_t kernel_lock_owner = ATOMIC_INIT(0);

int kernel_locked(void)
{
	return atomic_read(&kernel_lock_owner) == (int)cpu_id() + 1;
}

/*
 * Spin for the ticket, serving the cross-CPU calls aimed at this CPU: it may
 * spin with IRQs masked while the holder waits for it to answer one.
 */
static void kernel_lock_wait(void)
{
	int ticket = atomic_fetch_add(1, &kernel_lock.next);

	(void)atomic_cond_read_acquire(&kernel_lock.owner,
		VAL == ticket || (flush_smp_call_function_queue(), 0));
}

void lock_kernel(void)
{
	if (kernel_locked())
		return;
	if (DEBUG_LOCK_ORDER)
		BUG_ON(ir0_spin_held() != 0);
	if (CONFIG_SMP)
		kernel_lock_wait();
	/* One holder: a second CPU here means the lock let two in. */
	BUG_ON(atomic_read(&kernel_lock_owner) != 0);
	atomic_set(&kernel_lock_owner, (int)cpu_id() + 1);
}

void unlock_kernel(void)
{
	if (!kernel_locked())
		return;
	atomic_set(&kernel_lock_owner, 0);
	if (CONFIG_SMP)
		ticket_spin_unlock(&kernel_lock);
}

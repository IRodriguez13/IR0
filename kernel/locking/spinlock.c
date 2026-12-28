/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Lock-order checker shared by every ir0_spinlock_t (<ir0/spinlock.h>),
 * Linux lockdep-lite: the levels of smp-scheduler-design.md D8 and the
 * stack of locks held on each CPU, kept in its per-CPU area (IRQs are off
 * while a lock is held, so only that CPU touches it). Called only when
 * CONFIG_DEBUG_LOCK_ORDER is set.
 *
 * Like Linux lockdep, the first violation prints one report and turns the
 * checker off (debug_locks_off()); the kernel keeps running. The QEMU
 * runners fail on the report line (tests/tools/ktm_host_safety.py).
 */

#include <klog.h>
#include <ir0/percpu.h>
#include <ir0/spinlock.h>

/* Stack depth IR0_LOCK_STACK_DEPTH: deeper than any nest (three today). */
static struct ir0_held_locks *this_cpu_held_locks(void)
{
	return &cpu_local()->held_locks;
}

/* Linux debug_locks: cleared by the first report, never set again. */
static int lock_order_off;

unsigned long ir0_spin_violations;
unsigned int ir0_spin_expected_violations;

/*
 * Linux print_circular_bug() in short: what went wrong, the held locks
 * (level and address, newest last), the lock being taken (none for a
 * context switch or a release) and the caller, enough for nm to name them.
 */
static void lock_order_report(const ir0_spinlock_t *lock, void *caller,
			      const char *what)
{
	const struct ir0_held_locks *held = this_cpu_held_locks();
	unsigned int i;

	klog_print("\nWARNING: lock order violation: ");
	klog_print(what);
	klog_print("\nlock order: held");
	for (i = 0; i < held->depth; i++)
	{
		klog_print(" ");
		klog_hex32((uint32_t)held->lock[i]->level);
		klog_print("@");
		klog_hex64((uint64_t)(uintptr_t)held->lock[i]);
	}
	klog_print(" taking ");
	klog_hex32(lock ? (uint32_t)lock->level : ~0U);
	klog_print("@");
	klog_hex64((uint64_t)(uintptr_t)lock);
	klog_print(" at ");
	klog_hex64((uint64_t)(uintptr_t)caller);
	klog_print("\nturning off the locking correctness validator.\n");
}

/*
 * Count the violation. One a test announced is only counted; any other is
 * reported once and turns the checker off, so a report cannot recurse
 * through klog and later checks are skipped. 1 when the checker is off.
 */
static int lock_order_violation(const ir0_spinlock_t *lock, void *caller,
				const char *what)
{
	ir0_spin_violations++;
	if (ir0_spin_expected_violations)
	{
		ir0_spin_expected_violations--;
		return 0;
	}
	lock_order_off = 1;
	lock_order_report(lock, caller, what);
	return 1;
}

void ir0_lock_acquire(const ir0_spinlock_t *lock)
{
	struct ir0_held_locks *held = this_cpu_held_locks();
	unsigned int i;

	if (lock_order_off)
		return;
	for (i = 0; i < held->depth; i++)
	{
		if (held->lock[i]->level >= lock->level)
		{
			if (lock_order_violation(lock, __builtin_return_address(0),
						 held->lock[i] == lock ?
						 "lock taken twice" :
						 "level taken under a deeper one"))
				return;
			break;
		}
	}
	if (held->depth == IR0_LOCK_STACK_DEPTH)
	{
		(void)lock_order_violation(lock, __builtin_return_address(0),
					   "held-lock stack overflow");
		return;
	}
	held->lock[held->depth++] = lock;
}

/* Locks may be released out of order: remove the newest entry for @lock. */
void ir0_lock_release(const ir0_spinlock_t *lock)
{
	struct ir0_held_locks *held = this_cpu_held_locks();
	unsigned int i = held->depth;

	if (lock_order_off)
		return;
	while (i > 0)
	{
		i--;
		if (held->lock[i] != lock)
			continue;
		for (; i + 1 < held->depth; i++)
			held->lock[i] = held->lock[i + 1];
		held->depth--;
		return;
	}
	(void)lock_order_violation(lock, __builtin_return_address(0),
				   "releasing a lock that is not held");
}

unsigned int ir0_spin_held(void)
{
	return this_cpu_held_locks()->depth;
}

void ir0_spin_assert_none_held(void)
{
	if (DEBUG_LOCK_ORDER && !lock_order_off &&
	    this_cpu_held_locks()->depth)
		(void)lock_order_violation(NULL, __builtin_return_address(0),
					   "spinlock held across a context switch");
}

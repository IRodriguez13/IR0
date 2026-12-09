/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Lock-order checker shared by every ir0_spinlock_t (<ir0/spinlock.h>),
 * Linux lockdep-lite: the levels of smp-scheduler-design.md D8 and the
 * stack of locks held on this CPU. One CPU today, per-CPU when the SMP
 * backend lands. Called only when CONFIG_DEBUG_LOCK_ORDER is set.
 */

#include <ir0/oops.h>
#include <klog.h>
#include <ir0/spinlock.h>

/* Deeper than any nest in the tree (three levels today). */
#define IR0_LOCK_STACK_DEPTH 16U

struct ir0_held_locks
{
	unsigned int depth;
	const ir0_spinlock_t *lock[IR0_LOCK_STACK_DEPTH];
};

static struct ir0_held_locks held_locks;

/* Linux debug_locks_off(): the panic path may take locks of its own. */
static int lock_order_off;

unsigned long ir0_spin_violations;
unsigned int ir0_spin_expected_violations;

/*
 * Held locks (level and address, newest last), the lock being taken (none
 * for a context switch) and the caller: enough for nm to name them.
 */
static void lock_order_report(const ir0_spinlock_t *lock, void *caller)
{
	unsigned int i;

	klog_print("lock order: held");
	for (i = 0; i < held_locks.depth; i++)
	{
		klog_print(" ");
		klog_hex32((uint32_t)held_locks.lock[i]->level);
		klog_print("@");
		klog_hex64((uint64_t)(uintptr_t)held_locks.lock[i]);
	}
	klog_print(" taking ");
	klog_hex32(lock ? (uint32_t)lock->level : ~0U);
	klog_print("@");
	klog_hex64((uint64_t)(uintptr_t)lock);
	klog_print(" at ");
	klog_hex64((uint64_t)(uintptr_t)caller);
	klog_print("\n");
}

static void lock_order_violation(const ir0_spinlock_t *lock, void *caller,
				 const char *what)
{
	ir0_spin_violations++;
	if (ir0_spin_expected_violations)
	{
		ir0_spin_expected_violations--;
		return;
	}
	lock_order_off = 1;
	lock_order_report(lock, caller);
	panic(what);
}

void ir0_lock_acquire(const ir0_spinlock_t *lock)
{
	unsigned int i;

	if (lock_order_off)
		return;
	for (i = 0; i < held_locks.depth; i++)
	{
		if (held_locks.lock[i]->level >= lock->level)
		{
			lock_order_violation(lock, __builtin_return_address(0),
					     held_locks.lock[i] == lock ?
					     "lock order: lock taken twice" :
					     "lock order: level taken under a deeper one");
			break;
		}
	}
	if (held_locks.depth == IR0_LOCK_STACK_DEPTH)
	{
		lock_order_off = 1;
		panic("lock order: held-lock stack overflow");
	}
	held_locks.lock[held_locks.depth++] = lock;
}

/* Locks may be released out of order: remove the newest entry for @lock. */
void ir0_lock_release(const ir0_spinlock_t *lock)
{
	unsigned int i = held_locks.depth;

	if (lock_order_off)
		return;
	while (i > 0)
	{
		i--;
		if (held_locks.lock[i] != lock)
			continue;
		for (; i + 1 < held_locks.depth; i++)
			held_locks.lock[i] = held_locks.lock[i + 1];
		held_locks.depth--;
		return;
	}
	lock_order_off = 1;
	panic("lock order: releasing a lock that is not held");
}

unsigned int ir0_spin_held(void)
{
	return held_locks.depth;
}

void ir0_spin_assert_none_held(void)
{
	if (DEBUG_LOCK_ORDER && !lock_order_off && held_locks.depth)
		lock_order_violation(NULL, __builtin_return_address(0),
				     "lock order: spinlock held across a context switch");
}

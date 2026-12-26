/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: futex.c
 * Description: futex wait queues: a hash of queue heads keyed by
 *              (address space, address) for private words and by physical
 *              address for MAP_SHARED ones (Linux kernel/futex/core.c,
 *              waitwake.c, requeue.c).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/clock.h>
#include <ir0/futex.h>
#include <ir0/clock_wait.h>
#include <ir0/copy_user.h>
#include <ir0/mman.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/spinlock.h>
#include <ir0/timekeeping.h>
#include <ir0/vma.h>

#define FUTEX_HASH_SIZE 64U
#define FUTEX_PAGE_MASK 0xfffUL

/*
 * A word on private memory is (mm, address): threads share an mm, other
 * processes never match. A shared futex on MAP_SHARED memory is its
 * physical address, the same in every process that maps it. As in Linux
 * get_futex_key(), a shared and a private futex on one private word are
 * different keys (FUT_OFF_MMSHARED): a shared wake misses private waiters.
 */
struct futex_key
{
	const void *space;
	uintptr_t word;
	unsigned int shared;
};

/*
 * A waiter lives on the sleeping task's kernel stack (Linux futex_q).
 * Wake, requeue, timeout, signal and exit unlink it; pprev is NULL once
 * it is off every queue.
 */
struct futex_q
{
	struct futex_q *next;
	struct futex_q **pprev;
	process_t *proc;
	struct futex_key key;
	uint32_t bitset;
	int woken;
};

/*
 * The queues and the key and woken word of every waiter on them. One lock:
 * requeue works on two queues. User memory is read with it dropped.
 */
static ir0_spinlock_t futex_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
static struct futex_q *futex_queues[FUTEX_HASH_SIZE];


void (*ir0_futex_before_sleep)(process_t *proc);

static struct futex_q **futex_bucket(const struct futex_key *key)
{
	uintptr_t h = (key->word >> 2) ^ ((uintptr_t)key->space >> 4);

	h ^= h >> 13;
	return &futex_queues[h % FUTEX_HASH_SIZE];
}

static int futex_key_eq(const struct futex_key *a, const struct futex_key *b)
{
	return a->space == b->space && a->word == b->word &&
	       a->shared == b->shared;
}

/*
 * futex_key_get - Key of @uaddr in @proc. A misaligned word is EINVAL and
 * a user process's word outside its VA window EFAULT. A shared futex
 * (IR0_FUTEX_SHARED) on a MAP_SHARED mapping keys by (object, offset), the
 * same in every process and whether its page is resident or not; everything
 * else keys by (mm, address).
 */
static int futex_key_get(process_t *proc, int *uaddr, unsigned int flags,
			 struct futex_key *key)
{
	uintptr_t addr = (uintptr_t)uaddr;
	struct mmap_region *vma;

	if (addr & (sizeof(int) - 1))
		return -EINVAL;
	if (proc->mode == USER_MODE && !access_ok(uaddr, sizeof(int)))
		return -EFAULT;

	key->space = proc->mm;
	key->word = addr;
	key->shared = flags & IR0_FUTEX_SHARED;
	if (!(flags & IR0_FUTEX_SHARED) || proc->mode != USER_MODE)
		return 0;

	mmap_read_lock(proc->mm);
	vma = find_vma(proc, addr);
	if (vma && (vma->flags & MAP_SHARED) && vma->mapping)
	{
		key->space = vma->mapping;
		key->word = vma_pgoff(vma, addr) * PAGE_SIZE_4KB +
			    (addr & FUTEX_PAGE_MASK);
	}
	mmap_read_unlock(proc->mm);
	return 0;
}

/*
 * Append @q to its key's bucket: waiters of one word wake in FIFO order.
 * This and the next two want futex_lock held.
 */
static void futex_q_link(struct futex_q *q)
{
	struct futex_q **pp = futex_bucket(&q->key);

	while (*pp)
		pp = &(*pp)->next;
	q->next = NULL;
	q->pprev = pp;
	*pp = q;
}

static void futex_q_unlink(struct futex_q *q)
{
	if (!q->pprev)
		return;
	*q->pprev = q->next;
	if (q->next)
		q->next->pprev = q->pprev;
	q->next = NULL;
	q->pprev = NULL;
}

/* The waiter, whose stack holds @q, leaves only after it takes the lock. */
static void futex_q_wake(struct futex_q *q)
{
	futex_q_unlink(q);
	q->woken = 1;
	wake_up_process(q->proc);
}

/* Take @q off its queue; 1 when a waker had already done so. */
static int futex_q_leave(struct futex_q *q)
{
	unsigned long irq_flags = ir0_spin_lock_irqsave(&futex_lock);
	int woken = q->woken;

	futex_q_unlink(q);
	ir0_spin_unlock_irqrestore(&futex_lock, irq_flags);
	return woken;
}

/* Read the futex word: @proc is current, or a kernel thread's own word. */
static int futex_get_value(int *uaddr, int *val)
{
	return copy_from_user(val, uaddr, sizeof(*val));
}

int ir0_futex_wait(process_t *proc, int *uaddr, int val, unsigned int flags,
		   uint32_t bitset, uint64_t deadline_ns)
{
	struct futex_q q;
	int timed = deadline_ns != IR0_FUTEX_NO_TIMEOUT;
	int cur = 0;
	int ret;
	unsigned long irq_flags;

	if (!proc || !uaddr || !bitset)
		return -EINVAL;
	/* Fault the word in first: a shared key needs its page mapped. */
	ret = futex_get_value(uaddr, &cur);
	if (ret == 0)
		ret = futex_key_get(proc, uaddr, flags, &q.key);
	if (ret)
		return ret;

	q.proc = proc;
	q.bitset = bitset;
	q.woken = 0;
	q.pprev = NULL;
	irq_flags = ir0_spin_lock_irqsave(&futex_lock);
	futex_q_link(&q);
	ir0_spin_unlock_irqrestore(&futex_lock, irq_flags);

	/*
	 * Linux futex_wait_setup(): queue first, then compare, so a waker
	 * that changes the word after our read finds us on the queue.
	 */
	ret = futex_get_value(uaddr, &cur);
	if (ret == 0 && cur != val)
		ret = -EAGAIN;
	if (ret)
		return futex_q_leave(&q) ? 0 : ret;

	if (timed)
		ir0_clock_wait_arm(proc, deadline_ns);
	for (;;)
	{
		/*
		 * prepare_to_wait: BLOCKED before the tests, so a wake, the
		 * deadline or a signal in between sets READY instead of
		 * being lost.
		 */
		set_current_state(PROCESS_BLOCKED);
		if (q.woken)
		{
			ret = 0;
			break;
		}
		if (timed && ktime_get_ns() >= deadline_ns)
		{
			ret = -ETIMEDOUT;
			break;
		}
		if (signal_pending(proc))
		{
			/*
			 * Linux futex_wait(): an untimed wait restarts unless
			 * a handler without SA_RESTART runs. A timed one is
			 * restarted only when no handler runs; the deadline is
			 * absolute, so the restart keeps it for WAIT_BITSET.
			 */
			ret = timed ? -ERESTARTNOHAND : -ERESTARTSYS;
			break;
		}
		if (timed && !ir0_clock_wait_armed(proc))
			ir0_clock_wait_arm(proc, deadline_ns);
		if (ir0_futex_before_sleep)
			ir0_futex_before_sleep(proc);
		/* A wake since the tests already made us READY: test again. */
		if (proc->state == PROCESS_BLOCKED)
			schedule();
	}

	__set_current_state(PROCESS_RUNNING);
	if (timed)
		ir0_clock_wait_disarm(proc);
	/* A wake that chose this waiter is not lost to a timeout or a signal. */
	return futex_q_leave(&q) ? 0 : ret;
}

int ir0_futex_wake(process_t *proc, int *uaddr, unsigned int flags,
		   int nr_wake, uint32_t bitset)
{
	struct futex_key key;
	struct futex_q *q;
	struct futex_q *next;
	int woke = 0;
	int ret;
	unsigned long irq_flags;

	if (!proc || !uaddr || !bitset)
		return -EINVAL;
	if ((flags & IR0_FUTEX_SHARED) && proc == process_get_current())
	{
		int unused = 0;

		/* Linux get_user_pages_fast(): map the page to key it. */
		(void)futex_get_value(uaddr, &unused);
	}
	ret = futex_key_get(proc, uaddr, flags, &key);
	if (ret)
		return ret;

	irq_flags = ir0_spin_lock_irqsave(&futex_lock);
	for (q = *futex_bucket(&key); q; q = next)
	{
		next = q->next;
		if (!futex_key_eq(&q->key, &key) || !(q->bitset & bitset))
			continue;
		futex_q_wake(q);
		/* Linux futex_wake(): nr_wake <= 0 still wakes one. */
		if (++woke >= nr_wake)
			break;
	}
	ir0_spin_unlock_irqrestore(&futex_lock, irq_flags);
	return woke;
}

/* The signed 12-bit argument of an encoded operation at bit @shift. */
static int futex_op_arg(uint32_t encoded_op, int shift)
{
	return (int)(encoded_op << (20 - shift)) >> 20;
}

static int futex_op_apply(int op, int old, int arg, int *new_value)
{
	switch (op)
	{
	case FUTEX_OP_SET:
		*new_value = arg;
		return 0;
	case FUTEX_OP_ADD:
		*new_value = (int)((uint32_t)old + (uint32_t)arg);
		return 0;
	case FUTEX_OP_OR:
		*new_value = old | arg;
		return 0;
	case FUTEX_OP_ANDN:
		*new_value = old & ~arg;
		return 0;
	case FUTEX_OP_XOR:
		*new_value = old ^ arg;
		return 0;
	default:
		return -ENOSYS;
	}
}

static int futex_op_test(int cmp, int old, int arg)
{
	switch (cmp)
	{
	case FUTEX_OP_CMP_EQ:
		return old == arg;
	case FUTEX_OP_CMP_NE:
		return old != arg;
	case FUTEX_OP_CMP_LT:
		return old < arg;
	case FUTEX_OP_CMP_LE:
		return old <= arg;
	case FUTEX_OP_CMP_GT:
		return old > arg;
	case FUTEX_OP_CMP_GE:
		return old >= arg;
	default:
		return -ENOSYS;
	}
}

/*
 * Linux futex_atomic_op_inuser(): 1 or 0 as the old value of @uaddr passes
 * the comparison. As there, an unknown one is found after the change.
 */
static int futex_op_user(int *uaddr, uint32_t encoded_op)
{
	int op = (int)(encoded_op >> 28) & 7;
	int arg = futex_op_arg(encoded_op, 12);
	uint32_t seen = 0;
	uint32_t old;
	int new_value;
	int ret;

	if (encoded_op & ((uint32_t)FUTEX_OP_OPARG_SHIFT << 28))
		arg = (int)(1U << (arg & 31));
	ret = futex_get_value(uaddr, (int *)&seen);
	if (ret)
		return ret;
	do
	{
		old = seen;
		ret = futex_op_apply(op, (int)old, arg, &new_value);
		if (ret == 0)
			ret = cmpxchg_user((uint32_t *)uaddr, &seen,
					   (uint32_t)new_value);
		if (ret)
			return ret;
	} while (seen != old);
	return futex_op_test((int)(encoded_op >> 24) & 15, (int)old,
			     futex_op_arg(encoded_op, 0));
}

int ir0_futex_wake_op(process_t *proc, int *uaddr, int *uaddr2,
		      unsigned int flags, int nr_wake, int nr_wake2,
		      uint32_t encoded_op)
{
	struct futex_key key;
	int passed;
	int woke;
	int more;
	int ret;

	if (!proc || !uaddr || !uaddr2)
		return -EINVAL;
	ret = futex_key_get(proc, uaddr, flags, &key);
	if (ret == 0)
		ret = futex_key_get(proc, uaddr2, flags, &key);
	if (ret)
		return ret;
	/*
	 * A waiter queues before it compares, so one that saw the old value
	 * is on its queue by now and the wakes below find it.
	 */
	passed = futex_op_user(uaddr2, encoded_op);
	if (passed < 0)
		return passed;
	woke = ir0_futex_wake(proc, uaddr, flags, nr_wake,
			      FUTEX_BITSET_MATCH_ANY);
	if (woke < 0 || !passed)
		return woke;
	more = ir0_futex_wake(proc, uaddr2, flags, nr_wake2,
			      FUTEX_BITSET_MATCH_ANY);
	return more < 0 ? more : woke + more;
}

int ir0_futex_requeue(process_t *proc, int *uaddr, int *uaddr2,
		      unsigned int flags, int nr_wake, int nr_requeue,
		      const int *cmpval)
{
	struct futex_key key1;
	struct futex_key key2;
	struct futex_q *q;
	struct futex_q *next;
	int count = 0;
	int cur = 0;
	int ret;
	unsigned long irq_flags;

	if (!proc || !uaddr || !uaddr2)
		return -EINVAL;
	if (nr_wake < 0 || nr_requeue < 0)
		return -EINVAL;
	ret = futex_key_get(proc, uaddr, flags, &key1);
	if (ret == 0)
		ret = futex_key_get(proc, uaddr2, flags, &key2);
	if (ret)
		return ret;
	if (cmpval)
	{
		ret = futex_get_value(uaddr, &cur);
		if (ret)
			return ret;
		if (cur != *cmpval)
			return -EAGAIN;
	}

	/*
	 * Linux futex_requeue(): the first nr_wake waiters wake, the next
	 * nr_requeue move to uaddr2; the result counts both. A waiter moved
	 * to another bucket's tail has key2 and is skipped if met again.
	 */
	irq_flags = ir0_spin_lock_irqsave(&futex_lock);
	for (q = *futex_bucket(&key1); q; q = next)
	{
		next = q->next;
		if (count - nr_wake >= nr_requeue)
			break;
		if (!futex_key_eq(&q->key, &key1))
			continue;
		if (++count <= nr_wake)
		{
			futex_q_wake(q);
			continue;
		}
		if (!futex_key_eq(&key1, &key2))
		{
			futex_q_unlink(q);
			q->key = key2;
			futex_q_link(q);
		}
	}
	ir0_spin_unlock_irqrestore(&futex_lock, irq_flags);
	return count;
}

void ir0_futex_drop_process(process_t *proc)
{
	unsigned int i;
	struct futex_q *q;
	struct futex_q *next;
	unsigned long irq_flags;

	if (!proc)
		return;
	irq_flags = ir0_spin_lock_irqsave(&futex_lock);
	for (i = 0; i < FUTEX_HASH_SIZE; i++)
	{
		for (q = futex_queues[i]; q; q = next)
		{
			next = q->next;
			if (q->proc == proc)
				futex_q_unlink(q);
		}
	}
	ir0_spin_unlock_irqrestore(&futex_lock, irq_flags);
}

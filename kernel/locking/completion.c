/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — completions over a wait queue (Linux kernel/sched/completion.c).
 */

#include <ir0/clock_wait.h>
#include <ir0/completion.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/percpu.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/spinlock.h>
#include <ir0/timekeeping.h>

#define COMPLETION_ALL (~0U)

void init_completion(struct completion *x)
{
	x->done = 0;
	init_waitqueue_head(&x->wait);
}

void reinit_completion(struct completion *x)
{
	x->done = 0;
}

/*
 * The wake is under the lock: @x may be on the stack of a waiter that is
 * awake for another reason, and returns as soon as it can take the signal.
 */
static void completion_signal(struct completion *x, int all)
{
	unsigned long flags = ir0_spin_lock_irqsave(&x->wait.lock);

	if (all)
		x->done = COMPLETION_ALL;
	else if (x->done != COMPLETION_ALL)
		x->done++;
	__wake_up_locked(&x->wait, 0);
	ir0_spin_unlock_irqrestore(&x->wait.lock, flags);
}

void complete(struct completion *x)
{
	completion_signal(x, 0);
}

void complete_all(struct completion *x)
{
	completion_signal(x, 1);
}

/* Take one signal, if there is one. */
static int completion_take(struct completion *x)
{
	unsigned long flags = ir0_spin_lock_irqsave(&x->wait.lock);
	int taken = x->done != 0;

	if (taken && x->done != COMPLETION_ALL)
		x->done--;
	ir0_spin_unlock_irqrestore(&x->wait.lock, flags);
	return taken;
}

/*
 * Before this CPU runs its first task (boot drivers) there is nothing to
 * switch to: idle until the interrupt that completes it, the timer tick
 * bounding the deadline. Interrupts must be on, as they are for drivers.
 */
static int completion_idle_wait(struct completion *x, uint64_t deadline)
{
	unsigned long flags;
	int done;

	for (;;)
	{
		flags = irq_save();
		done = completion_take(x);
		if (done || (deadline && ktime_get_ns() >= deadline))
			break;
		/* Returns with interrupts on; a complete() in between is kept. */
		cpu_idle();
	}
	irq_restore(flags);
	return done;
}

/*
 * @deadline 0: no limit. Returns 1 when completed, 0 at the deadline,
 * -ERESTARTSYS when @ended says that a signal ends the sleep.
 */
static int completion_wait(struct completion *x, uint64_t deadline,
			   int (*ended)(process_t *self))
{
	process_t *self = process_get_current();
	struct wait_queue_entry entry;
	int done = 0;

	if (!cpu_local()->sched_has_running_context)
		return completion_idle_wait(x, deadline);

	init_waitqueue_entry(&entry, self);
	add_wait_queue(&x->wait, &entry);
	for (;;)
	{
		/* BLOCKED before the test: a complete() in between is not lost. */
		set_current_state(PROCESS_BLOCKED);
		done = completion_take(x);
		if (done || (deadline && ktime_get_ns() >= deadline))
			break;
		if (ended && ended(self))
		{
			done = -ERESTARTSYS;
			break;
		}
		if (deadline)
			ir0_clock_wait_arm(self, deadline);
		schedule();
		if (deadline)
			ir0_clock_wait_disarm(self);
	}
	__set_current_state(PROCESS_RUNNING);
	remove_wait_queue(&x->wait, &entry);
	process_restore_user_task_segments(self);
	return done;
}

void wait_for_completion(struct completion *x)
{
	(void)completion_wait(x, 0, NULL);
}

int wait_for_completion_killable(struct completion *x)
{
	return completion_wait(x, 0, fatal_signal_pending) < 0 ? -ERESTARTSYS : 0;
}

int wait_for_completion_interruptible(struct completion *x)
{
	return completion_wait(x, 0, signal_pending) < 0 ? -ERESTARTSYS : 0;
}

int wait_for_completion_timeout(struct completion *x, uint64_t timeout_ns)
{
	if (timeout_ns == 0)
		return completion_take(x);
	return completion_wait(x, ktime_get_ns() + timeout_ns, NULL);
}

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: core.c
 * Description: Scheduler core: pick the next task, switch to it, reschedule.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "core.h"
#include <ir0/atomic.h>
#include <ir0/clock.h>
#include <ir0/context.h>
#include <ir0/cpu.h>
#include <ir0/oops.h>
#include <ir0/percpu.h>
#include <ir0/process.h>
#include <ir0/problems.h>
#include <ir0/smp_lock.h>
#include <ir0/spinlock.h>
#include <ir0/task_access.h>
#include <ir0/tlb_sync.h>

/* The boot CPU's runqueue; SMP makes one per CPU. */
static struct rq runqueue;

static struct rq *this_rq(void)
{
	return &runqueue;
}

void sched_add(process_t *p)
{
	struct rq *rq = this_rq();
	unsigned long irq_flags;

	if (!p)
		return;
	irq_flags = rq_lock();
	if (!p->task.on_rq && p != rq->idle)
	{
		policy_enqueue(rq, p);
		p->task.on_rq = 1;
	}
	rq_unlock(irq_flags);
}

void sched_remove(process_t *p)
{
	struct rq *rq = this_rq();
	unsigned long irq_flags;

	if (!p)
		return;
	irq_flags = rq_lock();
	if (p->task.on_rq)
	{
		policy_dequeue(rq, p);
		p->task.on_rq = 0;
	}
	rq_unlock(irq_flags);
}

void sched_promote(process_t *p)
{
	unsigned long irq_flags;

	if (!p)
		return;
	irq_flags = rq_lock();
	if (p->task.on_rq)
		policy_promote(this_rq(), p);
	rq_unlock(irq_flags);
}

int sched_count_runnable(void)
{
	unsigned long irq_flags;
	int n;

	irq_flags = rq_lock();
	n = policy_nr_runnable(this_rq());
	rq_unlock(irq_flags);
	return n;
}

/*
 * Linux init_idle(idle, cpu): @idle becomes @cpu's idle task. It leaves the
 * policy queue for good; pick_next_task() returns it when the policy has
 * nothing to run. One runqueue serves the boot CPU until S5; an AP's idle
 * is only recorded in its per-CPU area.
 */
void init_idle(process_t *idle, unsigned int cpu)
{
	struct ir0_cpu_local *area = cpu_local_by_id(cpu);
	struct rq *rq = this_rq();
	unsigned long irq_flags;

	if (!idle || !area)
		return;
	irq_flags = rq_lock();
	if (idle->task.on_rq)
	{
		policy_dequeue(rq, idle);
		idle->task.on_rq = 0;
	}
	idle->task.cpu = (uint16_t)cpu;
	area->idle = idle;
	if (cpu == cpu_id())
		rq->idle = idle;
	rq_unlock(irq_flags);
}

int is_idle_task(const process_t *p)
{
	const struct ir0_cpu_local *area;

	if (!p)
		return 0;
	area = cpu_local_by_id(p->task.cpu);
	return area && area->idle == p;
}

/*
 * Linux pick_next_task(): the policy's choice, else the idle task, which
 * is chosen by its place in @rq and never by its name. NULL only before
 * init_idle(). The caller holds the rq lock.
 */
static process_t *pick_next_task(struct rq *rq)
{
	process_t *next = policy_pick_next(rq);

	return next ? next : rq->idle;
}

/*
 * Linux prepare_task_switch(): with the rq lock held, before switch_to().
 * @next runs on this CPU from now on. The CPU records @prev so that the
 * resumed side can check the "last" that switch_to() hands it.
 */
static void prepare_task_switch(task_t *prev, task_t *next)
{
	struct ir0_cpu_local *cpu = cpu_local();

	if (atomic_read(&cpu->switch_pending))
		panic("prepare_task_switch: the previous switch was never finished");
	atomic_set(&cpu->switch_pending, 1);
	cpu->switch_prev = prev;
	if (task_mm_root(next))
		mm_tlb_note_root((uintptr_t)task_mm_root(next));
	atomic_set(&next->on_cpu, 1);
}

/*
 * Linux finish_task_switch(): the first code after a switch, on the resumed
 * task's stack, on the CPU that took the rq lock. @prev is "last", the task
 * that ran here before; its registers are saved, so its on_cpu clears with a
 * release store and from then on it may run elsewhere or be freed. The
 * caller releases the rq lock afterwards: on one CPU the lock is the IRQ
 * mask, which the resumed task restores to its own saved state, and which a
 * new task drops in schedule_tail().
 */
static void finish_task_switch(task_t *prev)
{
	struct ir0_cpu_local *cpu = cpu_local();

	if (!atomic_read(&cpu->switch_pending) || cpu->switch_prev != prev)
		panic("finish_task_switch: last is not the task that switched out");
	cpu->switch_prev = NULL;
	atomic_set_release(&cpu->switch_pending, 0);
	if (prev)
		atomic_set_release(&prev->on_cpu, 0);
	/*
	 * Linux put_task_stack() + put_task_struct() on a TASK_DEAD prev: every
	 * dead task off every CPU, prev included, loses its stacks and its
	 * scheduler reference here, on the stack of the task that switched in.
	 * On one CPU the rq lock is the IRQ mask, so no lock nests in it.
	 */
	process_free_released();
}

/*
 * Linux schedule_tail(): finish the switch, then release the rq lock with
 * IRQs on (raw_spin_rq_unlock_irq()). The new task runs its thread or its
 * way back to userspace with interrupts enabled, like a syscall body; the
 * ISA user return masks them before it loads the user state. Like a task
 * resuming in schedule(), it then takes the big lock; a user task drops it
 * again on its way to user mode.
 */
void schedule_tail(task_t *prev)
{
	finish_task_switch(prev);
	rq_unlock_irq();
	lock_kernel();
}

void sched_switch_to(process_t *next)
{
	struct ir0_cpu_local *cpu;
	process_t *prev;
	task_t *last;
	unsigned long irq_flags;

	if (!next)
		return;

	irq_flags = rq_lock();
	cpu = cpu_local();
	prev = process_get_current();

	if (cpu->sched_has_running_context && prev == next)
	{
		rq_unlock(irq_flags);
		return;
	}

	if (prev && prev != next)
	{
		/* Linux nivcsw: switched away while still runnable. */
		if (prev->state == PROCESS_RUNNING)
			prev->nivcsw++;
		else
			prev->nvcsw++;
	}
	if (prev && prev->state == PROCESS_RUNNING)
		process_set_sched_state(prev, PROCESS_READY);
	/* Linux clear_tsk_need_resched(prev): the request is served. */
	if (prev)
		prev->task.need_resched = 0;

	process_set_sched_state(next, PROCESS_RUNNING);
	process_set_current(next);
	cpu_local_note_context_switch();

	if (!cpu->sched_has_running_context)
	{
		cpu->sched_has_running_context = 1;
		prepare_task_switch(NULL, &next->task);
		switch_to(NULL, &next->task);
		panic("Returned from first context switch");
	}

	if (prev)
	{
		prepare_task_switch(&prev->task, &next->task);
		last = switch_to(&prev->task, &next->task);
		/*
		 * This task runs again, maybe after many other switches: prev,
		 * next and cpu describe the switch that left it, not the one
		 * that resumed it. Only "last" and irq_flags are valid here.
		 */
		finish_task_switch(last);
	}

	rq_unlock(irq_flags);
}

/*
 * Linux activate_task(): the one place a task becomes runnable. Queue @p if
 * it left its runqueue and mark it READY. The caller holds the rq lock.
 */
static void activate_task(process_t *p)
{
	if (!p->task.on_rq)
		sched_add(p);
	process_set_sched_state(p, PROCESS_READY);
}

void set_current_state(unsigned int state)
{
	process_set_sched_state(process_get_current(), (process_state_t)state);
	/*
	 * Linux smp_store_mb(): the state store is ordered before the loads of
	 * the sleeper's condition that follow.
	 */
	smp_mb();
}

void __set_current_state(unsigned int state)
{
	process_set_sched_state(process_get_current(), (process_state_t)state);
}

int try_to_wake_up(process_t *p, unsigned int state)
{
	unsigned long irq_flags;

	if (!p)
		return 0;

	irq_flags = rq_lock();
	if ((unsigned int)p->state != state)
	{
		rq_unlock(irq_flags);
		return 0;
	}
	/*
	 * Linux ttwu waits for on_cpu == 0 before it enqueues a task that left
	 * its runqueue (smp_cond_load_acquire(&p->on_cpu, !VAL), D2): the CPU
	 * that ran @p may still be saving its registers. A task that is still
	 * queued only needs its state flipped (ttwu_runnable()). With one CPU
	 * and the rq lock held across the switch, a task off its runqueue that
	 * is not current has finished switching out.
	 */
	if (!p->task.on_rq && p != process_get_current())
		BUG_ON(atomic_read_acquire(&p->task.on_cpu) != 0);
	activate_task(p);
	/*
	 * Linux wakeup_preempt(): IR0 runs the woken task next, at the next
	 * return from an interrupt or syscall of the task running here.
	 */
	sched_promote(p);
	if (p != process_get_current())
		resched_curr();
	rq_unlock(irq_flags);
	return 1;
}

int wake_up_process(process_t *p)
{
	return try_to_wake_up(p, PROCESS_BLOCKED);
}

void sched_fork(process_t *p)
{
	if (!p)
		return;
	p->task.on_rq = 0;
	process_set_sched_state(p, PROCESS_READY);
}

/*
 * Linux wake_up_new_task(): the first wake of a new task. On Linux nothing
 * else touches a TASK_NEW task before it; here a fatal signal may already
 * have ended a fork child that was still pending, off-CPU, and released its
 * mm. Such a task stays dead: queued, it would run on a freed root.
 */
void wake_up_new_task(process_t *p)
{
	unsigned long irq_flags;

	if (!p)
		return;
	irq_flags = rq_lock();
	if (process_is_alive(p))
		activate_task(p);
	rq_unlock(irq_flags);
}

/*
 * Linux __schedule(). A task that is still BLOCKED under the rq lock goes to
 * sleep: it leaves its runqueue (deactivate_task()) and only a wake queues
 * it again. A wake that landed after the sleeper's condition test made it
 * READY already, so it stays queued and may be picked again: the wakeup is
 * not lost. The lock is held from that test until the switch, so no wake
 * runs in between on this CPU.
 *
 * Called with IRQs on (PREEMPT_NONE syscalls, D10); returns with them on
 * (Linux raw_spin_rq_unlock_irq()). A caller on the interrupt return masks
 * them again itself.
 */
void schedule(void)
{
	process_t *prev;
	process_t *next;

	/*
	 * Linux schedule_debug(): the IRQ enable on the way out would open a
	 * held spinlock's section even when no switch happens. The big lock
	 * is not held across the switch: it is dropped here and the task
	 * takes it back when it resumes (Linux release_kernel_lock() and
	 * reacquire_kernel_lock()), so a task in the kernel always holds it.
	 */
	unlock_kernel();
	ir0_spin_assert_none_held();
	rq_lock_irq();
	prev = process_get_current();
	if (prev && prev->state == PROCESS_BLOCKED && prev->task.on_rq)
		sched_remove(prev);
	next = pick_next_task(this_rq());
	if (next)
		sched_switch_to(next);
	rq_unlock_irq();
	lock_kernel();
}

void resched_curr(void)
{
	process_t *curr = process_get_current();
	unsigned long irq_flags;

	if (!curr)
		return;
	irq_flags = rq_lock();
	curr->task.need_resched = 1;
	rq_unlock(irq_flags);
}

int sched_take_resched(void)
{
	process_t *curr = process_get_current();
	unsigned long irq_flags;
	int take;

	if (!curr || curr->state == PROCESS_BLOCKED)
		return 0;
	irq_flags = rq_lock();
	/*
	 * Another task can run when the policy holds one besides @curr: the
	 * running task stays queued, the idle task never is.
	 */
	if (policy_nr_runnable(this_rq()) <= (curr->task.on_rq ? 1 : 0))
	{
		rq_unlock(irq_flags);
		return 0;
	}
	take = curr->task.need_resched;
	curr->task.need_resched = 0;
	rq_unlock(irq_flags);
	return take;
}

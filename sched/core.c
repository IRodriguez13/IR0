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
#include <ir0/rcupdate.h>
#include <ir0/problems.h>
#include <ir0/smp.h>
#include <ir0/spinlock.h>
#include <ir0/task_access.h>
#include <ir0/tlb_sync.h>

/* A fair task's turn, in ticks. */
#define SCHED_QUANTUM_TICKS \
	(CONFIG_TICK_RATE_HZ >= 100 ? CONFIG_TICK_RATE_HZ * SCHED_QUANTUM_MS / 1000 : 1)

static struct rq runqueues[NR_CPUS] = {
	[0 ... NR_CPUS - 1] = { .lock = IR0_SPINLOCK_INIT(IR0_LOCK_RQ) },
};

static struct rq *cpu_rq(unsigned int cpu)
{
	return &runqueues[cpu];
}

static struct rq *this_rq(void)
{
	return cpu_rq(cpu_id());
}

static unsigned int task_cpu(const process_t *p)
{
	return *(const volatile uint16_t *)&p->task.cpu;
}

/*
 * Linux task_rq_lock(): lock the queue of the CPU @p belongs to. That lock
 * guards p->task.cpu too, so the task may move while this one waits.
 */
static struct rq *task_rq_lock(const process_t *p, unsigned long *flags)
{
	for (;;)
	{
		struct rq *rq = cpu_rq(task_cpu(p));

		*flags = rq_lock(rq);
		if (rq == cpu_rq(task_cpu(p)))
			return rq;
		rq_unlock(rq, *flags);
	}
}

/* The task running on @rq's CPU; it changes under the rq lock only. */
static process_t *rq_curr(const struct rq *rq)
{
	return task_to_process(cpu_local_by_id(rq->cpu)->current_task);
}

/* The rq lock is held for everything named with an rq from here on. */
static void enqueue_task(struct rq *rq, process_t *p)
{
	if (p->task.on_rq || p == rq->idle)
		return;
	if (rt_task(p))
		rt_enqueue(&rq->rt, p, 0);
	else
		policy_enqueue(rq, p);
	p->task.on_rq = 1;
	atomic_add(1, &rq->nr_queued);
}

static void dequeue_task(struct rq *rq, process_t *p)
{
	if (!p->task.on_rq)
		return;
	if (rt_task(p))
		rt_dequeue(&rq->rt, p);
	else
		policy_dequeue(rq, p);
	p->task.on_rq = 0;
	atomic_add(-1, &rq->nr_queued);
}

/* Linux resched_curr(rq): an interrupt makes another CPU look at the flag. */
static void resched_rq(struct rq *rq)
{
	process_t *curr = rq_curr(rq);

	if (!curr)
		return;
	curr->task.need_resched = 1;
	if (rq->cpu != cpu_id())
		smp_send_reschedule(rq->cpu);
}

/*
 * How bad @cpu is for @p. A real-time task looks for the CPU whose first task
 * has the lowest priority (Linux find_lowest_rq()); any other avoids those
 * with a real-time task, which leave little time to the rest. Then the
 * number of queued tasks counts.
 */
static int cpu_cost(const process_t *p, unsigned int cpu)
{
	struct rq *rq = cpu_rq(cpu);
	int highest = atomic_read(&rq->rt.highest);

	if (!rt_task(p))
		highest = highest > 0;
	return (highest << 16) + atomic_read(&rq->nr_queued);
}

/*
 * Linux select_task_rq(): the online CPU @p may use with the lowest cost,
 * its own when no other has less. The loads are read without their
 * locks: a stale one costs a worse choice, nothing else.
 */
static unsigned int select_task_cpu(const process_t *p)
{
	uint64_t online = cpu_online_mask();
	uint64_t allowed = p->cpu_affinity & online;
	unsigned int best = task_cpu(p);
	int best_load = -1;
	unsigned int cpu;
	int only = task_only_cpu(p);

	/* None of its CPUs is online: run it anywhere (select_fallback_rq()). */
	if (!allowed)
		allowed = online;
	/* A started WebAssembly task cannot leave the worker that began it. */
	if (only >= 0)
		allowed &= 1ULL << only;
	if (!allowed && only >= 0)
		return (unsigned int)only;
	if (allowed & (1ULL << best))
		best_load = cpu_cost(p, best);
	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		int load;

		if (!(allowed & (1ULL << cpu)))
			continue;
		load = cpu_cost(p, cpu);
		if (best_load < 0 || load < best_load)
		{
			best = cpu;
			best_load = load;
		}
	}
	return best;
}

/*
 * @p is off every queue and off every CPU, and @rq, its CPU's, is locked:
 * settle it on @cpu. Returns the queue that is locked instead. Between the
 * two locks @p is READY and unqueued, so no waker and no puller takes it; an
 * affinity change that got in between picks the CPU again.
 */
static struct rq *move_task(struct rq *rq, process_t *p, unsigned int cpu)
{
	while (cpu != task_cpu(p))
	{
		p->task.cpu = (uint16_t)cpu;
		rq_lock_next(rq, cpu_rq(cpu));
		rq = cpu_rq(cpu);
		if (!cpu_allowed(p, cpu))
			cpu = select_task_cpu(p);
	}
	return rq;
}

/*
 * Linux wakeup_preempt(): make the CPU look at @p, unless it runs a real-time
 * task that @p does not go before.
 */
static void wakeup_preempt(struct rq *rq, const process_t *p)
{
	const process_t *curr = rq_curr(rq);

	/* The boot code waits halted, as its CPU's idle task: see schedule(). */
	if (curr == p && p != rq->idle)
		return;
	if (curr && rt_task(curr) && p->rt_priority <= curr->rt_priority)
		return;
	resched_rq(rq);
}

/* Queue @p, next in line in its class. */
static void activate_task(struct rq *rq, process_t *p)
{
	enqueue_task(rq, p);
	if (!rt_task(p))
		policy_promote(rq, p);
	wakeup_preempt(rq, p);
}

/* Tasks of any class queued on @rq that can run. */
static int rq_nr_runnable(struct rq *rq)
{
	return rt_nr_runnable(&rq->rt) + policy_nr_runnable(rq);
}

/*
 * The first real-time task that waits on @rq, may run on @cpu and goes before
 * priority @above. One more important than what @rq's CPU runs is about to
 * run there.
 */
static process_t *rt_pick_waiting(struct rq *rq, unsigned int cpu, int above)
{
	process_t *p = rt_pick_migratable(&rq->rt, cpu);
	const process_t *curr = rq_curr(rq);

	if (!p || !curr || p->rt_priority <= above ||
	    p->rt_priority > curr->rt_priority)
		return NULL;
	return p;
}

/*
 * Linux pull_rt_task(): @cpu has nothing left as important as what it ran.
 * Bring the most important real-time task that waits behind another on some
 * CPU, if it goes before those of @cpu. No rq lock is held. Returns 1 when
 * one was moved.
 */
static int pull_rt_task(unsigned int cpu)
{
	int above = atomic_read(&cpu_rq(cpu)->rt.highest);
	struct rq *from = NULL;
	unsigned long flags;
	unsigned int other;
	process_t *p;

	for (other = 0; other < NR_CPUS; other++)
	{
		struct rq *rq = cpu_rq(other);

		if (other == cpu || atomic_read(&rq->rt.nr) < 2)
			continue;
		flags = rq_lock(rq);
		p = rt_pick_waiting(rq, cpu, above);
		if (p)
		{
			above = p->rt_priority;
			from = rq;
		}
		rq_unlock(rq, flags);
	}
	if (!from)
		return 0;
	flags = rq_lock(from);
	/* It may have run or left since: any as important will do. */
	p = rt_pick_waiting(from, cpu, above - 1);
	if (p)
	{
		dequeue_task(from, p);
		from = move_task(from, p, cpu);
		activate_task(from, p);
	}
	rq_unlock(from, flags);
	return p != NULL;
}

void sched_remove(process_t *p)
{
	unsigned long flags;
	struct rq *rq;
	int left;

	if (!p)
		return;
	rq = task_rq_lock(p, &flags);
	left = p->task.on_rq && rt_task(p) && rq_curr(rq) == p;
	dequeue_task(rq, p);
	rq_unlock(rq, flags);
	if (left)
		(void)pull_rt_task(rq->cpu);
}

void sched_promote(process_t *p)
{
	unsigned long flags;
	struct rq *rq;

	if (!p)
		return;
	rq = task_rq_lock(p, &flags);
	if (p->task.on_rq && !rt_task(p))
		policy_promote(rq, p);
	rq_unlock(rq, flags);
}

int sched_count_runnable(void)
{
	struct rq *rq = this_rq();
	unsigned long flags = rq_lock(rq);
	int n = rq_nr_runnable(rq);

	rq_unlock(rq, flags);
	return n;
}

/*
 * Linux init_idle(idle, cpu): @idle becomes @cpu's idle task. It leaves the
 * policy queue for good; pick_next_task() returns it when the policy has
 * nothing to run.
 */
void init_idle(process_t *idle, unsigned int cpu)
{
	struct ir0_cpu_local *area = cpu_local_by_id(cpu);
	struct rq *rq = cpu_rq(cpu);
	unsigned long flags;

	if (!idle || !area)
		return;
	sched_remove(idle);
	flags = rq_lock(rq);
	idle->task.cpu = (uint16_t)cpu;
	idle->cpu_affinity = 1ULL << cpu;
	area->idle = idle;
	rq->cpu = cpu;
	rq->idle = idle;
	rq_unlock(rq, flags);
}

void sched_start_cpu(void)
{
	struct ir0_cpu_local *cpu = cpu_local();

	process_set_current(cpu->idle);
	process_set_sched_state(cpu->idle, PROCESS_RUNNING);
	atomic_set(&cpu->idle->task.on_cpu, 1);
	cpu->sched_has_running_context = 1;
}

int is_idle_task(const process_t *p)
{
	const struct ir0_cpu_local *area;

	if (!p)
		return 0;
	area = cpu_local_by_id(task_cpu(p));
	return area && area->idle == p;
}

/*
 * Linux pick_next_task(): a real-time task, else the policy's choice, else
 * the idle task, which is chosen by its place in @rq and never by its name.
 * Real-time tasks that used their share wait only for others that can run.
 * NULL only before init_idle().
 */
static process_t *pick_next_task(struct rq *rq)
{
	process_t *next = rt_pick_next(&rq->rt);

	if (next && !(rt_throttled(&rq->rt, clock_get_tick_count()) &&
		      policy_nr_runnable(rq)))
	{
		policy_put_prev(rq);
		return next;
	}
	next = policy_pick_next(rq);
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
	/* A task still switching out elsewhere must not start here. */
	if (atomic_read_acquire(&next->on_cpu))
		panic("prepare_task_switch: next runs on another CPU");
	atomic_set(&next->on_cpu, 1);
}

/*
 * Linux finish_task_switch(): the first code after a switch, on the resumed
 * task's stack, on the CPU that took the rq lock. @prev is "last", the task
 * that ran here before; its registers are saved, so its on_cpu clears with a
 * release store and from then on it may run elsewhere or be freed. Releases
 * the rq lock with IRQs on, as every path into schedule() has them
 * (PREEMPT_NONE, D10).
 */
static void finish_task_switch(task_t *prev)
{
	struct ir0_cpu_local *cpu = cpu_local();
	struct rq *rq = this_rq();
	process_t *push = rq->push;
	process_t *dead = NULL;

	if (!atomic_read(&cpu->switch_pending) || cpu->switch_prev != prev)
		panic("finish_task_switch: last is not the task that switched out");
	cpu->switch_prev = NULL;
	rq->push = NULL;
	atomic_set_release(&cpu->switch_pending, 0);
	/*
	 * Linux prev_state == TASK_DEAD, read while prev is still on this CPU:
	 * once on_cpu clears, a task ended off-CPU may be freed by its reaper.
	 */
	if (prev && task_to_process(prev)->task_dead == TASK_DEAD_EXITED)
		dead = task_to_process(prev);
	if (prev)
		atomic_set_release(&prev->on_cpu, 0);
	if (push)
	{
		rq = move_task(rq, push, select_task_cpu(push));
		activate_task(rq, push);
	}
	rq_unlock_irq(rq);
	/*
	 * Linux put_task_stack() + put_task_struct_rcu_user() on a TASK_DEAD
	 * prev: the task that ended itself loses its stacks and its scheduler
	 * reference here, on this CPU, on the stack of the task that switched
	 * in. Only prev: no other CPU's dead tasks are touched.
	 */
	if (dead)
		put_task_dead(dead);
}

/*
 * Linux schedule_tail(): what a new task finds of the switch that started it.
 * It runs its thread or its way back to userspace with interrupts enabled,
 * like a syscall body; the ISA user return masks them.
 */
void schedule_tail(task_t *prev)
{
	finish_task_switch(prev);
}

/* Linux context_switch(): @rq is this CPU's, locked; returns with it free. */
static void context_switch(struct rq *rq, process_t *next)
{
	process_t *prev = rq_curr(rq);

	/* The code that runs would have nowhere to be saved. */
	if (!prev || !cpu_local()->sched_has_running_context)
		panic("context_switch: no task runs on this CPU yet");
	/* Linux nivcsw: switched away while still runnable. */
	if (prev->state == PROCESS_RUNNING)
	{
		prev->used.nivcsw++;
		process_set_sched_state(prev, PROCESS_READY);
	}
	else
	{
		prev->used.nvcsw++;
	}
	/* Linux clear_tsk_need_resched(prev): the request is served. */
	prev->task.need_resched = 0;
	process_set_sched_state(next, PROCESS_RUNNING);
	process_set_current(next);
	cpu_local_note_context_switch();

	prepare_task_switch(&prev->task, &next->task);
	/*
	 * This task runs again, maybe after many other switches and on another
	 * CPU: rq, prev and next describe the switch that left it, not the
	 * one that resumed it. Only "last" is valid here.
	 */
	finish_task_switch(switch_to(&prev->task, &next->task));
}

void sched_switch_to(process_t *next)
{
	struct rq *rq = this_rq();

	if (!next)
		return;
	(void)rq_lock(rq);
	if (rq_curr(rq) == next)
	{
		rq_unlock_irq(rq);
		return;
	}
	context_switch(rq, next);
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
	unsigned long flags;
	struct rq *rq;

	if (!p)
		return 0;
	/* Linux smp_mb__before_spinlock(): the condition, then the state. */
	smp_mb();
	rq = task_rq_lock(p, &flags);
	if ((unsigned int)p->state != state)
	{
		rq_unlock(rq, flags);
		return 0;
	}
	process_set_sched_state(p, PROCESS_READY);
	/* It slept: RLIMIT_RTTIME counts from here (Linux enqueue_rt_entity()). */
	if (!p->task.on_rq)
		p->rt_timeout = 0;
	/*
	 * A task still queued has not gone to sleep yet, or runs: its state is
	 * all it needs (Linux ttwu_runnable()). One that left its queue and is
	 * still its CPU's current is in schedule(), where dequeue_curr() let the
	 * lock go: it is queued there again. Any other left under this lock,
	 * held from the pick until the switch was over: on_cpu is clear (D2)
	 * and it may wake on any CPU.
	 */
	if (!p->task.on_rq && p != rq_curr(rq))
	{
		BUG_ON(atomic_read_acquire(&p->task.on_cpu) != 0);
		rq = move_task(rq, p, select_task_cpu(p));
	}
	activate_task(rq, p);
	rq_unlock(rq, flags);
	return 1;
}

int wake_up_process(process_t *p)
{
	return try_to_wake_up(p, PROCESS_BLOCKED);
}

/*
 * Linux kick_process(): @p runs on another CPU, maybe in user mode; make it
 * pass through the kernel to see what changed (a signal).
 */
void kick_process(process_t *p)
{
	unsigned int cpu = task_cpu(p);

	if (cpu != cpu_id() && atomic_read(&p->task.on_cpu))
		smp_send_reschedule(cpu);
}

/*
 * The band of the "prio" policy: default at nice 0, one band per five steps,
 * clamped to the bands it has; the lowest for SCHED_IDLE.
 */
static int prio_band(const process_t *p)
{
	int band = IR0_SCHED_PRIO_DEFAULT - p->sched_nice / 5;

	if (band < 0 || p->sched_policy == SCHED_IDLE)
		return 0;
	return band > IR0_SCHED_PRIO_MAX ? IR0_SCHED_PRIO_MAX : band;
}

void sched_fork(process_t *p, const process_t *parent)
{
	if (!p)
		return;
	p->sched_policy = SCHED_NORMAL;
	p->rt_priority = 0;
	p->sched_nice = 0;
	if (parent && !parent->sched_reset_on_fork)
	{
		p->sched_policy = parent->sched_policy;
		p->rt_priority = parent->rt_priority;
		p->sched_nice = parent->sched_nice;
	}
	else if (parent && parent->sched_nice > 0)
	{
		p->sched_nice = parent->sched_nice;
	}
	p->sched_reset_on_fork = 0;
	p->rt_slice = 0;
	p->rt_timeout = 0;
	p->sched_prio = prio_band(p);
	p->task.on_rq = 0;
	p->task.cpu = (uint16_t)cpu_id();
	process_set_sched_state(p, PROCESS_READY);
}

/*
 * Linux wake_up_new_task(): the first wake of a new task, on the least
 * loaded of its CPUs.
 */
void wake_up_new_task(process_t *p)
{
	unsigned long flags;
	struct rq *rq;

	if (!p)
		return;
	rq = task_rq_lock(p, &flags);
	if (process_is_alive(p) && !p->task.on_rq)
	{
		rq = move_task(rq, p, select_task_cpu(p));
		enqueue_task(rq, p);
		/* A CPU with something to run takes it in its turn. */
		if (rq_curr(rq) == rq->idle || rt_task(p))
			wakeup_preempt(rq, p);
	}
	rq_unlock(rq, flags);
}

/*
 * Linux sched_balance_newidle(): this CPU has nothing to run; take a waiting
 * task from the CPU with the most, a real-time one first. Returns 1 when one
 * was moved here.
 */
int sched_pull_task(void)
{
	unsigned int this_cpu = cpu_id();
	struct rq *busiest = NULL;
	unsigned long flags;
	int max_load = 1;	/* a CPU with one task is running it */
	process_t *p;
	unsigned int cpu;

	if (pull_rt_task(this_cpu))
		return 1;
	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		int load = atomic_read(&cpu_rq(cpu)->nr_queued);

		if (cpu != this_cpu && load > max_load)
		{
			busiest = cpu_rq(cpu);
			max_load = load;
		}
	}
	if (!busiest)
		return 0;
	flags = rq_lock(busiest);
	p = rt_pick_migratable(&busiest->rt, this_cpu);
	if (!p)
		p = policy_pick_migratable(busiest, this_cpu);
	if (p)
	{
		dequeue_task(busiest, p);
		busiest = move_task(busiest, p, this_cpu);
		activate_task(busiest, p);
	}
	rq_unlock(busiest, flags);
	return p != NULL;
}

/*
 * Linux set_cpus_allowed_ptr(). A queued task that waits moves at once; one
 * that runs on a CPU it lost leaves it in its next schedule(), which this
 * asks for.
 */
void set_cpus_allowed(process_t *p, uint64_t mask)
{
	unsigned long flags;
	struct rq *rq = task_rq_lock(p, &flags);

	p->cpu_affinity = mask;
	if (p->task.on_rq && !cpu_allowed(p, rq->cpu))
	{
		if (rq_curr(rq) == p)
		{
			resched_rq(rq);
		}
		else
		{
			dequeue_task(rq, p);
			rq = move_task(rq, p, select_task_cpu(p));
			activate_task(rq, p);
		}
	}
	rq_unlock(rq, flags);
}

void sched_set_policy(process_t *p, int policy, int rt_priority, int nice)
{
	unsigned long flags;
	struct rq *rq = task_rq_lock(p, &flags);
	int queued = p->task.on_rq;
	int before = p->rt_priority;
	int lowered = 0;

	/* Queue it again: the class, the weight and the band are of a queue. */
	if (queued)
		dequeue_task(rq, p);
	p->sched_policy = (uint8_t)policy;
	p->rt_priority = (uint8_t)rt_priority;
	p->rt_slice = 0;
	p->sched_nice = (int8_t)nice;
	p->sched_prio = prio_band(p);
	if (queued)
	{
		enqueue_task(rq, p);
		/* A lower priority puts it before its new equals (POSIX). */
		if (rt_task(p) && rt_priority < before)
		{
			rt_dequeue(&rq->rt, p);
			rt_enqueue(&rq->rt, p, 1);
		}
		/* One that runs may have others before it now. */
		if (rq_curr(rq) == p)
		{
			resched_rq(rq);
			lowered = rt_priority < before;
		}
		else if (rt_task(p))
		{
			wakeup_preempt(rq, p);
		}
	}
	rq_unlock(rq, flags);
	if (lowered)
		(void)pull_rt_task(rq->cpu);
}

void set_user_nice(process_t *p, int nice)
{
	/* A real-time task keeps its place; the nice is for when it is not. */
	if (rt_task(p))
		p->sched_nice = (int8_t)nice;
	else
		sched_set_policy(p, p->sched_policy, 0, nice);
}

void yield(void)
{
	struct rq *rq = this_rq();
	unsigned long flags = rq_lock(rq);
	process_t *curr = rq_curr(rq);

	if (curr && rt_task(curr) && curr->task.on_rq)
	{
		rt_dequeue(&rq->rt, curr);
		rt_enqueue(&rq->rt, curr, 0);
	}
	rq_unlock(rq, flags);
	schedule();
}

/*
 * @prev runs on @rq's CPU, this one, and leaves its queue. After a real-time
 * task, one that waits on another CPU may be the next: the lock is free while
 * it moves.
 */
static void dequeue_curr(struct rq *rq, process_t *prev)
{
	dequeue_task(rq, prev);
	if (!rt_task(prev))
		return;
	rq_unlock_masked(rq);
	(void)pull_rt_task(rq->cpu);
	(void)rq_lock(rq);
}

/*
 * Linux __schedule(). A task that is still BLOCKED under the rq lock goes to
 * sleep: it leaves its runqueue (deactivate_task()) and only a wake queues
 * it again. A wake that landed after the sleeper's condition test made it
 * READY already, so it stays queued and may be picked again: the wakeup is
 * not lost. The lock is held from the pick until the switch is over, so a
 * waker on any CPU finds the task queued, still running here, in which case
 * it queues it here again, or gone from this CPU.
 *
 * Called with IRQs on (PREEMPT_NONE syscalls, D10); returns with them on
 * (Linux raw_spin_rq_unlock_irq()). A caller on the interrupt return masks
 * them again itself.
 */
void schedule(void)
{
	process_t *prev;
	process_t *next;
	struct rq *rq;

	/*
	 * Linux schedule_debug(): the IRQ enable on the way out would open a
	 * held spinlock's section even when no switch happens.
	 */
	ir0_spin_assert_none_held();
	if (rcu_read_lock_held())
		panic("schedule: in an RCU reader");
	rq = this_rq();
	(void)rq_lock(rq);
	prev = rq_curr(rq);
	if (prev && prev->task.on_rq && prev->state == PROCESS_BLOCKED)
		dequeue_curr(rq, prev);
	/* Also one woken in between, with another affinity. */
	if (prev && prev->task.on_rq && !cpu_allowed(prev, rq->cpu) &&
	    (prev->cpu_affinity & cpu_online_mask()))
	{
		rq->push = prev;
		dequeue_curr(rq, prev);
	}
	next = pick_next_task(rq);
	if (next && next != prev)
	{
		context_switch(rq, next);
		return;
	}
	/*
	 * The boot code, its CPU's idle task, waits and nothing else runs here:
	 * halt until an interrupt. The lock goes with IRQs still masked, so the
	 * interrupt of a wake that follows ends the halt.
	 */
	if (next && next == rq->idle && next->state == PROCESS_BLOCKED)
	{
		rq_unlock_masked(rq);
		cpu_idle();
		return;
	}
	if (next)
	{
		process_set_sched_state(next, PROCESS_RUNNING);
		next->task.need_resched = 0;
	}
	rq_unlock_irq(rq);
}

void sched_tick(uint64_t ticks)
{
	struct ir0_cpu_local *cpu = cpu_local();
	struct rq *rq = this_rq();
	unsigned long flags = rq_lock(rq);
	process_t *curr = rq_curr(rq);
	int over = 0;
	int rt = 0;

	if (curr && curr != rq->idle && ticks)
	{
		rt = rt_task(curr) && curr->task.on_rq;
		if (rt)
		{
			over = rt_tick(&rq->rt, curr, ticks);
		}
		else
		{
			cpu->quantum_ticks += (unsigned int)ticks;
			over = cpu->quantum_ticks >= SCHED_QUANTUM_TICKS;
			if (over)
				cpu->quantum_ticks = 0;
			/* A new period: those that had used their share go on. */
			if (atomic_read(&rq->rt.highest) &&
			    !rt_throttled(&rq->rt, clock_get_tick_count()))
				over = 1;
		}
	}
	if (over)
		resched_rq(rq);
	rq_unlock(rq, flags);
	if (rt)
		rt_watchdog(curr, ticks);
}

int sched_selftest(void)
{
	return rt_selftest() != 0 ? -1 : policy_selftest();
}

int sched_take_resched(void)
{
	process_t *curr = process_get_current();
	struct rq *rq = this_rq();
	unsigned long flags;
	int take = 0;

	/*
	 * Before this CPU's scheduler runs a first task, the code running
	 * (boot, the kernel test suite on its stack) is no task a switch can
	 * come back to: a yield would abandon it, so there is none
	 * (clock_sleep() and completion waits do the same).
	 */
	if (!curr || curr->state == PROCESS_BLOCKED ||
	    !cpu_local()->sched_has_running_context)
		return 0;
	flags = rq_lock(rq);
	/*
	 * Another task can run when the policy holds one besides @curr: the
	 * running task stays queued, the idle task never is. A task that may
	 * not stay on this CPU leaves it even for idle.
	 */
	if (rq_nr_runnable(rq) > (curr->task.on_rq ? 1 : 0) ||
	    !cpu_allowed(curr, rq->cpu))
	{
		take = curr->task.need_resched;
		curr->task.need_resched = 0;
	}
	rq_unlock(rq, flags);
	return take;
}

int cond_resched(void)
{
	if (!sched_take_resched())
		return 0;
	schedule();
	return 1;
}

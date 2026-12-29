/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: update.c
 * Description: Grace periods and callbacks of RCU (Linux kernel/rcu/).
 */

#include <ir0/rcupdate.h>
#include <ir0/completion.h>
#include <ir0/cpu.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/oops.h>
#include <ir0/smp.h>
#include <ir0/spinlock.h>

/* Callbacks of one tick, or a part of those that wait if they are many. */
#define RCU_BATCH 128UL
#define RCU_BATCH_SHIFT 4
/* A func below it is where in its object the head is: kfree_rcu(). */
#define RCU_KFREE_OFFSET 4096UL

/*
 * A grace period ends when each CPU took a tick out of any reader since it
 * began. Every CPU has a periodic tick, the idle ones too, and the kernel is
 * not preempted: a reader is on its CPU from beginning to end, and nothing
 * else has to be told about it (Linux needs its idle and nohz states here).
 *
 * @started and @completed are numbers of grace periods; one is under way when
 * they differ, and @pending has the CPUs it waits for. rcu_lock guards all of
 * it. Its acquire and release also order the memory: who removed something
 * did so before the start, a CPU reports after its readers' last load.
 */
static struct
{
	uint64_t started;
	atomic64_t completed;
	uint64_t wanted;
	atomic64_t pending;
} rcu_state;
static ir0_spinlock_t rcu_lock = IR0_SPINLOCK_INIT(IR0_LOCK_RCU);

struct rcu_list
{
	struct rcu_head *first;
	struct rcu_head *last;
	unsigned long len;
};

/*
 * The callbacks of a CPU, which alone touches them, with interrupts off:
 * new ones, those that wait for the end of @gp, and those that can run.
 */
struct rcu_data
{
	struct rcu_list next;
	struct rcu_list wait;
	struct rcu_list done;
	uint64_t gp;
};

static struct rcu_data rcu_data[NR_CPUS];

static void rcu_list_add(struct rcu_list *list, struct rcu_head *head)
{
	head->next = NULL;
	if (list->last)
		list->last->next = head;
	else
		list->first = head;
	list->last = head;
	list->len++;
}

/* All of @from goes to the end of @to. */
static void rcu_list_splice(struct rcu_list *to, struct rcu_list *from)
{
	if (!from->first)
		return;
	if (to->last)
		to->last->next = from->first;
	else
		to->first = from->first;
	to->last = from->last;
	to->len += from->len;
	*from = (struct rcu_list){ 0 };
}

/* rcu_lock held, no grace period under way. */
static void rcu_start_gp(void)
{
	rcu_state.started++;
	atomic64_set(&rcu_state.pending, (int64_t)cpu_online_mask());
}

/* The first grace period that begins from now on, which will take place. */
static uint64_t rcu_request_gp(void)
{
	unsigned long flags = ir0_spin_lock_irqsave(&rcu_lock);
	uint64_t gp = rcu_state.started + 1;

	if (rcu_state.started == (uint64_t)atomic64_read(&rcu_state.completed))
		rcu_start_gp();
	else
		rcu_state.wanted = gp;
	ir0_spin_unlock_irqrestore(&rcu_lock, flags);
	return gp;
}

/* This CPU has no reader. One that went offline has none either. */
static void rcu_report_qs(void)
{
	uint64_t gone = 1ULL << cpu_id() | ~cpu_online_mask();
	unsigned long flags;
	uint64_t left;

	if (!((uint64_t)atomic64_read(&rcu_state.pending) & gone))
		return;
	flags = ir0_spin_lock_irqsave(&rcu_lock);
	left = (uint64_t)atomic64_read(&rcu_state.pending);
	if (left)
	{
		left &= ~gone;
		atomic64_set(&rcu_state.pending, (int64_t)left);
		if (!left)
		{
			atomic64_set_release(&rcu_state.completed,
					     (int64_t)rcu_state.started);
			if (rcu_state.wanted > rcu_state.started)
				rcu_start_gp();
		}
	}
	ir0_spin_unlock_irqrestore(&rcu_lock, flags);
}

/* Linux rcu_do_batch(). */
static void rcu_run_done(struct rcu_data *rdp)
{
	unsigned long n = rdp->done.len >> RCU_BATCH_SHIFT;

	for (n = n > RCU_BATCH ? n : RCU_BATCH; n && rdp->done.first; n--)
	{
		struct rcu_head *head = rdp->done.first;

		rdp->done.first = head->next;
		if (!head->next)
			rdp->done.last = NULL;
		rdp->done.len--;
		if ((uintptr_t)head->func < RCU_KFREE_OFFSET)
			kfree((char *)head - (uintptr_t)head->func);
		else
			head->func(head);
	}
}

void rcu_tick(void)
{
	struct rcu_data *rdp = &rcu_data[cpu_id()];

	if (!rcu_read_lock_held())
		rcu_report_qs();
	if (rdp->wait.first &&
	    (uint64_t)atomic64_read_acquire(&rcu_state.completed) >= rdp->gp)
		rcu_list_splice(&rdp->done, &rdp->wait);
	if (!rdp->wait.first && rdp->next.first)
	{
		rcu_list_splice(&rdp->wait, &rdp->next);
		rdp->gp = rcu_request_gp();
	}
	rcu_run_done(rdp);
}

void call_rcu(struct rcu_head *head, void (*func)(struct rcu_head *head))
{
	unsigned long flags = irq_save();

	head->func = func;
	rcu_list_add(&rcu_data[cpu_id()].next, head);
	irq_restore(flags);
}

struct rcu_synchronize
{
	struct rcu_head head;	/* first: wakeme_after_rcu() gets this one */
	struct completion done;
};

static void wakeme_after_rcu(struct rcu_head *head)
{
	complete(&((struct rcu_synchronize *)head)->done);
}

void synchronize_rcu(void)
{
	struct rcu_synchronize rs;

	if (rcu_read_lock_held())
		panic("synchronize_rcu: in a reader, which it would wait for");
	/* The only CPU runs this, so no reader. During boot there is no tick. */
	if (cpu_online_mask() == 1ULL << cpu_id())
		return;
	init_completion(&rs.done);
	call_rcu(&rs.head, wakeme_after_rcu);
	wait_for_completion(&rs.done);
}

struct rcu_barrier_wait
{
	struct rcu_head heads[NR_CPUS];
	atomic_t left;
	struct completion done;
};

static struct rcu_barrier_wait rcu_barrier_wait;
static DEFINE_MUTEX(rcu_barrier_mutex);

static void rcu_barrier_callback(struct rcu_head *head)
{
	(void)head;
	if (atomic_add_return(-1, &rcu_barrier_wait.left) == 0)
		complete(&rcu_barrier_wait.done);
}

/* The callbacks of a CPU run in order: this one after those there are. */
static void rcu_barrier_queue(void *unused)
{
	(void)unused;
	atomic_add(1, &rcu_barrier_wait.left);
	call_rcu(&rcu_barrier_wait.heads[cpu_id()], rcu_barrier_callback);
}

/* The callbacks of the only CPU, which has no reader: they need not wait. */
static void rcu_run_all(void)
{
	struct rcu_data *rdp = &rcu_data[cpu_id()];
	unsigned long flags = irq_save();

	rcu_list_splice(&rdp->done, &rdp->wait);
	rcu_list_splice(&rdp->done, &rdp->next);
	while (rdp->done.first)
	{
		rcu_run_done(rdp);
		rcu_list_splice(&rdp->done, &rdp->next);
	}
	irq_restore(flags);
}

void rcu_barrier(void)
{
	unsigned long flags;

	if (rcu_read_lock_held())
		panic("rcu_barrier: in a reader, which it would wait for");
	if (cpu_online_mask() == 1ULL << cpu_id())
	{
		rcu_run_all();
		return;
	}
	mutex_lock(&rcu_barrier_mutex);
	/* Dropped below, once every CPU has its callback. */
	atomic_set(&rcu_barrier_wait.left, 1);
	init_completion(&rcu_barrier_wait.done);
	smp_call_function_many(cpu_online_mask() & ~(1ULL << cpu_id()),
			       rcu_barrier_queue, NULL, 1);
	flags = irq_save();
	rcu_barrier_queue(NULL);
	irq_restore(flags);
	rcu_barrier_callback(NULL);
	wait_for_completion(&rcu_barrier_wait.done);
	mutex_unlock(&rcu_barrier_mutex);
}

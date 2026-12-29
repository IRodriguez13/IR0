/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: lifetime.c
 * Description: process_t lifetime: usage references; a dead task released
 *              by its last switch-out, or by the reaper if it ended
 *              off-CPU.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "process_internal.h"
#include <ir0/atomic.h>
#include <ir0/clock_wait.h>

/*
 * Tasks ended while not running (TASK_DEAD_OFF_CPU) whose scheduler
 * reference is still held, under the registry lock. The reaper releases
 * each once it is off every CPU and runqueue (smp-scheduler-design.md D6).
 * A task that ends itself never joins it: its own switch-out releases it.
 */
static process_t *dead_tasks;

/*
 * Readers take no lock and may see a mix of two names, as in Linux; the last
 * byte is never anything but the end.
 */
void set_task_comm(process_t *p, const char *name)
{
	strncpy(p->comm, name, sizeof(p->comm) - 1);
}

process_t *alloc_task_struct(void)
{
	process_t *p = kmalloc(sizeof(*p));

	if (!p)
		return NULL;
	memset(p, 0, sizeof(*p));
	p->alloc_lock = (ir0_spinlock_t)IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_OUTER);
	refcount_set(&p->usage, 1);
	init_waitqueue_head(&p->wait_pidfd);
	ir0_clock_wait_init(p);
	return p;
}

process_t *find_get_task_by_vpid(pid_t pid)
{
	uint64_t irq_flags = process_registry_lock();
	process_t *proc = find_task_by_vpid(pid);

	if (proc)
		get_task_struct(proc);
	process_registry_unlock(irq_flags);
	return proc;
}

process_t *find_get_task_by_pid(pid_t pid)
{
	uint64_t irq_flags = process_registry_lock();
	process_t *proc = find_task_by_pid(pid);

	if (proc)
		get_task_struct(proc);
	process_registry_unlock(irq_flags);
	return proc;
}

process_t *find_get_next_task(pid_t pid)
{
	uint64_t irq_flags = process_registry_lock();
	process_t *best = NULL;
	process_t *p;

	for (p = process_list; p; p = p->next)
	{
		if (p->task.pid > pid &&
		    (!best || p->task.pid < best->task.pid))
			best = p;
	}
	if (best)
		get_task_struct(best);
	process_registry_unlock(irq_flags);
	return best;
}

void put_task_struct(process_t *p)
{
	if (!p || !refcount_dec_and_test(&p->usage))
		return;
	process_destroy(p);
	kfree(p);
}

/*
 * Linux put_task_stack(): free the stack @p runs on in the kernel, which a
 * kernel thread runs on too. Idempotent.
 */
void put_task_stack(process_t *p)
{
	process_kernel_stack_free(p);
}

void put_task_dead(process_t *p)
{
	put_task_stack(p);
	put_task_struct(p);
}

void process_task_dead(process_t *p)
{
	if (p->task_dead)
		return;
	if (p == process_get_current())
	{
		p->task_dead = TASK_DEAD_EXITED;
		return;
	}
	p->task_dead = TASK_DEAD_OFF_CPU;
	p->dead_next = dead_tasks;
	dead_tasks = p;
}

void process_release_dead_off_cpu(void)
{
	process_t *list;
	process_t *keep = NULL;
	process_t *next;
	uint64_t irq_flags;

	irq_flags = process_registry_lock();
	list = dead_tasks;
	dead_tasks = NULL;
	process_registry_unlock(irq_flags);
	for (; list; list = next)
	{
		next = list->dead_next;
		/* Still on a CPU or a runqueue: the next reap tries again. */
		if (atomic_read_acquire(&list->task.on_cpu) || list->task.on_rq)
		{
			list->dead_next = keep;
			keep = list;
			continue;
		}
		list->dead_next = NULL;
		put_task_dead(list);
	}
	if (!keep)
		return;
	irq_flags = process_registry_lock();
	for (list = keep; list->dead_next; list = list->dead_next)
		;
	list->dead_next = dead_tasks;
	dead_tasks = keep;
	process_registry_unlock(irq_flags);
}

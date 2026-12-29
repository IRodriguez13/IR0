/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: rcupdate.h
 * Description: Read-copy-update (Linux <linux/rcupdate.h>): readers that
 *              write nothing another CPU reads, and memory freed once no
 *              reader can have it.
 */

#pragma once

#include <ir0/atomic.h>
#include <ir0/percpu.h>
#include <stddef.h>

struct rcu_head
{
	struct rcu_head *next;
	void (*func)(struct rcu_head *head);
};

/*
 * What is reached with rcu_dereference() between these stays allocated. The
 * task may neither sleep nor go to user mode in between: schedule() panics.
 * They nest. For tasks, and for interrupt handlers, which finish before their
 * CPU takes a tick.
 */
static inline void rcu_read_lock(void)
{
	cpu_local()->rcu_nesting++;
	barrier();
}

static inline void rcu_read_unlock(void)
{
	barrier();
	cpu_local()->rcu_nesting--;
}

/* A pointer that others replace while readers follow it. */
#define rcu_dereference(p)		READ_ONCE(p)
#define rcu_assign_pointer(p, v)	smp_store_release(&(p), (v))

/* Nonzero between them. */
static inline int rcu_read_lock_held(void)
{
	return cpu_local()->rcu_nesting != 0;
}

/*
 * @func(@head) once every reader of now has ended: what @head is in was made
 * unreachable before. It runs in the timer interrupt of this CPU, so it may
 * free memory and wake tasks, not sleep. For any context.
 */
void call_rcu(struct rcu_head *head, void (*func)(struct rcu_head *head));
/*
 * kfree(@p) then; @member is its struct rcu_head, in its first page (Linux
 * kfree_rcu()).
 */
#define kfree_rcu(p, member)						\
	call_rcu(&(p)->member, (void (*)(struct rcu_head *))		\
				(uintptr_t)offsetof(__typeof__(*(p)), member))
/* Sleep until every reader of now has ended. */
void synchronize_rcu(void);
/*
 * Sleep until the callbacks queued before now, on any CPU, have run (Linux
 * rcu_barrier()): what they free is free.
 */
void rcu_barrier(void);

/* The tick of this CPU, with interrupts off. */
void rcu_tick(void);

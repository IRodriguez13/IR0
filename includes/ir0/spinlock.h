/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: spinlock.h
 * Description: UP spinlock facade (irq-save); SMP backend later.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/cpu.h>
#include <config.h>

#include <ir0/atomic.h>

/*
 * Every build masks IRQs for the critical section. An SMP build
 * (CONFIG_SMP) also takes a ticket lock, so the lock owner is a CPU:
 * tickets are served in order, so no CPU starves (Linux ticket spinlock).
 * The ticket code compiles on UP too and is skipped by a constant test.
 */

/*
 * Lock order (smp-scheduler-design.md D8), outermost first. A path may skip
 * levels, never go back up: taking a lock whose level is lower than or
 * equal to one already held is a violation. Level 2 is split where
 * subsystem locks nest (2a outer, 2b everything else, 2c a leaf taken under
 * a 2b lock); level 7 orders heap_lock before pmm_lock. The numbers keep
 * gaps for later splits.
 */
enum ir0_lock_level
{
	/* 0 is a lock without IR0_SPINLOCK_INIT() */
	IR0_LOCK_REGISTRY = 10,		/* 1: process_registry */
	IR0_LOCK_SUBSYS_OUTER = 20,	/* 2a: holds another level-2 lock */
	IR0_LOCK_SUBSYS = 21,		/* 2b: subsystem object locks */
	IR0_LOCK_SUBSYS_INNER = 22,	/* 2c: leaf taken under a 2b lock */
	IR0_LOCK_SUBSYS_LEAF = 23,	/* 2d: leaf taken under a 2c lock */
	IR0_LOCK_WAITQUEUE = 30,	/* 3: wait-queue lock */
	IR0_LOCK_EPOLL = 35,		/* 3b: an epoll's ready list and queue, taken
					 * under a watched file's queue lock */
	IR0_LOCK_PI = 40,		/* 4: p->pi_lock */
	IR0_LOCK_RQ = 50,		/* 5: rq->lock */
	IR0_LOCK_RECLAIM = 60,		/* 6: swap_area_lock, reclaimer_lock */
	IR0_LOCK_HEAP = 70,		/* 7: heap_lock */
	IR0_LOCK_PMM_PCP = 71,		/* 7: a CPU's free frames, the page-table cache */
	IR0_LOCK_PMM = 72,		/* 7: pmm_lock */
	IR0_LOCK_TIMER = 73,		/* 7: the timer queue, a leaf */
	IR0_LOCK_RCU = 74,		/* 7: the grace periods, a leaf the tick takes */
	IR0_LOCK_TIMEKEEPING = 75,	/* 7: the timekeeper, a leaf the tick takes */
	IR0_LOCK_RANDOM = 77,		/* 7: the random pool, a leaf */
	IR0_LOCK_CONSOLE = 80,		/* 8: klog_console_lock */
	IR0_LOCK_VT = 82,		/* 8: vt_lock, the virtual consoles */
	IR0_LOCK_FB_DAMAGE = 85,	/* 8: a screen's damage, a leaf fbcon takes */
};

/*
 * One lock object per protected structure, so an SMP backend has something
 * to spin on. On UP the IRQ state lives with the holder (Linux
 * spin_lock_irqsave), so the lock works from IRQ context. Every lock is
 * defined with IR0_SPINLOCK_INIT(level).
 */
typedef struct ir0_spinlock
{
	enum ir0_lock_level level;
	atomic_t next;		/* ticket the next CPU to ask will draw */
	atomic_t owner;		/* ticket that holds the lock now */
} ir0_spinlock_t;

#define IR0_SPINLOCK_INIT(lvl) \
	{ .level = (lvl), .next = ATOMIC_INIT(0), .owner = ATOMIC_INIT(0) }

/*
 * Draw a ticket and spin until it is served. The acquire load orders the
 * critical section after the previous owner's release store. Counters wrap
 * through unsigned arithmetic; only equality is ever tested.
 */
static inline void ticket_spin_lock(ir0_spinlock_t *lock)
{
	int ticket = atomic_fetch_add(1, &lock->next);

	(void)atomic_cond_read_acquire(&lock->owner, VAL == ticket);
}

/* Only the owner writes owner, so a plain read before the release store. */
static inline void ticket_spin_unlock(ir0_spinlock_t *lock)
{
	unsigned int served = (unsigned int)atomic_read(&lock->owner) + 1U;

	atomic_set_release(&lock->owner, (int)served);
}

static inline int ticket_spin_is_locked(const ir0_spinlock_t *lock)
{
	return atomic_read(&lock->owner) != atomic_read(&lock->next);
}

/*
 * Lock-order checker (CONFIG_DEBUG_LOCK_ORDER, Linux lockdep-lite), in
 * kernel/locking/spinlock.c. It keeps the stack of locks held on this CPU
 * (per CPU, in struct ir0_cpu_local). An acquisition whose level
 * is not above every held one, or a context switch with a lock held, is a
 * violation: it is counted in ir0_spin_violations. Unless a test announced
 * it in ir0_spin_expected_violations first, the first one prints a
 * "WARNING: lock order violation" report and turns the checker off, as
 * Linux lockdep does; the kernel keeps running and the runners fail.
 */
extern unsigned long ir0_spin_violations;
extern unsigned int ir0_spin_expected_violations;

void ir0_lock_acquire(const ir0_spinlock_t *lock);
void ir0_lock_release(const ir0_spinlock_t *lock);
unsigned int ir0_spin_held(void);

static inline unsigned long ir0_spin_lock_irqsave(ir0_spinlock_t *lock)
{
	unsigned long flags;

	flags = irq_save();
	/* Check the order before spinning: an inversion is reported, not hung. */
	if (DEBUG_LOCK_ORDER)
		ir0_lock_acquire(lock);
	if (CONFIG_SMP)
		ticket_spin_lock(lock);
	return flags;
}

static inline void ir0_spin_unlock_irqrestore(ir0_spinlock_t *lock,
					      unsigned long flags)
{
	if (CONFIG_SMP)
		ticket_spin_unlock(lock);
	if (DEBUG_LOCK_ORDER)
		ir0_lock_release(lock);
	irq_restore(flags);
}

/*
 * Linux schedule_debug(): no spinlock may be held across a context switch.
 * The rq lock that the switch hands over (D1) is not an ir0_spinlock_t yet.
 */
void ir0_spin_assert_none_held(void);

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

/*
 * UP (default): mask IRQs for the critical section.
 *
 * SMP (future): a per-lock word taken with test_and_set_bit_lock() and
 * released with clear_bit_unlock() from <ir0/atomic.h>; not wired yet.
 */
#if defined(CONFIG_SMP) && CONFIG_SMP
#error "ir0_spinlock: SMP backend not implemented — use UP build for now"
#endif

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
	IR0_LOCK_BIG = 0,		/* 0: big kernel lock (reserved, S3) */
	IR0_LOCK_REGISTRY = 10,		/* 1: process_registry */
	IR0_LOCK_SUBSYS_OUTER = 20,	/* 2a: holds another level-2 lock */
	IR0_LOCK_SUBSYS = 21,		/* 2b: subsystem object locks */
	IR0_LOCK_SUBSYS_INNER = 22,	/* 2c: leaf taken under a 2b lock */
	IR0_LOCK_WAITQUEUE = 30,	/* 3: wait-queue lock */
	IR0_LOCK_PI = 40,		/* 4: p->pi_lock */
	IR0_LOCK_RQ = 50,		/* 5: rq->lock */
	IR0_LOCK_RECLAIM = 60,		/* 6: swap_area_lock, reclaimer_lock */
	IR0_LOCK_HEAP = 70,		/* 7: heap_lock */
	IR0_LOCK_PMM = 71,		/* 7: pmm_lock, the innermost leaf */
};

/*
 * One lock object per protected structure, so an SMP backend has something
 * to spin on. On UP the IRQ state lives with the holder (Linux
 * spin_lock_irqsave), so the lock works from IRQ context. Every lock is
 * defined with IR0_SPINLOCK_INIT(level).
 */
typedef struct
{
	enum ir0_lock_level level;
} ir0_spinlock_t;

#define IR0_SPINLOCK_INIT(lvl) { .level = (lvl) }

/*
 * Lock-order checker (CONFIG_DEBUG_LOCK_ORDER, Linux lockdep-lite), in
 * kernel/locking/spinlock.c. It keeps the stack of locks held on this CPU
 * (one CPU today, per-CPU with the SMP backend). An acquisition whose level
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
	if (DEBUG_LOCK_ORDER)
		ir0_lock_acquire(lock);
	return flags;
}

static inline void ir0_spin_unlock_irqrestore(ir0_spinlock_t *lock,
					      unsigned long flags)
{
	if (DEBUG_LOCK_ORDER)
		ir0_lock_release(lock);
	irq_restore(flags);
}

/*
 * Linux schedule_debug(): no spinlock may be held across a context switch.
 * The rq lock that the switch hands over (D1) is not an ir0_spinlock_t yet.
 */
void ir0_spin_assert_none_held(void);

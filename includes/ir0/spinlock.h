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
 * One lock object per protected structure, so an SMP backend has something
 * to spin on. On UP the IRQ state lives with the holder (Linux
 * spin_lock_irqsave), so the lock works from IRQ context.
 *
 * depth counts the holders. A real spinlock deadlocks when its holder takes
 * it again, so a second acquisition is counted in ir0_spin_violations
 * instead of being silently allowed. ir0_spin_held counts the locks held
 * right now (one CPU); ir0_spin_assert_none_held() lets the outermost lock
 * of the order (smp-scheduler-design.md D8) count a caller that already
 * holds another. Both are counters, not panics: the lock-order checker
 * makes them fatal.
 */
typedef struct
{
	unsigned int depth;
} ir0_spinlock_t;

/* kernel/locking/spinlock.c */
extern unsigned long ir0_spin_violations;
extern unsigned int ir0_spin_held;

static inline unsigned long ir0_spin_lock_irqsave(ir0_spinlock_t *lock)
{
	unsigned long flags;

	flags = irq_save();
	if (lock->depth)
		ir0_spin_violations++;
	lock->depth++;
	ir0_spin_held++;
	return flags;
}

static inline void ir0_spin_unlock_irqrestore(ir0_spinlock_t *lock,
					      unsigned long flags)
{
	lock->depth--;
	ir0_spin_held--;
	irq_restore(flags);
}

/* Call before taking the outermost lock of the order. */
static inline void ir0_spin_assert_none_held(void)
{
	if (ir0_spin_held)
		ir0_spin_violations++;
}

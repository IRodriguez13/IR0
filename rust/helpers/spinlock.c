/* SPDX-License-Identifier: GPL-3.0-only */
/* The spinlock calls are inline in C; Rust reaches them through these. */

#include <ir0/rust_helpers.h>
#include <ir0/spinlock.h>

unsigned long ir0_rust_spin_lock_irqsave(struct ir0_spinlock *lock)
{
	return ir0_spin_lock_irqsave(lock);
}

void ir0_rust_spin_unlock_irqrestore(struct ir0_spinlock *lock,
				     unsigned long flags)
{
	ir0_spin_unlock_irqrestore(lock, flags);
}

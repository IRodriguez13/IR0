/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Lock accounting shared by every ir0_spinlock_t (<ir0/spinlock.h>): one
 * CPU today, per-CPU when the SMP backend lands.
 */

#include <ir0/spinlock.h>

unsigned long ir0_spin_violations;
unsigned int ir0_spin_held;

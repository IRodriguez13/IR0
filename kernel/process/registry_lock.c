/* SPDX-License-Identifier: GPL-3.0-only */
/* Ownership boundary for the global PID/process registry. */

#include "process_internal.h"
#include <ir0/spinlock.h>

#if defined(CONFIG_SMP) && CONFIG_SMP
#error "process registry: SMP lock backend not implemented"
#endif

/*
 * Linux tasklist_lock: level 1 of the lock order (smp-scheduler-design.md
 * D8), so no other lock may be held when it is taken.
 */
static ir0_spinlock_t process_registry;

uint64_t process_registry_lock(void)
{
	ir0_spin_assert_none_held();
	return (uint64_t)ir0_spin_lock_irqsave(&process_registry);
}

void process_registry_unlock(uint64_t irq_flags)
{
	ir0_spin_unlock_irqrestore(&process_registry, (unsigned long)irq_flags);
}

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: owner.h
 * Description: The task that has a sleeping lock (mutex.c, rwsem.c).
 */

#pragma once

#include <ir0/atomic.h>
#include <ir0/cpu.h>
#include <ir0/percpu.h>
#include <ir0/process.h>

/* The owner while the boot CPU runs before the first task exists. */
#define LOCK_OWNER_BOOT 1

static inline int64_t lock_self(void)
{
	process_t *curr = process_get_current();

	return curr ? (int64_t)(uintptr_t)curr : LOCK_OWNER_BOOT;
}

/*
 * Is @owner running on another CPU? The tasks are compared, never read: the
 * owner may have let go and be gone by now.
 */
static inline int lock_owner_running(int64_t owner)
{
	unsigned int cpu;

	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		const struct ir0_cpu_local *local;

		if (!cpu_is_online(cpu) || cpu == cpu_id())
			continue;
		local = cpu_local_by_id(cpu);
		if (local->current_task &&
		    (int64_t)(uintptr_t)task_to_process(local->current_task) == owner)
			return 1;
	}
	return 0;
}

/*
 * Wait while a running task has the lock whose owner is in @owner. 1 when
 * nobody has it; 0 to sleep, as the owner does or because this CPU is wanted
 * for another task (Linux mutex_spin_on_owner(), rwsem_spin_on_owner()).
 */
static inline int lock_spin_on_owner(atomic64_t *owner)
{
	const process_t *curr = process_get_current();

	if (!CONFIG_SMP || !curr)
		return 0;
	return atomic64_cond_read_acquire(owner, !VAL ||
					  curr->task.need_resched ||
					  !lock_owner_running(VAL)) == 0;
}

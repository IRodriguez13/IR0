/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: percpu_counter.c
 * Description: A count that many CPUs change and few read.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/cpu.h>
#include <ir0/percpu_counter.h>

void percpu_counter_add(struct percpu_counter *c, int32_t amount)
{
	unsigned long flags = irq_save();
	int32_t *mine = &c->cpu[cpu_id()].n;
	int32_t n = *mine + amount;

	if (n >= PERCPU_COUNTER_BATCH || n <= -PERCPU_COUNTER_BATCH)
	{
		atomic64_add(n, &c->count);
		n = 0;
	}
	WRITE_ONCE(*mine, n);
	irq_restore(flags);
}

int64_t percpu_counter_read_positive(const struct percpu_counter *c)
{
	int64_t n = atomic64_read(&c->count);

	return n > 0 ? n : 0;
}

int64_t percpu_counter_sum_positive(const struct percpu_counter *c)
{
	int64_t n = atomic64_read(&c->count);
	unsigned int cpu;

	for (cpu = 0; cpu < NR_CPUS; cpu++)
		n += READ_ONCE(c->cpu[cpu].n);
	return n > 0 ? n : 0;
}

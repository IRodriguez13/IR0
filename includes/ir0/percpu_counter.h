/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: percpu_counter.h
 * Description: A count that many CPUs change and few read (Linux percpu_counter.h).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <config.h>
#include <ir0/atomic.h>
#include <stdint.h>

/* A CPU keeps less than this of the count to itself. */
#define PERCPU_COUNTER_BATCH 32

struct percpu_counter
{
	atomic64_t count;
	struct
	{
		int32_t n;
	} __attribute__((aligned(64))) cpu[NR_CPUS];
};

void percpu_counter_add(struct percpu_counter *c, int32_t amount);
/* Fast, and PERCPU_COUNTER_BATCH wrong for each CPU at most. Not negative. */
int64_t percpu_counter_read_positive(const struct percpu_counter *c);
/* What all the CPUs have. Not negative. */
int64_t percpu_counter_sum_positive(const struct percpu_counter *c);

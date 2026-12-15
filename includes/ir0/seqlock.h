/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: seqlock.h
 * Description: Sequence counters (Linux seqcount_t)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/atomic.h>

/*
 * A writer makes the count odd while it updates the data it guards and even
 * again after; a reader that saw an odd count, or a different count after
 * reading, saw a partial update and reads again. Readers never block the
 * writer, so a reader may run in any context, an interrupt included.
 * Writers must exclude each other by other means (a lock, one CPU).
 */
typedef struct
{
	atomic_t sequence;
} seqcount_t;

#define SEQCNT_ZERO	{ ATOMIC_INIT(0) }

static inline unsigned int read_seqcount_begin(const seqcount_t *s)
{
	return (unsigned int)atomic_cond_read_acquire(&s->sequence,
						      !(VAL & 1));
}

static inline int read_seqcount_retry(const seqcount_t *s, unsigned int start)
{
	smp_rmb();
	return (unsigned int)atomic_read(&s->sequence) != start;
}

static inline void write_seqcount_begin(seqcount_t *s)
{
	atomic_set(&s->sequence, atomic_read(&s->sequence) + 1);
	smp_wmb();
}

static inline void write_seqcount_end(seqcount_t *s)
{
	smp_wmb();
	atomic_set(&s->sequence, atomic_read(&s->sequence) + 1);
}

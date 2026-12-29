/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: refcount.h
 * Description: Reference counter of a shared object (Linux <linux/refcount.h>
 *              subset) on top of <ir0/atomic.h>.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/atomic.h>
#include <ir0/oops.h>
#include <stdbool.h>

/*
 * An atomic count needs no lock, so a shared object (files_struct,
 * mm_struct, sighand_struct) takes no place in the lock order
 * (smp-scheduler-design.md D8). The last refcount_dec_and_test() frees the
 * object; dropping a reference that is not there is a use-after-free and
 * panics.
 */
typedef struct
{
	atomic_t refs;
} refcount_t;

static inline void refcount_set(refcount_t *r, int n)
{
	atomic_set(&r->refs, n);
}

static inline int refcount_read(const refcount_t *r)
{
	return atomic_read(&r->refs);
}

/* What the others did before they dropped theirs is seen. */
static inline int refcount_read_acquire(const refcount_t *r)
{
	return atomic_read_acquire(&r->refs);
}

static inline void refcount_inc(refcount_t *r)
{
	atomic_add(1, &r->refs);
}

/*
 * Take a reference unless the last one is gone (Linux
 * refcount_inc_not_zero()): false for an object on its way out.
 */
static inline bool refcount_inc_not_zero(refcount_t *r)
{
	int refs = atomic_read(&r->refs);

	while (refs > 0)
	{
		int seen = atomic_cmpxchg(&r->refs, refs, refs + 1);

		if (seen == refs)
			return true;
		refs = seen;
	}
	return false;
}

/*
 * Drop the only reference (Linux refcount_dec_if_one()): false when there are
 * more. Nobody can take one after.
 */
static inline bool refcount_dec_if_one(refcount_t *r)
{
	return atomic_cmpxchg(&r->refs, 1, 0) == 1;
}

/*
 * Drop a reference that is not the last one (Linux refcount_dec_not_one()):
 * false, and nothing dropped, when it is.
 */
static inline bool refcount_dec_not_one(refcount_t *r)
{
	int refs = atomic_read(&r->refs);

	while (refs > 1)
	{
		int seen = atomic_cmpxchg(&r->refs, refs, refs - 1);

		if (seen == refs)
			return true;
		refs = seen;
	}
	return false;
}

/* Fully ordered; true when this call dropped the last reference. */
static inline bool refcount_dec_and_test(refcount_t *r)
{
	int refs;

	refs = atomic_add_return(-1, &r->refs);
	if (refs < 0)
		panic("refcount_t: underflow; use-after-free");
	return refs == 0;
}

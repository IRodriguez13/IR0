/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: errseq.c
 * Description: Errors with a counter (Linux lib/errseq.c).
 */

#include <ir0/errseq.h>
#include <ir0/atomic.h>

/* The errno, a bit for "somebody was told", and the counter above it. */
#define ERRNO_MASK	0xfffU
#define ERRSEQ_SEEN	0x1000U
#define ERRSEQ_CTR_INC	0x2000U

void errseq_set(errseq_t *eseq, int err)
{
	errseq_t old = READ_ONCE(*eseq);

	if (err >= 0 || (uint32_t)-err > ERRNO_MASK)
		return;
	for (;;)
	{
		errseq_t new = (old & ~(ERRNO_MASK | ERRSEQ_SEEN)) | (uint32_t)-err;
		errseq_t cur;

		/* An error nobody was told of yet is the same one for all. */
		if (old & ERRSEQ_SEEN)
			new += ERRSEQ_CTR_INC;
		if (new == old)
			return;
		cur = cmpxchg(eseq, old, new);
		if (cur == old || cur == new)
			return;
		old = cur;
	}
}

errseq_t errseq_sample(const errseq_t *eseq)
{
	errseq_t old = READ_ONCE(*eseq);

	return (old & ERRSEQ_SEEN) ? old : 0;
}

int errseq_check_and_advance(errseq_t *eseq, errseq_t *since)
{
	errseq_t old = READ_ONCE(*eseq);

	while (old != *since)
	{
		const errseq_t new = old | ERRSEQ_SEEN;

		/* @since only gets what was stored: see errseq_set(). */
		if (new != old)
		{
			const errseq_t cur = cmpxchg(eseq, old, new);

			if (cur != old)
			{
				old = cur;
				continue;
			}
		}
		*since = new;
		return -(int)(new & ERRNO_MASK);
	}
	return 0;
}

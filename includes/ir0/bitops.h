/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: bitops.h
 * Description: Bitmaps of unsigned long words, Linux include/linux/bitops.h
 *              names. __set_bit and __clear_bit are not atomic: the caller
 *              owns the bitmap (a device being set up, or under its lock).
 *              test_bit comes from <ir0/atomic.h>.
 */

#pragma once

#include <stddef.h>
#include <ir0/atomic.h>

#define BITS_PER_LONG		(8 * (int)sizeof(long))
#define BIT_WORD(nr)		((nr) / BITS_PER_LONG)
#define BIT_MASK(nr)		(1UL << ((nr) % BITS_PER_LONG))
#define BITS_TO_LONGS(nr)	(((nr) + BITS_PER_LONG - 1) / BITS_PER_LONG)

static inline void __set_bit(unsigned long nr, unsigned long *addr)
{
	addr[BIT_WORD(nr)] |= BIT_MASK(nr);
}

static inline void __clear_bit(unsigned long nr, unsigned long *addr)
{
	addr[BIT_WORD(nr)] &= ~BIT_MASK(nr);
}

/* The first bit of @size at @from or after of @addr ^ @invert; @size: none. */
static inline unsigned long __find_next_bit(const unsigned long *addr, unsigned long size,
					    unsigned long from, unsigned long invert)
{
	unsigned long word;
	unsigned long i;

	if (from >= size)
		return size;
	i = BIT_WORD(from);
	word = (addr[i] ^ invert) & (~0UL << (from % BITS_PER_LONG));
	while (!word)
	{
		if (++i * BITS_PER_LONG >= size)
			return size;
		word = addr[i] ^ invert;
	}
	from = i * BITS_PER_LONG + (unsigned long)__builtin_ctzl(word);
	return from < size ? from : size;
}

/* The first bit set, or clear, of @size at @from or after; @size: none. */
static inline unsigned long find_next_bit(const unsigned long *addr, unsigned long size,
					  unsigned long from)
{
	return __find_next_bit(addr, size, from, 0);
}

static inline unsigned long find_next_zero_bit(const unsigned long *addr, unsigned long size,
					       unsigned long from)
{
	return __find_next_bit(addr, size, from, ~0UL);
}

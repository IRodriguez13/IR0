/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: string.h
 * Description: Copy and fill of memory on x86-64.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* Below this the string instructions take longer to start than a loop. */
#define __MEM_REP_MIN 128

typedef uint64_t __attribute__((may_alias, aligned(1))) __mem_u64;

/*
 * Linux memcpy_orig: the processor moves whole lines with rep movsq, and
 * unaligned words cost next to nothing. The kernel always runs with the
 * direction flag clear.
 */
static inline void __memcpy(void *dest, const void *src, size_t num)
{
	unsigned char *d = dest;
	const unsigned char *s = src;

	if (num >= __MEM_REP_MIN)
	{
		size_t words = num / 8;

		__asm__ volatile("rep movsq" : "+D"(d), "+S"(s), "+c"(words)
				 : : "memory");
		num %= 8;
	}
	for (; num >= 8; num -= 8, d += 8, s += 8)
		*(__mem_u64 *)d = *(const __mem_u64 *)s;
	while (num-- > 0)
		*d++ = *s++;
}

static inline void __memset(void *ptr, unsigned char byte, size_t num)
{
	const uint64_t word = 0x0101010101010101ULL * byte;
	unsigned char *p = ptr;

	if (num >= __MEM_REP_MIN)
	{
		size_t words = num / 8;

		__asm__ volatile("rep stosq" : "+D"(p), "+c"(words)
				 : "a"(word) : "memory");
		num %= 8;
	}
	for (; num >= 8; num -= 8, p += 8)
		*(__mem_u64 *)p = word;
	while (num-- > 0)
		*p++ = byte;
}

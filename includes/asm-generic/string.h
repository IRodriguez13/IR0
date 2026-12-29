/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: string.h
 * Description: Copy and fill of memory for an ISA with nothing better.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* What memcpy() and memset() of lib/string.c do (<asm/string.h>). */

typedef uintptr_t __attribute__((may_alias)) __mem_word_t;
#define __MEM_WORD sizeof(__mem_word_t)

/* Words want both pointers aligned: with different offsets it goes by bytes. */
static inline void __memcpy(void *dest, const void *src, size_t num)
{
	unsigned char *d = dest;
	const unsigned char *s = src;

	if (((uintptr_t)d & (__MEM_WORD - 1)) == ((uintptr_t)s & (__MEM_WORD - 1)))
	{
		while (num > 0 && ((uintptr_t)d & (__MEM_WORD - 1)))
		{
			*d++ = *s++;
			num--;
		}
		while (num >= __MEM_WORD)
		{
			*(__mem_word_t *)d = *(const __mem_word_t *)s;
			d += __MEM_WORD;
			s += __MEM_WORD;
			num -= __MEM_WORD;
		}
	}
	while (num-- > 0)
		*d++ = *s++;
}

static inline void __memset(void *ptr, unsigned char byte, size_t num)
{
	const __mem_word_t word = (__mem_word_t)-1 / 0xFF * byte;
	unsigned char *p = ptr;

	while (num > 0 && ((uintptr_t)p & (__MEM_WORD - 1)))
	{
		*p++ = byte;
		num--;
	}
	while (num >= __MEM_WORD)
	{
		*(__mem_word_t *)p = word;
		p += __MEM_WORD;
		num -= __MEM_WORD;
	}
	while (num-- > 0)
		*p++ = byte;
}

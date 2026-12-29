/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: uaccess.h
 * Description: Copies to and from the program at its own addresses.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <ir0/extable.h>

/* Below this the string instructions take longer to start than a loop. */
#define __UACCESS_REP_MIN 128

/*
 * Copy @n bytes, one of the two sides the program's. Return how many at the
 * end were not copied, because a page is not there or does not allow it.
 */
static inline size_t __copy_user(void *to, const void *from, size_t n)
{
	size_t words = n / 8;
	size_t tail = n % 8;
	uint64_t tmp;

	if (n >= __UACCESS_REP_MIN)
		__asm__ volatile("1: rep movsq\n"
				 "2:\n" _ASM_EXTABLE(1b, 2b)
				 : "+D"(to), "+S"(from), "+c"(words)
				 : : "memory");
	else
		__asm__ volatile("   test %[words], %[words]\n"
				 "   jz 3f\n"
				 "1: mov (%[from]), %[tmp]\n"
				 "2: mov %[tmp], (%[to])\n"
				 "   add $8, %[from]\n"
				 "   add $8, %[to]\n"
				 "   dec %[words]\n"
				 "   jnz 1b\n"
				 "3:\n" _ASM_EXTABLE(1b, 3b) _ASM_EXTABLE(2b, 3b)
				 : [to] "+r"(to), [from] "+r"(from),
				   [words] "+r"(words), [tmp] "=&r"(tmp)
				 : : "memory", "cc");
	if (words)
		return words * 8 + tail;
	if (tail)
		__asm__ volatile("1: movb (%[from]), %b[tmp]\n"
				 "2: movb %b[tmp], (%[to])\n"
				 "   inc %[from]\n"
				 "   inc %[to]\n"
				 "   dec %[tail]\n"
				 "   jnz 1b\n"
				 "3:\n" _ASM_EXTABLE(1b, 3b) _ASM_EXTABLE(2b, 3b)
				 : [to] "+r"(to), [from] "+r"(from),
				   [tail] "+r"(tail), [tmp] "=&q"(tmp)
				 : : "memory", "cc");
	return tail;
}

static inline size_t raw_copy_to_user(void *to, const void *from, size_t n)
{
	return __copy_user(to, from, n);
}

static inline size_t raw_copy_from_user(void *to, const void *from, size_t n)
{
	return __copy_user(to, from, n);
}

/* As __copy_user(), with zeros. */
static inline size_t raw_clear_user(void *to, size_t n)
{
	size_t words = n / 8;
	size_t tail = n % 8;

	__asm__ volatile("1: rep stosq\n"
			 "2:\n" _ASM_EXTABLE(1b, 2b)
			 : "+D"(to), "+c"(words) : "a"(0UL) : "memory");
	if (words)
		return words * 8 + tail;
	__asm__ volatile("1: rep stosb\n"
			 "2:\n" _ASM_EXTABLE(1b, 2b)
			 : "+D"(to), "+c"(tail) : "a"(0UL) : "memory");
	return tail;
}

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

/*
 * LDTR and STTR reach what the program itself could, whatever the kernel may.
 * Each loop moves @count units of @size bytes and leaves what it did not.
 */
#define __UACCESS_LOOP(load, store, size, reg, to, from, count, tmp)           \
	__asm__ volatile("   cbz %[n], 3f\n"                                   \
			 "1: " load " %" reg "[t], [%[s]]\n"                   \
			 "2: " store " %" reg "[t], [%[d]]\n"                  \
			 "   add %[s], %[s], #" size "\n"                      \
			 "   add %[d], %[d], #" size "\n"                      \
			 "   sub %[n], %[n], #1\n"                             \
			 "   cbnz %[n], 1b\n"                                  \
			 "3:\n" _ASM_EXTABLE(1b, 3b) _ASM_EXTABLE(2b, 3b)      \
			 : [d] "+r"(to), [s] "+r"(from), [n] "+r"(count),      \
			   [t] "=&r"(tmp)                                      \
			 : : "memory")

/* The bytes at the end that were not copied: a page not there, or not allowed. */
static inline size_t raw_copy_to_user(void *to, const void *from, size_t n)
{
	size_t words = n / 8;
	size_t tail = n % 8;
	uint64_t tmp;

	__UACCESS_LOOP("ldr", "sttr", "8", "x", to, from, words, tmp);
	if (words)
		return words * 8 + tail;
	__UACCESS_LOOP("ldrb", "sttrb", "1", "w", to, from, tail, tmp);
	return tail;
}

static inline size_t raw_copy_from_user(void *to, const void *from, size_t n)
{
	size_t words = n / 8;
	size_t tail = n % 8;
	uint64_t tmp;

	__UACCESS_LOOP("ldtr", "str", "8", "x", to, from, words, tmp);
	if (words)
		return words * 8 + tail;
	__UACCESS_LOOP("ldtrb", "strb", "1", "w", to, from, tail, tmp);
	return tail;
}

static inline size_t raw_clear_user(void *to, size_t n)
{
	size_t words = n / 8;
	size_t tail = n % 8;

	__asm__ volatile("   cbz %[n], 2f\n"
			 "1: sttr xzr, [%[d]]\n"
			 "   add %[d], %[d], #8\n"
			 "   sub %[n], %[n], #1\n"
			 "   cbnz %[n], 1b\n"
			 "2:\n" _ASM_EXTABLE(1b, 2b)
			 : [d] "+r"(to), [n] "+r"(words) : : "memory");
	if (words)
		return words * 8 + tail;
	__asm__ volatile("   cbz %[n], 2f\n"
			 "1: sttrb wzr, [%[d]]\n"
			 "   add %[d], %[d], #1\n"
			 "   sub %[n], %[n], #1\n"
			 "   cbnz %[n], 1b\n"
			 "2:\n" _ASM_EXTABLE(1b, 2b)
			 : [d] "+r"(to), [n] "+r"(tail) : : "memory");
	return tail;
}

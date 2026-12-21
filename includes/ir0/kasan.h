/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Marks for the address sanitizer
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: kasan.h
 * Description: What an allocator tells the sanitizer (Linux <linux/kasan.h>).
 *              Without it, as in every kernel but `make hosted` with
 *              HOSTED_SAN=address, these are nothing.
 */

#pragma once

#include <stddef.h>

#if defined(IR0_KASAN)
/* Any access to these bytes is an error, until they are unpoisoned. */
void kasan_poison_range(const void *addr, size_t size);
void kasan_unpoison_range(const void *addr, size_t size);
#else
static inline void kasan_poison_range(const void *addr, size_t size)
{
	(void)addr;
	(void)size;
}

static inline void kasan_unpoison_range(const void *addr, size_t size)
{
	(void)addr;
	(void)size;
}
#endif

/* For a function that reads past the end on purpose, inside of a word. */
#define __no_sanitize_address __attribute__((no_sanitize_address))

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: the address sanitizer
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: sanitizer.c
 * Description: The runtime of the compiler, for the kernel half. Empty in a
 *              build without it.
 */

#include "../host.h"

#if defined(IR0_KASAN)

#include <sanitizer/asan_interface.h>
#include <sanitizer/common_interface_defs.h>

/*
 * A stack kept after the return of its function belongs to a thread of the
 * host, and a kernel task is not one.
 */
const char *__asan_default_options(void)
{
	return "detect_stack_use_after_return=0";
}

void host_poison(const void *addr, size_t size)
{
	__asan_poison_memory_region(addr, size);
}

void host_unpoison(const void *addr, size_t size)
{
	__asan_unpoison_memory_region(addr, size);
}

void host_stack_switch(const void *bottom, size_t size)
{
	__sanitizer_start_switch_fiber(NULL, bottom, size);
}

void host_stack_switched(const void **bottom_old, size_t *size_old)
{
	__sanitizer_finish_switch_fiber(NULL, bottom_old, size_old);
}

#endif

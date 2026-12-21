/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: the address sanitizer
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: kasan.c
 * Description: The marks of <ir0/kasan.h> for the runtime of the compiler,
 *              which hosted links like any program.
 */

#include "host.h"
#include "hosted.h"

#include <asm/memory.h>
#include <config.h>
#include <ir0/kasan.h>
#include <ir0/paging.h>
#include <stdint.h>

#if defined(IR0_KASAN)

/* The stack main() had: the first one left. */
static const void *boot_stack;
static size_t boot_stack_size;

void hosted_kasan_switch(uintptr_t next_sp)
{
	uintptr_t end = IR0_KSTACK_VA_BASE +
			IR0_KSTACK_SLOT_SIZE * IR0_KSTACK_MAX_SLOTS;
	uintptr_t base;

	if (next_sp < IR0_KSTACK_VA_BASE || next_sp >= end)
	{
		host_stack_switch(boot_stack, boot_stack_size);
		return;
	}
	base = next_sp - (next_sp - IR0_KSTACK_VA_BASE) % IR0_KSTACK_SLOT_SIZE +
	       PAGE_SIZE_4KB;
	host_stack_switch((const void *)base, IR0_PROC_KSTACK_SIZE);
}

void hosted_kasan_switched(void)
{
	const void *old;
	size_t size;

	host_stack_switched(&old, &size);
	if (!boot_stack)
	{
		boot_stack = old;
		boot_stack_size = size;
	}
}

void kasan_poison_range(const void *addr, size_t size)
{
	host_poison(addr, size);
}

void kasan_unpoison_range(const void *addr, size_t size)
{
	host_unpoison(addr, size);
}

#endif

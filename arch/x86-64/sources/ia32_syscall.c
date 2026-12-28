/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: ia32_syscall.c
 * Description: System calls of the 32-bit ABI, by int $0x80. A 64-bit
 *              program may use it too: Wine's WoW64 sets the FS segment of
 *              its 32-bit code so, the only way Linux has. The table has
 *              what that takes; the rest is ENOSYS.
 */

#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <asm/unistd_32.h>
#include "ia32_syscall.h"
#include "segment.h"

/* Where isr_common_stub_64 saved the registers, from @stack. */
#define FRAME_RAX	(-1)
#define FRAME_RBX	(-4)

/* An address of the 32-bit ABI: the upper half of a register is ignored. */
static void *ia32_ptr(uint64_t reg)
{
	return (void *)(uintptr_t)(uint32_t)reg;
}

void ia32_syscall(uint64_t *stack)
{
	int64_t ret;

	enable_interrupts();
	switch ((uint32_t)stack[FRAME_RAX])
	{
	case __NR_set_thread_area:
		ret = sys_set_thread_area(ia32_ptr(stack[FRAME_RBX]));
		break;
	case __NR_get_thread_area:
		ret = sys_get_thread_area(ia32_ptr(stack[FRAME_RBX]));
		break;
	default:
		ret = -ENOSYS;
		break;
	}
	disable_interrupts();
	stack[FRAME_RAX] = (uint64_t)ret;
}

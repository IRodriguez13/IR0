/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: user_mode.c
 * Description: x86-64 transition to ring 3 (implements switch_to_user declared in <ir0/context.h>)
 */

#include <stdint.h>
#include <config.h>
#include <ir0/vga.h>
#include <ir0/cpu.h>
#include <ir0/oops.h>
#include <ir0/ktm/klog.h>
#include <ir0/task.h>
#include <ir0/tls.h>
#include <ir0/context.h>
#include <ir0/process.h>
#include <ir0/paging.h>
#include <ir0/sched.h>
#include <ir0/tlb.h>
#include <asm/context.h>
#include <ir0/context_backend.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <asm/segment.h>

/* The frame IRETQ gets: anything wrong with it but this is the program's. */
static void user_frame_check(const task_t *task)
{
    if ((task->arch.cs & SEGMENT_RPL_MASK) != 3U ||
        (task->arch.ss & SEGMENT_RPL_MASK) != 3U)
        panic("switch_to_user_task: CS/SS not of ring 3");
}

/*
 * Detect MinGW-w64 cross-compilation
 */
#if defined(__MINGW32__) || defined(__MINGW64__) || defined(_WIN32)
    #define MINGW_BUILD 1
#else
    #define MINGW_BUILD 0
#endif

#if !MINGW_BUILD
#endif

/*
 * exec: a new program, with every register 0 but the entry and the stack
 * (Linux ELF_PLAT_INIT): what the kernel had in them is not its business.
 * The segment registers and the bases are the new image's since
 * tls_flush_thread().
 */
void switch_to_user(uintptr_t entry, uintptr_t stack_top)
{
    process_t *p = process_get_current();
    const syscall_user_frame_t start = {
        .rip = entry,
        .rsp = stack_top,
        .rflags = RFLAGS_IF,
        /* Of 32 or 64 bits: set_personality(). */
        .cs = p->syscall_frame.cs,
        .ss = p->syscall_frame.ss,
    };

    /* No switch may save a kernel context over the user state. */
    disable_interrupts();
    process_apply_syscall_frame_to_task(&p->task, &start, 0);
    switch_to_user_task(&p->task);
}

void switch_to_user_task(const task_t *task)
{
#if MINGW_BUILD
    (void)task;
    panic("switch_to_user_task not supported in Windows build");
#else
    if (!task)
        panic("switch_to_user_task: null task");

    if (process_get_current() && process_mm_root(process_get_current()))
	    paging_activate_address_space(
		    (uintptr_t)process_mm_root(process_get_current()));

    user_frame_check(task);
    /*
     * The user state loads with interrupts masked, as on the syscall exit:
     * a task entered from schedule_tail() or a syscall runs here with IRQs
     * on, and iretq sets IF from the frame.
     */
    disable_interrupts();
    switch_to_user_task_asm(task);
    panic("Returned from switch_to_user_task unexpectedly");
#endif
}


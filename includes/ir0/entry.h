/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: entry.h
 * Description: Common work on the way back to userspace from an interrupt
 *              (Linux kernel/entry/common.c).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

/*
 * irqentry_exit_to_user_mode - Exit work for an interrupt that came from
 * userspace (Linux irqentry_exit_to_user_mode()). @frame is the ISA
 * exception frame the interrupt will return through.
 *
 * Called by the ISA after the interrupt is acknowledged and the IRQ nesting
 * is left. A pending reschedule sleeps in schedule() on this kernel stack
 * (preemption of a task running in userspace). A deliverable signal is
 * handled like the syscall exit does: default actions run, or the task
 * returns into its handler with @frame's state saved for rt_sigreturn. In
 * that case the return goes through the task's full user state and this
 * function does not return.
 */
void irqentry_exit_to_user_mode(void *frame);

/*
 * user_exception_enter - An exception from user mode (a fault, a trap) is
 * about to run its handler: kernel work on behalf of the task, under the
 * big lock (Linux enter_from_user_mode()). A page fault does not call it:
 * mm_page_fault_handle() takes the lock where it needs it. Device interrupts do not call
 * it; their handlers never take the lock.
 */
void user_exception_enter(void);

/*
 * user_exception_exit - The exception handler is done: the same exit work
 * as after an interrupt (Linux irqentry_exit()). A signal raised while the
 * fault was handled, the OOM killer's included, is delivered here and not at
 * the next tick. @frame is the exception's; IRQs are masked on return.
 */
void user_exception_exit(void *frame);

/*
 * ret_from_fork_to_user - First return to user mode of a new task: one that
 * was killed before it ever ran ends here.
 */
void ret_from_fork_to_user(void);

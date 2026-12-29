/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: coredump.h
 * Description: ELF core dumps of a task dying by a Core-action signal
 *              (Linux fs/coredump.c, core(5)).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>

/* 1 when @sig's default action is Core in signal(7) (Linux SIG_KERNEL_COREDUMP_MASK). */
int sig_kernel_coredump(int sig);

struct core_thread;
struct process;

/*
 * A core dump under way (Linux struct core_state): signal->core_state, set
 * with the group's exit, and on the stack of the thread that writes it.
 */
struct core_state
{
	int sig;
	struct core_thread *threads;	/* the ended ones; registry lock */
};

/* Does current @p, that dies by @sig, leave a core? */
int coredump_wanted(const struct process *p, int sig);

/*
 * The thread @p, current, ends: its registers go into the core its group
 * leaves, if any (Linux coredump_task_exit()).
 */
void coredump_task_exit(struct process *p);

/*
 * do_coredump - Write an ELF core of the current task, about to die, as
 * core_pattern names it, within RLIMIT_CORE. Returns 1 when the core file was
 * started (the parent then sees WCOREDUMP), 0 otherwise. The other threads
 * have ended; what they left in @core is freed.
 */
int do_coredump(struct core_state *core);

/* /proc/sys/kernel/core_pattern. */
int proc_sys_kernel_core_pattern_read(char *buf, size_t count);
int proc_sys_kernel_core_pattern_write(const char *buf, size_t count);

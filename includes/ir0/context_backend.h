/**
 * IR0 Kernel — Core system software
 *
 * File: context_backend.h
 * Description: ISA hooks behind switch_to() (sched/switch and arch/ only).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/task.h>

struct process;

/*
 * Linux __switch_to/cpu_switch_to: save @prev's kernel continuation, load
 * @next's (address space, stack, registers) and continue it. Returns "last"
 * when @prev runs again. A task that has never run continues in the ISA's
 * ret_from_fork, which calls schedule_tail(last).
 */
task_t *__switch_to(task_t *prev, task_t *next);

/*
 * First run of a task that has never run. The ISA's switch resumes it in
 * ret_from_fork_asm with "last" and, for a kernel thread, its entry; that
 * calls ret_from_fork(), which runs schedule_tail(@last) and then @fn, or
 * returns to userspace when @fn is NULL (Linux ret_from_fork).
 */
void ret_from_fork_asm(void);
void ret_from_fork(task_t *last, void (*fn)(void));

/*
 * First transfer from boot into @next; does not return. The task's first
 * run calls schedule_tail(NULL): nothing ran on this CPU before it.
 */
void first_switch_to(struct process *next);

/* Point the CPU's kernel-entry stack at @p's kernel stack. */
void set_current_kernel_stack(struct process *p);

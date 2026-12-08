/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: context.h
 * Description: Context-switch facade (Linux switch_to model).
 *
 * switch_to(prev, next) saves @prev's kernel continuation and resumes
 * @next's on its own kernel stack; it returns when @prev runs again, with
 * "last": the task that ran on this CPU just before (Linux
 * switch_to(prev, next, last)). With prev == NULL it is the first transfer
 * from boot and does not return. A task that has never run starts in the
 * ISA's ret_from_fork, which calls schedule_tail(last) and then enters the
 * kernel thread or returns to userspace through switch_to_user_task().
 * ISA hooks live in <ir0/context_backend.h>, never in portable callers.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/task.h>

task_t *switch_to(task_t *prev, task_t *next);

/* Enter userspace with @task's saved user register state (fork, signals). */
void switch_to_user_task(const struct task *task);

/* Enter userspace at @entry with stack @stack (first image of a task). */
void switch_to_user(uintptr_t entry, uintptr_t stack);

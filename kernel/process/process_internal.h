/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: process_internal.h
 * Description: Internal APIs for kernel/process/ ownership split (not a public facade).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/console.h>
#include <ir0/debug_runtime.h>
#include <ir0/devfs.h>
#include <ir0/pseudo_fs.h>
#include <ir0/process.h>
#include <config.h>
#include <ir0/clock.h>
#include <ir0/clock_wait.h>
#include <ir0/mm_struct.h>
#include <ir0/pid_namespace.h>
#include <ir0/mm.h>
#include <asm/pgtable.h>
#include <ir0/files_struct.h>
#include <ir0/sched.h>
#include <ir0/kmem.h>
#include <ir0/pipe.h>
#include <ir0/paging.h>
#include <ir0/vfs.h>
#include <ir0/ktm/klog.h>
#include <ir0/cred.h>
#include <ir0/signals.h>
#include <ir0/oops.h>
#include <string.h>
#include <stddef.h>
#include <ir0/errno.h>
#include <ir0/cpu.h>
#include <ir0/copy_user.h>
#include <ir0/fcntl.h>
#include <ir0/pmm.h>
#include <kernel/process/process_syscalls.h>
#include <fs/epoll_syscalls.h>
#include <fs/io_syscalls.h>

/* lifetime.c */
/*
 * Linux TASK_DEAD: @p never runs again; marking twice is a no-op. Registry
 * lock held. The running task that ends itself is released by its last
 * switch-out (put_task_dead()); a task ended while not running joins the
 * off-CPU list.
 */
void process_task_dead(process_t *p);
/*
 * The reaper's part: release the tasks on the off-CPU list that are off
 * every CPU and runqueue; the others stay for the next reap.
 */
void process_release_dead_off_cpu(void);
/*
 * Reap every child of @parent that wait(2) could report as exited, with
 * no status (zap_pid_ns_processes()). Takes the registry lock.
 */
void process_reap_zombie_children(process_t *parent);
/* Put the tasks on @list, that left the task list. Registry lock not held. */
void process_put_released(process_t *list);
/* These want the registry lock held. */
int process_unlink(process_t *target);
/* Put @process on the task list. Registry lock held. */
void process_link(process_t *process);
/* Returns the zombies it took off the list, for the caller to put. */
process_t *process_reparent_children(process_t *dying);
/* 1 if the parent leaves nothing to collect. */
int process_notify_parent_of_exit(process_t *dying);
/* 0 if zombie @p has no tracer, that hears of its end before anyone else. */
int process_notify_tracer_of_exit(process_t *p);
process_t *process_exit_report(process_t *p, process_t *released);
void process_lifecycle_publish_exit_locked(process_t *process, int code);
void process_lifecycle_publish_reaped(process_t *process);
/* Nothing can adopt the orphans of init: its exit is a panic. */
void process_lifecycle_check_init_exit(const process_t *process, int code);
/* process_lifecycle_publish_exit() and process_exit_notify() in one step. */
void process_publish_exit_notify(process_t *dying, int code);
void put_task_stack(process_t *p);

/* wait.c */
void wait_exit_audit_classify_user_frame(const char *tag, process_t *p);
void wait_exit_audit_process_wait_block(pid_t wait_pid, int *status);
void wait_exit_audit_process_wait_reap(pid_t reaped_pid, int status_val, int *status);

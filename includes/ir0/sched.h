/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sched.h
 * Description: Portable scheduler facade — no <sched/...> includes.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

typedef struct process process_t;
struct task;

/* The turn of a fair task. */
#define SCHED_QUANTUM_MS 10

/* The files sched_* of /proc/sys/kernel (Linux kernel/sched/rt.c). */
enum sched_sysctl
{
	SCHED_RT_PERIOD_US,
	SCHED_RT_RUNTIME_US,
	SCHED_RR_TIMESLICE_MS,
	SCHED_SYSCTLS,
};

int sched_sysctl_get(enum sched_sysctl which);
/* Set it: 0, or -EINVAL out of its Linux range. */
int sched_sysctl_set(enum sched_sysctl which, int value);

/* Run the next task the policy picks; returns when this task runs again. */
void schedule(void);

/* Switch to @next directly (the exit path hands the CPU to idle). */
void sched_switch_to(process_t *next);

/*
 * First code a new task runs (Linux schedule_tail(), called from each ISA's
 * ret_from_fork): finishes the switch that left @prev.
 */
void schedule_tail(struct task *prev);

/*
 * Charge @ticks to the task running on this CPU, from its timer interrupt
 * (Linux sched_tick()): at the end of its turn it is switched away at the
 * next return from an interrupt or syscall.
 */
void sched_tick(uint64_t ticks);

/*
 * Consume the running task's reschedule request (need_resched). Returns 1
 * when it was set and another task can run; the caller then calls
 * schedule(). Always 0 before this CPU's scheduler runs its first task:
 * nothing could switch back to the caller.
 */
int sched_take_resched(void);
/*
 * Let another task run if this one was asked to: for long loops in a system
 * call, with no spinlock held. Returns 1 if it did.
 */
int cond_resched(void);

/*
 * Sleeping and waking (Linux kernel/sched/core.c). A sleeper publishes
 * set_current_state(PROCESS_BLOCKED), tests its condition and calls
 * schedule() only if the condition is still false; it ends the wait with
 * __set_current_state(PROCESS_RUNNING). A waker changes the condition and
 * then calls wake_up_process(). schedule() takes a sleeper off its runqueue
 * only while it is still BLOCKED under the rq lock, so a wake that lands
 * between the test and schedule() is not lost. Only the scheduler makes a
 * task READY: these calls, never a direct state store.
 *
 * @state is a process_state_t (<ir0/process.h>).
 */
void set_current_state(unsigned int state);
void __set_current_state(unsigned int state);

/*
 * Make @p READY if it is in @state, enqueue it if it left its runqueue and
 * prefer it for the next pick. Returns 1 when @p was woken, 0 when it was
 * not in @state (already runnable, or exited).
 */
int try_to_wake_up(process_t *p, unsigned int state);
/* try_to_wake_up(@p, PROCESS_BLOCKED). */
int wake_up_process(process_t *p);

/*
 * Scheduler fields of a task that was never queued: READY, off the runqueue,
 * with the policy and nice of @parent, or the default ones without it.
 */
void sched_fork(process_t *p, const process_t *parent);
/* Make a new task READY and queue it (Linux wake_up_new_task()). */
void wake_up_new_task(process_t *p);

/* Make the CPU that runs @p, if another one, look at its signals (Linux). */
void kick_process(process_t *p);

/* Take a task that ends off its runqueue. */
void sched_remove(process_t *proc);
/* Make the queued @proc the policy's next candidate. */
void sched_promote(process_t *proc);
/* Tasks READY or RUNNING queued on this CPU; the idle task never is. */
int sched_count_runnable(void);
/* Bring a waiting task from a busier CPU to this one; 1 if there was one. */
int sched_pull_task(void);

/*
 * CPU @p must keep running on, or -1 when any CPU of its affinity may run
 * it. WebAssembly returns the CPU of a task that has already started: its
 * engine stack lives on that worker, and another one cannot resume it.
 * Other ports return -1.
 */
int task_only_cpu(const process_t *p);
/* Restrict @p to the CPUs of @mask, moving it if it must (Linux). */
void set_cpus_allowed(process_t *p, uint64_t mask);
/* setpriority(2): @nice and the runqueue band it maps to (Linux). */
void set_user_nice(process_t *p, int nice);
/*
 * Give @p a policy that the caller checked: @rt_priority is 0 unless it is
 * SCHED_FIFO or SCHED_RR (Linux __setscheduler()).
 */
void sched_set_policy(process_t *p, int policy, int rt_priority, int nice);
/* sched_yield(2): the caller goes behind the tasks of its priority. */
void yield(void);

/*
 * Make @idle the idle task of @cpu (Linux init_idle()): it leaves the
 * runqueue and runs only when nothing queued is runnable.
 */
void init_idle(process_t *idle, unsigned int cpu);
/*
 * What runs on this CPU becomes its idle task: from here on it can wait in
 * schedule() and come back. The boot CPU calls it before the others start.
 */
void sched_start_cpu(void);
/* @p is a CPU's idle task, by its per-CPU slot, never by name. */
int is_idle_task(const process_t *p);

const char *sched_policy_name(void);
/* Self-check of the classes at boot; 0 when it holds. */
int sched_selftest(void);

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: task.h
 * Description: Per-task CPU context (canonical facade; sched/ includes this)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <ir0/atomic.h>
#include <ir0/types.h>

#include <asm/task_context.h>

/*
 * Scheduler-facing task state (canonical). Numeric values for READY/RUNNING/
 * SLEEPING/TERMINATED stay stable; STOPPED is additive.
 * Compatibility macros TASK_* keep call sites compiling during migration.
 */
typedef enum
{
	TASK_SCHED_RUNNABLE = 0,
	TASK_SCHED_RUNNING = 1,
	TASK_SCHED_SLEEPING = 2,
	TASK_SCHED_TERMINATED = 3,
	TASK_SCHED_STOPPED = 4
} task_sched_state_t;

typedef task_sched_state_t task_state_t;

#define TASK_READY TASK_SCHED_RUNNABLE
#define TASK_RUNNING TASK_SCHED_RUNNING
#define TASK_BLOCKED TASK_SCHED_SLEEPING
#define TASK_TERMINATED TASK_SCHED_TERMINATED

/*
 * Scheduling entity (Linux struct sched_entity). The policy linked from
 * sched/ owns the fields while the task is on a runqueue: @next links the
 * queue, @vruntime and @last_charge are the fair policy's clock (unused by
 * the others).
 */
struct sched_entity
{
	struct sched_entity *next;
	uint64_t vruntime;
	uint64_t last_charge;
};

/*
 * Proceso / hilo del kernel: registros guardados y metadatos mínimos.
 * La política de planificación usa priority y la lista next.
 */
typedef struct task
{
	arch_task_context_t arch;

	pid_t pid;
	uint8_t priority;   /* 0-255, mayor = más prioridad */
	/* Queued on its runqueue (Linux task_struct::on_rq); set by the policy. */
	uint8_t on_rq;
	/* CPU whose runqueue holds the task (Linux task_cpu()). */
	uint16_t cpu;
	task_state_t state;
	/*
	 * 1 from prepare_task_switch() until the CPU that ran the task has saved
	 * its registers (finish_task_switch(), release store). Nothing runs or
	 * frees a task while it is 1 (Linux task_struct::on_cpu).
	 */
	atomic_t on_cpu;

	void *stack_base;
	uint32_t stack_size;
	/*
	 * The task held the big lock when it called schedule(), which takes it
	 * back for it. 1 for a new task.
	 */
	uint8_t big_lock;
	void (*entry)(void *);
	void *entry_arg;

	uint32_t context_switches;
	/*
	 * Another task should run here at the next return from an interrupt
	 * or syscall (Linux TIF_NEED_RESCHED). Set by resched_curr(), taken
	 * by sched_take_resched() and cleared by the switch away, under the
	 * rq lock. It fills the padding before se, so the
	 * process_t offsets the ISA entry code uses do not move.
	 */
	uint8_t need_resched;
	/*
	 * Run-queue node, embedded so that queueing a task never allocates
	 * (Linux task_struct::se). It takes the place of two unused counters
	 * and a list pointer, so the process_t offsets do not move.
	 */
	struct sched_entity se;
} task_t;

TASK_CONTEXT_ASSERT_LAYOUT(task_t);

#include <ir0/task_access.h>

#define MAX_TASKS 256
#define DEFAULT_STACK_SIZE (4 * 1024)

#define TASK_INIT(name, prio)              \
	{                                      \
		.pid = 0,                          \
		.priority = (prio),                \
		.state = TASK_READY,               \
		.context_switches = 0,             \
		.next = NULL,                      \
	}

#define task_is_ready(t) ((t)->state == TASK_READY)
#define task_is_running(t) ((t)->state == TASK_RUNNING)
#define task_is_blocked(t) ((t)->state == TASK_BLOCKED)
#define task_is_terminated(t) ((t)->state == TASK_TERMINATED)

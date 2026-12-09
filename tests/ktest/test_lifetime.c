/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: test_lifetime.c
 * Description: Task lifetime (smp-scheduler-design.md D6): a dead task's
 *              stacks and process_t outlive its last switch-out, whoever
 *              reaps it first.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <tests/ktest/ktest_harness.h>
#include <ir0/atomic.h>
#include <ir0/kmem.h>
#include <ir0/ktm/checkpoint.h>
#include <ir0/percpu.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/wait_status.h>
#include <string.h>

static process_t *life_holder;
static arch_task_context_t life_holder_arch;

/* Exit for real; the exit's schedule() switches back to the holder. */
static void life_exit_entry(void)
{
	sched_promote(life_holder);
	process_exit(0);
}

/* Parked until it is killed; it never runs. */
static void life_parked_entry(void)
{
	for (;;)
		schedule();
}

/*
 * Switch to @child and come back when it has exited: the holder resumes in
 * sched_switch_to(), whose finish_task_switch(last == @child) releases the
 * dead tasks off every CPU. As in sched_finish_switch, the holder stands for
 * the running task and its never-run context is restored afterwards.
 */
static void life_run_until_exit(process_t *child)
{
	struct ir0_cpu_local *cpu = cpu_local();
	process_state_t saved_state = life_holder->state;
	int saved_running = cpu->sched_has_running_context;

	life_holder_arch = life_holder->task.arch;
	cpu->sched_has_running_context = 1;
	atomic_set(&life_holder->task.on_cpu, 1);

	KTM_CHECKPOINT(KTM_CP_SCHED_SWITCH);
	sched_switch_to(child);

	atomic_set(&life_holder->task.on_cpu, 0);
	cpu->sched_has_running_context = saved_running;
	life_holder->task.arch = life_holder_arch;
	life_holder->state = saved_state;
}

/*
 * The kernel stack a fresh task would get now. A stack released early is
 * handed out again at once (lowest free slot on x86_64).
 */
static void *life_next_kernel_stack(void)
{
	process_t *probe = kmalloc(sizeof(*probe));
	void *base = NULL;

	if (!probe)
		return NULL;
	memset(probe, 0, sizeof(*probe));
	if (process_kernel_stack_alloc(probe) == 0)
		base = probe->kstack_base;
	process_kernel_stack_free(probe);
	kfree(probe);
	return base;
}

/*
 * A SIGKILL ends @victim off-CPU and wait4 reaps it before any switch: the
 * reap drops only the registry reference, so the victim's kernel stack is
 * still held. The next finish_task_switch() releases it.
 */
void ktest_task_reap_before_finish(void)
{
	process_t *victim;
	process_t *exiter;
	void *victim_stack;
	pid_t victim_pid;
	pid_t exiter_pid;
	int status = -1;

	KTEST_BEGIN("task_reap_before_finish");
	life_holder = process_get_current();
	KASSERT(life_holder != NULL);
	if (!life_holder)
	{
		KTEST_END();
		return;
	}

	victim_pid = spawn_kernel(life_parked_entry, "life-victim");
	KASSERT_GT(victim_pid, 0);
	victim = victim_pid > 0 ? process_find_by_pid(victim_pid) : NULL;
	KASSERT(victim != NULL);
	if (!victim)
	{
		KTEST_END();
		return;
	}
	victim_stack = victim->kstack_base;
	KASSERT(victim_stack != NULL);

	KASSERT_EQ(send_signal(victim_pid, SIGKILL), 0);
	KTM_CHECKPOINT(KTM_CP_PROCESS_EXIT);
	KASSERT_EQ(process_wait(victim_pid, &status, 0), victim_pid);
	KASSERT(WIFSIGNALED(status));
	KASSERT(process_find_by_pid(victim_pid) == NULL);

	/* Reaped, but its finish_task_switch has not run: the stack is held. */
	KASSERT(life_next_kernel_stack() != victim_stack);

	exiter_pid = spawn_kernel(life_exit_entry, "life-exiter");
	KASSERT_GT(exiter_pid, 0);
	exiter = exiter_pid > 0 ? process_find_by_pid(exiter_pid) : NULL;
	KASSERT(exiter != NULL);
	if (!exiter)
	{
		KTEST_END();
		return;
	}
	life_run_until_exit(exiter);

	/* That switch released the victim and the exiter's stacks. */
	KASSERT(life_next_kernel_stack() == victim_stack);
	KASSERT(exiter->kstack_base == NULL);
	KASSERT_EQ(process_wait(exiter_pid, &status, 0), exiter_pid);
	KASSERT(WIFEXITED(status));
	KTEST_END();
}

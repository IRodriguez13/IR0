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
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/refcount.h>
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

#define LIFE_LOOP_ROUNDS 32

/* One spawn, a real exit and a wait4; the exited task's references. */
static int life_spawn_exit_wait(void)
{
	process_t *child;
	pid_t pid;
	int status = -1;
	int ok;

	pid = spawn_kernel(life_exit_entry, "life-loop");
	child = pid > 0 ? find_get_task_by_vpid(pid) : NULL;
	if (!child)
		return 0;
	/* Registry, scheduler and this lookup. */
	ok = refcount_read(&child->usage) == 3;
	life_run_until_exit(child);
	/* finish_task_switch() dropped the scheduler reference and the stacks. */
	ok = ok && refcount_read(&child->usage) == 2 && !child->kstack_base &&
	     !child->stack && process_is_zombie(child);
	ok = ok && process_wait(pid, &status, 0) == pid && WIFEXITED(status);
	/* The reap dropped the registry reference; ours is the last. */
	ok = ok && refcount_read(&child->usage) == 1 &&
	     process_find_by_pid(pid) == NULL;
	put_task_struct(child);
	return ok;
}

/*
 * fork/exit/wait loop: every round frees all it took. The frame count, the
 * PMM owner audit and the next kernel stack come back to where they were.
 */
void ktest_task_exit_wait_loop(void)
{
	uint64_t orphan[2];
	uint64_t double_free[2];
	uint64_t owner_missing[2];
	size_t total;
	size_t used[2];
	size_t free_frames;
	void *stack_before;
	int round;
	int ok = 1;

	KTEST_BEGIN("task_exit_wait_loop");
	life_holder = process_get_current();
	KASSERT(life_holder != NULL);
	if (!life_holder)
	{
		KTEST_END();
		return;
	}
	/* One warm-up round: lazily grown pools settle first. */
	KASSERT(life_spawn_exit_wait());
	stack_before = life_next_kernel_stack();
	pmm_stats(&total, &used[0], &free_frames);
	pmm_owner_audit(&orphan[0], &double_free[0], &owner_missing[0]);

	for (round = 0; round < LIFE_LOOP_ROUNDS && ok; round++)
		ok = life_spawn_exit_wait();
	KASSERT(ok);
	KASSERT_EQ(round, LIFE_LOOP_ROUNDS);

	pmm_stats(&total, &used[1], &free_frames);
	pmm_owner_audit(&orphan[1], &double_free[1], &owner_missing[1]);
	KASSERT_EQ((long)used[1], (long)used[0]);
	KASSERT_EQ((long)orphan[1], (long)orphan[0]);
	KASSERT_EQ((long)double_free[1], (long)double_free[0]);
	KASSERT_EQ((long)owner_missing[1], (long)owner_missing[0]);
	KASSERT(life_next_kernel_stack() == stack_before);
	KTEST_END();
}

/*
 * fcntl14 under the LTP timeout: a fork returns with its child still
 * pending (attached, not yet woken), the parent sleeps in the syscall exit,
 * and a group SIGKILL ends the child off-CPU first, freeing its mm. The
 * parent's fork exit (@abort 0) or its own death (@abort 1) then wakes the
 * pending child. A killed child must stay dead: queued, the next switch
 * would load its freed address-space root.
 */
static void life_killed_pending_child_stays_dead(int abort)
{
	process_t *holder = life_holder;
	arch_task_context_t saved_arch = holder->task.arch;
	arch_syscall_frame_t saved_frame = holder->syscall_frame;
	int saved_mode = holder->mode;
	process_t *child;
	int status = -1;
	pid_t pid;

	/* A user parent takes the arch child-return path of a real fork. */
	holder->mode = USER_MODE;
	pid = fork_with_stack(NULL, 0);
	holder->mode = saved_mode;
	holder->syscall_frame = saved_frame;
	holder->task.arch = saved_arch;
	child = pid > 0 ? process_find_by_pid(pid) : NULL;
	KASSERT(child != NULL);
	if (!child)
		return;
	KASSERT(holder->fork_pending_child == child);

	KASSERT_EQ(send_signal(pid, SIGKILL), 0);
	KASSERT(process_is_zombie(child));
	KASSERT(child->mm == NULL);
	if (abort)
		process_fork_abort_pending_on_exit(holder);
	else
		process_fork_wake_pending(holder);
	KASSERT(holder->fork_pending_child == NULL);
	KASSERT(!child->task.on_rq);
	KASSERT_EQ((int)child->state, (int)PROCESS_ZOMBIE);

	/* Red: never let a later switch pick the dead child. */
	if (child->task.on_rq)
		sched_remove(child);
	KASSERT_EQ(process_wait(pid, &status, 0), pid);
	KASSERT(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
}

void ktest_task_killed_pending_child_stays_dead(void)
{
	KTEST_BEGIN("task_killed_pending_child_stays_dead");
	life_holder = process_get_current();
	KASSERT(life_holder != NULL && process_pgd(life_holder) != NULL);
	if (!life_holder || !process_pgd(life_holder))
	{
		KTEST_END();
		return;
	}
	/* The parent's fork exit wakes it, or the parent dies too. */
	life_killed_pending_child_stays_dead(0);
	life_killed_pending_child_stays_dead(1);
	KTEST_END();
}

/*
 * A multi-threaded parent forks; while the forking thread sleeps in the
 * syscall exit, only the pending child is SIGKILLed and a sibling thread's
 * wait4 reaps it (the holder runs that wait here: a thread group shares its
 * children). The next finish_task_switch() drops the child's scheduler
 * reference. The parent's pending slot must still own a reference, or its
 * fork exit (@abort 0) or its death (@abort 1) wakes a freed process_t.
 */
static void life_reaped_pending_child_stays_referenced(int abort)
{
	process_t *holder = life_holder;
	arch_task_context_t saved_arch = holder->task.arch;
	arch_syscall_frame_t saved_frame = holder->syscall_frame;
	int saved_mode = holder->mode;
	process_t *child;
	int status = -1;
	int live;
	pid_t pid;

	holder->mode = USER_MODE;
	pid = fork_with_stack(NULL, 0);
	holder->mode = saved_mode;
	holder->syscall_frame = saved_frame;
	holder->task.arch = saved_arch;
	child = pid > 0 ? process_find_by_pid(pid) : NULL;
	KASSERT(child != NULL);
	if (!child)
		return;
	KASSERT(holder->fork_pending_child == child);

	KASSERT_EQ(send_signal(pid, SIGKILL), 0);
	KASSERT_EQ(process_wait(pid, &status, 0), pid);
	KASSERT(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
	/* What the next finish_task_switch() runs: off-CPU, off-rq. */
	process_free_released();

	/*
	 * Only the slot's reference may be left. Red: the release dropped
	 * the last one and freed the process_t; nothing allocated since, so
	 * the stale count still reads 0. Never wake freed memory.
	 */
	live = refcount_read(&child->usage) == 1;
	KASSERT(live);
	if (!live)
	{
		holder->fork_pending_child = NULL;
		return;
	}
	if (abort)
		process_fork_abort_pending_on_exit(holder);
	else
		process_fork_wake_pending(holder);
	KASSERT(holder->fork_pending_child == NULL);
}

void ktest_task_reaped_pending_child_stays_referenced(void)
{
	KTEST_BEGIN("task_reaped_pending_child_stays_referenced");
	life_holder = process_get_current();
	KASSERT(life_holder != NULL && process_pgd(life_holder) != NULL);
	if (!life_holder || !process_pgd(life_holder))
	{
		KTEST_END();
		return;
	}
	life_reaped_pending_child_stays_referenced(0);
	life_reaped_pending_child_stays_referenced(1);
	KTEST_END();
}

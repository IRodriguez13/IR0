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
 *              reaps it first; a task that ends itself is released by its
 *              own switch-out, one ended off-CPU by the reaper.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <tests/ktest/ktest_harness.h>
#include <ir0/atomic.h>
#include <ir0/kmem.h>
#include <ir0/ktm/checkpoint.h>
#include <ir0/percpu.h>
#include <ir0/pmm.h>
#include <ir0/process.h>
#include <ir0/rcupdate.h>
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

/* Where a kernel thread's frames are, then exit as life_exit_entry. */
static uint64_t life_frame;

static void life_frame_entry(void)
{
	volatile uint8_t here = 0;

	life_frame = (uint64_t)(uintptr_t)&here;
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
 * sched_switch_to(), whose finish_task_switch(last == @child) releases
 * @child on this CPU. As in sched_finish_switch, the holder stands for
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

/* @p ends without ever running: a zombie that is off every CPU. */
static void life_end_off_cpu(process_t *p, int sig)
{
	process_pre_zombie_teardown(p);
	p->exit_signal = sig;
	process_lifecycle_publish_exit(p, 0);
	sched_remove(p);
	process_exit_notify(p);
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
 * A killer ends @victim while it is still on a CPU (on_cpu stands for the
 * switch away from it that has not finished) and wait4 reaps it: the reap
 * drops only the registry reference, so the victim's stacks are still held.
 * Once it is off the CPU, the next reap releases it. A task that ends itself
 * is released by its own last switch-out, on its CPU, before any reap.
 */
void ktest_task_reap_before_finish(void)
{
	process_t *victim;
	process_t *exiter;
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
	victim = victim_pid > 0 ? find_get_task_by_vpid(victim_pid) : NULL;
	KASSERT(victim != NULL);
	if (!victim)
	{
		KTEST_END();
		return;
	}
	KASSERT(victim->kstack_base != NULL);

	/* Off its runqueue, still on a CPU: it never runs here. */
	sched_remove(victim);
	atomic_set(&victim->task.on_cpu, 1);
	life_end_off_cpu(victim, SIGKILL);
	KTM_CHECKPOINT(KTM_CP_PROCESS_EXIT);
	KASSERT_EQ(process_wait(victim_pid, &status, 0, NULL), victim_pid);
	KASSERT(WIFSIGNALED(status));
	KASSERT(process_find_by_pid(victim_pid) == NULL);

	/* Reaped while on a CPU: the stack and the scheduler reference hold. */
	KASSERT(victim->kstack_base != NULL);
	KASSERT_EQ(refcount_read(&victim->usage), 2);
	atomic_set_release(&victim->task.on_cpu, 0);

	exiter_pid = spawn_kernel(life_exit_entry, "life-exiter");
	KASSERT_GT(exiter_pid, 0);
	exiter = exiter_pid > 0 ? find_get_task_by_vpid(exiter_pid) : NULL;
	KASSERT(exiter != NULL);
	if (!exiter)
	{
		put_task_struct(victim);
		KTEST_END();
		return;
	}
	life_run_until_exit(exiter);

	/* Its own switch-out released the exiter, before any reap. */
	KASSERT(exiter->kstack_base == NULL);
	KASSERT_EQ(refcount_read(&exiter->usage), 2);
	KASSERT_EQ(process_wait(exiter_pid, &status, 0, NULL), exiter_pid);
	KASSERT(WIFEXITED(status));

	/* That reap released the victim, now off every CPU. */
	KASSERT(victim->kstack_base == NULL);
	KASSERT_EQ(refcount_read(&victim->usage), 1);
	KASSERT_EQ(refcount_read(&exiter->usage), 1);
	put_task_struct(exiter);
	put_task_struct(victim);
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
	     process_is_zombie(child);
	ok = ok && process_wait(pid, &status, 0, NULL) == pid && WIFEXITED(status);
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
	/*
	 * The same rounds once before: the pools settle at what waits for RCU
	 * in them, and only a leak grows any further.
	 */
	for (round = 0; round < LIFE_LOOP_ROUNDS && ok; round++)
		ok = life_spawn_exit_wait();
	stack_before = life_next_kernel_stack();
	/* What was closed before this may still wait for its readers. */
	rcu_barrier();
	pmm_stats(&total, &used[0], &free_frames);
	pmm_owner_audit(&orphan[0], &double_free[0], &owner_missing[0]);

	for (round = 0; round < LIFE_LOOP_ROUNDS && ok; round++)
		ok = life_spawn_exit_wait();
	KASSERT(ok);
	KASSERT_EQ(round, LIFE_LOOP_ROUNDS);

	rcu_barrier();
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
 * fcntl14 under the LTP timeout: a fork returns with its child still pending
 * (attached, not yet woken) and a SIGKILL reaches the child first. The
 * signal neither starts nor ends it: the child keeps its mm until the
 * parent's fork exit (@abort 0) or its own death (@abort 1) wakes it, and
 * dies in its first run, before it returns to user mode.
 */
static void life_killed_pending_child_dies_when_run(int abort)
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
	KASSERT(!process_is_zombie(child));
	KASSERT(child->mm != NULL);
	KASSERT(!child->task.on_rq);
	if (abort)
		process_fork_abort_pending_on_exit(holder);
	else
		process_fork_wake_pending(holder);
	KASSERT(holder->fork_pending_child == NULL);
	KASSERT(child->task.on_rq);

	sched_promote(holder);
	life_run_until_exit(child);
	KASSERT(process_is_zombie(child));
	KASSERT_EQ(process_wait(pid, &status, 0, NULL), pid);
	KASSERT(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
}

void ktest_task_killed_pending_child_dies_when_run(void)
{
	KTEST_BEGIN("task_killed_pending_child_dies_when_run");
	life_holder = process_get_current();
	KASSERT(life_holder != NULL && process_pgd(life_holder) != NULL);
	if (!life_holder || !process_pgd(life_holder))
	{
		KTEST_END();
		return;
	}
	/* The parent's fork exit wakes it, or the parent dies too. */
	life_killed_pending_child_dies_when_run(0);
	life_killed_pending_child_dies_when_run(1);
	KTEST_END();
}

/*
 * A kernel thread runs on its kernel stack, below which a guard page is
 * unmapped (Linux kernel threads, CONFIG_VMAP_STACK): running deeper faults
 * at once instead of writing over the heap.
 */
void ktest_kthread_runs_on_guarded_stack(void)
{
	process_t *child;
	uint64_t base;
	uint64_t top;
	pid_t pid;
	int status = -1;

	KTEST_BEGIN("kthread_runs_on_guarded_stack");
	life_holder = process_get_current();
	KASSERT(life_holder != NULL);
	pid = life_holder ? spawn_kernel(life_frame_entry, "life-frame") : -1;
	child = pid > 0 ? find_get_task_by_vpid(pid) : NULL;
	KASSERT(child != NULL);
	if (!child)
	{
		KTEST_END();
		return;
	}
	base = (uint64_t)(uintptr_t)child->kstack_base;
	top = child->kstack_top;
	life_frame = 0;
	life_run_until_exit(child);
	KASSERT(base != 0 && life_frame > base && life_frame < top);
	KASSERT_EQ(process_wait(pid, &status, 0, NULL), pid);
	put_task_struct(child);
	KTEST_END();
}

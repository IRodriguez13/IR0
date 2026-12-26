/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: test_sched.c
 * Description: Scheduler core ktests: the rq lock handover across switch_to(),
 *              a wake between the sleeper's test and schedule(), and no
 *              voluntary yield before this CPU's scheduler runs.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <tests/ktest/ktest_harness.h>
#include <ir0/atomic.h>
#include <ir0/oops.h>
#include <ir0/percpu.h>
#include <ir0/process.h>
#include <ir0/clock.h>
#include <ir0/cpu.h>
#include <ir0/delay.h>
#include <ir0/sched.h>
#include <ir0/signals.h>

static process_t *switch_holder;
static int switch_child_ran;
static int switch_child_saw_holder_on_cpu;
static int switch_child_saw_self_on_cpu;
static unsigned int switch_child_saw_pending;
static arch_task_context_t switch_holder_arch;

/*
 * First run of the child: ret_from_fork has called schedule_tail(last). If
 * "last" was the holder, the holder's on_cpu is already 0 and no switch is
 * pending on this CPU. Switch back; the child is never resumed.
 */
static void ktest_switch_child_entry(void)
{
	switch_child_ran = 1;
	switch_child_saw_holder_on_cpu = atomic_read(&switch_holder->task.on_cpu);
	switch_child_saw_self_on_cpu =
		atomic_read(&process_get_current()->task.on_cpu);
	switch_child_saw_pending = atomic_read(&cpu_local()->switch_pending);
	sched_switch_to(switch_holder);
	panic("sched_finish_switch: the parked child was resumed");
}

/*
 * Two real switches: holder -> new kernel thread (its first run goes through
 * the ISA's ret_from_fork and schedule_tail()) -> holder (resumed in
 * sched_switch_to(), which calls finish_task_switch(last)). Each side must
 * clear the on_cpu of exactly the task that switched out, once.
 * finish_task_switch() itself panics when "last" is not the task that
 * prepare_task_switch() recorded, or when a switch is finished twice.
 */
void ktest_sched_finish_switch(void)
{
	struct ir0_cpu_local *cpu = cpu_local();
	process_state_t saved_state;
	int saved_running;
	int holder_on_cpu;
	int child_on_cpu;
	unsigned int pending;
	process_t *child;
	pid_t pid;
	int status = -1;

	KTEST_BEGIN("sched_finish_switch");
	switch_holder = process_get_current();
	KASSERT(switch_holder != NULL);
	if (!switch_holder)
	{
		KTEST_END();
		return;
	}
	pid = spawn_kernel(ktest_switch_child_entry, "ktest-switch");
	KASSERT_GT(pid, 0);
	child = pid > 0 ? process_find_by_pid(pid) : NULL;
	KASSERT(child != NULL);
	if (!child)
	{
		KTEST_END();
		return;
	}
	KASSERT_EQ(atomic_read(&child->task.on_cpu), 0);

	/*
	 * The suite runs on the boot stack with the holder as current but not
	 * yet switched to: let the holder stand for the running task, so that
	 * switching away saves this continuation into it. Its context is
	 * restored afterwards because it never really ran.
	 */
	switch_holder_arch = switch_holder->task.arch;
	saved_state = switch_holder->state;
	saved_running = cpu->sched_has_running_context;
	cpu->sched_has_running_context = 1;
	atomic_set(&switch_holder->task.on_cpu, 1);

	sched_switch_to(child);

	holder_on_cpu = atomic_read(&switch_holder->task.on_cpu);
	child_on_cpu = atomic_read(&child->task.on_cpu);
	pending = atomic_read(&cpu->switch_pending);

	atomic_set(&switch_holder->task.on_cpu, 0);
	cpu->sched_has_running_context = saved_running;
	switch_holder->task.arch = switch_holder_arch;
	switch_holder->state = saved_state;

	KASSERT_EQ(switch_child_ran, 1);
	KASSERT_EQ(switch_child_saw_holder_on_cpu, 0);
	KASSERT_EQ(switch_child_saw_self_on_cpu, 1);
	KASSERT_EQ(switch_child_saw_pending, 0);
	KASSERT(process_get_current() == switch_holder);
	KASSERT_EQ(holder_on_cpu, 1);
	KASSERT_EQ(child_on_cpu, 0);
	KASSERT_EQ(pending, 0);

	process_lifecycle_publish_exit(child, 0);
	sched_remove(child);
	KASSERT_EQ(process_wait(pid, &status, 0, NULL), pid);
	KTEST_END();
}

/*
 * A wake that lands between set_current_state(PROCESS_BLOCKED) and
 * schedule() is not lost: schedule() finds the task READY under the rq
 * lock, keeps it on its runqueue, and the woken task (promoted to be the
 * next pick) runs again without switching away. A lost wake would take it
 * off the runqueue and switch away for good.
 */
void ktest_sched_wake_before_schedule(void)
{
	struct ir0_cpu_local *cpu = cpu_local();
	process_t *self = process_get_current();
	uint64_t switches;
	int saved_running;
	int woke;
	int on_rq;
	process_state_t state;

	KTEST_BEGIN("sched_wake_before_schedule");
	KASSERT(self != NULL);
	if (!self)
	{
		KTEST_END();
		return;
	}
	KASSERT_EQ(self->task.on_rq, 1);

	/* As in sched_finish_switch: the holder stands for the running task. */
	saved_running = cpu->sched_has_running_context;
	cpu->sched_has_running_context = 1;
	atomic_set(&self->task.on_cpu, 1);
	switches = self->used.nvcsw + self->used.nivcsw;

	set_current_state(PROCESS_BLOCKED);
	woke = wake_up_process(self);
	schedule();

	state = self->state;
	on_rq = self->task.on_rq;
	atomic_set(&self->task.on_cpu, 0);
	cpu->sched_has_running_context = saved_running;

	KASSERT_EQ(woke, 1);
	KASSERT_EQ((int)state, (int)PROCESS_RUNNING);
	KASSERT_EQ(on_rq, 1);
	KASSERT_EQ((long)(self->used.nvcsw + self->used.nivcsw), (long)switches);
	KTEST_END();
}

/*
 * cpu_idle() must not lose a wakeup that arrives between the idle loop's
 * last runnable check (IRQs masked) and the sleep. Hold IRQs masked until a
 * timer tick is pending, then idle: the pending tick must end the sleep
 * itself (one tick). If cpu_idle() unmasks before the sleep instruction can
 * see the interrupt, the tick is taken first and the CPU then sleeps until
 * the following one (two ticks), as a wakeup posted by that IRQ would wait.
 *
 * A host that stalls the guest can slip a second tick in before the count is
 * read, so one clean round of a few is enough; the defect never gives one.
 */
#define IDLE_WAKE_ROUNDS 5

static uint64_t ktest_next_tick_counter(void)
{
	uint64_t tick = clock_get_tick_count();

	/* A CPU that cannot be interrupted anywhere (wasm) is here. */
	while (clock_get_tick_count() == tick)
		(void)timer_read();
	return timer_read();
}

void ktest_sched_idle_pending_wakeup(void)
{
	uint64_t period;
	uint64_t start;
	uint64_t before;
	uint64_t after;
	int round;

	KTEST_BEGIN("sched_idle_pending_wakeup");
	/* Counter cycles per tick, measured between two tick edges. */
	enable_interrupts();
	start = ktest_next_tick_counter();
	period = ktest_next_tick_counter() - start;
	for (round = 0; round < IDLE_WAKE_ROUNDS; round++)
	{
		disable_interrupts();
		/* Three tick periods with IRQs masked: a tick is surely pending. */
		start = timer_read();
		while (timer_read() - start < 3 * period)
			;
		/* Interrupts, not jiffies: a late one counts for several. */
		before = cpu_local()->local_timer_ticks;
		cpu_idle();
		after = cpu_local()->local_timer_ticks;
		enable_interrupts();
		if (after - before == 1)
			break;
	}
	KASSERT_EQ((long)(after - before), 1L);
	KTEST_END();
}

/* Queued on this CPU and never run: the suite ends it off-CPU. */
static void ktest_resched_peer_entry(void)
{
	panic("sched_cond_resched_before_start: the peer ran");
}

/*
 * Until this CPU's scheduler runs its first task, the code that runs (boot,
 * or this suite on the boot stack) is no task the scheduler can resume: a
 * switch away from it is the CPU's first switch and never comes back. So a
 * voluntary yield there does nothing, as clock_sleep() and completion waits
 * already do without a running context. A peer is queued on this CPU and a
 * reschedule is asked: cond_resched() must return to its caller.
 */
void ktest_sched_cond_resched_before_start(void)
{
	process_t *peer;
	pid_t pid;
	int status = -1;
	int yielded;

	KTEST_BEGIN("sched_cond_resched_before_start");
	KASSERT(!cpu_local()->sched_has_running_context);
	pid = spawn_kernel(ktest_resched_peer_entry, "resched-peer");
	KASSERT_GT(pid, 0);
	peer = pid > 0 ? process_find_by_pid(pid) : NULL;
	KASSERT(peer != NULL);
	if (!peer)
	{
		KTEST_END();
		return;
	}
	KASSERT_EQ(peer->task.on_rq, 1);
	KASSERT_EQ((int)peer->task.cpu, (int)cpu_id());

	resched_curr();
	yielded = cond_resched();
	KASSERT_EQ(yielded, 0);

	process_pre_zombie_teardown(peer);
	peer->exit_signal = SIGKILL;
	process_lifecycle_publish_exit(peer, 0);
	sched_remove(peer);
	process_exit_notify(peer);
	KASSERT_EQ(process_wait(pid, &status, 0, NULL), pid);
	KTEST_END();
}

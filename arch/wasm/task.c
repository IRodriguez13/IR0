/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - WebAssembly: tasks
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: task.c
 * Description: A task has two stacks: the engine's, that only the host can switch, and the shadow stack in memory, for what has an address.
 */

#include "wasm.h"

#include <ir0/context.h>
#include <ir0/context_backend.h>
#include <ir0/cpu.h>
#include <ir0/entry.h>
#include <ir0/fpu_backend.h>
#include <ir0/oops.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/task_access.h>
#include <ir0/tls.h>
#include <stdint.h>
#include <string.h>

/* What the ABI asks of a stack pointer. */
#define STACK_ALIGN 16U

void set_current_kernel_stack(struct process *p)
{
	(void)p;
}

void ret_from_fork(task_t *last, void (*fn)(void))
{
	schedule_tail(last);
	if (fn)
	{
		fn();
		panic("ret_from_fork: kernel thread returned");
	}
	ret_from_fork_to_user();
	switch_to_user_task(&process_get_current()->task);
}

/* On its own stack, for the first time. The entry of a kernel thread is its ip. */
HOST_EXPORT(ir0_task_start) void ir0_task_start(void *last)
{
	process_t *p = process_get_current();
	void (*fn)(void) = NULL;

	if (p->mode != USER_MODE)
		fn = (void (*)(void))(uintptr_t)task_get_ip(&p->task);
	ret_from_fork(last, fn);
}

/* The shadow stack a task that has never run starts with. */
static uintptr_t first_stack(task_t *task)
{
	process_t *p = task_to_process(task);
	uintptr_t top = p->mode == USER_MODE ? (uintptr_t)p->kstack_top :
					       (uintptr_t)task_get_sp(task);

	if (!top)
		panic("__switch_to: task without kernel stack");
	return top & ~(uintptr_t)(STACK_ALIGN - 1);
}

task_t *__switch_to(task_t *prev, task_t *next)
{
	uintptr_t sp = 0;

	if (!next->arch.kctx_valid)
	{
		sp = first_stack(next);
		next->arch.kctx_valid = 1;
	}
	if (task_mm_root(next))
		paging_activate_address_space((uintptr_t)task_mm_root(next));
	fpu_switch(prev, next);
	if (prev)
		prev->arch.kctx_valid = 1;
	return host_switch(prev, next, sp);
}

/*
 * The engine stack of a started task lives on the worker that began it.
 * Another CPU cannot resume it, so the scheduler keeps it there. Affinity
 * stays what the program set: a task that has not run may start elsewhere.
 */
int arch_task_only_cpu(const process_t *p)
{
	if (!p || !p->task.arch.kctx_valid)
		return -1;
	return (int)p->task.cpu;
}

void first_switch_to(struct process *next)
{
	(void)__switch_to(NULL, &next->task);
	panic("first_switch_to: the boot stack ran again");
}

/*
 * The program's state is in task->arch. What the kernel had on this stack is
 * over, as after an eret: the program's loop begins on an empty one.
 */
void switch_to_user_task(const task_t *task)
{
	process_t *p = process_get_current();

	if (!p || task != &p->task)
		panic("switch_to_user_task: not the current task");
	if (!p->kstack_top)
		panic("switch_to_user_task: task without kernel stack");
	if (process_mm_root(p))
		paging_activate_address_space((uintptr_t)process_mm_root(p));
	disable_interrupts();
	tls_restore_current();
	host_user(&p->task, (uintptr_t)p->kstack_top & ~(uintptr_t)(STACK_ALIGN - 1));
}

/* A new program: Linux starts it with every register 0. */
void switch_to_user(uintptr_t entry, uintptr_t stack_top)
{
	task_t *t = &process_get_current()->task;

	memset(&t->arch.x0, 0, 31 * sizeof(uint64_t));
	task_set_ip(t, entry);
	task_set_sp(t, stack_top);
	task_set_flags(t, 0);
	switch_to_user_task(t);
}

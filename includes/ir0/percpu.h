/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <stddef.h>
#include <stdint.h>

struct task;
struct ir0_spinlock;

/* Locks held on one CPU, outermost first (lock-order checker). */
#define IR0_LOCK_STACK_DEPTH 16U

struct ir0_held_locks
{
	unsigned int depth;
	const struct ir0_spinlock *lock[IR0_LOCK_STACK_DEPTH];
};

struct ir0_cpu_local
{
	unsigned int logical_id;
	struct task *current_task;
	uintptr_t kernel_stack_top;
	unsigned int irq_depth;
	uint64_t context_switches;
	uint64_t interrupts;
	void *irq_frame;	/* opaque ISA frame of the IRQ being handled */
	/* Set by the first switch_to() on this CPU, which leaves the boot stack. */
	int sched_has_running_context;
	/*
	 * Switch in flight on this CPU: prepare_task_switch() records the task
	 * switching out, finish_task_switch() on the resumed side checks it
	 * against switch_to()'s "last" and clears it.
	 */
	unsigned int switch_pending;
	struct task *switch_prev;
	struct ir0_held_locks held_locks;
};

struct ir0_cpu_local *cpu_local(void);
struct ir0_cpu_local *cpu_local_by_id(unsigned int cpu);
void cpu_local_set_current_task(struct task *task);
void cpu_local_set_kernel_stack(uintptr_t stack_top);
void cpu_local_irq_enter(void);
int cpu_local_irq_leave(void);
void *cpu_local_set_irq_frame(void *frame);
void *cpu_local_irq_frame(void);
void cpu_local_note_context_switch(void);

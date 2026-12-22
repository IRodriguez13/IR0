/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include "host.h"

#include <ir0/process.h>
#include <ir0/task.h>
#include <stdint.h>

/* What the files of the kernel half of hosted share. */

/*
 * Tell the address sanitizer of a switch to the stack @next_sp is in, and on
 * the other side that it was made. Nothing in a build without it.
 */
#if defined(IR0_KASAN)
void hosted_kasan_switch(uintptr_t next_sp);
void hosted_kasan_switched(void);
#else
static inline void hosted_kasan_switch(uintptr_t next_sp)
{
	(void)next_sp;
}

static inline void hosted_kasan_switched(void)
{
}
#endif

/* Register the disks the command line names. */
int hosted_disks_init(void);
/* The power operations of the platform: leaving the program. */
void hosted_platform_register(void);

/*
 * switch_<isa>.S: save this task on its stack, note that in *@prev_sp and go
 * on on @next_sp. Returns the task that ran here before.
 */
task_t *hosted_switch(task_t *prev, uint64_t *prev_sp, uint64_t next_sp);

/*
 * What the guest of a task needs that is the task's own, above its kernel
 * stack (task.c): the user registers while it is in the kernel, and the user
 * stack pointer of a task that has not run yet, which its first switch uses.
 */
struct hosted_task_area
{
	struct host_guest_regs regs;
	uint64_t first_user_sp;
};

/* The area of @p, which has a kernel stack. */
static inline struct hosted_task_area *hosted_task_area(const process_t *p)
{
	return (struct hosted_task_area *)p->kstack_top;
}

/* switch_<isa>.S: hosted_user_loop() on an empty stack, that ends at @top. */
void hosted_user_enter(uintptr_t top) __attribute__((noreturn));
void hosted_cpu_enter(uintptr_t top, void (*fn)(unsigned int cpu),
		      unsigned int cpu) __attribute__((noreturn));
/* guest.c: the current task runs in user mode, until it leaves it for good. */
void hosted_user_loop(void) __attribute__((noreturn));
/* guest.c: the guest touched @addr, that its tables allow: give it the page. */
int hosted_guest_page_fault(uintptr_t addr, int write, int exec);

/* guest_<isa>.c: the registers of @task, which goes to user mode. */
void hosted_guest_load_task(struct host_guest_regs *regs, const task_t *task);
/* guest_<isa>.c: the vector state of @task to the guest, and back. */
void hosted_guest_fpu_out(struct host_guest_regs *regs, const task_t *task);
void hosted_guest_fpu_in(const struct host_guest_regs *regs, task_t *task);
/* guest_<isa>.c: what the ISA's entries do for each reason to stop. */
void hosted_guest_syscall(struct host_guest_regs *regs);
void hosted_guest_exception(struct host_guest_regs *regs,
			    const struct host_guest_stop *stop);
void hosted_guest_interrupted(struct host_guest_regs *regs);

/* irq.c: the interrupt a guest stopped for, with its frame. */
void hosted_irq_from_user(void *frame);
/* irq.c: set when the timer went off and nothing took it yet. */
const volatile int *hosted_timer_pending(void);

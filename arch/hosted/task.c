/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: tasks
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: task.c
 * Description: Kernel stacks from the host and the switch between them. The
 *              registers of the kernel stay on the stack of the task.
 */

#include "hosted.h"

#include <arch/x86-64/sources/segment.h>
#include <asm/memory.h>
#include <asm/prctl.h>
#include <asm/segment.h>
#include <config.h>
#include <ir0/context.h>
#include <ir0/context_backend.h>
#include <ir0/entry.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/fpu_backend.h>
#include <ir0/kasan.h>
#include <ir0/oops.h>
#include <ir0/page.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/spinlock.h>
#include <ir0/task_access.h>
#include <stdint.h>

#define KSTACK_MAP_WORDS ((IR0_KSTACK_MAX_SLOTS + 63U) / 64U)
/* Above the stack of a task: its area (hosted.h), in whole pages. */
#define TASK_AREA_SIZE                                                     \
	((sizeof(struct hosted_task_area) + PAGE_SIZE_4KB - 1) &          \
	 ~(PAGE_SIZE_4KB - 1))
#define KSTACK_MAP_SIZE (IR0_PROC_KSTACK_SIZE + TASK_AREA_SIZE)

_Static_assert(PAGE_SIZE_4KB + KSTACK_MAP_SIZE <= IR0_KSTACK_SLOT_SIZE,
	       "a kernel stack slot holds the guard, the stack and the area");

static uint64_t kstack_slots[KSTACK_MAP_WORDS];
static ir0_spinlock_t kstack_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

static int kstack_slot_take(uint32_t *out)
{
	unsigned long flags = ir0_spin_lock_irqsave(&kstack_lock);
	uint32_t slot;

	for (slot = 0; slot < IR0_KSTACK_MAX_SLOTS; slot++)
	{
		uint64_t bit = 1ULL << (slot % 64U);

		if (kstack_slots[slot / 64U] & bit)
			continue;
		kstack_slots[slot / 64U] |= bit;
		ir0_spin_unlock_irqrestore(&kstack_lock, flags);
		*out = slot;
		return 0;
	}
	ir0_spin_unlock_irqrestore(&kstack_lock, flags);
	return -ENOMEM;
}

static void kstack_slot_release(uint32_t slot)
{
	unsigned long flags = ir0_spin_lock_irqsave(&kstack_lock);

	kstack_slots[slot / 64U] &= ~(1ULL << (slot % 64U));
	ir0_spin_unlock_irqrestore(&kstack_lock, flags);
}

/* The page under the stack, first of its slot, is never mapped. */
int process_kernel_stack_alloc(process_t *p)
{
	uint32_t slot;
	uintptr_t va;

	if (!p)
		return -EINVAL;
	if (p->kstack_base)
		return 0;
	if (kstack_slot_take(&slot) != 0)
		return -ENOMEM;
	va = (uintptr_t)IR0_KSTACK_VA_BASE +
	     (uintptr_t)slot * IR0_KSTACK_SLOT_SIZE + PAGE_SIZE_4KB;
	if (host_memory_map(va, KSTACK_MAP_SIZE) != 0)
	{
		kstack_slot_release(slot);
		return -ENOMEM;
	}
	/* The last task of the slot left its frames marked. */
	kasan_unpoison_range((void *)va, KSTACK_MAP_SIZE);
	__builtin_memset((void *)va, IR0_KSTACK_POISON, IR0_PROC_KSTACK_SIZE);
	p->kstack_base = (void *)va;
	p->kstack_top = va + IR0_PROC_KSTACK_SIZE;
	return 0;
}

void process_kernel_stack_free(process_t *p)
{
	uintptr_t va;

	if (!p || !p->kstack_base)
		return;
	va = (uintptr_t)p->kstack_base;
	host_memory_unmap(va, KSTACK_MAP_SIZE);
	kstack_slot_release((uint32_t)((va - IR0_KSTACK_VA_BASE) /
				       IR0_KSTACK_SLOT_SIZE));
	p->kstack_base = NULL;
	p->kstack_top = 0;
}

void set_current_kernel_stack(struct process *p)
{
	(void)p;
}

void ret_from_fork(task_t *last, void (*fn)(void))
{
	hosted_kasan_switched();
	schedule_tail(last);
	if (fn)
	{
		fn();
		panic("ret_from_fork: kernel thread returned");
	}
	ret_from_fork_to_user();
	process_get_current()->task.arch.rsp =
		hosted_task_area(process_get_current())->first_user_sp;
	switch_to_user_task(&process_get_current()->task);
}

/*
 * The stack of a task that has never run, as hosted_switch() leaves one:
 * six registers, of which rbx is the first pushed, and where to return.
 * ret_from_fork_asm calls with the stack as that return leaves it, which
 * must be 16-byte aligned (SysV ABI): two zero slots above the address.
 */
static void prepare_first_run(task_t *next)
{
	int user = (next->arch.cs & 3) != 0;
	process_t *p = task_to_process(next);
	uintptr_t top = user || p->kstack_top ? p->kstack_top : next->arch.rsp;
	uint64_t *sp;

	if (!top)
		panic("__switch_to: task without kernel stack");
	/* Its stack pointer is about to hold the kernel's. */
	if (user)
		hosted_task_area(p)->first_user_sp = next->arch.rsp;
	sp = (uint64_t *)(top & ~(uintptr_t)15);
	*--sp = 0;	/* a backtrace ends here */
	*--sp = 0;
	*--sp = (uint64_t)(uintptr_t)ret_from_fork_asm;
	*--sp = 0;	/* rbp */
	*--sp = user ? 0 : next->arch.rip;	/* rbx */
	*--sp = 0;
	*--sp = 0;
	*--sp = 0;
	*--sp = 0;
	next->arch.rsp = (uint64_t)(uintptr_t)sp;
	next->arch.kctx_valid = 1;
}

task_t *__switch_to(task_t *prev, task_t *next)
{
	/*
	 * As switch_x64.asm: a user code segment says the context holds user
	 * registers to start from (a fork child's are its parent's copy), and
	 * a task that leaves keeps a kernel continuation.
	 */
	if (!next->arch.kctx_valid || (next->arch.cs & 3))
		prepare_first_run(next);
	/* As the ISAs' switch loads CR3 or TTBR0: the guest's TLB follows. */
	if (task_mm_root(next))
		paging_activate_address_space((uintptr_t)task_mm_root(next));
	fpu_switch(prev, next);
	prev->arch.kctx_valid = 1;
	prev->arch.cs = KERNEL_CODE_SEL;
	hosted_kasan_switch(next->arch.rsp);
	prev = hosted_switch(prev, &prev->arch.rsp, next->arch.rsp);
	hosted_kasan_switched();
	return prev;
}

/*
 * The task's user state is in task->arch. What the kernel had on this
 * stack is over, as after an iretq: the guest runs on an empty one.
 */
void switch_to_user_task(const task_t *task)
{
	process_t *p = process_get_current();

	if (!p || task != &p->task)
		panic("switch_to_user_task: not the current task");
	if (process_mm_root(p))
		paging_activate_address_space((uintptr_t)process_mm_root(p));
	disable_interrupts();
	/* The frames left on the stack will never return to unpoison it. */
	kasan_unpoison_range(p->kstack_base, IR0_PROC_KSTACK_SIZE);
	hosted_user_enter(p->kstack_top);
}

/* The guest has the TLS of the task each time it runs (guest.c). */
void tls_set_base(uint64_t base)
{
	(void)base;
}

/* The host keeps the guest's GS base: IR0 Hosted does not set it. */
int64_t tls_arch_prctl(struct task *t, int code, unsigned long addr)
{
	uint64_t base = process_tls_get(task_to_process(t));

	if (code != ARCH_GET_FS)
		return -EINVAL;
	return copy_to_user((void *)(uintptr_t)addr, &base, sizeof(base)) ?
		       -EFAULT :
		       0;
}

void tls_flush_thread(struct task *t)
{
	(void)t;
}

/*
 * The segment registers are the host's, that has its own descriptors in
 * them: a program here has the flat 64-bit ones and no other.
 */
int user_ss_valid(uint16_t sel)
{
	return sel == USER_DATA_SEL;
}

void segments_fork(struct task *child, struct task *parent)
{
	(void)child;
	(void)parent;
}

void segments_get_regs(const struct task *t, uint64_t *regs)
{
	(void)t;
	(void)regs;
}

/* Any but the ones all programs have is refused. */
int segments_set_regs(struct task *t, const uint64_t *regs)
{
	(void)t;
	return (uint16_t)regs[USER_REGS_CS] == USER_CODE_SEL &&
	       regs[USER_REGS_FS_BASE] < mm_user_va_end() ? 0 : -EIO;
}

/* A started task may resume on any CPU its affinity allows. */
int task_only_cpu(const process_t *p)
{
	(void)p;
	return -1;
}

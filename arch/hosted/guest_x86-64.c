/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: user mode on x86-64
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: guest_x86-64.c
 * Description: The entries of x86-64 for a guest that stopped. Each builds
 *              the frame that syscall_64.asm or isr_stubs_64.asm would have
 *              on the stack, and runs the same C code on it; what that code
 *              leaves in the frame is what the guest resumes with.
 */

#include "guest_regs_x86-64.h"
#include "hosted.h"

#include <arch/x86-64/sources/fault.h>
#include <config.h>
#include <ir0/context.h>
#include <ir0/entry.h>
#include <ir0/irq.h>
#include <ir0/oops.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/task_ops.h>
#include <kernel/entry/syscall_dispatch.h>
#include <asm-generic/pgtable.h>
#include <asm-generic/processor.h>
#include <stdint.h>
#include <string.h>

/* Page fault error code: present, write, user, instruction fetch. */
#define X86_PF_PRESENT 0x1U
#define X86_PF_WRITE 0x2U
#define X86_PF_USER 0x4U
#define X86_PF_INSTR 0x10U
/* What a 64-bit int $0x80 is on IR0: #GP on the gate, an IDT selector. */
#define X86_GP_INT80 ((0x80U << 3) | 0x2U)
/* The vector an interrupt of the guest is given: the local timer's. */
#define GUEST_IRQ_VECTOR 236U
#define GUEST_IRQ_GPRS 15
#define GUEST_SYSCALL_SLOTS 16

/*
 * isr_stubs_64.asm: the general registers, r15 lowest, then the frame
 * the handlers get a pointer to.
 */
struct guest_irq_frame
{
	uint64_t gpr[GUEST_IRQ_GPRS];
	uint64_t vector;
	uint64_t error;
	uint64_t rip;
	uint64_t cs;
	uint64_t rflags;
	uint64_t rsp;
	uint64_t ss;
};

static const uint8_t irq_gpr[GUEST_IRQ_GPRS] = {
	GUEST_R15, GUEST_R14, GUEST_R13, GUEST_R12, GUEST_R11,
	GUEST_R10, GUEST_R9,  GUEST_R8,  GUEST_RDI, GUEST_RSI,
	GUEST_RBP, GUEST_RBX, GUEST_RDX, GUEST_RCX, GUEST_RAX,
};

/*
 * syscall_64.asm after it pushed the number: rax, then from the r9 slot up
 * r9 r8 r10 rdx rsi rdi rbx rbp r12 r13 r14 r15 rflags rip rsp.
 */
static const uint8_t syscall_slot[GUEST_SYSCALL_SLOTS] = {
	GUEST_RAX, GUEST_R9,  GUEST_R8,  GUEST_R10, GUEST_RDX, GUEST_RSI,
	GUEST_RDI, GUEST_RBX, GUEST_RBP, GUEST_R12, GUEST_R13, GUEST_R14,
	GUEST_R15, GUEST_EFL, GUEST_RIP, GUEST_RSP,
};

static void irq_frame_fill(struct guest_irq_frame *f,
			   const struct host_guest_regs *regs, uint64_t vector,
			   uint64_t error)
{
	unsigned int i;

	for (i = 0; i < GUEST_IRQ_GPRS; i++)
		f->gpr[i] = regs->reg[irq_gpr[i]];
	f->vector = vector;
	f->error = error;
	f->rip = regs->reg[GUEST_RIP];
	f->cs = USER_CODE_SEL;
	f->rflags = regs->reg[GUEST_EFL];
	f->rsp = regs->reg[GUEST_RSP];
	f->ss = USER_DATA_SEL;
}

static void irq_frame_back(struct host_guest_regs *regs,
			   const struct guest_irq_frame *f)
{
	unsigned int i;

	for (i = 0; i < GUEST_IRQ_GPRS; i++)
		regs->reg[irq_gpr[i]] = f->gpr[i];
	regs->reg[GUEST_RIP] = f->rip;
	regs->reg[GUEST_EFL] = f->rflags;
	regs->reg[GUEST_RSP] = f->rsp;
}

void hosted_guest_load_task(struct host_guest_regs *regs, const task_t *task)
{
	const arch_task_context_t *a = &task->arch;

	regs->reg[GUEST_RAX] = a->rax;
	regs->reg[GUEST_RBX] = a->rbx;
	regs->reg[GUEST_RCX] = a->rcx;
	regs->reg[GUEST_RDX] = a->rdx;
	regs->reg[GUEST_RSI] = a->rsi;
	regs->reg[GUEST_RDI] = a->rdi;
	regs->reg[GUEST_R8] = a->r8;
	regs->reg[GUEST_R9] = a->r9;
	regs->reg[GUEST_R10] = a->r10;
	regs->reg[GUEST_R11] = a->r11;
	regs->reg[GUEST_R12] = a->r12;
	regs->reg[GUEST_R13] = a->r13;
	regs->reg[GUEST_R14] = a->r14;
	regs->reg[GUEST_R15] = a->r15;
	regs->reg[GUEST_RBP] = a->rbp;
	regs->reg[GUEST_RSP] = a->rsp;
	regs->reg[GUEST_RIP] = a->rip;
	regs->reg[GUEST_EFL] = a->rflags;
}

void hosted_guest_syscall(struct host_guest_regs *regs)
{
	uint64_t f[GUEST_SYSCALL_SLOTS];
	int64_t ret;
	unsigned int i;

	for (i = 0; i < GUEST_SYSCALL_SLOTS; i++)
		f[i] = regs->reg[syscall_slot[i]];
	process_capture_syscall_frame_at_entry(&f[7], f[14]);
	enable_interrupts();
	ret = syscall_dispatch(f[0], f[6], f[5], f[4], f[3], f[2], f[1]);
	disable_interrupts();
	process_syscall_restore_exit_regs(&f[1]);
	for (i = 1; i < GUEST_SYSCALL_SLOTS; i++)
		regs->reg[syscall_slot[i]] = f[i];
	regs->reg[GUEST_RAX] = (uint64_t)ret;
	/* What the syscall instruction left in them, as sysret reads them. */
	regs->reg[GUEST_RCX] = f[14];
	regs->reg[GUEST_R11] = f[13];
}

/*
 * The host gives the error code of the host's tables: whether the page was
 * present is IR0's to say, as the CPU would have seen IR0's tables.
 */
static uint64_t page_fault_error(const struct host_guest_regs *regs)
{
	process_t *p = process_get_current();
	uint64_t error = (regs->reg[GUEST_ERR] & ~(uint64_t)X86_PF_PRESENT) |
			 X86_PF_USER;
	const uint64_t *pte;

	pte = p && process_pgd(p) ?
		      paging_get_pte(process_pgd(p), regs->reg[GUEST_CR2]) :
		      NULL;
	if (pte && pte_user(*pte) && !pte_protnone(*pte))
		error |= X86_PF_PRESENT;
	return error;
}

void hosted_guest_exception(struct host_guest_regs *regs,
			    const struct host_guest_stop *stop)
{
	struct guest_irq_frame f;
	uint64_t vector = regs->reg[GUEST_TRAPNO];
	uint64_t error = regs->reg[GUEST_ERR];

	if (stop->signal == SIGSYS)
	{
		/* A system call of another ABI: int $0x80 has no gate. */
		vector = X86_TRAP_GP;
		error = X86_GP_INT80;
	}
	else if (vector == X86_TRAP_PF)
	{
		regs->reg[GUEST_CR2] = stop->addr;
		if (hosted_guest_page_fault(stop->addr,
					    (error & X86_PF_WRITE) != 0,
					    (error & X86_PF_INSTR) != 0))
			return;
		error = page_fault_error(regs);
	}
	irq_frame_fill(&f, regs, vector, error);
	x86_exception_handle(vector, &f.vector);
	/* Whatever the fault made present, the guest has before it runs. */
	if (vector == X86_TRAP_PF)
		(void)hosted_guest_page_fault(stop->addr,
					      (error & X86_PF_WRITE) != 0,
					      (error & X86_PF_INSTR) != 0);
	irqentry_exit_to_user_mode(&f.vector);
	irq_frame_back(regs, &f);
}

void hosted_guest_interrupted(struct host_guest_regs *regs)
{
	struct guest_irq_frame f;

	irq_frame_fill(&f, regs, GUEST_IRQ_VECTOR, 0);
	hosted_irq_from_user(&f.vector);
	irq_frame_back(regs, &f);
}

/* The CR2 of the fault the current task's guest stopped for. */
uintptr_t read_fault_address(void)
{
	process_t *p = process_get_current();

	return p && p->kstack_top ?
		       (uintptr_t)hosted_task_area(p)->regs.reg[GUEST_CR2] :
		       0;
}

/*
 * exec, and the first task: a new program, with every register 0 but the
 * entry and the stack (Linux ELF_PLAT_INIT).
 */
void switch_to_user(uintptr_t entry, uintptr_t stack_top)
{
	task_t *t = &process_get_current()->task;
	arch_task_context_t *a = &t->arch;

	a->rax = a->rbx = a->rcx = a->rdx = 0;
	a->rsi = a->rdi = a->rbp = 0;
	a->r8 = a->r9 = a->r10 = a->r11 = 0;
	a->r12 = a->r13 = a->r14 = a->r15 = 0;
	a->rip = entry;
	a->rsp = stack_top;
	a->rflags = task_initial_user_status();
	a->cs = USER_CODE_SEL;
	a->ss = USER_DATA_SEL;
	switch_to_user_task(t);
}

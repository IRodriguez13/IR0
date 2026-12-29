/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: debug_trap.c
 * Description: #DB and the debug registers of a task (Linux
 *              arch/x86/kernel/hw_breakpoint.c, ptrace.c and exc_debug_*()).
 */

#include <asm/debug_trap.h>
#include <asm/debugreg.h>
#include <asm/processor-flags.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/signals.h>

/*
 * What a program may have, and all a signal frame or a tracer can ask for
 * (Linux FIX_EFLAGS, plus the ones POPF sets in ring 3): never IOPL or VM.
 */
#define X86_EFLAGS_USER                                                       \
	(X86_EFLAGS_CF | X86_EFLAGS_PF | X86_EFLAGS_AF | X86_EFLAGS_ZF |       \
	 X86_EFLAGS_SF | X86_EFLAGS_TF | X86_EFLAGS_DF | X86_EFLAGS_OF |       \
	 X86_EFLAGS_NT | X86_EFLAGS_RF | X86_EFLAGS_AC | X86_EFLAGS_ID)

#define DR_SLOTS 4U
/* DR7: the two enable bits of a slot, and its type and length. */
#define DR7_ENABLE(slot) (3ULL << ((slot) * 2U))
#define DR7_ANY_ENABLE 0xffULL
#define DR7_CONTROL_SHIFT 16U
#define DR7_CONTROL_BITS 4U
#define DR7_TYPE(control) ((control) & 3U)
#define DR7_LEN(control) ((control) >> 2)
#define DR7_TYPE_EXECUTE 0U
#define DR7_TYPE_IO 2U
/* Exact matches, for all slots (Linux DR_GLOBAL_SLOWDOWN). */
#define DR7_GLOBAL_EXACT (1ULL << 9)

uint64_t ir0_rflags_sanitize_user(uint64_t rflags)
{
	return (rflags & X86_EFLAGS_USER) | X86_EFLAGS_FIXED | X86_EFLAGS_IF;
}

static unsigned int dr7_control(uint64_t dr7, unsigned int slot)
{
	return (unsigned int)(dr7 >> (DR7_CONTROL_SHIFT +
				      slot * DR7_CONTROL_BITS)) & 0xfU;
}

/* Of the task's DR7 only what the slots in use say reaches the CPU. */
static uint64_t dr7_hardware(uint64_t dr7)
{
	uint64_t out = 0;
	unsigned int i;

	for (i = 0; i < DR_SLOTS; i++)
	{
		if (!(dr7 & DR7_ENABLE(i)))
			continue;
		out |= DR7_ENABLE(i) | DR7_GLOBAL_EXACT;
		out |= (uint64_t)dr7_control(dr7, i)
		       << (DR7_CONTROL_SHIFT + i * DR7_CONTROL_BITS);
	}
	return out;
}

void debug_trap_init(void)
{
	debug_reg_write(6, DR6_RESERVED);
	debug_reg_write(7, 0);
}

void debugregs_switch(const struct task *prev, const struct task *next)
{
	const arch_task_context_t *a = &next->arch;

	if (a->dr7 & DR7_ANY_ENABLE)
	{
		/* None may match with the address of another. */
		debug_reg_write(7, 0);
		debug_reg_write(0, a->dr0);
		debug_reg_write(1, a->dr1);
		debug_reg_write(2, a->dr2);
		debug_reg_write(3, a->dr3);
		debug_reg_write(7, dr7_hardware(a->dr7));
	}
	else if (prev && (prev->arch.dr7 & DR7_ANY_ENABLE))
		debug_reg_write(7, 0);
}

void debugregs_flush(struct task *t)
{
	arch_task_context_t *a = &t->arch;

	if ((a->dr7 & DR7_ANY_ENABLE) && t == &process_get_current()->task)
		debug_reg_write(7, 0);
	a->dr0 = 0;
	a->dr1 = 0;
	a->dr2 = 0;
	a->dr3 = 0;
	a->dr6 = 0;
	a->dr7 = 0;
}

static uint64_t *task_dr_address(struct task *t, unsigned int slot)
{
	uint64_t *const dr[DR_SLOTS] = { &t->arch.dr0, &t->arch.dr1,
					 &t->arch.dr2, &t->arch.dr3 };

	return dr[slot];
}

uint64_t ptrace_get_debugreg(struct task *t, unsigned int regno)
{
	if (regno < DR_SLOTS)
		return *task_dr_address(t, regno);
	if (regno == 6)
		return t->arch.dr6 ^ DR6_RESERVED;
	return regno == 7 ? t->arch.dr7 : 0;
}

/*
 * Linux hw_breakpoint_arch_parse(): may slot @slot of @dr7 match at @addr?
 * Never in the kernel: a match there would be the whole system's.
 */
static int slot_valid(uint64_t dr7, unsigned int slot, uint64_t addr)
{
	const unsigned int control = dr7_control(dr7, slot);
	/* Encoded 0, 1, 2, 3 for 1, 2, 8 and 4 bytes. */
	static const uint8_t len_of[] = { 1, 2, 8, 4 };
	const unsigned int len = len_of[DR7_LEN(control)];

	if (!(dr7 & DR7_ENABLE(slot)))
		return 1;
	if (DR7_TYPE(control) == DR7_TYPE_IO ||
	    (DR7_TYPE(control) == DR7_TYPE_EXECUTE && len != 1))
		return 0;
	return (addr & (len - 1U)) == 0;
}

int ptrace_set_debugreg(struct task *t, unsigned int regno, uint64_t val)
{
	unsigned int i;

	/* There is no DR4 or DR5. */
	if (regno > 7 || regno == 4 || regno == 5)
		return -EIO;
	if (regno == 6)
	{
		t->arch.dr6 = val ^ DR6_RESERVED;
		return 0;
	}
	if (val != 0 && !cpu_has_debug_registers())
		return -ENOSPC;
	if (regno < DR_SLOTS)
	{
		if (val >= mm_user_va_end() ||
		    !slot_valid(t->arch.dr7, regno, val))
			return -EINVAL;
		*task_dr_address(t, regno) = val;
		return 0;
	}
	for (i = 0; i < DR_SLOTS; i++)
	{
		if (!slot_valid(val, i, *task_dr_address(t, i)))
			return -EINVAL;
	}
	t->arch.dr7 = val;
	return 0;
}

/* DR6 with the bits that mean something set; the CPU never clears it. */
static uint64_t read_reset_dr6(void)
{
	const uint64_t dr6 = debug_reg_read(6) ^ DR6_RESERVED;

	debug_reg_write(6, DR6_RESERVED);
	return dr6;
}

/* The slots of @t in @dr6: it has bits of slots not in use too. */
static uint64_t slots_matched(const struct task *t, uint64_t dr6)
{
	uint64_t matched = 0;
	unsigned int i;

	for (i = 0; i < DR_SLOTS; i++)
	{
		if ((dr6 & (1ULL << i)) && (t->arch.dr7 & DR7_ENABLE(i)))
			matched |= 1ULL << i;
	}
	return matched;
}

int debug_trap_user(uint64_t *stack)
{
	struct task *t = &process_get_current()->task;
	const uint64_t dr6 = read_reset_dr6();
	uint64_t matched = slots_matched(t, dr6);
	unsigned int i;

	/* No reason at all: the program's own INT1. */
	if (dr6 == 0)
		return TRAP_BRKPT;
	for (i = 0; i < DR_SLOTS; i++)
	{
		if (!(matched & (1ULL << i)) ||
		    DR7_TYPE(dr7_control(t->arch.dr7, i)) != DR7_TYPE_EXECUTE)
			continue;
		/*
		 * An instruction breakpoint comes before its instruction, that
		 * RF lets run after it. The step before it goes first.
		 */
		if (dr6 & DR_STEP)
			matched &= ~(1ULL << i);
		else
			stack[4] |= X86_EFLAGS_RF;
	}
	t->arch.dr6 = (dr6 & DR_STEP) | matched;
	if (dr6 & DR_STEP)
		return TRAP_TRACE;
	return matched ? TRAP_HWBKPT : 0;
}

/*
 * The kernel has touched what the program watches, in a system call; or the
 * program's MOV SS put the trap off to the first instruction of the kernel.
 * On the stack of #DB, the GS base set, whatever the kernel was at: nothing
 * here may sleep or take a lock. The tracer reads it in DR6, and there is no
 * signal (Linux exc_debug_kernel()).
 */
void debug_trap_kernel(uint64_t *stack)
{
	struct process *p = process_get_current();
	const uint64_t dr6 = read_reset_dr6();

	if (p)
		p->task.arch.dr6 |= slots_matched(&p->task, dr6);
	/* No entry leaves TF set. */
	if (dr6 & DR_STEP)
		stack[4] &= ~X86_EFLAGS_TF;
}

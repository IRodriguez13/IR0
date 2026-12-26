/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - WebAssembly: programs
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: guest.c
 * Description: The emulator runs a program until it stops, and what stopped it goes in the registers and the frame arm64 has for an exception of EL0, to arm64's own code.
 */

#include "wasm.h"

#include <arch/arm64/sources/exc_early.h>
#include <arch/arm64/sources/fpsimd.h>
#include <asm-generic/processor.h>
#include <asm/esr.h>
#include <asm/exc_frame.h>
#include <ir0/cpu.h>
#include <ir0/entry.h>
#include <ir0/fpu_backend.h>
#include <ir0/oops.h>
#include <ir0/page.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/task_access.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* x0..x30, sp, elr and spsr (asm/exc_frame.h). */
#define FRAME_WORDS (ARM64_EXC_FRAME_SIZE / sizeof(uint64_t))
/* sp and pc follow x0..x30 in both. */
#define SHARED_WORDS (ARM64_EXC_IDX_ELR + 1)
#define PSTATE_NZCV 0xF0000000UL
/* The timer stops a program: this only has to be larger than a tick. */
#define RUN_BUDGET (1ULL << 40)

/* Fault status codes at the last level (ARM DDI 0487, ESR_ELx.ISS). */
#define FSC_TRANSLATION_L3 0x07UL
#define FSC_PERMISSION_L3 0x0FUL
#define FSC_ALIGNMENT 0x21UL

_Static_assert(offsetof(struct kw_regs, sp) == ARM64_EXC_FRAME_SP &&
	       offsetof(struct kw_regs, pc) == ARM64_EXC_FRAME_ELR,
	       "the emulator's registers begin as the exception frame does");
_Static_assert(sizeof(((struct kw_regs *)0)->v) ==
	       sizeof(((struct user_fpsimd_state *)0)->vregs),
	       "32 vector registers");

/* The vector registers of the CPU are the emulator's. */
void fpsimd_save(struct user_fpsimd_state *state)
{
	const struct kw_regs *regs = &this_wasm_cpu()->regs;

	memcpy(state->vregs, regs->v, sizeof(regs->v));
	state->fpsr = regs->fpsr;
	state->fpcr = regs->fpcr;
}

void fpsimd_load(const struct user_fpsimd_state *state)
{
	struct kw_regs *regs = &this_wasm_cpu()->regs;

	memcpy(regs->v, state->vregs, sizeof(regs->v));
	regs->fpsr = state->fpsr;
	regs->fpcr = state->fpcr;
}

void fpu_init(void)
{
	static const struct user_fpsimd_state zero;

	fpsimd_load(&zero);
}

uintptr_t read_fault_address(void)
{
	return (uintptr_t)read_sysreg(far_el1);
}

/* ESR_EL1 of a page fault: the tables say which of the two it is. */
static uint64_t fault_syndrome(const struct kw_event *ev)
{
	process_t *p = process_get_current();
	const uint64_t *pte = NULL;
	uint64_t esr;

	if (p && process_pgd(p))
		pte = paging_get_pte(process_pgd(p), ev->addr);
	esr = pte && mm_pte_present(*pte) ? FSC_PERMISSION_L3 : FSC_TRANSLATION_L3;
	if (ev->access == KW_ACCESS_EXEC)
		return esr | (ESR_EC_IABT_LOWER << ESR_EC_SHIFT);
	if (ev->access == KW_ACCESS_WRITE)
		esr |= ESR_ISS_WNR;
	return esr | (ESR_EC_DABT_LOWER << ESR_EC_SHIFT);
}

static uint64_t syndrome(uint32_t kind, const struct kw_regs *regs,
			 const struct kw_event *ev)
{
	switch (kind)
	{
	case KW_EV_SYSCALL:
		return ESR_EC_SVC64 << ESR_EC_SHIFT;
	case KW_EV_FAULT:
		return fault_syndrome(ev);
	case KW_EV_BREAKPOINT:
		return ESR_EC_BRK64 << ESR_EC_SHIFT;
	case KW_EV_MISALIGNED:
		if (ev->addr == regs->pc)
			return ESR_EC_PC_ALIGN << ESR_EC_SHIFT;
		return (ESR_EC_DABT_LOWER << ESR_EC_SHIFT) | FSC_ALIGNMENT;
	case KW_EV_ILLEGAL:
		return ESR_EC_UNKNOWN << ESR_EC_SHIFT;
	default:
		panic("wasm: the emulator stopped for no reason");
	}
}

static uint32_t run(struct wasm_cpu *c, uint64_t *frame)
{
	uint32_t kind;

	memcpy(&c->regs, frame, SHARED_WORDS * sizeof(uint64_t));
	c->regs.nzcv = (uint32_t)(frame[ARM64_EXC_IDX_SPSR] & PSTATE_NZCV);
	c->regs.tpidr_el0 = c->sysregs.tpidr_el0;
	c->emulator->budget = RUN_BUDGET;
	kw_clear_reservation(c->emulator);
	kind = kw_run(c->emulator, &c->regs);
	memcpy(frame, &c->regs, SHARED_WORDS * sizeof(uint64_t));
	frame[ARM64_EXC_IDX_SPSR] = c->regs.nzcv;
	c->sysregs.tpidr_el0 = c->regs.tpidr_el0;
	c->sysregs.elr_el1 = c->regs.pc;
	c->sysregs.spsr_el1 = c->regs.nzcv;
	c->sysregs.sp_el0 = c->regs.sp;
	return kind;
}

HOST_EXPORT(ir0_user_loop) void ir0_user_loop(void)
{
	const task_t *task = &process_get_current()->task;
	uint64_t frame[FRAME_WORDS];

	memcpy(frame, &task->arch.x0, 31 * sizeof(uint64_t));
	frame[ARM64_EXC_IDX_SP] = task_get_sp(task);
	frame[ARM64_EXC_IDX_ELR] = task_get_ip(task);
	frame[ARM64_EXC_IDX_SPSR] = task->arch.spsr_el1;
	for (;;)
	{
		struct wasm_cpu *c = this_wasm_cpu();
		uint32_t kind = run(c, frame);

		if (kind == KW_EV_INTERRUPT || kind == KW_EV_BUDGET)
		{
			arm64_save_user_tls();
			wasm_irq_run(frame);
			irqentry_exit_to_user_mode(frame);
			continue;
		}
		c->sysregs.far_el1 = c->emulator->ev.addr;
		c->sysregs.esr_el1 = syndrome(kind, &c->regs, &c->emulator->ev);
		arm64_exc_sync_lower(frame);
	}
}

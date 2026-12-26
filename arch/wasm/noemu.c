/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - WebAssembly: a kernel without an emulator
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: noemu.c
 * Description: What stands for the arm64 emulator (kwemu/kw_emu.h) when none
 *              is linked, that is without KWEMU=. It runs no instruction: the
 *              kernel boots as far as its first program, and says why it
 *              stops there.
 */

#include "wasm.h"

#include <ir0/oops.h>

void kw_cpu_init(struct kw_cpu *cpu, uint64_t size)
{
	(void)cpu;
	(void)size;
}

uint32_t kw_run(struct kw_cpu *cpu, struct kw_regs *regs)
{
	(void)cpu;
	(void)regs;
	panic("wasm: no arm64 emulator is linked in: this kernel cannot run programs");
}

void kw_set_pgd(struct kw_cpu *cpu, uint64_t pgd)
{
	cpu->pgd = pgd;
}

void kw_flush_tlb_all(struct kw_cpu *cpu)
{
	(void)cpu;
}

void kw_flush_tlb_range(struct kw_cpu *cpu, uint64_t start, uint64_t end)
{
	(void)cpu;
	(void)start;
	(void)end;
}

void kw_clear_reservation(struct kw_cpu *cpu)
{
	(void)cpu;
}

uint64_t kw_isa_supported(void)
{
	return 0;
}

uint64_t kw_set_isa(struct kw_cpu *cpu, uint64_t isa)
{
	(void)cpu;
	(void)isa;
	return 0;
}

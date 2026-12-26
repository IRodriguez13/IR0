/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - ARM64: vector registers
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: fpsimd.c
 * Description: The instructions that move them; whose they are is fpu.c's.
 */

#include "fpsimd.h"

#include <asm/sysreg.h>
#include <ir0/cpu.h>
#include <ir0/fpu_backend.h>
#include <stdint.h>

/* CPACR_EL1.FPEN = 0b11: FP/SIMD does not trap at EL0 or EL1. */
#define CPACR_EL1_FPEN (3UL << 20)

void fpsimd_save(struct user_fpsimd_state *state)
{
	uint64_t fpsr;
	uint64_t fpcr;

	__asm__ volatile(
		".arch_extension fp\n\t"
		".arch_extension simd\n\t"
		"stp q0, q1, [%2, #0]\n\t"
		"stp q2, q3, [%2, #32]\n\t"
		"stp q4, q5, [%2, #64]\n\t"
		"stp q6, q7, [%2, #96]\n\t"
		"stp q8, q9, [%2, #128]\n\t"
		"stp q10, q11, [%2, #160]\n\t"
		"stp q12, q13, [%2, #192]\n\t"
		"stp q14, q15, [%2, #224]\n\t"
		"stp q16, q17, [%2, #256]\n\t"
		"stp q18, q19, [%2, #288]\n\t"
		"stp q20, q21, [%2, #320]\n\t"
		"stp q22, q23, [%2, #352]\n\t"
		"stp q24, q25, [%2, #384]\n\t"
		"stp q26, q27, [%2, #416]\n\t"
		"stp q28, q29, [%2, #448]\n\t"
		"stp q30, q31, [%2, #480]\n\t"
		"mrs %0, fpsr\n\t"
		"mrs %1, fpcr\n\t"
		: "=&r"(fpsr), "=&r"(fpcr)
		: "r"(state->vregs)
		: "memory");
	state->fpsr = (uint32_t)fpsr;
	state->fpcr = (uint32_t)fpcr;
}

void fpsimd_load(const struct user_fpsimd_state *state)
{
	__asm__ volatile(
		".arch_extension fp\n\t"
		".arch_extension simd\n\t"
		"ldp q0, q1, [%0, #0]\n\t"
		"ldp q2, q3, [%0, #32]\n\t"
		"ldp q4, q5, [%0, #64]\n\t"
		"ldp q6, q7, [%0, #96]\n\t"
		"ldp q8, q9, [%0, #128]\n\t"
		"ldp q10, q11, [%0, #160]\n\t"
		"ldp q12, q13, [%0, #192]\n\t"
		"ldp q14, q15, [%0, #224]\n\t"
		"ldp q16, q17, [%0, #256]\n\t"
		"ldp q18, q19, [%0, #288]\n\t"
		"ldp q20, q21, [%0, #320]\n\t"
		"ldp q22, q23, [%0, #352]\n\t"
		"ldp q24, q25, [%0, #384]\n\t"
		"ldp q26, q27, [%0, #416]\n\t"
		"ldp q28, q29, [%0, #448]\n\t"
		"ldp q30, q31, [%0, #480]\n\t"
		"msr fpsr, %1\n\t"
		"msr fpcr, %2\n\t"
		:
		: "r"(state->vregs), "r"((uint64_t)state->fpsr),
		  "r"((uint64_t)state->fpcr)
		: "memory");
}

void fpu_init(void)
{
	static const struct user_fpsimd_state zero;

	write_sysreg(read_sysreg(cpacr_el1) | CPACR_EL1_FPEN, cpacr_el1);
	cpu_sync();
	fpsimd_load(&zero);
}

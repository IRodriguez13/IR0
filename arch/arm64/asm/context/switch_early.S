/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: switch_early.S
 * Description: ARM64 EL1 cooperative context switch (callee-saved + SP).
 */

	.global	arm64_cpu_switch
	.type	arm64_cpu_switch, %function
arm64_cpu_switch:
	/*
	 * x0 = prev, x1 = next — struct arm64_cpu_ctx; x2 = prev's task. The
	 * resumed side returns x2 as "last". prev == NULL (first switch from
	 * boot) saves nothing.
	 */
	cbz	x0, 1f
	stp	x19, x20, [x0, #0]
	stp	x21, x22, [x0, #16]
	stp	x23, x24, [x0, #32]
	stp	x25, x26, [x0, #48]
	stp	x27, x28, [x0, #64]
	stp	x29, x30, [x0, #80]
	mov	x9, sp
	str	x9, [x0, #96]

1:	ldp	x19, x20, [x1, #0]
	ldp	x21, x22, [x1, #16]
	ldp	x23, x24, [x1, #32]
	ldp	x25, x26, [x1, #48]
	ldp	x27, x28, [x1, #64]
	ldp	x29, x30, [x1, #80]
	ldr	x9, [x1, #96]
	bic	x9, x9, #0xf		/* AAPCS64: SP must be 16-byte aligned */
	mov	sp, x9
	mov	x0, x2
	ret
	.size	arm64_cpu_switch, .-arm64_cpu_switch

	/*
	 * First run of a task (Linux ret_from_fork): x0 = last from
	 * arm64_cpu_switch, x19 = kernel thread entry, 0 for a user task.
	 */
	.global	ret_from_fork_asm
	.type	ret_from_fork_asm, %function
ret_from_fork_asm:
	mov	x1, x19
	bl	ret_from_fork
	brk	#0
	.size	ret_from_fork_asm, .-ret_from_fork_asm

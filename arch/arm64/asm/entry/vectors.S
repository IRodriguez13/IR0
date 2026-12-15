/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: vectors.S
 * Description: EL1 exception vector table (VBAR_EL1).
 *
 * Layout: 16 entries × 0x80 bytes, table 0x800-aligned (ARM DDI 0487).
 * Every entry saves x0..x30, SP_EL0, ELR_EL1 and SPSR_EL1 (asm/exc_frame.h),
 * passes the frame to its C handler in x0 and restores it before eret.
 * The entries IR0 does not handle (SP0 mode, FIQ, SError, AArch32) report
 * which one fired and panic (Linux bad_mode()), instead of spinning.
 */

#include <asm/exc_frame.h>

	.macro	exc_save
	sub	sp, sp, #ARM64_EXC_FRAME_SIZE
	stp	x0, x1, [sp, #0]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x19, [sp, #144]
	stp	x20, x21, [sp, #160]
	stp	x22, x23, [sp, #176]
	stp	x24, x25, [sp, #192]
	stp	x26, x27, [sp, #208]
	stp	x28, x29, [sp, #224]
	str	x30, [sp, #240]
	mrs	x21, sp_el0
	mrs	x22, elr_el1
	mrs	x23, spsr_el1
	stp	x21, x22, [sp, #ARM64_EXC_FRAME_SP]
	str	x23, [sp, #ARM64_EXC_FRAME_SPSR]
	.endm

	.macro	exc_restore
	ldp	x21, x22, [sp, #ARM64_EXC_FRAME_SP]
	ldr	x23, [sp, #ARM64_EXC_FRAME_SPSR]
	msr	sp_el0, x21
	msr	elr_el1, x22
	msr	spsr_el1, x23
	ldr	x30, [sp, #240]
	ldp	x28, x29, [sp, #224]
	ldp	x26, x27, [sp, #208]
	ldp	x24, x25, [sp, #192]
	ldp	x22, x23, [sp, #176]
	ldp	x20, x21, [sp, #160]
	ldp	x18, x19, [sp, #144]
	ldp	x16, x17, [sp, #128]
	ldp	x14, x15, [sp, #112]
	ldp	x12, x13, [sp, #96]
	ldp	x10, x11, [sp, #80]
	ldp	x8, x9, [sp, #64]
	ldp	x6, x7, [sp, #48]
	ldp	x4, x5, [sp, #32]
	ldp	x2, x3, [sp, #16]
	ldp	x0, x1, [sp, #0]
	add	sp, sp, #ARM64_EXC_FRAME_SIZE
	eret
	.endm

	.macro	exc_entry, c_handler
	exc_save
	mov	x0, sp
	bl	\c_handler
	exc_restore
	.endm

	/* Entry @n of the table (offset n * 0x80); never returns. */
	.macro	exc_bad, n
exc_bad_\n:
	exc_save
	mov	x0, sp
	mov	x1, #\n
	bl	arm64_exc_bad_mode
	b	.
	.endm

	.section .vectors, "ax"
	.balign 0x800
	.global ir0_el1_vectors
ir0_el1_vectors:
	/* Current EL with SP0 */
	.org 0x000
	b	exc_bad_0
	.org 0x080
	b	exc_bad_1
	.org 0x100
	b	exc_bad_2
	.org 0x180
	b	exc_bad_3
	/* Current EL with SPx (EL1h) */
	.org 0x200
	b	exc_sync_el1h
	.org 0x280
	b	exc_irq
	.org 0x300
	b	exc_bad_6
	.org 0x380
	b	exc_bad_7
	/* Lower EL AArch64 */
	.org 0x400
	b	exc_sync_lower
	.org 0x480
	b	exc_irq
	.org 0x500
	b	exc_bad_10
	.org 0x580
	b	exc_bad_11
	/* Lower EL AArch32 */
	.org 0x600
	b	exc_bad_12
	.org 0x680
	b	exc_bad_13
	.org 0x700
	b	exc_bad_14
	.org 0x780
	b	exc_bad_15
	.org 0x800

	.text
	.align 2

exc_sync_el1h:
	exc_entry arm64_exc_sync_el1

exc_sync_lower:
	exc_entry arm64_exc_sync_lower

exc_irq:
	exc_entry arm64_exc_irq_el1

	exc_bad 0
	exc_bad 1
	exc_bad 2
	exc_bad 3
	exc_bad 6
	exc_bad 7
	exc_bad 10
	exc_bad 11
	exc_bad 12
	exc_bad 13
	exc_bad 14
	exc_bad 15

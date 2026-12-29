/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * A 64-bit program that exits with 0 when it starts with every general
 * register but the stack pointer at 0, and with 1 when not (Linux
 * ELF_PLAT_INIT). A C library's start code would hide some of them.
 */
	.text
	.globl _start
_start:
	or	%rbx, %rax
	or	%rcx, %rax
	or	%rdx, %rax
	or	%rsi, %rax
	or	%rdi, %rax
	or	%rbp, %rax
	or	%r8, %rax
	or	%r9, %rax
	or	%r10, %rax
	or	%r11, %rax
	or	%r12, %rax
	or	%r13, %rax
	or	%r14, %rax
	or	%r15, %rax
	xor	%edi, %edi
	test	%rax, %rax
	setnz	%dil
	mov	$231, %eax	/* exit_group */
	syscall
	hlt

	.section .note.GNU-stack, "", @progbits

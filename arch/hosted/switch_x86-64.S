/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * task_t *hosted_switch(task_t *prev, uint64_t *prev_sp, uint64_t next_sp)
 *
 * Keep what a C function must keep on this stack, note the stack in
 * *prev_sp and return on that of next, to whoever switched away from it,
 * with prev as the value ("last", Linux switch_to()).
 */
	.text
	.globl hosted_switch
	.type hosted_switch, @function
hosted_switch:
	pushq	%rbp
	pushq	%rbx
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	movq	%rsp, (%rsi)
	movq	%rdx, %rsp
	movq	%rdi, %rax
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbx
	popq	%rbp
	ret
	.size hosted_switch, . - hosted_switch

/* A new task: ret_from_fork(last, its function), which does not return. */
	.globl ret_from_fork_asm
	.type ret_from_fork_asm, @function
ret_from_fork_asm:
	movq	%rax, %rdi
	movq	%rbx, %rsi
	call	ret_from_fork
	ud2
	.size ret_from_fork_asm, . - ret_from_fork_asm

/*
 * void hosted_user_enter(uintptr_t top): hosted_user_loop() on the stack
 * that ends at top, as a call from there; nothing returns to the caller.
 */
	.globl hosted_user_enter
	.type hosted_user_enter, @function
hosted_user_enter:
	andq	$-16, %rdi
	movq	%rdi, %rsp
	xorl	%ebp, %ebp
	call	hosted_user_loop
	ud2
	.size hosted_user_enter, . - hosted_user_enter

	/* hosted_cpu_enter(top, fn, cpu): fn(cpu) on the stack that ends at top. */
	.globl hosted_cpu_enter
	.type hosted_cpu_enter, @function
hosted_cpu_enter:
	andq	$-16, %rdi
	movq	%rdi, %rsp
	xorl	%ebp, %ebp
	movq	%rdx, %rdi
	call	*%rsi
	ud2
	.size hosted_cpu_enter, . - hosted_cpu_enter

	.section .note.GNU-stack, "", @progbits

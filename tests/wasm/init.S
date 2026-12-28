/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The first program of the disk that tests/smoke/smoke_wasm.sh makes: what
 * arch/wasm/guest.c does with each reason for a program to stop. It uses only
 * instructions that tests/wasm/mini_a64.c knows, and says a line for each
 * step; the first that goes wrong ends it with "not ok".
 */

#define SYS_kill	129
#define SYS_write	64
#define SYS_exit	93
#define SYS_nanosleep	101
#define SYS_rt_sigaction 134
#define SYS_reboot	142
#define SYS_getpid	172
#define SYS_clone	220
#define SYS_wait4	260

#define SIGKILL		9
#define SIGUSR1		10
#define SIGSEGV		11
#define SIGILL		4
#define SIGCHLD		17

	.macro	sys nr
	mov	x8, #\nr
	svc	#0
	.endm

	.macro	say label
	adr	x1, \label
	mov	x2, #(\label\()_end - \label)
	mov	x0, #1
	sys	SYS_write
	.endm

	.macro	line label, text
\label:	.ascii	"\text\n"
\label\()_end:
	.endm

	/* x0 = 0 in the child, whose stack is a copy of this one. */
	.macro	fork
	mov	x0, #SIGCHLD
	mov	x1, #0
	mov	x2, #0
	mov	x3, #0
	mov	x4, #0
	sys	SYS_clone
	.endm

	/* The wait status of child x0 in w9, but for "core dumped". */
	.macro	wait
	sub	x1, sp, #16
	mov	x2, #0
	mov	x3, #0
	sys	SYS_wait4
	sub	x1, sp, #16
	ldr	w9, [x1]
	mov	w10, #0xff7f
	and	w9, w9, w10
	.endm

	.macro	want reg, value
	cmp	\reg, #\value
	b.ne	fail
	.endm

	.text
	.global	_start
_start:
	say	hello

	/* A page nobody has touched, and the register of thread storage. */
	ldr	x19, =data
	mov	x4, #42
	str	x4, [x19]
	ldr	x5, [x19]
	want	x5, 42
	msr	tpidr_el0, x4
	dup	v3.2d, x4
	say	zeroed

	/* The child writes on its copy of the page; this one stays. */
	fork
	cbz	x0, child_writes
	wait
	want	w9, (7 << 8)
	ldr	x5, [x19]
	want	x5, 42
	mrs	x5, tpidr_el0
	want	x5, 42
	mov	x5, v3.d[1]
	want	x5, 42
	say	forked

	/* An address that is not mapped, and an instruction that is not one. */
	fork
	cbz	x0, child_faults
	wait
	want	w9, SIGSEGV
	fork
	cbz	x0, child_illegal
	wait
	want	w9, SIGILL
	say	killed

	/* A handler, and the way back from it. */
	mov	x0, #SIGUSR1
	ldr	x1, =action
	mov	x2, #0
	mov	x3, #8
	sys	SYS_rt_sigaction
	want	x0, 0
	sys	SYS_getpid
	mov	x1, #SIGUSR1
	mov	x20, #5
	sys	SYS_kill
	want	x0, 0
	want	x20, 5
	ldr	x5, [x19]
	want	x5, SIGUSR1
	say	handled

	/* A child that never stops: only the timer gives this one the CPU. */
	fork
	cbz	x0, child_spins
	mov	x21, x0
	ldr	x0, =pause
	mov	x1, #0
	sys	SYS_nanosleep
	want	x0, 0
	mov	x0, x21
	mov	x1, #SIGKILL
	sys	SYS_kill
	mov	x0, x21
	wait
	want	w9, SIGKILL
	say	preempted

	/* The host has back the stacks of the dead: it runs out near 3000. */
	mov	x22, #6000
next_child:
	fork
	cbz	x0, child_writes
	wait
	want	w9, (7 << 8)
	sub	x22, x22, #1
	cbnz	x22, next_child
	say	many

	say	done
	ldr	x0, =0xfee1dead
	ldr	x1, =672274793
	ldr	x2, =0x4321fedc		/* power off */
	mov	x3, #0
	sys	SYS_reboot
fail:
	say	failed
	mov	x0, #1
	sys	SYS_exit

child_writes:
	mov	x4, #1
	str	x4, [x19]
	msr	tpidr_el0, x4
	dup	v3.2d, x4
	mov	x0, #7
	sys	SYS_exit
child_faults:
	mov	x4, #0
	str	x4, [x4]
	b	fail
child_illegal:
	udf	#0
	b	fail
child_spins:
	b	child_spins

handler:
	ldr	x19, =data
	str	x0, [x19]
	mov	x20, #6			/* rt_sigreturn(2) brings it back */
	ret

	.ltorg
	line	hello, "ok 1 - a program runs and writes"
	line	zeroed, "ok 2 - a page is made on its first access"
	line	forked, "ok 3 - fork: memory, TLS and vector registers of its own"
	line	killed, "ok 4 - SIGSEGV and SIGILL"
	line	handled, "ok 5 - a signal handler and its return"
	line	preempted, "ok 6 - the timer stops a program that does not"
	line	many, "ok 7 - 6000 children, one after another"
	line	done, "wasm init: all 7 done"
	line	failed, "not ok"

	.data
	.balign	8
action:	.quad	handler, 0, 0, 0	/* handler, flags, restorer, mask */
pause:	.quad	0, 50000000
	.bss
	.balign	4096
data:	.skip	8192

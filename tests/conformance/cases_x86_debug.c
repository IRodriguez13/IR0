/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_x86_debug.c
 * Description: What a debugger of x86-64 programs asks of ptrace(2): the FP
 *              and XSAVE registers, single steps, and the debug registers;
 *              and that a program that watches its own memory cannot hurt
 *              the kernel.
 */

#include "conf.h"

#if defined(__x86_64__)

#include <signal.h>
#include <sys/uio.h>

#define WAIT_MS 5000L

#define PT_TRACEME_ 0
#define PT_PEEKUSR_ 3
#define PT_POKEUSR_ 6
#define PT_CONT_ 7
#define PT_SINGLESTEP_ 9
#define PT_GETREGS_ 12
#define PT_SETREGS_ 13
#define PT_GETFPREGS_ 14
#define PT_SETFPREGS_ 15
#define PT_GETSIGINFO_ 0x4202
#define PT_GETREGSET_ 0x4204
#define PT_SETREGSET_ 0x4205
#define NT_PRFPREG_ 2
#define NT_X86_XSTATE_ 0x202

/* struct user: u_debugreg, and its size. */
#define DR(n) (848L + 8L * (n))
#define USER_END 912L
#define DR7_LOCAL(n) (1L << (2 * (n)))
#define DR7_TYPE(n, type, len) (((long)(len) << 2 | (type)) << (16 + 4 * (n)))
#define DR_EXEC 0
#define DR_WRITE 1
#define DR_IO 2
#define DR_RW 3
#define DR_LEN1 0
#define DR_LEN2 1
#define DR_LEN8 2

#define EFL_TF 0x100UL
#define FX_BYTES 512
#define FX_MXCSR 24
#define FX_XMM7 (160 + 7 * 16)
#define XS_XCR0 464
#define XS_HEADER 512
#define XS_YMM7 (576 + 7 * 16)
#define XS_MAX 4096
#define XCR0_YMM 4UL
#define TRAP_BRKPT_ 1
#define TRAP_TRACE_ 2
#define TRAP_HWBKPT_ 4
#define ARCH_SET_GS_ 0x1001
#define MOVSS_ROUNDS 50
#define STOPS_MAX 2000

/* struct user_regs_struct. */
struct regs
{
	unsigned long r15, r14, r13, r12, bp, bx, r11, r10, r9, r8, ax, cx, dx;
	unsigned long si, di, orig_ax, ip, cs, flags, sp, ss, fs_base, gs_base;
	unsigned long ds, es, fs, gs;
};

extern char dbg_step[], dbg_step1[], dbg_step2[], dbg_step3[], dbg_step4[];
extern char dbg_wrote[], dbg_read[], dbg_fn[];
void dbg_touch(volatile long *at);
long dbg_movss_syscall(const unsigned short *ss);
long dbg_movss_int80(const unsigned short *ss);
long dbg_movss_int3(const unsigned short *ss);
long dbg_step_self(void);

__asm__(".text\n"
	"dbg_step:	nop\n"
	"dbg_step1:	movl $39, %eax\n"	/* getpid */
	"dbg_step2:	syscall\n"
	"dbg_step3:	incq %rbx\n"
	"dbg_step4:	ud2\n"
	"dbg_touch:	movq $1, (%rdi)\n"
	"dbg_wrote:	movq (%rdi), %rax\n"
	"dbg_read:	nop\n"
	"dbg_fn:		ret\n"
	"dbg_movss_syscall:\n"
	"	movl $39, %eax\n"
	"	movw (%rdi), %ss\n"
	"	syscall\n"
	"	ret\n"
	"dbg_movss_int80:\n"
	"	pushq %rbx\n"
	"	movl $20, %eax\n"		/* getpid of i386 */
	"	movw (%rdi), %ss\n"
	"	int $0x80\n"
	"	popq %rbx\n"
	"	ret\n"
	"dbg_movss_int3:\n"
	"	movw (%rdi), %ss\n"
	"	int3\n"
	"	ret\n"
	"dbg_step_self:\n"
	"	pushfq\n"
	"	orq $0x100, (%rsp)\n"
	"	popfq\n"
	"	nop\n"
	"	nop\n"
	"	pushfq\n"
	"	andq $~0x100, (%rsp)\n"
	"	popfq\n"
	"	ret\n");

static volatile long g_watched[2] __attribute__((aligned(16)));
static volatile int g_traps;
static volatile int g_codes_bad;

static long pt(long request, long pid, long addr, long data)
{
	return S4(SYS_ptrace, request, pid, addr, data);
}

/* A traced child, stopped by its own SIGSTOP before @body, which exits. */
static long traced(void (*body)(void))
{
	int status;
	long pid = rt_fork();

	if (pid == 0)
	{
		if (pt(PT_TRACEME_, 0, 0, 0) != 0)
			rt_exit(120);
		(void)S2(SYS_kill, S0(SYS_getpid), SIGSTOP);
		body();
		rt_exit(121);
	}
	if (pid > 0 && (conf_child_status(pid, &status, WAIT_MS) != pid ||
			status != (SIGSTOP << 8 | 0x7f)))
		return -1;
	return pid;
}

/* The signal @pid stops with next, or -1. */
static int next_stop(long pid)
{
	int status;

	if (conf_child_status(pid, &status, WAIT_MS) != pid ||
	    (status & 0xff) != 0x7f)
		return -1;
	return status >> 8;
}

static int code_of_stop(long pid)
{
	siginfo_t info;

	return pt(PT_GETSIGINFO_, pid, 0, (long)&info) == 0 ? info.si_code : -1;
}

/* The bits of DR6 of the four slots. */
static long slots_hit(long pid)
{
	long dr6 = 0;

	return pt(PT_PEEKUSR_, pid, DR(6), (long)&dr6) == 0 ? dr6 & 0xf : -1;
}

static int resumed_ends(long pid, int want)
{
	int status;

	return pt(PT_CONT_, pid, 0, 0) == 0 &&
	       conf_child_status(pid, &status, WAIT_MS) == pid && status == want;
}

/* Stops with @g_watched[0] in xmm7, and exits 0 if it then has [1]. */
static void hold_xmm7(void)
{
	long out[2];

	__asm__ volatile("movq %1, %%xmm7\n\t"
			 "punpcklqdq %%xmm7, %%xmm7\n\t"
			 "syscall\n\t"
			 "movups %%xmm7, %0"
			 : "=m"(out)
			 : "m"(g_watched[0]), "a"(SYS_kill),
			   "D"(S0(SYS_getpid)), "S"(SIGSTOP)
			 : "rcx", "r11", "xmm7", "memory");
	rt_exit(out[0] == g_watched[1] && out[1] == g_watched[1] ? 0 : 1);
}

int x86_ptrace_fpregs(void)
{
	static unsigned char fx[FX_BYTES] __attribute__((aligned(16)));
	static unsigned char set[FX_BYTES + 8] __attribute__((aligned(16)));
	struct iovec iov = { set, sizeof(set) };
	unsigned int mxcsr = ~0U;
	unsigned long now;
	long pid;

	g_watched[0] = 0x1122334455667788L;
	g_watched[1] = 0x0102030405060708L;
	pid = traced(hold_xmm7);
	CHECK(pid > 0);
	EXPECT(pt(PT_CONT_, pid, 0, 0), 0);
	EXPECT(next_stop(pid), SIGSTOP);
	EXPECT(pt(PT_GETFPREGS_, pid, 0, (long)fx), 0);
	__builtin_memcpy(&now, fx + FX_XMM7 + 8, 8);
	EXPECT(now, g_watched[0]);
	EXPECT(pt(PT_GETREGSET_, pid, NT_PRFPREG_, (long)&iov), 0);
	EXPECT(iov.iov_len, FX_BYTES);
	CHECK(rt_memeq(set, fx, FX_BYTES));

	/* An MXCSR that would fault when loaded changes nothing. */
	__builtin_memcpy(set + FX_MXCSR, &mxcsr, 4);
	__builtin_memcpy(set + FX_XMM7, &mxcsr, 4);
	EXPECT_ERR(pt(PT_SETFPREGS_, pid, 0, (long)set), EINVAL);
	EXPECT_ERR(pt(PT_SETREGSET_, pid, NT_PRFPREG_, (long)&iov), EINVAL);
	EXPECT(pt(PT_GETFPREGS_, pid, 0, (long)set), 0);
	CHECK(rt_memeq(set, fx, FX_BYTES));
	iov.iov_len = 9;
	EXPECT_ERR(pt(PT_GETREGSET_, pid, NT_PRFPREG_, (long)&iov), EINVAL);
	EXPECT_ERR(pt(PT_GETREGSET_, pid, 0x7777, (long)&iov), EINVAL);
	EXPECT_ERR(pt(PT_GETFPREGS_, pid, 0, 8), EFAULT);

	__builtin_memcpy(fx + FX_XMM7, (const void *)&g_watched[1], 8);
	__builtin_memcpy(fx + FX_XMM7 + 8, (const void *)&g_watched[1], 8);
	EXPECT(pt(PT_SETFPREGS_, pid, 0, (long)fx), 0);
	CHECK(resumed_ends(pid, 0));
	return CONF_PASS;
}

static int cpu_osxsave(void)
{
	unsigned int a = 1;
	unsigned int b;
	unsigned int c = 0;
	unsigned int d;

	__asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
	return (c >> 27) & 1;
}

static void hold_ymm7(void)
{
	unsigned long out[4];

	__asm__ volatile("vbroadcastsd %1, %%ymm7\n\t"
			 "syscall\n\t"
			 "vmovups %%ymm7, %0"
			 : "=m"(out)
			 : "m"(g_watched[0]), "a"(SYS_kill),
			   "D"(S0(SYS_getpid)), "S"(SIGSTOP)
			 : "rcx", "r11", "xmm7", "memory");
	rt_exit(out[0] == (unsigned long)g_watched[0] &&
		out[2] == (unsigned long)g_watched[1] ? 0 : 1);
}

int x86_ptrace_xstate(void)
{
	static unsigned char xs[XS_MAX] __attribute__((aligned(64)));
	struct iovec iov = { xs, sizeof(xs) };
	unsigned int lo;
	unsigned int hi;
	unsigned long word;
	unsigned long bad = ~0UL;
	size_t size;
	long pid;

	if (!cpu_osxsave())
		return CONF_TCONF;
	__asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
	if (!(lo & XCR0_YMM))
		return CONF_TCONF;
	g_watched[0] = 0x1122334455667788L;
	g_watched[1] = 0x0102030405060708L;
	pid = traced(hold_ymm7);
	CHECK(pid > 0);
	EXPECT(pt(PT_CONT_, pid, 0, 0), 0);
	EXPECT(next_stop(pid), SIGSTOP);
	EXPECT(pt(PT_GETREGSET_, pid, NT_X86_XSTATE_, (long)&iov), 0);
	size = iov.iov_len;
	CHECK(size >= 832 && size < sizeof(xs));
	__builtin_memcpy(&word, xs + XS_XCR0, 8);
	/* All there is, or less where a host has it for itself. */
	EXPECT(word & ~(((unsigned long)hi << 32) | lo), 0);
	CHECK(word & XCR0_YMM);
	__builtin_memcpy(&word, xs + XS_YMM7, 8);
	EXPECT(word, g_watched[0]);

	/* Components the CPU has not, and a header with more in it. */
	__builtin_memcpy(&word, xs + XS_HEADER, 8);
	__builtin_memcpy(xs + XS_HEADER, &bad, 8);
	EXPECT_ERR(pt(PT_SETREGSET_, pid, NT_X86_XSTATE_, (long)&iov), EINVAL);
	__builtin_memcpy(xs + XS_HEADER, &word, 8);
	xs[XS_HEADER + 40] = 1;
	EXPECT_ERR(pt(PT_SETREGSET_, pid, NT_X86_XSTATE_, (long)&iov), EINVAL);
	xs[XS_HEADER + 40] = 0;

	__builtin_memcpy(xs + XS_YMM7, (const void *)&g_watched[1], 8);
	EXPECT(pt(PT_SETREGSET_, pid, NT_X86_XSTATE_, (long)&iov), 0);
	CHECK(resumed_ends(pid, 0));
	return CONF_PASS;
}

static void nothing(void)
{
	rt_exit(0);
}

/* One step of @pid: to @ip, the TF of the step not among its flags. */
static int step_to(long pid, const char *ip, int code)
{
	struct regs r;

	EXPECT(pt(PT_SINGLESTEP_, pid, 0, 0), 0);
	EXPECT(next_stop(pid), SIGTRAP);
	EXPECT(pt(PT_GETREGS_, pid, 0, (long)&r), 0);
	EXPECT(r.ip, (unsigned long)ip);
	EXPECT(r.flags & EFL_TF, 0);
	EXPECT(code_of_stop(pid), code);
	return CONF_PASS;
}

int x86_ptrace_singlestep(void)
{
	struct regs r;
	int status;
	long pid = traced(nothing);

	CHECK(pid > 0);
	EXPECT(pt(PT_GETREGS_, pid, 0, (long)&r), 0);
	r.ip = (unsigned long)dbg_step;
	r.bx = 41;
	EXPECT(pt(PT_SETREGS_, pid, 0, (long)&r), 0);
	/* Out of the system call it stopped in, and through another. */
	EXPECT(step_to(pid, dbg_step1, TRAP_TRACE_), CONF_PASS);
	EXPECT(step_to(pid, dbg_step2, TRAP_TRACE_), CONF_PASS);
	EXPECT(step_to(pid, dbg_step3, TRAP_BRKPT_), CONF_PASS);
	EXPECT(pt(PT_GETREGS_, pid, 0, (long)&r), 0);
	EXPECT(r.ax, pid);
	EXPECT(step_to(pid, dbg_step4, TRAP_TRACE_), CONF_PASS);
	EXPECT(pt(PT_GETREGS_, pid, 0, (long)&r), 0);
	EXPECT(r.bx, 42);
	/* And no step more once it goes on. */
	EXPECT(pt(PT_CONT_, pid, 0, 0), 0);
	EXPECT(next_stop(pid), SIGILL);
	EXPECT(pt(PT_CONT_, pid, 0, SIGILL), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status & 0x7f, SIGILL);
	return CONF_PASS;
}

static void on_usr1(int sig)
{
	(void)sig;
	g_traps++;
}

static void one_handler(void)
{
	(void)rt_sigaction(SIGUSR1, on_usr1, 0, 0);
	(void)S2(SYS_kill, S0(SYS_getpid), SIGUSR1);
	rt_exit(g_traps == 1 ? 0 : 1);
}

/*
 * A step into a signal stops at the first instruction of its handler, and
 * what the handler returns to does not trap.
 */
int x86_ptrace_step_handler(void)
{
	struct regs r;
	long pid = traced(one_handler);

	CHECK(pid > 0);
	EXPECT(pt(PT_CONT_, pid, 0, 0), 0);
	EXPECT(next_stop(pid), SIGUSR1);
	EXPECT(pt(PT_SINGLESTEP_, pid, 0, SIGUSR1), 0);
	EXPECT(next_stop(pid), SIGTRAP);
	EXPECT(pt(PT_GETREGS_, pid, 0, (long)&r), 0);
	EXPECT(r.ip, (unsigned long)on_usr1);
	CHECK(resumed_ends(pid, 0));
	return CONF_PASS;
}

/* What the debug registers are to see; a pipe gives the kernel's write. */
static void touch_all(void)
{
	int fds[2];
	long word = 5;
	int status;
	long pid;

	dbg_touch(g_watched);
	/* The kernel writes there: no signal. */
	if (S2(SYS_pipe2, fds, 0) != 0 || S3(SYS_write, fds[1], &word, 8) != 8 ||
	    S3(SYS_read, fds[0], g_watched, 8) != 8 || g_watched[0] != 5)
		rt_exit(1);
	(void)S2(SYS_kill, S0(SYS_getpid), SIGSTOP);
	/* A child has its own registers, that watch nothing. */
	pid = rt_fork();
	if (pid == 0)
	{
		g_watched[0] = 6;
		rt_exit(7);
	}
	if (rt_wait(pid, &status, 0) != pid || status != 7 << 8)
		rt_exit(2);
	rt_exit(0);
}

int x86_ptrace_watchpoint(void)
{
	const long at = (long)g_watched;
	struct regs r;
	long pid = traced(touch_all);
	long ret;

	CHECK(pid > 0);
	ret = pt(PT_POKEUSR_, pid, DR(0), at);
	if (ret == -ENOSPC)
	{
		(void)S2(SYS_kill, pid, SIGKILL);
		(void)conf_child_status(pid, 0, WAIT_MS);
		return CONF_TCONF;
	}
	EXPECT(ret, 0);
	EXPECT(pt(PT_POKEUSR_, pid, DR(7),
		  DR7_LOCAL(0) | DR7_TYPE(0, DR_WRITE, DR_LEN8)), 0);
	EXPECT(pt(PT_PEEKUSR_, pid, DR(0), (long)&ret), 0);
	EXPECT(ret, at);
	EXPECT(pt(PT_CONT_, pid, 0, 0), 0);
	EXPECT(next_stop(pid), SIGTRAP);
	EXPECT(code_of_stop(pid), TRAP_HWBKPT_);
	EXPECT(pt(PT_GETREGS_, pid, 0, (long)&r), 0);
	EXPECT(r.ip, (unsigned long)dbg_wrote);
	EXPECT(slots_hit(pid), 1);
	EXPECT(pt(PT_POKEUSR_, pid, DR(6), 0), 0);
	EXPECT(slots_hit(pid), 0);

	/* A read, only seen by the other type; then an instruction. */
	EXPECT(pt(PT_POKEUSR_, pid, DR(2), (long)dbg_fn), 0);
	EXPECT(pt(PT_POKEUSR_, pid, DR(7),
		  DR7_LOCAL(0) | DR7_TYPE(0, DR_RW, DR_LEN8) | DR7_LOCAL(2)), 0);
	EXPECT(pt(PT_CONT_, pid, 0, 0), 0);
	EXPECT(next_stop(pid), SIGTRAP);
	EXPECT(pt(PT_GETREGS_, pid, 0, (long)&r), 0);
	EXPECT(r.ip, (unsigned long)dbg_read);
	EXPECT(slots_hit(pid), 1);
	EXPECT(pt(PT_CONT_, pid, 0, 0), 0);
	EXPECT(next_stop(pid), SIGTRAP);
	EXPECT(code_of_stop(pid), TRAP_HWBKPT_);
	EXPECT(pt(PT_GETREGS_, pid, 0, (long)&r), 0);
	EXPECT(r.ip, (unsigned long)dbg_fn);
	EXPECT(slots_hit(pid), 4);

	/* Only the writes from here: the kernel's in read(2). */
	EXPECT(pt(PT_POKEUSR_, pid, DR(6), 0), 0);
	EXPECT(pt(PT_POKEUSR_, pid, DR(7),
		  DR7_LOCAL(0) | DR7_TYPE(0, DR_WRITE, DR_LEN8)), 0);
	EXPECT(pt(PT_CONT_, pid, 0, 0), 0);
	EXPECT(next_stop(pid), SIGSTOP);
	/* The child writes, then the parent sees SIGCHLD and ends. */
	EXPECT(pt(PT_CONT_, pid, 0, 0), 0);
	EXPECT(next_stop(pid), SIGCHLD);
	CHECK(resumed_ends(pid, 0));
	return CONF_PASS;
}

/* No tracer watches the kernel, nor gives the CPU what it refuses. */
int x86_ptrace_debugreg_bounds(void)
{
	static const long bad_dr7[] = {
		DR7_LOCAL(1) | DR7_TYPE(1, DR_IO, DR_LEN1),
		DR7_LOCAL(1) | DR7_TYPE(1, DR_EXEC, DR_LEN2),
		DR7_LOCAL(1) | DR7_TYPE(1, DR_WRITE, DR_LEN8),
		DR7_LOCAL(1) | DR7_TYPE(1, DR_WRITE, DR_LEN2),
	};
	long pid = traced(nothing);
	long word;
	size_t i;

	CHECK(pid > 0);
	EXPECT_ERR(pt(PT_PEEKUSR_, pid, DR(0) + 1, (long)&word), EIO);
	EXPECT_ERR(pt(PT_PEEKUSR_, pid, USER_END, (long)&word), EIO);
	EXPECT_ERR(pt(PT_PEEKUSR_, pid, -8, (long)&word), EIO);
	EXPECT_ERR(pt(PT_POKEUSR_, pid, USER_END, 0), EIO);
	EXPECT_ERR(pt(PT_POKEUSR_, pid, 300, 0), EIO);
	EXPECT_ERR(pt(PT_POKEUSR_, pid, 304, 0), EIO);
	EXPECT_ERR(pt(PT_POKEUSR_, pid, DR(4), 0), EIO);
	EXPECT_ERR(pt(PT_POKEUSR_, pid, DR(5), 0), EIO);
	word = pt(PT_POKEUSR_, pid, DR(1), (long)g_watched + 1);
	if (word != -ENOSPC)
	{
		EXPECT(word, 0);
		for (i = 0; i < sizeof(bad_dr7) / sizeof(bad_dr7[0]); i++)
		{
			EXPECT_ERR(pt(PT_POKEUSR_, pid, DR(7), bad_dr7[i]),
				   EINVAL);
			EXPECT(pt(PT_PEEKUSR_, pid, DR(7), (long)&word), 0);
			EXPECT(word, 0);
		}
		/* An address in use, moved where its length does not fit. */
		EXPECT(pt(PT_POKEUSR_, pid, DR(1), (long)g_watched), 0);
		EXPECT(pt(PT_POKEUSR_, pid, DR(7), bad_dr7[2]), 0);
		EXPECT_ERR(pt(PT_POKEUSR_, pid, DR(1), (long)g_watched + 4),
			   EINVAL);
	}
	/* IR0 refuses it to all; Linux to those without CAP_SYS_ADMIN. */
	if (conf_guest)
	{
		CHECK(pt(PT_POKEUSR_, pid, DR(0), -4096L) < 0);
		CHECK(pt(PT_POKEUSR_, pid, DR(0), 0x800000000000L) < 0);
	}
	CHECK(resumed_ends(pid, 0));
	return CONF_PASS;
}

/* A register of struct user, written alone. */
int x86_ptrace_pokeuser(void)
{
	struct regs r;
	unsigned long word;
	long pid = traced(nothing);

	CHECK(pid > 0);
	EXPECT(pt(PT_GETREGS_, pid, 0, (long)&r), 0);
	EXPECT(pt(PT_POKEUSR_, pid, __builtin_offsetof(struct regs, bx), 77), 0);
	EXPECT(pt(PT_PEEKUSR_, pid, __builtin_offsetof(struct regs, bx),
		  (long)&word), 0);
	EXPECT(word, 77);
	r.bx = 77;
	EXPECT_ERR(pt(PT_POKEUSR_, pid, __builtin_offsetof(struct regs, cs),
		      0x10), EIO);
	EXPECT_ERR(pt(PT_POKEUSR_, pid, __builtin_offsetof(struct regs, fs_base),
		      -4096L), EIO);
	EXPECT(pt(PT_GETREGS_, pid, 0, (long)&r), 0);
	EXPECT(r.bx, 77);
	EXPECT(r.cs & 3, 3);
	(void)S2(SYS_kill, pid, SIGKILL);
	(void)conf_child_status(pid, 0, WAIT_MS);
	return CONF_PASS;
}

/* The selector that MOV SS loads is what is watched. */
static void movss_all(void)
{
	unsigned short *ss = (unsigned short *)(uintptr_t)g_watched;
	int i;

	/* A GS base of its own shows a kernel that runs with it. */
	(void)S2(SYS_arch_prctl, ARCH_SET_GS_, 0x1000);
	__asm__ volatile("movw %%ss, %0" : "=m"(*ss));
	for (i = 0; i < MOVSS_ROUNDS; i++)
	{
		if (dbg_movss_syscall(ss) != S0(SYS_getpid))
			rt_exit(1);
		(void)dbg_movss_int80(ss);
		(void)dbg_movss_int3(ss);
	}
	rt_exit(0);
}

/*
 * MOV SS puts the trap of its own read off until after the next instruction:
 * one that enters the kernel takes it there (CVE-2018-8897).
 */
int x86_movss_watchpoint(void)
{
	long pid = traced(movss_all);
	int status = 0;
	int stops;
	long ret;

	CHECK(pid > 0);
	ret = pt(PT_POKEUSR_, pid, DR(0), (long)g_watched);
	if (ret == -ENOSPC)
	{
		(void)S2(SYS_kill, pid, SIGKILL);
		(void)conf_child_status(pid, 0, WAIT_MS);
		return CONF_TCONF;
	}
	EXPECT(ret, 0);
	EXPECT(pt(PT_POKEUSR_, pid, DR(7),
		  DR7_LOCAL(0) | DR7_TYPE(0, DR_RW, DR_LEN2)), 0);
	for (stops = 0; stops < STOPS_MAX; stops++)
	{
		EXPECT(pt(PT_CONT_, pid, 0, 0), 0);
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		if ((status & 0xff) != 0x7f)
			break;
		EXPECT(status >> 8, SIGTRAP);
	}
	EXPECT(status, 0);
	CHECK(stops >= MOVSS_ROUNDS);
	return CONF_PASS;
}

static volatile int g_code_want;

static void on_trap(int sig, siginfo_t *info, void *context)
{
	(void)sig;
	(void)context;
	g_traps++;
	if (info->si_code != g_code_want)
		g_codes_bad++;
}

/*
 * A program that sets TF gets a SIGTRAP after each of its instructions, those
 * of the handler not among them.
 */
int x86_trap_flag_steps(void)
{
	struct ksigaction old;

	EXPECT(rt_sigaction(SIGTRAP, (void (*)(int))(void *)on_trap, SA_SIGINFO,
			    &old), 0);
	g_traps = 0;
	g_codes_bad = 0;
	g_code_want = TRAP_TRACE_;
	(void)dbg_step_self();
	EXPECT(g_codes_bad, 0);
	EXPECT(g_traps, 5);
	EXPECT(rt_sigaction(SIGTRAP, old.handler, old.flags, 0), 0);
	return CONF_PASS;
}

#else

#define X86_ONLY(name)                                                       \
	int name(void)                                                       \
	{                                                                    \
		return CONF_TCONF;                                           \
	}

X86_ONLY(x86_ptrace_fpregs)
X86_ONLY(x86_ptrace_xstate)
X86_ONLY(x86_ptrace_singlestep)
X86_ONLY(x86_ptrace_step_handler)
X86_ONLY(x86_ptrace_watchpoint)
X86_ONLY(x86_ptrace_debugreg_bounds)
X86_ONLY(x86_ptrace_pokeuser)
X86_ONLY(x86_movss_watchpoint)
X86_ONLY(x86_trap_flag_steps)

#endif

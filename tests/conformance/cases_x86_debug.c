/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_x86_debug.c
 * Description: What a debugger of x86-64 programs asks of ptrace(2): the FP
 *              and XSAVE registers.
 */

#include "conf.h"

#if defined(__x86_64__)

#include <signal.h>
#include <sys/uio.h>

#define WAIT_MS 5000L

#define PT_TRACEME_ 0
#define PT_CONT_ 7
#define PT_GETFPREGS_ 14
#define PT_SETFPREGS_ 15
#define PT_GETREGSET_ 0x4204
#define PT_SETREGSET_ 0x4205
#define NT_PRFPREG_ 2
#define NT_X86_XSTATE_ 0x202

#define FX_BYTES 512
#define FX_MXCSR 24
#define FX_XMM7 (160 + 7 * 16)
#define XS_XCR0 464
#define XS_HEADER 512
#define XS_YMM7 (576 + 7 * 16)
#define XS_MAX 4096
#define XCR0_YMM 4UL

static volatile long g_watched[2] __attribute__((aligned(16)));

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

#else

#define X86_ONLY(name)                                                       \
	int name(void)                                                       \
	{                                                                    \
		return CONF_TCONF;                                           \
	}

X86_ONLY(x86_ptrace_fpregs)
X86_ONLY(x86_ptrace_xstate)

#endif

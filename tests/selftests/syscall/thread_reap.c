/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: thread_reap.c
 * Description: A thread (CLONE_THREAD) that exits is released at once
 *              (Linux exit_notify() autoreap): tgkill(2) then finds no
 *              such thread, without anyone calling wait(2).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#ifdef IR0_SELFTEST_NOLIBC
#include "ir0/nolibc.h"
#define SYS_tgkill 131
#else
#include <errno.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#endif

#include "ir0/ksft.h"

#define T_ESRCH 3
#define T_CLONE_THREAD_FLAGS 0x10f00UL /* CLONE_VM|FS|FILES|SIGHAND|THREAD */
#define T_STACK 8192UL

static unsigned char g_stack[T_STACK] __attribute__((aligned(16)));
static volatile int g_done;

/* Run @fn on @stack_top in a new thread that exits when @fn returns. */
static long t_thread_start(void (*fn)(void), void *stack_top)
{
	void **sp = (void **)stack_top - 2;

	sp[0] = (void *)fn;
#if defined(__x86_64__)
	register long r10 __asm__("r10") = 0;
	register long r8 __asm__("r8") = 0;
	long ret;

	__asm__ volatile("syscall\n\t"
			 "test %%rax, %%rax\n\t"
			 "jnz 1f\n\t"
			 "pop %%rax\n\t"
			 "pop %%rcx\n\t"
			 "call *%%rax\n\t"
			 "mov $60, %%eax\n\t"
			 "xor %%edi, %%edi\n\t"
			 "syscall\n\t"
			 "1:"
			 : "=a"(ret)
			 : "0"((long)SYS_clone), "D"(T_CLONE_THREAD_FLAGS),
			   "S"(sp), "d"(0L), "r"(r10), "r"(r8)
			 : "rcx", "r11", "memory");
	return ret;
#else
	register long x8 __asm__("x8") = SYS_clone;
	register long x0 __asm__("x0") = (long)T_CLONE_THREAD_FLAGS;
	register long x1 __asm__("x1") = (long)sp;
	register long x2 __asm__("x2") = 0;
	register long x3 __asm__("x3") = 0;
	register long x4 __asm__("x4") = 0;

	__asm__ volatile("svc #0\n\t"
			 "cbnz x0, 1f\n\t"
			 "ldr x9, [sp], #16\n\t"
			 "blr x9\n\t"
			 "mov x8, #93\n\t"
			 "mov x0, #0\n\t"
			 "svc #0\n\t"
			 "1:"
			 : "+r"(x0)
			 : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4)
			 : "x9", "x30", "memory");
	return x0;
#endif
}

static void t_sleep_ms(long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	nanosleep(&ts, 0);
}

static void t_thread(void)
{
	g_done = 1;
}

int main(void)
{
	long tid;
	long pid = syscall(SYS_getpid);
	long r = 0;
	int i;

	ksft_set_plan(1);
	tid = t_thread_start(t_thread, g_stack + sizeof(g_stack));
	for (i = 0; tid > 0 && !g_done && i < 200; i++)
		t_sleep_ms(10);
	/* Released threads are gone: tgkill(tgid, tid, 0) is ESRCH. */
	for (i = 0; tid > 0 && g_done && i < 100; i++)
	{
		r = syscall(SYS_tgkill, pid, tid, 0);
		if (r < 0 && errno == T_ESRCH)
			break;
		t_sleep_ms(10);
	}
	ksft_test_result(tid > 0 && g_done && r < 0 && errno == T_ESRCH,
			 "thread_released_at_exit");
	t_sleep_ms(1000); /* As init, let the console drain before the exit. */
	return ksft_exit();
}

/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: thread_wait.c
 * Description: wait(2) never reports a CLONE_THREAD task (Linux: threads
 *              are not children), and a thread group leader that exited is
 *              reported only once its whole group has exited.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#ifdef IR0_SELFTEST_NOLIBC
#include "ir0/nolibc.h"
#define SYS_exit_group 94
#else
#include <errno.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

#include "ir0/ksft.h"

#define T_ECHILD 10
#define T_WNOHANG 1
#define T_WALL 0x40000000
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

static volatile int g_go;

/* Blocks until the main thread lets it go, then exits (SYS_exit). */
static void t_waiting_thread(void)
{
	while (!g_go)
		t_sleep_ms(10);
}

/* The last thread of the group: exit_group(2) after the leader is gone. */
static void t_last_thread(void)
{
	t_sleep_ms(300);
	syscall(SYS_exit_group, 7);
}

int main(void)
{
	long tid;
	long r;
	long r1;
	long r2;
	int st = 0;
	int pid;
	int err;

	ksft_set_plan(2);

	/* 1: a live thread is no child: wait4(-1, WNOHANG|__WALL) is ECHILD. */
	tid = t_thread_start(t_waiting_thread, g_stack + sizeof(g_stack));
	r = syscall(SYS_wait4, -1, (long)&st, T_WNOHANG | T_WALL, 0);
	err = errno;
	g_go = 1;
	t_sleep_ms(100);
	ksft_test_result(tid > 0 && r < 0 && err == T_ECHILD, "thread_not_waitable");

	/* 2: the exited leader waits for its last thread before wait(2) sees it. */
	pid = fork();
	if (pid == 0)
	{
		if (t_thread_start(t_last_thread, g_stack + sizeof(g_stack)) <= 0)
			syscall(SYS_exit_group, 1);
		syscall(SYS_exit, 3);
	}
	t_sleep_ms(100);
	r1 = syscall(SYS_wait4, pid, (long)&st, T_WNOHANG | T_WALL, 0);
	r2 = syscall(SYS_wait4, pid, (long)&st, 0, 0);
	ksft_test_result(pid > 0 && r1 == 0 && r2 == pid && WIFEXITED(st),
			 "leader_reported_after_group");
	t_sleep_ms(1000); /* As init, let the console drain before the exit. */
	return ksft_exit();
}

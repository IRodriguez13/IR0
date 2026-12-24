/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fault.c
 * Description: User page-fault selftest: anonymous demand paging, SIGSEGV
 *              on an unmapped access (logged when it kills, quiet when the
 *              task handles it), through the common MM handler.
 */

/* SPDX-License-Identifier: GPL-3.0-only */


#include "ir0/ksft.h"

#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAULT_PAGE_SIZE 4096UL
#define FAULT_UNMAPPED_ADDR 0x8UL
/* Where the handled fault lands; the runner checks the log never names it. */
#define FAULT_HANDLED_ADDR 0x7770UL

static sigjmp_buf fault_env;

/* Two untouched anonymous pages must fault in and keep what was written. */
static int lazy_anon_rw(void)
{
	volatile unsigned char *p;
	unsigned long i;

	p = mmap(0, 2 * FAULT_PAGE_SIZE, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED)
	{
		ksft_print_num("mmap_errno", errno);
		return 0;
	}

	for (i = 0; i < 2; i++)
		p[i * FAULT_PAGE_SIZE + 7] = (unsigned char)(0xa5 + i);
	for (i = 0; i < 2; i++)
		if (p[i * FAULT_PAGE_SIZE + 7] != (unsigned char)(0xa5 + i))
		{
			ksft_print_num("readback_page", (long)i);
			return 0;
		}
	return 1;
}

/*
 * Precondition for segv_child_killed: a fork child resumes with its own user
 * registers and runs its post-fork code (corrupt registers would crash it).
 */
static int fork_child_exit_status(void)
{
	int status = 0;
	int pid;

	pid = fork();
	if (pid < 0)
	{
		ksft_print_num("fork_errno", errno);
		return 0;
	}
	if (pid == 0)
		_exit(42);
	if (wait4(pid, &status, 0, 0) != pid)
	{
		ksft_print_num("wait4_errno", errno);
		return 0;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 42)
	{
		ksft_print_num("wait_status", status);
		return 0;
	}
	return 1;
}

/* A store to an unmapped address must kill the task with SIGSEGV. */
static int segv_child_killed(void)
{
	int status = 0;
	int pid;

	pid = fork();
	if (pid < 0)
	{
		ksft_print_num("fork_errno", errno);
		return 0;
	}
	if (pid == 0)
	{
		*(volatile unsigned long *)FAULT_UNMAPPED_ADDR = 1;
		_exit(0);
	}
	if (wait4(pid, &status, 0, 0) != pid)
	{
		ksft_print_num("wait4_errno", errno);
		return 0;
	}
	if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGSEGV)
	{
		ksft_print_num("wait_status", status);
		return 0;
	}
	return 1;
}

static void fault_recover(int sig)
{
	(void)sig;
	siglongjmp(fault_env, 1);
}

/*
 * A task that handles its own SIGSEGV goes on, and the kernel does not
 * log the fault (Linux show_unhandled_signals): the JVM does this for
 * every implicit null check.
 */
static int segv_handled_quiet(void)
{
	struct sigaction sa = { 0 };

	sa.sa_handler = fault_recover;
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGSEGV, &sa, 0) != 0)
		return 0;
	if (sigsetjmp(fault_env, 1) == 0)
	{
		(void)*(volatile unsigned long *)FAULT_HANDLED_ADDR;
		return 0;
	}
	sa.sa_handler = SIG_DFL;
	(void)sigaction(SIGSEGV, &sa, 0);
	return 1;
}

int main(void)
{
	ksft_set_plan(4);
	ksft_test_result(lazy_anon_rw(), "lazy_anon_rw");
	ksft_test_result(fork_child_exit_status(), "fork_child_exit_status");
	ksft_test_result(segv_child_killed(), "segv_child_killed");
	ksft_test_result(segv_handled_quiet(), "segv_handled_quiet");
	return ksft_exit();
}

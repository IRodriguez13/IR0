/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_ptrace.c
 * Description: ptrace(2) as Linux runs it: a tracer sees its tracee's
 *              stops in wait(2), decides its signals, reads its syscalls,
 *              registers and memory, and lets it go.
 */

#include "conf.h"
#include <signal.h>

#define WAIT_MS 5000L
#define SYSCALL_STOPS_MAX 40
#define PEEK_WORD 0x1234L
#define POKE_WORD 42L

/* <linux/ptrace.h> values, not in every libc. */
#define PT_TRACEME 0
#define PT_PEEKDATA 2
#define PT_POKEDATA 5
#define PT_CONT 7
#define PT_ATTACH 16
#define PT_DETACH 17
#define PT_SYSCALL 24
#define PT_SETOPTIONS 0x4200
#define PT_GETEVENTMSG 0x4201
#define PT_GETSIGINFO 0x4202
#define PT_GETREGSET 0x4204
#define PT_SEIZE 0x4206
#define PT_GET_SYSCALL_INFO 0x420e
#define PT_O_TRACESYSGOOD 0x01
#define PT_O_TRACEEXEC 0x10
/* No PTRACE_O_* has this bit. */
#define PT_O_INVALID 0x1000000
#define PT_EVENT_EXEC 4
#define PT_INFO_ENTRY 1
#define PT_INFO_EXIT 2
#define PT_NT_PRSTATUS 1

#define PT_STOPPED(s) (((s) & 0xff) == 0x7f)
#define PT_STOPSIG(s) (((s) >> 8) & 0xff)
#define PT_EVENT(s) (((s) >> 8) & 0xffff)

/* struct ptrace_syscall_info. */
struct pt_syscall_info
{
	unsigned char op;
	unsigned char pad[3];
	unsigned int arch;
	unsigned long ip;
	unsigned long sp;
	union
	{
		struct
		{
			unsigned long nr;
			unsigned long args[6];
		} entry;
		struct
		{
			long rval;
			unsigned char is_error;
		} exit;
	} u;
};

struct pt_iovec
{
	void *base;
	unsigned long len;
};

static volatile long g_word = PEEK_WORD;

static long pt(long request, long pid, long addr, long data)
{
	return S4(SYS_ptrace, request, pid, addr, data);
}

/*
 * A child traced by this process, stopped by its own SIGSTOP; once let go
 * it runs @body, which does not return.
 */
static long traced_child(void (*body)(void))
{
	long pid = rt_fork();

	if (pid == 0)
	{
		if (pt(PT_TRACEME, 0, 0, 0) != 0)
			rt_exit(120);
		(void)S2(SYS_kill, S0(SYS_getpid), SIGSTOP);
		body();
	}
	return pid;
}

/* The next stop of @pid, or -1 when it is not a stop. */
static int next_stop(long pid, int *status)
{
	if (conf_child_status(pid, status, WAIT_MS) != pid ||
	    !PT_STOPPED(*status))
		return -1;
	return PT_STOPSIG(*status);
}

static void exit_seven(void)
{
	rt_exit(7);
}

static void raise_two(void)
{
	(void)S2(SYS_kill, S0(SYS_getpid), SIGUSR1);
	(void)S2(SYS_kill, S0(SYS_getpid), SIGUSR2);
	rt_exit(3);
}

static void call_getppid(void)
{
	(void)S0(SYS_getppid);
	rt_exit(0);
}

static void exit_word(void)
{
	rt_exit((int)g_word);
}

static void exec_exit_five(void)
{
	char *argv[] = { (char *)conf_self, (char *)"--probe", (char *)"exit",
			 (char *)"5", 0 };

	(void)S3(SYS_execve, conf_self, argv, 0);
	rt_exit(121);
}

static void sleep_forever(void)
{
	for (;;)
		rt_sleep_ms(1000);
}

/* PTRACE_TRACEME: the child's SIGSTOP is a stop its parent waits for. */
int ptrace_traceme_stop(void)
{
	int status = 0;
	long pid = traced_child(exit_seven);

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 7);
	return CONF_PASS;
}

/*
 * Each signal stops the tracee first; resuming with 0 drops it, with
 * another signal delivers that one instead.
 */
int ptrace_signal_stops(void)
{
	siginfo_t info;
	int status = 0;
	long pid = traced_child(raise_two);

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(next_stop(pid, &status), SIGUSR1);
	EXPECT(pt(PT_GETSIGINFO, pid, 0, (long)&info), 0);
	EXPECT(info.si_signo, SIGUSR1);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(next_stop(pid, &status), SIGUSR2);
	EXPECT(pt(PT_CONT, pid, 0, SIGTERM), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_SIGNALED(status));
	EXPECT(RT_TERMSIG(status), SIGTERM);
	return CONF_PASS;
}

/*
 * PTRACE_SYSCALL stops at the entry and the exit of each call, with
 * SIGTRAP | 0x80 under PTRACE_O_TRACESYSGOOD; the call and its result
 * are in PTRACE_GET_SYSCALL_INFO, the registers in PTRACE_GETREGSET.
 */
int ptrace_syscall_stops(void)
{
	struct pt_syscall_info info;
	unsigned long regs[64];
	struct pt_iovec iov;
	int saw_entry = 0;
	int saw_exit = 0;
	int status = 0;
	long pid = traced_child(call_getppid);
	int i;

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_SETOPTIONS, pid, 0, PT_O_TRACESYSGOOD), 0);
	for (i = 0; i < SYSCALL_STOPS_MAX; i++)
	{
		EXPECT(pt(PT_SYSCALL, pid, 0, 0), 0);
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		if (!PT_STOPPED(status))
			break;
		EXPECT(PT_STOPSIG(status), SIGTRAP | 0x80);
		CHECK(pt(PT_GET_SYSCALL_INFO, pid, sizeof(info),
			 (long)&info) > 0);
		CHECK(info.arch != 0);
		if (info.op == PT_INFO_ENTRY && info.u.entry.nr == SYS_getppid)
		{
			saw_entry = 1;
			iov.base = regs;
			iov.len = sizeof(regs);
			EXPECT(pt(PT_GETREGSET, pid, PT_NT_PRSTATUS,
				  (long)&iov), 0);
			CHECK(iov.len > 0 && iov.len < sizeof(regs));
		}
		else if (info.op == PT_INFO_EXIT && saw_entry && !saw_exit)
		{
			EXPECT(info.u.exit.rval, S0(SYS_getpid));
			EXPECT(info.u.exit.is_error, 0);
			saw_exit = 1;
		}
	}
	CHECK(saw_entry && saw_exit);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 0);
	return CONF_PASS;
}

/* PEEKDATA reads a word of the stopped tracee, POKEDATA writes one. */
int ptrace_peek_poke(void)
{
	long word = 0;
	int status = 0;
	long pid = traced_child(exit_word);

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_PEEKDATA, pid, (long)&g_word, (long)&word), 0);
	EXPECT(word, PEEK_WORD);
	EXPECT(pt(PT_POKEDATA, pid, (long)&g_word, POKE_WORD), 0);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), POKE_WORD);
	return CONF_PASS;
}

/*
 * PTRACE_ATTACH stops the task with SIGSTOP; a task has one tracer, never
 * itself; requests need it stopped; DETACH lets it run on.
 */
int ptrace_attach_detach(void)
{
	int status = 0;
	long pid = rt_fork();

	CHECK(pid >= 0);
	if (pid == 0)
		sleep_forever();
	EXPECT_ERR(pt(PT_CONT, pid, 0, 0), ESRCH);
	EXPECT_ERR(pt(PT_ATTACH, S0(SYS_getpid), 0, 0), EPERM);
	EXPECT(pt(PT_ATTACH, pid, 0, 0), 0);
	EXPECT_ERR(pt(PT_ATTACH, pid, 0, 0), EPERM);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_DETACH, pid, 0, 0), 0);
	EXPECT_ERR(pt(PT_CONT, pid, 0, 0), ESRCH);
	rt_sleep_ms(20);
	EXPECT(rt_wait(pid, &status, WNOHANG), 0);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_SIGNALED(status));
	EXPECT(RT_TERMSIG(status), SIGKILL);
	return CONF_PASS;
}

/* PTRACE_SEIZE traces without stopping: the tracee is not stopped yet. */
int ptrace_seize_runs(void)
{
	int status = 0;
	long pid = rt_fork();

	CHECK(pid >= 0);
	if (pid == 0)
		sleep_forever();
	EXPECT_ERR(pt(PT_SEIZE, pid, 0, PT_O_INVALID), EIO);
	EXPECT(pt(PT_SEIZE, pid, 0, PT_O_TRACESYSGOOD), 0);
	rt_sleep_ms(20);
	EXPECT(rt_wait(pid, &status, WNOHANG), 0);
	EXPECT_ERR(pt(PT_CONT, pid, 0, 0), ESRCH);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_SIGNALED(status));
	return CONF_PASS;
}

/*
 * execve(2) of a tracee stops with PTRACE_EVENT_EXEC under
 * PTRACE_O_TRACEEXEC, the event message being its pid.
 */
int ptrace_exec_event(void)
{
	unsigned long msg = 0;
	int status = 0;
	long pid = traced_child(exec_exit_five);

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_SETOPTIONS, pid, 0, PT_O_TRACEEXEC), 0);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(PT_STOPPED(status));
	EXPECT(PT_EVENT(status), SIGTRAP | (PT_EVENT_EXEC << 8));
	EXPECT(pt(PT_GETEVENTMSG, pid, 0, (long)&msg), 0);
	EXPECT((long)msg, pid);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 5);
	return CONF_PASS;
}

/* Without PTRACE_O_TRACEEXEC a traced execve(2) is followed by SIGTRAP. */
int ptrace_exec_sigtrap(void)
{
	int status = 0;
	long pid = traced_child(exec_exit_five);

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(next_stop(pid, &status), SIGTRAP);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 5);
	return CONF_PASS;
}

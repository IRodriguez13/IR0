/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_seccomp.c
 * Description: seccomp(2) as Linux runs it: strict mode, what a filter sees
 *              of a system call, what each action does, which programs and
 *              callers are refused, and who has a filter after fork(2) and
 *              execve(2).
 */

#include "conf.h"
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/ptrace.h>
#include <linux/seccomp.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/ucontext.h>

#define WAIT_MS 10000L
#define ARG_A 0x1122334455667788UL
#define ARG_B 0xfffffffffffffffeUL
#define NOBODY 65534
#define DATA_ERRNO 77
/* What a system call may have to run: 32768 instructions, 4 per filter. */
#define FULL_FILTERS 7
#define SI_CODE_SECCOMP 1
/* Between those of KILL_THREAD and TRAP there is none. */
#define UNKNOWN_ACTION 0x00010000U
#define NOTIF_VALUE 0x1234567890L
/* The headers of a cross compiler can be older. */
#ifndef SECCOMP_FILTER_FLAG_WAIT_KILLABLE_RECV
#define SECCOMP_FILTER_FLAG_WAIT_KILLABLE_RECV (1UL << 5)
#endif

#if defined(__x86_64__)
#define NATIVE_ARCH AUDIT_ARCH_X86_64
#else
#define NATIVE_ARCH AUDIT_ARCH_AARCH64
#endif

#define COUNT_OF(a) (sizeof(a) / sizeof((a)[0]))
#define DATA_AT(field) ((uint32_t)offsetof(struct seccomp_data, field))
#define LOAD(field) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, DATA_AT(field))
#define LOAD_AT(at) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (at))
#define RETURN(k) BPF_STMT(BPF_RET | BPF_K, (k))
/* The next instruction runs only when A is k. */
#define ONLY_IF(k) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)(k), 0, 1)
/* Go on when A is k; if not, to the last of the @n instructions left. */
#define UNLESS(k, n) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)(k), 0, (n))

static struct
{
	siginfo_t info;
	int count;
} trapped;

static char full_stack[16384] __attribute__((aligned(16)));

static long seccomp(unsigned int op, unsigned int flags, const void *args)
{
	return S3(SYS_seccomp, op, flags, args);
}

static long filter_of(unsigned int flags, struct sock_filter *insns,
		      unsigned short len)
{
	struct sock_fprog prog = { len, insns };

	return seccomp(SECCOMP_SET_MODE_FILTER, flags, &prog);
}

static long no_new_privs(void)
{
	return S5(SYS_prctl, PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
}

/* From now on system call @nr has @action; the others are allowed. */
static long filter_nr(long nr, uint32_t action)
{
	struct sock_filter f[] = {
		LOAD(nr), ONLY_IF(nr), RETURN(action),
		RETURN(SECCOMP_RET_ALLOW),
	};

	return filter_of(0, f, COUNT_OF(f));
}

/* The wait status of a child that runs @fn and exits with what it returns. */
static long child_status(int (*fn)(void))
{
	int status = 0;
	long pid = rt_fork();
	long r;

	if (pid == 0)
		rt_exit(fn());
	if (pid < 0)
		return pid;
	r = conf_child_status(pid, &status, WAIT_MS);
	return r < 0 ? r : status;
}

/* A number of /proc/self/status, or -1. */
static long status_field(const char *name)
{
	static char buf[4096];
	long fd = S4(SYS_openat, AT_FDCWD, "/proc/self/status", 0, 0);
	size_t len = rt_strlen(name);
	long n;
	long i;

	if (fd < 0)
		return -1;
	n = S3(SYS_read, fd, buf, sizeof(buf) - 1);
	S1(SYS_close, fd);
	if (n <= 0)
		return -1;
	buf[n] = 0;
	for (i = 0; i + (long)len < n; i++)
	{
		if ((i == 0 || buf[i - 1] == '\n') &&
		    rt_memeq(buf + i, name, len))
			return rt_atol(buf + i + len + 1);
	}
	return -1;
}

static int strict_allowed(void)
{
	char c = 'x';
	int fds[2];

	if (S2(SYS_pipe2, fds, 0) != 0 ||
	    S2(SYS_prctl, PR_SET_SECCOMP, SECCOMP_MODE_STRICT) != 0)
		return 1;
	if (S3(SYS_write, fds[1], &c, 1) != 1 ||
	    S3(SYS_read, fds[0], &c, 1) != 1)
		S1(SYS_exit, 2);
	S1(SYS_exit, 42);
	return 3;
}

static int strict_getpid(void)
{
	if (seccomp(SECCOMP_SET_MODE_STRICT, 0, 0) != 0)
		return 1;
	S0(SYS_getpid);
	S1(SYS_exit, 2);
	return 3;
}

/* Not even the end of the whole process, only of the thread. */
static int strict_exit_group(void)
{
	if (S2(SYS_prctl, PR_SET_SECCOMP, SECCOMP_MODE_STRICT) != 0)
		return 1;
	S1(SYS_exit_group, 2);
	return 3;
}

/* Strict mode has read, write, exit and sigreturn; another call is SIGKILL. */
int seccomp_strict(void)
{
	EXPECT_ERR(seccomp(SECCOMP_SET_MODE_STRICT, 1, 0), EINVAL);
	EXPECT_ERR(seccomp(SECCOMP_SET_MODE_STRICT, 0, full_stack), EINVAL);
	EXPECT(S1(SYS_prctl, PR_GET_SECCOMP), SECCOMP_MODE_DISABLED);
	EXPECT_ERR(S2(SYS_prctl, PR_SET_SECCOMP, 3), EINVAL);
	EXPECT(child_status(strict_allowed), 42 << 8);
	EXPECT(child_status(strict_getpid), SIGKILL);
	EXPECT(child_status(strict_exit_group), SIGKILL);
	return CONF_PASS;
}

static int filter_then_strict(void)
{
	EXPECT(no_new_privs(), 0);
	EXPECT(filter_nr(SYS_getppid, SECCOMP_RET_ERRNO | 7), 0);
	EXPECT_ERR(S0(SYS_getppid), 7);
	EXPECT(S1(SYS_prctl, PR_GET_SECCOMP), SECCOMP_MODE_FILTER);
	/* From one mode there is no way to the other. */
	EXPECT_ERR(seccomp(SECCOMP_SET_MODE_STRICT, 0, 0), EINVAL);
	/* An error may be 0, and is 4095 at most. */
	EXPECT(filter_nr(SYS_getuid, SECCOMP_RET_ERRNO), 0);
	EXPECT(filter_nr(SYS_getgid, SECCOMP_RET_ERRNO | 0xffff), 0);
	EXPECT(S0(SYS_getuid), 0);
	EXPECT_ERR(S0(SYS_getgid), 4095);
	/* All filters run. Of equal actions, the last installed gives data. */
	EXPECT(filter_nr(SYS_getppid, SECCOMP_RET_ALLOW), 0);
	EXPECT_ERR(S0(SYS_getppid), 7);
	EXPECT(filter_nr(SYS_getppid, SECCOMP_RET_ERRNO | 9), 0);
	EXPECT_ERR(S0(SYS_getppid), 9);
	/* LOG is less than ERRNO, and lets the call run. */
	EXPECT(filter_nr(SYS_getppid, SECCOMP_RET_LOG), 0);
	EXPECT_ERR(S0(SYS_getppid), 9);
	EXPECT(filter_nr(SYS_gettid, SECCOMP_RET_LOG), 0);
	CHECK(S0(SYS_gettid) == S0(SYS_getpid));
	/* A number that no system call has goes through the filters too. */
	EXPECT(filter_nr(0x7ffffff, SECCOMP_RET_ERRNO | 11), 0);
	EXPECT_ERR(S0(0x7ffffff), 11);
	EXPECT_ERR(S0(0x7fffffe), ENOSYS);
	return 0;
}

int seccomp_filter_errno(void)
{
	EXPECT(child_status(filter_then_strict), 0);
	return CONF_PASS;
}

/* A filter sees number, architecture and the six arguments, 64 bits each. */
int seccomp_filter_data(void)
{
	struct sock_filter f[] = {
		LOAD(nr), UNLESS(SYS_getppid, 14),
		LOAD(arch), UNLESS(NATIVE_ARCH, 12),
		LOAD(args[0]), UNLESS(0x55667788, 10),
		LOAD_AT(DATA_AT(args[0]) + 4), UNLESS(0x11223344, 8),
		LOAD(args[5]), UNLESS(0xfffffffe, 6),
		LOAD_AT(DATA_AT(args[5]) + 4), UNLESS(0xffffffff, 4),
		BPF_STMT(BPF_LD | BPF_W | BPF_LEN, 0), UNLESS(64, 2),
		BPF_STMT(BPF_ALU | BPF_ADD | BPF_K, 13),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | DATA_ERRNO),
		RETURN(SECCOMP_RET_ALLOW),
	};

	EXPECT(no_new_privs(), 0);
	EXPECT(filter_of(0, f, COUNT_OF(f)), 0);
	EXPECT_ERR(S6(SYS_getppid, ARG_A, 0, 0, 0, 0, ARG_B), DATA_ERRNO);
	CHECK(S6(SYS_getppid, ARG_A + 1, 0, 0, 0, 0, ARG_B) > 0);
	CHECK(S6(SYS_getppid, ARG_A ^ 1UL << 63, 0, 0, 0, 0, ARG_B) > 0);
	CHECK(S6(SYS_getppid, ARG_A, 0, 0, 0, 0, 0xfffffffeUL) > 0);
	return CONF_PASS;
}

/* Install @f: the result. What Linux has no use for in a filter is EINVAL. */
#define REFUSED(...)                                                         \
	do                                                                   \
	{                                                                    \
		struct sock_filter f_[] = { __VA_ARGS__ };                   \
									     \
		EXPECT_ERR(filter_of(0, f_, COUNT_OF(f_)), EINVAL);          \
	} while (0)

int seccomp_filter_refused(void)
{
	static struct sock_filter big[BPF_MAXINSNS + 1];
	struct sock_filter ok[] = { RETURN(SECCOMP_RET_ALLOW) };
	struct sock_fprog prog = { 1, (struct sock_filter *)8 };
	uint32_t action = SECCOMP_RET_ERRNO;
	unsigned int i;

	EXPECT_ERR(seccomp(99, 0, 0), EINVAL);
	EXPECT_ERR(seccomp(SECCOMP_SET_MODE_FILTER, 0x8000, 0), EINVAL);
	EXPECT(no_new_privs(), 0);
	EXPECT_ERR(seccomp(SECCOMP_SET_MODE_FILTER, 0, 0), EFAULT);
	EXPECT_ERR(seccomp(SECCOMP_SET_MODE_FILTER, 0, &prog), EFAULT);
	prog.filter = (struct sock_filter *)0xffffffff80000000UL;
	EXPECT_ERR(seccomp(SECCOMP_SET_MODE_FILTER, 0, &prog), EFAULT);
	EXPECT_ERR(filter_of(0, ok, 0), EINVAL);
	for (i = 0; i < COUNT_OF(big); i++)
		big[i] = ok[0];
	EXPECT_ERR(filter_of(0, big, BPF_MAXINSNS + 1), EINVAL);

	/* Loads: a word, aligned, that is there. */
	REFUSED(LOAD_AT(64), RETURN(0));
	REFUSED(LOAD_AT(2), RETURN(0));
	REFUSED(LOAD_AT(0xfffff000U), RETURN(0));
	REFUSED(LOAD_AT(0xffffffffU), RETURN(0));
	REFUSED(BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 0), RETURN(0));
	REFUSED(BPF_STMT(BPF_LD | BPF_B | BPF_ABS, 0), RETURN(0));
	REFUSED(BPF_STMT(BPF_LD | BPF_W | BPF_IND, 0), RETURN(0));
	REFUSED(BPF_STMT(BPF_LDX | BPF_B | BPF_MSH, 0), RETURN(0));
	REFUSED(BPF_STMT(BPF_ALU | BPF_MOD | BPF_K, 3), RETURN(0));
	/* And what no classic program may do. */
	REFUSED(BPF_STMT(BPF_ALU | BPF_DIV | BPF_K, 0), RETURN(0));
	REFUSED(BPF_STMT(BPF_ALU | BPF_LSH | BPF_K, 32), RETURN(0));
	REFUSED(BPF_STMT(BPF_LD | BPF_MEM, 1), RETURN(0));
	REFUSED(BPF_STMT(BPF_ST, 16), RETURN(0));
	REFUSED(BPF_STMT(BPF_JMP | BPF_JA, 0xffffffffU), RETURN(0));
	REFUSED(BPF_STMT(BPF_JMP | BPF_JA, 1), RETURN(0));
	REFUSED(LOAD(nr));
	REFUSED(BPF_STMT(0xffff, 0), RETURN(0));
	EXPECT(S1(SYS_prctl, PR_GET_SECCOMP), SECCOMP_MODE_DISABLED);

	EXPECT(seccomp(SECCOMP_GET_ACTION_AVAIL, 0, &action), 0);
	action = UNKNOWN_ACTION;
	EXPECT_ERR(seccomp(SECCOMP_GET_ACTION_AVAIL, 0, &action), EOPNOTSUPP);
	EXPECT_ERR(seccomp(SECCOMP_GET_ACTION_AVAIL, 1, &action), EINVAL);
	EXPECT_ERR(seccomp(SECCOMP_GET_ACTION_AVAIL, 0, 0), EFAULT);

	/* The limit is of all the filters together. */
	for (i = 0; i < FULL_FILTERS; i++)
		EXPECT(filter_of(0, big, BPF_MAXINSNS), 0);
	EXPECT_ERR(filter_of(0, big, BPF_MAXINSNS), ENOMEM);
	EXPECT(filter_of(SECCOMP_FILTER_FLAG_LOG |
			 SECCOMP_FILTER_FLAG_SPEC_ALLOW, ok, 1), 0);
	return CONF_PASS;
}

static int filter_as_nobody(void)
{
	struct sock_filter ok[] = { RETURN(SECCOMP_RET_ALLOW) };

	/* root may without; a task without privileges must give them up. */
	EXPECT(filter_of(0, ok, 1), 0);
	EXPECT(S3(SYS_setresuid, NOBODY, NOBODY, NOBODY), 0);
	EXPECT_ERR(filter_of(0, ok, 1), EACCES);
	/* Its length and its address come first, its instructions last. */
	EXPECT_ERR(filter_of(0, ok, 0), EINVAL);
	EXPECT_ERR(seccomp(SECCOMP_SET_MODE_FILTER, 0, 0), EFAULT);
	EXPECT_ERR(filter_of(0, (struct sock_filter *)8, 1), EACCES);
	EXPECT(no_new_privs(), 0);
	EXPECT(filter_of(0, ok, 1), 0);
	return 0;
}

int seccomp_needs_no_new_privs(void)
{
	if (S0(SYS_getuid) != 0)
		return CONF_TCONF;
	EXPECT(child_status(filter_as_nobody), 0);
	return CONF_PASS;
}

static void on_sigsys(int sig, siginfo_t *info, void *context)
{
	(void)context;
	trapped.info = *info;
	trapped.count += sig == SIGSYS;
}

static int trap_blocked(void)
{
	unsigned long mask = 1UL << (SIGSYS - 1);

	if (rt_sigaction(SIGSYS, (void (*)(int))(void *)on_sigsys, SA_SIGINFO, 0) != 0 ||
	    S4(SYS_rt_sigprocmask, SIG_BLOCK, &mask, 0, 8) != 0 ||
	    filter_nr(SYS_getppid, SECCOMP_RET_TRAP) != 0)
		return 1;
	S0(SYS_getppid);
	return 2;
}

/* SIGSYS tells the call; the registers are those of before it. */
int seccomp_trap(void)
{
	int status;
	long r;

	EXPECT(no_new_privs(), 0);
	EXPECT(rt_sigaction(SIGSYS, (void (*)(int))(void *)on_sigsys, SA_SIGINFO, 0), 0);
	EXPECT(filter_nr(SYS_getppid, SECCOMP_RET_TRAP | 0x1234), 0);
	r = S1(SYS_getppid, 0x4321);
	EXPECT(trapped.count, 1);
	EXPECT(trapped.info.si_signo, SIGSYS);
	EXPECT(trapped.info.si_code, SI_CODE_SECCOMP);
	EXPECT(trapped.info.si_errno, 0x1234);
	EXPECT(trapped.info.si_syscall, SYS_getppid);
	EXPECT(trapped.info.si_arch, NATIVE_ARCH);
	CHECK(trapped.info.si_call_addr != 0);
	/* The register of the result: x86 has the number there, arm64 x0. */
#if defined(__x86_64__)
	EXPECT(r, SYS_getppid);
#else
	EXPECT(r, 0x4321);
#endif
	/* A fault does not wait: blocked, it ends the process. */
	status = (int)child_status(trap_blocked);
	CHECK(RT_SIGNALED(status));
	EXPECT(RT_TERMSIG(status), SIGSYS);
	return CONF_PASS;
}

static uint32_t kill_action;

static int kill_self(void)
{
	if (filter_nr(SYS_getppid, kill_action) != 0)
		return 1;
	S0(SYS_getppid);
	return 2;
}

static volatile int peer_died;

static int peer_killed(void *arg)
{
	(void)arg;
	/* Only this thread has the filter: threads do not share them. */
	if (filter_nr(SYS_getppid, kill_action) != 0)
		return 1;
	peer_died = 1;
	S0(SYS_getppid);
	peer_died = 2;
	return 0;
}

static int kill_in_thread(void)
{
	int i;

	if (rt_clone_fn(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
				CLONE_THREAD | CLONE_SYSVSEM,
			full_stack + sizeof(full_stack), peer_killed, 0) < 0)
		return 3;
	for (i = 0; i < 100 && !peer_died; i++)
		rt_sleep_ms(10);
	rt_sleep_ms(100);
	/* This one may still make the call. */
	return peer_died == 1 && S0(SYS_getppid) > 0 ? 40 : 4;
}

/* How each action ends the process, or only the thread of the call. */
int seccomp_kill(void)
{
	/* The last of them is none, and then the strictest counts. */
	static const uint32_t actions[] = {
		SECCOMP_RET_KILL_PROCESS, SECCOMP_RET_KILL_THREAD,
		SECCOMP_RET_KILL_THREAD | 0xffff, UNKNOWN_ACTION,
	};
	unsigned int i;
	long status;

	EXPECT(no_new_privs(), 0);
	for (i = 0; i < COUNT_OF(actions); i++)
	{
		kill_action = actions[i];
		status = child_status(kill_self);
		CHECK(RT_SIGNALED(status));
		EXPECT(RT_TERMSIG(status), SIGSYS);
	}
	kill_action = SECCOMP_RET_KILL_THREAD;
	EXPECT(child_status(kill_in_thread), 40 << 8);
	kill_action = SECCOMP_RET_KILL_PROCESS;
	status = child_status(kill_in_thread);
	CHECK(RT_SIGNALED(status));
	EXPECT(RT_TERMSIG(status), SIGSYS);
	return CONF_PASS;
}

/* The probe "seccomp", a new program: 0 when the filters are still there. */
int seccomp_exec_probe(void)
{
	return S0(SYS_getppid) == -DATA_ERRNO &&
	       S1(SYS_prctl, PR_GET_SECCOMP) == SECCOMP_MODE_FILTER &&
	       status_field("Seccomp:") == SECCOMP_MODE_FILTER &&
	       status_field("Seccomp_filters:") == 2 ? 0 : 1;
}

static int filters_after_exec(void)
{
	char *argv[] = { (char *)conf_self, (char *)"--probe",
			 (char *)"seccomp", (char *)"0", 0 };

	if (S0(SYS_getppid) != -DATA_ERRNO || status_field("Seccomp:") != 2)
		return 3;
	return (int)-S3(SYS_execve, conf_self, argv, 0);
}

/* fork(2) copies the filters and execve(2) keeps them: nothing sheds one. */
int seccomp_inherited(void)
{
	EXPECT(status_field("Seccomp:"), 0);
	EXPECT(status_field("Seccomp_filters:"), 0);
	EXPECT(no_new_privs(), 0);
	EXPECT(filter_nr(SYS_getppid, SECCOMP_RET_ERRNO | DATA_ERRNO), 0);
	EXPECT(filter_nr(SYS_getsid, SECCOMP_RET_ERRNO | 1), 0);
	EXPECT(child_status(filters_after_exec), 0);
	return CONF_PASS;
}

static void traced_calls(void)
{
	long parent = S0(SYS_getppid);

	if (no_new_privs() != 0 ||
	    filter_nr(SYS_getppid, SECCOMP_RET_TRACE | 0xabc) != 0 ||
	    filter_nr(SYS_getsid, SECCOMP_RET_ERRNO | 5) != 0)
		rt_exit(1);
	/* Without the option it is as without a tracer. */
	if (S0(SYS_getppid) != -ENOSYS)
		rt_exit(2);
	S2(SYS_kill, S0(SYS_getpid), SIGSTOP);
	/* Left as it is; skipped; another one; and one that is not allowed. */
	if (S0(SYS_getppid) != parent)
		rt_exit(3);
	if (S0(SYS_getppid) != 4242)
		rt_exit(4);
	if (S0(SYS_getppid) != S0(SYS_getpid))
		rt_exit(5);
	if (S1(SYS_getppid, 0) != -5)
		rt_exit(6);
	/* The tracer let go of the call: PTRACE_SYSCALL stops at its exit. */
	if (S0(SYS_getppid) != parent)
		rt_exit(7);
	rt_exit(0);
}

/* The next stop of @pid after @request: its status >> 8, or its exit. */
static long next_event(long request, long pid)
{
	int status = 0;

	if (S4(SYS_ptrace, request, pid, 0, 0) != 0 ||
	    conf_child_status(pid, &status, WAIT_MS) != pid)
		return -1;
	return (status & 0xff) == 0x7f ? status >> 8 : -2 - status;
}

/*
 * SECCOMP_RET_TRACE: a tracer with PTRACE_O_TRACESECCOMP sees the call, may
 * change it, and the filters judge what it left.
 */
int seccomp_trace(void)
{
	const long event = SIGTRAP | PTRACE_EVENT_SECCOMP << 8;
	struct ptrace_syscall_info info;
	unsigned long message = 0;
	uint32_t action = SECCOMP_RET_TRACE;
	int status = 0;
	long pid;

	EXPECT(seccomp(SECCOMP_GET_ACTION_AVAIL, 0, &action), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S4(SYS_ptrace, PTRACE_TRACEME, 0, 0, 0) != 0)
			rt_exit(120);
		traced_calls();
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, SIGSTOP << 8 | 0x7f);
	EXPECT(S4(SYS_ptrace, PTRACE_SETOPTIONS, pid, 0,
		  PTRACE_O_TRACESECCOMP | PTRACE_O_TRACESYSGOOD), 0);

	EXPECT(next_event(PTRACE_CONT, pid), event);
	EXPECT(S4(SYS_ptrace, PTRACE_GETEVENTMSG, pid, 0, &message), 0);
	EXPECT(message, 0xabc);
	EXPECT(S4(SYS_ptrace, PTRACE_GET_SYSCALL_INFO, pid, sizeof(info),
		  &info), offsetof(struct ptrace_syscall_info, seccomp) + 60);
	EXPECT(info.op, PTRACE_SYSCALL_INFO_SECCOMP);
	EXPECT(info.seccomp.nr, SYS_getppid);
	EXPECT(info.seccomp.ret_data, 0xabc);

	EXPECT(next_event(PTRACE_CONT, pid), event);
	EXPECT(conf_change_call(pid, -1, 4242), 0);
	EXPECT(next_event(PTRACE_CONT, pid), event);
	EXPECT(conf_change_call(pid, SYS_getpid, 0), 0);
	EXPECT(next_event(PTRACE_CONT, pid), event);
	EXPECT(conf_change_call(pid, SYS_getsid, 0), 0);
	EXPECT(next_event(PTRACE_CONT, pid), event);
	EXPECT(next_event(PTRACE_SYSCALL, pid), SIGTRAP | 0x80);
	EXPECT(S4(SYS_ptrace, PTRACE_GET_SYSCALL_INFO, pid, sizeof(info),
		  &info), offsetof(struct ptrace_syscall_info, exit) + 9);
	EXPECT(info.op, PTRACE_SYSCALL_INFO_EXIT);
	EXPECT(info.exit.rval, S0(SYS_getpid));
	EXPECT(next_event(PTRACE_CONT, pid), -2);
	return CONF_PASS;
}

/* A child of the caller that runs @fn from its first stop on, traced. */
static long traced_stopped(int (*fn)(void))
{
	int status = 0;
	long pid = rt_fork();

	if (pid == 0)
	{
		if (S4(SYS_ptrace, PTRACE_TRACEME, 0, 0, 0) != 0)
			rt_exit(120);
		rt_exit(fn());
	}
	if (pid > 0 && (conf_child_status(pid, &status, WAIT_MS) != pid ||
			status != (SIGSTOP << 8 | 0x7f)))
		return -1;
	return pid;
}

static int stop_self(void)
{
	return S2(SYS_kill, S0(SYS_getpid), SIGSTOP) != 0;
}

static int stop_with_two_filters(void)
{
	struct sock_filter log[] = { RETURN(SECCOMP_RET_ALLOW) };

	if (filter_nr(SYS_getppid, SECCOMP_RET_ERRNO | 5) != 0 ||
	    filter_of(SECCOMP_FILTER_FLAG_LOG, log, 1) != 0)
		return 1;
	return stop_self();
}

/* Traced by a child of its own that is not root, or that has a filter. */
static int filters_of_others(void)
{
	struct sock_filter ok[] = { RETURN(SECCOMP_RET_ALLOW) };
	struct seccomp_metadata meta = { 0, 0 };
	long pid = traced_stopped(stop_with_two_filters);
	const long to = pid;

	if (pid <= 0)
		return 1;
	EXPECT(S4(SYS_ptrace, PTRACE_SECCOMP_GET_FILTER, pid, 1, 0), 1);
	pid = rt_fork();
	if (pid == 0)
		rt_exit(S4(SYS_ptrace, PTRACE_SECCOMP_GET_FILTER, to, 1, 0) !=
			-ESRCH);
	EXPECT(conf_child_status(pid, &(int){ 0 }, WAIT_MS), pid);
	EXPECT(filter_of(0, ok, 1), 0);
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SECCOMP_GET_FILTER, to, 1, 0), EACCES);
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SECCOMP_GET_METADATA, to,
		      sizeof(meta), &meta), EACCES);
	return S2(SYS_kill, to, SIGKILL) != 0;
}

static int filters_as_nobody(void)
{
	long pid;

	EXPECT(no_new_privs(), 0);
	EXPECT(S3(SYS_setresuid, NOBODY, NOBODY, NOBODY), 0);
	pid = traced_stopped(stop_with_two_filters);
	CHECK(pid > 0);
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SECCOMP_GET_FILTER, pid, 0, 0), EACCES);
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SETOPTIONS, pid, 0,
		      PTRACE_O_SUSPEND_SECCOMP), EPERM);
	return S2(SYS_kill, pid, SIGKILL) != 0;
}

/* PTRACE_SECCOMP_GET_FILTER and _GET_METADATA: the programs as they came. */
int seccomp_get_filter(void)
{
	const struct sock_filter first[] = {
		LOAD(nr), ONLY_IF(SYS_getppid), RETURN(SECCOMP_RET_ERRNO | 5),
		RETURN(SECCOMP_RET_ALLOW),
	};
	struct sock_filter got[5];
	struct seccomp_metadata meta[2];
	long pid;

	if (S0(SYS_getuid) != 0)
		return CONF_TCONF;
	OK(pid, traced_stopped(stop_with_two_filters));
	__builtin_memset(got, 0x5a, sizeof(got));
	EXPECT(S4(SYS_ptrace, PTRACE_SECCOMP_GET_FILTER, pid, 0, 0), 4);
	EXPECT(S4(SYS_ptrace, PTRACE_SECCOMP_GET_FILTER, pid, 0, got), 4);
	CHECK(rt_memeq(got, first, sizeof(first)));
	EXPECT(got[4].k, 0x5a5a5a5aU);
	EXPECT(S4(SYS_ptrace, PTRACE_SECCOMP_GET_FILTER, pid, 1, got), 1);
	EXPECT(got[0].k, SECCOMP_RET_ALLOW);
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SECCOMP_GET_FILTER, pid, 2, got), ENOENT);
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SECCOMP_GET_FILTER, pid, -1L, got),
		   ENOENT);
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SECCOMP_GET_FILTER, pid, 0, 8), EFAULT);
	/* An address of the kernel, and one whose end is past the last. */
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SECCOMP_GET_FILTER, pid, 0, 1L << 63),
		   EFAULT);
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SECCOMP_GET_FILTER, pid, 0, -8L), EFAULT);

	__builtin_memset(meta, 0x5a, sizeof(meta));
	meta[0].filter_off = 1;
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SECCOMP_GET_METADATA, pid, 7, meta),
		   EINVAL);
	EXPECT(S4(SYS_ptrace, PTRACE_SECCOMP_GET_METADATA, pid, 8, meta), 8);
	EXPECT(meta[0].flags, 0x5a5a5a5a5a5a5a5aUL);
	EXPECT(S4(SYS_ptrace, PTRACE_SECCOMP_GET_METADATA, pid, sizeof(meta),
		  meta), sizeof(meta[0]));
	EXPECT(meta[0].flags, SECCOMP_FILTER_FLAG_LOG);
	EXPECT(meta[1].filter_off, 0x5a5a5a5a5a5a5a5aUL);
	meta[0].filter_off = 0;
	EXPECT(S4(SYS_ptrace, PTRACE_SECCOMP_GET_METADATA, pid, 16, meta), 16);
	EXPECT(meta[0].flags, 0);
	meta[0].filter_off = 2;
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SECCOMP_GET_METADATA, pid, 16, meta),
		   ENOENT);
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SECCOMP_GET_METADATA, pid, 16, 8),
		   EFAULT);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &(int){ 0 }, WAIT_MS), pid);

	OK(pid, traced_stopped(stop_self));
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SECCOMP_GET_FILTER, pid, 0, 0), EINVAL);
	EXPECT(next_event(PTRACE_CONT, pid), -2);
	EXPECT(child_status(filters_of_others), 0);
	EXPECT(child_status(filters_as_nobody), 0);
	return CONF_PASS;
}

/*
 * Stopped before each part: with the filter suspended, in a child too; with
 * it back; and without a tracer at the end.
 */
static int suspended_calls(void)
{
	const long parent = S0(SYS_getppid);
	int status = 0;
	long pid;

	if (filter_nr(SYS_getppid, SECCOMP_RET_ERRNO | 5) != 0 ||
	    S0(SYS_getppid) != -5 || stop_self() != 0)
		return 1;
	if (S0(SYS_getppid) != parent)
		return 2;
	pid = rt_fork();
	if (pid == 0)
		rt_exit(S0(SYS_getppid) <= 0);
	if (S4(SYS_wait4, pid, &status, 0, 0) != pid || status != 0)
		return 3;
	if (stop_self() != 0 || S0(SYS_getppid) != -5)
		return 4;
	if (stop_self() != 0 || S0(SYS_getppid) != parent)
		return 5;
	if (stop_self() != 0 || S0(SYS_getppid) != -5)
		return 6;
	return 0;
}

static int suspended_strict(void)
{
	if (stop_self() != 0 || seccomp(SECCOMP_SET_MODE_STRICT, 0, 0) != 0)
		return 1;
	if (S0(SYS_getpid) <= 0 || stop_self() != 0)
		return 2;
	S0(SYS_getpid);
	return 3;
}

/* PTRACE_O_SUSPEND_SECCOMP: while it is there the filters do not run. */
int seccomp_suspend(void)
{
	const long stop = SIGSTOP;
	const long options = PTRACE_O_SUSPEND_SECCOMP | PTRACE_O_TRACEFORK;
	unsigned long child = 0;
	int status = 0;
	long pid;

	if (S0(SYS_getuid) != 0)
		return CONF_TCONF;
	OK(pid, traced_stopped(suspended_calls));
	EXPECT(S4(SYS_ptrace, PTRACE_SETOPTIONS, pid, 0, options), 0);
	EXPECT(next_event(PTRACE_CONT, pid),
	       SIGTRAP | PTRACE_EVENT_FORK << 8);
	EXPECT(S4(SYS_ptrace, PTRACE_GETEVENTMSG, pid, 0, &child), 0);
	EXPECT(conf_child_status(child, &status, WAIT_MS), child);
	/* Its parent looks at how it ended. */
	(void)next_event(PTRACE_CONT, child);
	/* The end of its child, and the stop after it. */
	EXPECT(next_event(PTRACE_CONT, pid), SIGCHLD);
	EXPECT(next_event(PTRACE_CONT, pid), stop);
	EXPECT(S4(SYS_ptrace, PTRACE_SETOPTIONS, pid, 0, 0), 0);
	EXPECT(next_event(PTRACE_CONT, pid), stop);
	EXPECT(S4(SYS_ptrace, PTRACE_SETOPTIONS, pid, 0,
		  PTRACE_O_SUSPEND_SECCOMP), 0);
	EXPECT(next_event(PTRACE_CONT, pid), stop);
	EXPECT(S4(SYS_ptrace, PTRACE_DETACH, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);

	OK(pid, traced_stopped(suspended_strict));
	EXPECT(S4(SYS_ptrace, PTRACE_SETOPTIONS, pid, 0,
		  PTRACE_O_SUSPEND_SECCOMP), 0);
	EXPECT(next_event(PTRACE_CONT, pid), stop);
	EXPECT(S4(SYS_ptrace, PTRACE_DETACH, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, SIGKILL);
	return CONF_PASS;
}

/* A tracer that is suspended itself, or that has a filter, may not. */
static int suspends_with_filter(void)
{
	long pid = traced_stopped(stop_self);

	CHECK(pid > 0);
	EXPECT(filter_nr(SYS_getppid, SECCOMP_RET_ERRNO | 5), 0);
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SETOPTIONS, pid, 0,
		      PTRACE_O_SUSPEND_SECCOMP), EPERM);
	EXPECT(S4(SYS_ptrace, PTRACE_SETOPTIONS, pid, 0, PTRACE_O_EXITKILL), 0);
	return 0;
}

static int suspends_suspended(void)
{
	long pid;

	if (stop_self() != 0)
		return 1;
	pid = traced_stopped(stop_self);
	CHECK(pid > 0);
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SETOPTIONS, pid, 0,
		      PTRACE_O_SUSPEND_SECCOMP), EPERM);
	return S2(SYS_kill, pid, SIGKILL) != 0;
}

static int sleep_long(void)
{
	rt_sleep_ms(WAIT_MS);
	return 0;
}

int seccomp_suspend_refused(void)
{
	int status = 0;
	long event;
	long pid;

	if (S0(SYS_getuid) != 0)
		return CONF_TCONF;
	EXPECT(child_status(suspends_with_filter), 0);
	OK(pid, traced_stopped(suspends_suspended));
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SETOPTIONS, pid, 0, 1L << 22), EINVAL);
	EXPECT(S4(SYS_ptrace, PTRACE_SETOPTIONS, pid, 0,
		  PTRACE_O_SUSPEND_SECCOMP), 0);
	/* The end of its child can stop it before its own. */
	event = next_event(PTRACE_CONT, pid);
	while (event == SIGCHLD)
		event = next_event(PTRACE_CONT, pid);
	EXPECT(event, -2);

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(sleep_long());
	EXPECT_ERR(S4(SYS_ptrace, PTRACE_SEIZE, pid, 0, 1L << 22), EIO);
	EXPECT(S4(SYS_ptrace, PTRACE_SEIZE, pid, 0, PTRACE_O_SUSPEND_SECCOMP), 0);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, SIGKILL);
	return CONF_PASS;
}

#define SYNC_THREADS 3
#define SYNC_ROUNDS 200

static char sync_stacks[SYNC_THREADS][16384] __attribute__((aligned(16)));
static volatile int sync_go;
static volatile int sync_done;
static volatile int sync_stop;
static volatile long sync_tid;

static long sync_clone(int i, int (*fn)(void *))
{
	return rt_clone_fn(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
				   CLONE_THREAD | CLONE_SYSVSEM,
			   sync_stacks[i] + sizeof(sync_stacks[i]), fn, 0);
}

static int wait_for(volatile int *word, int value)
{
	int i;

	for (i = 0; i < 1000 && *word < value; i++)
		rt_sleep_ms(5);
	return *word >= value;
}

/* Has it the filter and no_new_privs that another thread set? */
static int synced_thread(void *arg)
{
	(void)arg;
	while (!sync_go)
		rt_sleep_ms(1);
	if (S0(SYS_getppid) == -DATA_ERRNO &&
	    S5(SYS_prctl, PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1 &&
	    S1(SYS_prctl, PR_GET_SECCOMP) == SECCOMP_MODE_FILTER)
		__sync_fetch_and_add(&sync_done, 1);
	return 0;
}

static int diverged_thread(void *arg)
{
	(void)arg;
	if (filter_nr(SYS_getsid, SECCOMP_RET_ERRNO | 3) == 0)
		sync_tid = S0(SYS_gettid);
	sync_go = 1;
	while (!sync_stop)
		rt_sleep_ms(1);
	/* It was left with its own. */
	if (S0(SYS_getppid) > 0 && S1(SYS_getsid, 0) == -3)
		sync_done = 1;
	return 0;
}

static int sync_all(void)
{
	struct sock_filter f[] = {
		LOAD(nr), ONLY_IF(SYS_getppid),
		RETURN(SECCOMP_RET_ERRNO | DATA_ERRNO),
		RETURN(SECCOMP_RET_ALLOW),
	};
	int i;

	for (i = 0; i < SYNC_THREADS; i++)
		CHECK(sync_clone(i, synced_thread) > 0);
	EXPECT(no_new_privs(), 0);
	EXPECT(filter_of(SECCOMP_FILTER_FLAG_TSYNC, f, COUNT_OF(f)), 0);
	sync_go = 1;
	CHECK(wait_for(&sync_done, SYNC_THREADS));
	return 0;
}

static int sync_diverged(void)
{
	struct sock_filter f[] = {
		LOAD(nr), ONLY_IF(SYS_getppid),
		RETURN(SECCOMP_RET_ERRNO | DATA_ERRNO),
		RETURN(SECCOMP_RET_ALLOW),
	};
	const unsigned int flags = SECCOMP_FILTER_FLAG_TSYNC;

	EXPECT(no_new_privs(), 0);
	CHECK(sync_clone(0, diverged_thread) > 0);
	CHECK(wait_for(&sync_go, 1));
	CHECK(sync_tid > 0);
	/* The number of the thread, or an error, and nobody has the filter. */
	EXPECT(filter_of(flags, f, COUNT_OF(f)), sync_tid);
	EXPECT_ERR(filter_of(flags | SECCOMP_FILTER_FLAG_TSYNC_ESRCH, f,
			     COUNT_OF(f)), ESRCH);
	EXPECT(S1(SYS_prctl, PR_GET_SECCOMP), SECCOMP_MODE_DISABLED);
	CHECK(S0(SYS_getppid) > 0);
	sync_stop = 1;
	CHECK(wait_for(&sync_done, 1));
	return 0;
}

static int calling_thread(void *arg)
{
	(void)arg;
	__sync_fetch_and_add(&sync_go, 1);
	while (!sync_stop)
	{
		long r = S0(SYS_getppid);

		/* Allowed, then an error, never anything else. */
		if (r <= 0 && r != -DATA_ERRNO)
			S1(SYS_exit_group, 9);
	}
	__sync_fetch_and_add(&sync_done, 1);
	return 0;
}

/* Filters arrive while the threads make calls, on all the CPUs. */
static int sync_storm(void)
{
	struct sock_filter f[] = {
		LOAD(nr), ONLY_IF(SYS_getppid),
		RETURN(SECCOMP_RET_ERRNO | DATA_ERRNO),
		RETURN(SECCOMP_RET_ALLOW),
	};
	int i;

	EXPECT(no_new_privs(), 0);
	for (i = 0; i < SYNC_THREADS; i++)
		CHECK(sync_clone(i, calling_thread) > 0);
	CHECK(wait_for(&sync_go, SYNC_THREADS));
	for (i = 0; i < SYNC_ROUNDS; i++)
		EXPECT(filter_of(SECCOMP_FILTER_FLAG_TSYNC, f, COUNT_OF(f)), 0);
	sync_stop = 1;
	CHECK(wait_for(&sync_done, SYNC_THREADS));
	return 0;
}

/* SECCOMP_FILTER_FLAG_TSYNC: the filter is for all the threads, or for none. */
int seccomp_tsync(void)
{
	EXPECT(child_status(sync_all), 0);
	EXPECT(child_status(sync_diverged), 0);
	EXPECT(child_status(sync_storm), 0);
	return CONF_PASS;
}

/* The listener of getppid(2), for this task and those it makes from now on. */
static long listen_getppid(unsigned int flags)
{
	struct sock_filter f[] = {
		LOAD(nr), ONLY_IF(SYS_getppid),
		RETURN(SECCOMP_RET_USER_NOTIF),
		RETURN(SECCOMP_RET_ALLOW),
	};

	return filter_of(SECCOMP_FILTER_FLAG_NEW_LISTENER | flags, f,
			 COUNT_OF(f));
}

static volatile int usr1_count;

static void count_usr1(int sig)
{
	usr1_count += sig == SIGUSR1;
}

static void notified_calls(long parent)
{
	char c = 'z';
	long fd;

	if (S1(SYS_getppid, 0x77) != NOTIF_VALUE)
		rt_exit(1);
	if (S0(SYS_getppid) != -7)
		rt_exit(2);
	if (S0(SYS_getppid) != parent)
		rt_exit(3);
	/* The answer is a descriptor of the listener's, a copy here. */
	fd = S0(SYS_getppid);
	if (fd < 0 || S3(SYS_fcntl, fd, F_GETFD, 0) != FD_CLOEXEC ||
	    S3(SYS_write, fd, &c, 1) != 1)
		rt_exit(4);
	/* A handler runs in the middle, and the call starts again. */
	if (rt_sigaction(SIGUSR1, count_usr1, SA_RESTART, 0) != 0 ||
	    S0(SYS_getppid) != 5 || usr1_count != 1)
		rt_exit(5);
	/* The listener is closed: nobody answers. */
	if (S0(SYS_getppid) != -ENOSYS || S0(SYS_getppid) != -ENOSYS)
		rt_exit(6);
	rt_exit(0);
}

static long notif_recv(long fd, struct seccomp_notif *n)
{
	rt_fill(n, 0, sizeof(*n));
	return S3(SYS_ioctl, fd, SECCOMP_IOCTL_NOTIF_RECV, n);
}

static long notif_send(long fd, uint64_t id, long val, int error,
		       unsigned int flags)
{
	struct seccomp_notif_resp r = { id, val, error, flags };

	return S3(SYS_ioctl, fd, SECCOMP_IOCTL_NOTIF_SEND, &r);
}

static int listener_events(long fd, int timeout_ms)
{
	struct pollfd p = { (int)fd, POLLIN | POLLOUT, 0 };
	struct timespec ts = { timeout_ms / 1000, timeout_ms % 1000 * 1000000L };

	return S5(SYS_ppoll, &p, 1, &ts, 0, 8) < 0 ? -1 : p.revents;
}

/* SECCOMP_RET_USER_NOTIF: another process answers the call. */
int seccomp_user_notif(void)
{
	struct seccomp_notif_sizes sizes = { 0 };
	struct seccomp_notif_addfd add = { 0 };
	struct seccomp_notif n;
	uint64_t first;
	int status = 0;
	int fds[2];
	long self = S0(SYS_getpid);
	long pid;
	long fd;
	char c = 0;

	EXPECT(seccomp(SECCOMP_GET_NOTIF_SIZES, 0, &sizes), 0);
	EXPECT(sizes.seccomp_notif, sizeof(struct seccomp_notif));
	EXPECT(sizes.seccomp_notif_resp, sizeof(struct seccomp_notif_resp));
	EXPECT(sizes.seccomp_data, sizeof(struct seccomp_data));
	EXPECT(no_new_privs(), 0);
	EXPECT(S2(SYS_pipe2, fds, 0), 0);
	EXPECT_ERR(listen_getppid(SECCOMP_FILTER_FLAG_TSYNC), EINVAL);
	EXPECT_ERR(filter_of(SECCOMP_FILTER_FLAG_WAIT_KILLABLE_RECV,
			     (struct sock_filter *)8, 1), EINVAL);
	OK(fd, listen_getppid(0));
	EXPECT(S3(SYS_fcntl, fd, F_GETFD, 0), FD_CLOEXEC);
	/* One listener for a call, not two. */
	EXPECT_ERR(listen_getppid(0), EBUSY);
	EXPECT(listener_events(fd, 0), 0);
	EXPECT_ERR(notif_send(fd, 1, 0, 0, 0), ENOENT);

	OK(pid, rt_fork());
	if (pid == 0)
	{
		S1(SYS_close, fd);
		notified_calls(self);
	}
	/* Not to bad memory, which leaves the call to be received. */
	EXPECT(listener_events(fd, WAIT_MS), POLLIN);
	n.id = 1;
	EXPECT_ERR(S3(SYS_ioctl, fd, SECCOMP_IOCTL_NOTIF_RECV, &n), EINVAL);
	EXPECT_ERR(S3(SYS_ioctl, fd, SECCOMP_IOCTL_NOTIF_RECV, 8), EFAULT);
	EXPECT(notif_recv(fd, &n), 0);
	EXPECT(n.pid, pid);
	EXPECT(n.flags, 0);
	EXPECT(n.data.nr, SYS_getppid);
	EXPECT(n.data.arch, NATIVE_ARCH);
	EXPECT(n.data.args[0], 0x77);
	EXPECT(listener_events(fd, 0), POLLOUT);
	EXPECT(S3(SYS_ioctl, fd, SECCOMP_IOCTL_NOTIF_ID_VALID, &n.id), 0);
	EXPECT_ERR(notif_send(fd, n.id + 1, 0, 0, 0), ENOENT);
	EXPECT_ERR(notif_send(fd, n.id, 0, 0, 2), EINVAL);
	EXPECT_ERR(notif_send(fd, n.id, 1, 0,
			      SECCOMP_USER_NOTIF_FLAG_CONTINUE), EINVAL);
	EXPECT(notif_send(fd, n.id, NOTIF_VALUE, 0, 0), 0);

	EXPECT(notif_recv(fd, &n), 0);
	EXPECT(notif_send(fd, n.id, 9, -7, 0), 0);
	EXPECT(notif_recv(fd, &n), 0);
	EXPECT(notif_send(fd, n.id, 0, 0, SECCOMP_USER_NOTIF_FLAG_CONTINUE), 0);

	EXPECT(notif_recv(fd, &n), 0);
	add.id = n.id;
	add.srcfd = 1000;
	EXPECT_ERR(S3(SYS_ioctl, fd, SECCOMP_IOCTL_NOTIF_ADDFD, &add), EBADF);
	add.srcfd = (unsigned int)fds[1];
	add.newfd = 3;
	EXPECT_ERR(S3(SYS_ioctl, fd, SECCOMP_IOCTL_NOTIF_ADDFD, &add), EINVAL);
	add.newfd_flags = O_APPEND;
	EXPECT_ERR(S3(SYS_ioctl, fd, SECCOMP_IOCTL_NOTIF_ADDFD, &add), EINVAL);
	/* At a place of the listener's choice, and then as the answer. */
	add.newfd_flags = O_CLOEXEC;
	add.newfd = 77;
	add.flags = SECCOMP_ADDFD_FLAG_SETFD;
	EXPECT(S3(SYS_ioctl, fd, SECCOMP_IOCTL_NOTIF_ADDFD, &add), 77);
	add.newfd = 0;
	add.flags = SECCOMP_ADDFD_FLAG_SEND;
	CHECK(S3(SYS_ioctl, fd, SECCOMP_IOCTL_NOTIF_ADDFD, &add) > 0);
	EXPECT(S3(SYS_read, fds[0], &c, 1), 1);
	EXPECT(c, 'z');

	/* A signal ends that wait: the number of the call is no more valid. */
	EXPECT(notif_recv(fd, &n), 0);
	first = n.id;
	EXPECT(S2(SYS_kill, pid, SIGUSR1), 0);
	EXPECT(notif_recv(fd, &n), 0);
	CHECK(n.id != first);
	EXPECT_ERR(S3(SYS_ioctl, fd, SECCOMP_IOCTL_NOTIF_ID_VALID, &first),
		   ENOENT);
	EXPECT(notif_send(fd, n.id, 5, 0, 0), 0);

	EXPECT(notif_recv(fd, &n), 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/* The listener hears that nobody has the filter any more. */
int seccomp_listener_hangup(void)
{
	struct seccomp_notif n;
	int status = 0;
	int fds[2];
	int theirs = -1;
	long pidfd;
	long pid;
	long fd;

	EXPECT(S2(SYS_pipe2, fds, 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		no_new_privs();
		theirs = (int)listen_getppid(0);
		(void)S3(SYS_write, fds[1], &theirs, sizeof(theirs));
		S0(SYS_getppid);
		rt_exit(1);
	}
	EXPECT(S3(SYS_read, fds[0], &theirs, sizeof(theirs)), sizeof(theirs));
	CHECK(theirs >= 0);
	OK(pidfd, S2(SYS_pidfd_open, pid, 0));
	OK(fd, S3(SYS_pidfd_getfd, pidfd, theirs, 0));
	EXPECT(listener_events(fd, WAIT_MS), POLLIN);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, SIGKILL);
	EXPECT(listener_events(fd, WAIT_MS), POLLHUP);
	EXPECT_ERR(notif_recv(fd, &n), ENOENT);
	EXPECT_ERR(notif_recv(fd, &n), ENOENT);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* SECCOMP_FILTER_FLAG_WAIT_KILLABLE_RECV: a received call is not cut short. */
int seccomp_notif_killable(void)
{
	struct seccomp_notif n;
	int status = 0;
	long pid;
	long fd;

	EXPECT(no_new_privs(), 0);
	OK(fd, listen_getppid(SECCOMP_FILTER_FLAG_WAIT_KILLABLE_RECV));
	OK(pid, rt_fork());
	if (pid == 0)
	{
		/* Without SA_RESTART: EINTR if the signal ended the wait. */
		if (rt_sigaction(SIGUSR1, count_usr1, 0, 0) != 0)
			rt_exit(1);
		rt_exit(S0(SYS_getppid) == 5 && usr1_count == 1 ? 0 : 2);
	}
	EXPECT(notif_recv(fd, &n), 0);
	EXPECT(S2(SYS_kill, pid, SIGUSR1), 0);
	/* No second call comes, and the first one still waits. */
	EXPECT(listener_events(fd, 100), POLLOUT);
	EXPECT(S3(SYS_ioctl, fd, SECCOMP_IOCTL_NOTIF_ID_VALID, &n.id), 0);
	EXPECT(notif_send(fd, n.id, 5, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);

	/* SIGKILL ends it all the same. */
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit((int)S0(SYS_getppid));
	EXPECT(notif_recv(fd, &n), 0);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, SIGKILL);
	EXPECT_ERR(notif_send(fd, n.id, 5, 0, 0), ENOENT);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * SECCOMP_ADDFD_FLAG_SETFD over the descriptor that the task of the call has
 * of the listener itself: that one is closed, and the listener goes on.
 */
int seccomp_addfd_on_listener(void)
{
	struct seccomp_notif_addfd add = { 0 };
	struct seccomp_notif n;
	int status = 0;
	int fds[2];
	char c = 'q';
	long pid;
	long fd;

	EXPECT(no_new_privs(), 0);
	EXPECT(S2(SYS_pipe2, fds, 0), 0);
	OK(fd, listen_getppid(0));
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S0(SYS_getppid) != 1 || S3(SYS_write, fd, &c, 1) != 1)
			rt_exit(1);
		rt_exit(S0(SYS_getppid) == 2 ? 0 : 2);
	}
	EXPECT(notif_recv(fd, &n), 0);
	add.id = n.id;
	add.srcfd = (unsigned int)fds[1];
	add.newfd = (unsigned int)fd;
	add.flags = SECCOMP_ADDFD_FLAG_SETFD;
	EXPECT(S3(SYS_ioctl, fd, SECCOMP_IOCTL_NOTIF_ADDFD, &add), fd);
	EXPECT(notif_send(fd, n.id, 1, 0, 0), 0);
	c = 0;
	EXPECT(S3(SYS_read, fds[0], &c, 1), 1);
	EXPECT(c, 'q');
	EXPECT(notif_recv(fd, &n), 0);
	/* The same with the listener as the file that is given. */
	add.id = n.id;
	add.srcfd = (unsigned int)fd;
	EXPECT(S3(SYS_ioctl, fd, SECCOMP_IOCTL_NOTIF_ADDFD, &add), fd);
	EXPECT(notif_send(fd, n.id, 2, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT(listener_events(fd, 0), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_proc_abi.c
 * Description: Linux process ABI that real programs (Firefox ESR among
 *              them) lean on: the SIGCHLD siginfo, oom_score_adj of a
 *              child, clone3(2), close_range(2), readahead(2) and
 *              posix_fadvise(2).
 */

#include "conf.h"
#include <fcntl.h>
#include <signal.h>

#define WAIT_MS 5000L
#define CHILD_UID 1000
#define CHILD_EXIT 7
#define SIGSET_BYTES 8
/* include/uapi/linux/sched.h: struct clone_args and its versions. */
#define CLONE_ARGS_SIZE_VER0 64
#define CLONE_ARGS_SIZE_VER2 88
#define CONF_CLONE_CLEAR_SIGHAND 0x100000000ULL
#define CONF_CLONE_SIGHAND 0x00000800ULL
#define CONF_CLONE_PARENT 0x00008000ULL
#define CONF_CLONE_PARENT_SETTID 0x00100000ULL
/* include/uapi/linux/close_range.h */
#define CONF_CLOSE_RANGE_UNSHARE (1U << 1)
#define CONF_CLOSE_RANGE_CLOEXEC (1U << 2)
#define FD_BASE 100
#define THREAD_FLAGS 0x00010f00UL
/* include/uapi/linux/fadvise.h */
#define CONF_FADV_NORMAL 0
#define CONF_FADV_WILLNEED 3
#define CONF_FADV_NOREUSE 5
#define CONF_FADV_BAD 6

struct conf_clone_args
{
	unsigned long long flags;
	unsigned long long pidfd;
	unsigned long long child_tid;
	unsigned long long parent_tid;
	unsigned long long exit_signal;
	unsigned long long stack;
	unsigned long long stack_size;
	unsigned long long tls;
	unsigned long long set_tid;
	unsigned long long set_tid_size;
	unsigned long long cgroup;
	unsigned long long pad[2];
};

/* The next SIGCHLD of this process, blocked, into @info: 0 or -errno. */
static long sigchld_wait(siginfo_t *info)
{
	unsigned long set = SIGBIT(SIGCHLD);
	struct timespec ts = { 5, 0 };

	return S4(SYS_rt_sigtimedwait, &set, info, &ts, SIGSET_BYTES) ==
			       SIGCHLD ? 0 : -1;
}

/*
 * Linux do_notify_parent() and do_notify_parent_cldstop(): the SIGCHLD of
 * an exit, a kill, a stop and a continue names the child, its real uid and
 * what happened; waitid(2) reports the same uid.
 */
int proc_sigchld_siginfo(void)
{
	unsigned long set = SIGBIT(SIGCHLD);
	siginfo_t info;
	int status = 0;
	long pid;

	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, &set, 0, SIGSET_BYTES), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S3(SYS_setresuid, CHILD_UID, CHILD_UID, CHILD_UID) != 0)
			rt_exit(120);
		rt_exit(CHILD_EXIT);
	}
	rt_fill(&info, 0, sizeof(info));
	EXPECT(sigchld_wait(&info), 0);
	EXPECT(info.si_signo, SIGCHLD);
	EXPECT(info.si_code, CLD_EXITED);
	EXPECT(info.si_pid, pid);
	EXPECT(info.si_uid, CHILD_UID);
	EXPECT(info.si_status, CHILD_EXIT);
	rt_fill(&info, 0, sizeof(info));
	EXPECT(S5(SYS_waitid, P_PID, pid, &info, WEXITED, 0), 0);
	EXPECT(info.si_code, CLD_EXITED);
	EXPECT(info.si_pid, pid);
	EXPECT(info.si_uid, CHILD_UID);
	EXPECT(info.si_status, CHILD_EXIT);

	OK(pid, rt_fork());
	if (pid == 0)
	{
		for (;;)
			rt_sleep_ms(1000);
	}
	EXPECT(S2(SYS_kill, pid, SIGSTOP), 0);
	EXPECT(sigchld_wait(&info), 0);
	EXPECT(info.si_code, CLD_STOPPED);
	EXPECT(info.si_pid, pid);
	EXPECT(info.si_uid, S0(SYS_getuid));
	EXPECT(info.si_status, SIGSTOP);
	EXPECT(S2(SYS_kill, pid, SIGCONT), 0);
	EXPECT(sigchld_wait(&info), 0);
	EXPECT(info.si_code, CLD_CONTINUED);
	EXPECT(info.si_pid, pid);
	EXPECT(info.si_status, SIGCONT);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(sigchld_wait(&info), 0);
	EXPECT(info.si_code, CLD_KILLED);
	EXPECT(info.si_pid, pid);
	EXPECT(info.si_status, SIGKILL);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, SIGKILL);
	return CONF_PASS;
}

/* Write @value to /proc/<pid>/oom_score_adj: 0 or -errno. */
static long oom_adj_write(long pid, const char *value)
{
	char path[48];
	long fd;
	long r;

	path[0] = '\0';
	rt_cat(path, sizeof(path), "/proc/");
	rt_catn(path, sizeof(path), pid);
	rt_cat(path, sizeof(path), "/oom_score_adj");
	fd = S4(SYS_openat, AT_FDCWD, path, O_WRONLY, 0);
	if (fd < 0)
		return fd;
	r = S3(SYS_write, fd, value, rt_strlen(value));
	S1(SYS_close, fd);
	return r < 0 ? r : 0;
}

/* The oom_score_adj checks, as an unprivileged task; 0 when all hold. */
static int oom_adj_unprivileged(void)
{
	long child = rt_fork();
	int status = 0;
	int ret = 0;

	if (child < 0)
		return 1;
	if (child == 0)
	{
		for (;;)
			rt_sleep_ms(1000);
	}
	/* Linux __set_oom_adj(): raising needs nothing, nor going back. */
	if (oom_adj_write(child, "500") != 0)
		ret = 2;
	else if (oom_adj_write(child, "100") != 0)
		ret = 3;
	else if (oom_adj_write(child, "-1") != -EACCES)
		ret = 4;
	else if (oom_adj_write(S0(SYS_getpid), "300") != 0)
		ret = 5;
	else if (oom_adj_write(S0(SYS_getpid), "0") != 0)
		ret = 6;
	(void)S2(SYS_kill, child, SIGKILL);
	(void)conf_child_status(child, &status, WAIT_MS);
	return ret;
}

/*
 * proc(5) oom_score_adj: the owner of a process may raise its bias, and
 * lower it again down to oom_score_adj_min; below that it takes
 * CAP_SYS_RESOURCE (EACCES).
 */
int proc_oom_score_adj_child(void)
{
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S3(SYS_setresgid, CHILD_UID, CHILD_UID, CHILD_UID) != 0 ||
		    S3(SYS_setresuid, CHILD_UID, CHILD_UID, CHILD_UID) != 0)
			rt_exit(120);
		rt_exit(oom_adj_unprivileged());
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

static long clone3(struct conf_clone_args *args, unsigned long size)
{
	return S2(SYS_clone3, args, size);
}

static void usr1_handler(int sig)
{
	(void)sig;
}

/* clone3(2): struct clone_args checked as Linux clone3_args_valid(). */
int proc_clone3(void)
{
	struct conf_clone_args args;
	struct ksigaction old;
	int status = 0;
	int ptid = 0;
	long pid;

	rt_fill(&args, 0, sizeof(args));
	args.exit_signal = SIGCHLD;
	EXPECT_ERR(clone3(&args, CLONE_ARGS_SIZE_VER0 - 8), EINVAL);
	EXPECT_ERR(clone3(&args, RT_PAGE + 8), E2BIG);
	args.pad[0] = 1;
	EXPECT_ERR(clone3(&args, sizeof(args)), E2BIG);
	args.pad[0] = 0;
	EXPECT_ERR(clone3((void *)RT_NONCANONICAL, CLONE_ARGS_SIZE_VER0),
		   EFAULT);
	args.exit_signal = 65;
	EXPECT_ERR(clone3(&args, CLONE_ARGS_SIZE_VER0), EINVAL);
	args.exit_signal = SIGCHLD;
	args.flags = CONF_CLONE_PARENT;
	EXPECT_ERR(clone3(&args, CLONE_ARGS_SIZE_VER0), EINVAL);
	args.flags = CONF_CLONE_CLEAR_SIGHAND | CONF_CLONE_SIGHAND;
	EXPECT_ERR(clone3(&args, CLONE_ARGS_SIZE_VER0), EINVAL);
	args.flags = 0;
	args.stack = 0x10000;
	EXPECT_ERR(clone3(&args, CLONE_ARGS_SIZE_VER0), EINVAL);
	args.stack = 0;

	/* A fork: the child sees 0, the parent its pid and SETTID word. */
	args.flags = CONF_CLONE_PARENT_SETTID;
	args.parent_tid = (unsigned long)&ptid;
	OK(pid, clone3(&args, sizeof(args)));
	if (pid == 0)
		rt_exit(CHILD_EXIT);
	EXPECT(ptid, pid);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, CHILD_EXIT << 8);

	/* CLONE_CLEAR_SIGHAND: the child starts with default handlers. */
	EXPECT(rt_sigaction(SIGUSR1, usr1_handler, 0, 0), 0);
	rt_fill(&args, 0, sizeof(args));
	args.flags = CONF_CLONE_CLEAR_SIGHAND;
	args.exit_signal = SIGCHLD;
	OK(pid, clone3(&args, CLONE_ARGS_SIZE_VER2));
	if (pid == 0)
	{
		if (rt_sigaction(SIGUSR1, SIG_DFL, 0, &old) != 0)
			rt_exit(120);
		rt_exit(old.handler == SIG_DFL ? CHILD_EXIT : 121);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, CHILD_EXIT << 8);
	EXPECT(rt_sigaction(SIGUSR1, SIG_DFL, 0, &old), 0);
	CHECK(old.handler == usr1_handler);
	return CONF_PASS;
}

static int fd_open(long fd)
{
	return S3(SYS_fcntl, fd, F_GETFD, 0) >= 0;
}

static volatile int g_unshared = -1;

static int unshare_and_close(void *arg)
{
	long fd = (long)arg;

	if (S3(SYS_close_range, fd, fd, CONF_CLOSE_RANGE_UNSHARE) != 0)
		g_unshared = 2;
	else
		g_unshared = fd_open(fd) ? 3 : 0;
	return 0;
}

/* close_range(2): a range closed, marked close-on-exec, or unshared first. */
int proc_close_range(void)
{
	static char stack[16384] __attribute__((aligned(16)));
	int status = 0;
	long src;
	long tid;
	long i;

	OK(src, conf_creat("range", 0));
	for (i = 0; i < 4; i++)
		EXPECT(S3(SYS_dup3, src, FD_BASE + i, 0), FD_BASE + i);
	EXPECT_ERR(S3(SYS_close_range, FD_BASE, FD_BASE + 3, 1U << 5), EINVAL);
	EXPECT_ERR(S3(SYS_close_range, FD_BASE + 1, FD_BASE, 0), EINVAL);
	EXPECT(S3(SYS_close_range, FD_BASE + 1, FD_BASE + 2, 0), 0);
	CHECK(fd_open(FD_BASE) && fd_open(FD_BASE + 3));
	CHECK(!fd_open(FD_BASE + 1) && !fd_open(FD_BASE + 2));
	EXPECT(S3(SYS_close_range, FD_BASE, FD_BASE + 3,
		  CONF_CLOSE_RANGE_CLOEXEC), 0);
	EXPECT(S3(SYS_fcntl, FD_BASE, F_GETFD, 0), FD_CLOEXEC);
	EXPECT(S3(SYS_fcntl, FD_BASE + 3, F_GETFD, 0), FD_CLOEXEC);
	EXPECT(S3(SYS_close_range, FD_BASE, ~0U, 0), 0);
	CHECK(!fd_open(FD_BASE) && !fd_open(FD_BASE + 3));

	/* A thread that unshares its table first closes only its own copy. */
	EXPECT(S3(SYS_dup3, src, FD_BASE, 0), FD_BASE);
	OK(tid, rt_fork());
	if (tid == 0)
	{
		long start = rt_now_ms();

		if (rt_clone_fn(THREAD_FLAGS, stack + sizeof(stack),
				unshare_and_close, (void *)(long)FD_BASE) < 0)
			rt_exit(120);
		while (g_unshared < 0 && rt_now_ms() - start < WAIT_MS)
			rt_sleep_ms(2);
		if (g_unshared != 0)
			rt_exit(121 + (g_unshared > 0 ? g_unshared : 0));
		rt_exit(fd_open(FD_BASE) ? 0 : 122);
	}
	EXPECT(conf_child_status(tid, &status, WAIT_MS), tid);
	EXPECT(status, 0);
	EXPECT(S1(SYS_close, FD_BASE), 0);
	S1(SYS_close, src);
	return CONF_PASS;
}

/* posix_fadvise(2) and readahead(2): advice only, with Linux's errors. */
int fs_fadvise_readahead(void)
{
	int pipefd[2];
	long fd;
	long wfd;

	OK(fd, conf_creat("advice", "some data to advise on\n"));
	S1(SYS_close, fd);
	OK(fd, S4(SYS_openat, AT_FDCWD, "advice", O_RDONLY, 0));
	OK(wfd, S4(SYS_openat, AT_FDCWD, "advice", O_WRONLY, 0));
	EXPECT(S4(SYS_fadvise64, fd, 0, 0, CONF_FADV_NORMAL), 0);
	EXPECT(S4(SYS_fadvise64, fd, 0, 4096, CONF_FADV_WILLNEED), 0);
	EXPECT(S4(SYS_fadvise64, fd, 4096, 1, CONF_FADV_NOREUSE), 0);
	EXPECT(S4(SYS_fadvise64, wfd, 0, 0, CONF_FADV_WILLNEED), 0);
	EXPECT_ERR(S4(SYS_fadvise64, fd, 0, 0, CONF_FADV_BAD), EINVAL);
	EXPECT_ERR(S4(SYS_fadvise64, fd, 0, -1L, CONF_FADV_NORMAL), EINVAL);
	EXPECT_ERR(S4(SYS_fadvise64, 999, 0, 0, CONF_FADV_NORMAL), EBADF);
	EXPECT(S3(SYS_readahead, fd, 0, 4096), 0);
	EXPECT_ERR(S3(SYS_readahead, wfd, 0, 4096), EBADF);
	EXPECT_ERR(S3(SYS_readahead, 999, 0, 4096), EBADF);
	EXPECT(S2(SYS_pipe2, pipefd, 0), 0);
	/* generic_fadvise(): a FIFO is ESPIPE; readahead() wants a file. */
	EXPECT_ERR(S4(SYS_fadvise64, pipefd[0], 0, 0, CONF_FADV_NORMAL), ESPIPE);
	EXPECT_ERR(S4(SYS_fadvise64, pipefd[0], 0, 0, CONF_FADV_BAD), ESPIPE);
	EXPECT_ERR(S3(SYS_readahead, pipefd[0], 0, 4096), EINVAL);
	S1(SYS_close, pipefd[0]);
	S1(SYS_close, pipefd[1]);
	S1(SYS_close, wfd);
	S1(SYS_close, fd);
	return CONF_PASS;
}

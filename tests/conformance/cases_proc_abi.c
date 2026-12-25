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

